module erebus.kernel;

import std;
import :base;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :priv_syscall_handlers;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::syscall::handlers {
namespace {
std::expected<void, Error> configure_thread(ipc::ThreadCap& thread, ipc::CapRights rights,
                                            const ipc::CSpace& cspace, ipc::CapId notification_id,
                                            ipc::Endpoint* fault_endpoint,
                                            std::uint64_t fault_badge) noexcept {
  if (!notification_id.is_null()) {
    auto notification = cspace.acquire<ipc::Notification>(notification_id, ipc::CapRights::Read);
    if (!notification) [[unlikely]] {
      return std::unexpected(notification.error());
    }

    auto bound = thread.bind_notification(rights, *notification->object);
    if (!bound) [[unlikely]] {
      return bound;
    }
  } else {
    auto unbound = thread.unbind_notification(rights);
    if (!unbound) [[unlikely]] {
      return unbound;
    }
  }

  return thread.set_fault_endpoint(rights, fault_endpoint, fault_badge);
}

[[nodiscard]] std::expected<sched::PriorityClass, Error> parse_user_priority(
    std::uint64_t raw) noexcept {
  if (raw < std::to_underlying(sched::PriorityClass::Background) ||
      raw > std::to_underlying(sched::PriorityClass::RealTime)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return static_cast<sched::PriorityClass>(raw);
}
}  // namespace

std::int64_t thread_spawn(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  auto cspace = caller_cspace();

  Error error = first_error(proc_id, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  std::array<char, sched::Thread::MAX_NAME_LEN> buffer{};
  auto name = copy_string_from_user(frame.address<1>(), frame.arg<2>(), buffer);
  if (!name) [[unlikely]] {
    return encode_error(name.error());
  }

  memory::VirtualAddress entry = frame.address<3>();
  std::uint64_t arg = frame.arg<4>();

  std::expected<ipc::CapRef<ipc::ThreadCap>, Error> thread = std::unexpected(Error::InvalidState);
  if (proc_id->is_null()) [[likely]] {
    proc::Process* self = proc::current_process();
    if (self == nullptr || self == proc::kernel_process()) [[unlikely]] {
      return encode_error(Error::InvalidState);
    }

    thread = ipc::ThreadCap::spawn_user(*self, *cspace, *name, entry, arg);
  } else {
    auto process = (*cspace)->acquire<ipc::ProcessCap>(*proc_id);
    if (!process) [[unlikely]] {
      return encode_error(process.error());
    }

    thread = process->object->spawn_thread(process->rights, *name, entry, arg);
  }

  if (!thread) [[unlikely]] {
    return encode_error(thread.error());
  }

  auto inserted = (*cspace)->insert(**thread, ipc::CapRights::All);
  if (!inserted) [[unlikely]] {
    (void)(*thread)->request_exit(ipc::CapRights::Manage);
  }

  return to_rax(inserted);
}

std::int64_t thread_exit(const Frame& frame) noexcept {
  auto thread_id = frame.cap_arg<0>();
  if (!thread_id) [[unlikely]] {
    return encode_error(thread_id.error());
  }

  if (thread_id->is_null()) [[likely]] {
    (void)sched::current()->request_exit();
    return 0;
  }

  return to_rax(acquire_cap<ipc::ThreadCap>(*thread_id).and_then([](const auto& thread) {
    return thread.object->request_exit(thread.rights);
  }));
}

std::int64_t thread_configure(const Frame& frame) noexcept {
  auto target_id = frame.cap_arg<0>();
  auto notification_id = frame.cap_arg<1>();
  auto fault_id = frame.cap_arg<2>();
  auto cspace = caller_cspace();

  Error error = first_error(target_id, notification_id, fault_id, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  std::uint64_t requested_badge = frame.arg<3>();
  ipc::Held<ipc::Endpoint> fault_endpoint{};
  std::uint64_t resolved_badge = 0;
  if (!fault_id->is_null()) {
    auto endpoint = (*cspace)->acquire<ipc::Endpoint>(*fault_id, ipc::CapRights::Write);
    if (!endpoint) [[unlikely]] {
      return encode_error(endpoint.error());
    }

    auto badge = resolve_badge(*endpoint, requested_badge);
    if (!badge) [[unlikely]] {
      return encode_error(badge.error());
    }

    resolved_badge = *badge;
    fault_endpoint = std::move(*endpoint);
  } else if (requested_badge != 0) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  if (target_id->is_null()) {
    ipc::ThreadCap* self = ipc::ThreadCap::current();
    if (self == nullptr) [[unlikely]] {
      return encode_error(Error::InvalidState);
    }

    return to_rax(configure_thread(*self, ipc::CapRights::All, **cspace, *notification_id,
                                   fault_endpoint.object.get(), resolved_badge));
  }

  auto thread = (*cspace)->acquire<ipc::ThreadCap>(*target_id);
  if (thread) {
    return to_rax(configure_thread(*thread->object, thread->rights, **cspace, *notification_id,
                                   fault_endpoint.object.get(), resolved_badge));
  }

  if (thread.error() != Error::InvalidArgument) [[unlikely]] {
    return encode_error(thread.error());
  }

  if (!notification_id->is_null()) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  auto process = (*cspace)->acquire<ipc::ProcessCap>(*target_id);
  if (!process) [[unlikely]] {
    return encode_error(process.error());
  }

  return to_rax(process->object->set_fault_endpoint(process->rights, fault_endpoint.object.get(),
                                                    resolved_badge));
}

std::int64_t thread_yield(const Frame&) noexcept {
  sched::Scheduler::yield();
  return 0;
}

std::int64_t thread_id(const Frame&) noexcept {
  return static_cast<std::int64_t>(sched::current()->tid());
}

std::int64_t thread_cpus(const Frame&) noexcept { return hw::smp::online_cpus(); }

std::int64_t thread_stats(const Frame& frame) noexcept {
  auto thread_id = frame.cap_arg<0>();
  if (!thread_id) [[unlikely]] {
    return encode_error(thread_id.error());
  }

  memory::VirtualAddress out = frame.address<1>();

  std::expected<sched::ThreadStats, Error> stats;
  if (thread_id->is_null()) [[likely]] {
    stats = sched::current()->stats();
  } else {
    stats = acquire_cap<ipc::ThreadCap>(*thread_id).and_then([](const auto& thread) {
      return thread.object->read_stats(thread.rights);
    });
  }

  return to_rax(
      stats.and_then([out](const sched::ThreadStats& value) { return copy_to_user(out, value); }));
}

std::int64_t thread_set_priority(const Frame& frame) noexcept {
  auto thread_id = frame.cap_arg<0>();
  auto prio = parse_user_priority(frame.arg<1>());
  Error error = first_error(thread_id, prio);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  if (thread_id->is_null()) [[likely]] {
    sched::Mutex::set_base_priority(*sched::current(), sched::Priority::of(*prio));
    return 0;
  }

  return to_rax(acquire_cap<ipc::ThreadCap>(*thread_id).and_then([prio](const auto& thread) {
    return thread.object->set_priority(thread.rights, *prio);
  }));
}
}  // namespace kernel::core::syscall::handlers
