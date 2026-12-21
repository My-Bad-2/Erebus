module erebus.kernel;

import erebus.base;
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
// A child its parent can't reach would run on with nobody to manage it, so if the capability
// can't be handed over, the child is ended. The parent can still collect it by ID.
[[nodiscard]] std::expected<ipc::CapId, Error> hand_over(
    ipc::CSpace& cspace, const ipc::CapRef<ipc::ProcessCap>& child) noexcept {
  auto id = cspace.insert(*child, ipc::CapRights::All);
  if (!id) [[unlikely]] {
    child->process().exit(proc::EXIT_FAULT);
  }

  return id;
}
}  // namespace

std::int64_t proc_create(const Frame& frame) noexcept {
  auto parent_id = frame.cap_arg<2>();
  auto cspace = caller_cspace();
  if (Error error = first_error(parent_id, cspace); error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  std::array<char, proc::Process::MAX_NAME_LEN> buffer{};
  auto name = copy_string_from_user(frame.address<0>(), frame.arg<1>(), buffer);
  if (!name) [[unlikely]] {
    return encode_error(name.error());
  }

  // Null makes it a child of the calling process. Another parent takes a capability that may
  // manage it, which also keeps it from going away meanwhile.
  proc::Process* parent = nullptr;
  ipc::Held<ipc::ProcessCap> held_parent{};
  if (!parent_id->is_null()) {
    auto acquired = (*cspace)->acquire<ipc::ProcessCap>(
        *parent_id, ipc::CapRights::Write | ipc::CapRights::Manage);
    if (!acquired) [[unlikely]] {
      return encode_error(acquired.error());
    }

    held_parent = std::move(*acquired);
    parent = &held_parent.object->process();
  }

  auto child = ipc::ProcessCap::create(*name, parent);
  if (!child) [[unlikely]] {
    return encode_error(child.error());
  }

  auto id = (*cspace)->insert(**child, ipc::CapRights::All);
  if (!id) [[unlikely]] {
    (*child)->process().discard();
  }

  return to_rax(id);
}

std::int64_t proc_fork(const Frame& frame) noexcept {
  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  std::array<char, proc::Process::MAX_NAME_LEN> buffer{};
  auto name = copy_string_from_user(frame.address<0>(), frame.arg<1>(), buffer);
  if (!name) [[unlikely]] {
    return encode_error(name.error());
  }

  proc::Process* self = proc::current_process();
  if (self == nullptr) [[unlikely]] {
    return encode_error(Error::InvalidState);
  }

  // The child has no fault endpoint until ThreadConfigure gives it one.
  auto child = ipc::ProcessCap::fork_from(*self, *name, frame.address<2>(), frame.arg<3>());
  if (!child) [[unlikely]] {
    return encode_error(child.error());
  }

  return to_rax(hand_over(**cspace, *child));
}

// Returns twice; see proc_fork_here in docs/syscalls.md for what the child gets.
std::int64_t proc_fork_here(const Frame& frame) noexcept {
  auto ctx = caller_context();
  if (!ctx) [[unlikely]] {
    return encode_error(ctx.error());
  }

  std::array<char, proc::Process::MAX_NAME_LEN> buffer{};
  auto name = copy_string_from_user(frame.address<0>(), frame.arg<1>(), buffer);
  if (!name) [[unlikely]] {
    return encode_error(name.error());
  }

  proc::Process* self = proc::current_process();
  if (self == nullptr || self == proc::kernel_process()) [[unlikely]] {
    return encode_error(Error::InvalidState);
  }

  const UserReturn& from = frame.from();
  hw::user::ResumeFrame at{
      .regs = frame.registers(),
      .rip = from.rip,
      .rsp = from.rsp,
      .rflags = from.rflags,
  };

  at.regs.rax = 0;
  at.regs.rdi = 0;
  at.regs.rcx = from.rip;
  at.regs.r11 = from.rflags;

  auto child = ipc::ProcessCap::fork_here(*self, *name, at, **ctx);
  if (!child) [[unlikely]] {
    return encode_error(child.error());
  }

  auto id = hand_over(*(*ctx)->cspace(), *child);
  if (!id) [[unlikely]] {
    return encode_error(id.error());
  }

  frame.set_second_result((*child)->pid());
  return to_rax(id);
}

std::int64_t proc_exit(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  if (!proc_id) [[unlikely]] {
    return encode_error(proc_id.error());
  }

  auto status = static_cast<int>(frame.arg<1>());
  if (proc_id->is_null()) [[likely]] {
    proc::Process* self = proc::current_process();
    if (self == nullptr || self == proc::kernel_process()) [[unlikely]] {
      return encode_error(Error::InvalidState);
    }

    // The thread goes back toward ring 3, and sched::Scheduler::return_to_user() ends it there.
    self->exit(status);
    return 0;
  }

  return to_rax(acquire_cap<ipc::ProcessCap>(*proc_id).and_then(
      [&](const auto& process) { return process.object->terminate(process.rights, status); }));
}

std::int64_t proc_wait(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  if (!proc_id || frame.arg<1>() > 0xFFFFFFFFull) [[unlikely]] {
    return encode_error(!proc_id ? proc_id.error() : Error::InvalidArgument);
  }

  auto target = static_cast<proc::ProcessId>(frame.arg<1>());
  std::uint64_t timeout = frame.arg<2>();
  memory::VirtualAddress status_at = frame.address<3>();

  // Checked first: once a child is collected, it cannot be waited for again.
  if (!status_at.is_null() && !hw::user::is_user_range(status_at, sizeof(int))) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  int status = 0;
  std::expected<proc::ProcessId, Error> collected;

  if (proc_id->is_null()) [[likely]] {
    proc::Process* self = proc::current_process();
    if (self == nullptr) [[unlikely]] {
      return encode_error(Error::InvalidState);
    }

    collected = timeout == 0 ? self->wait_child(target, &status)
                             : self->wait_child_for(target, nanoseconds(timeout), &status);
  } else {
    auto process = acquire_cap<ipc::ProcessCap>(*proc_id);
    if (!process) [[unlikely]] {
      return encode_error(process.error());
    }

    if (timeout == 0) {
      collected = process->object->wait_child(process->rights, target, &status);
    } else {
      collected =
          process->object->wait_child_for(process->rights, target, nanoseconds(timeout), &status);
    }
  }

  if (!collected) [[unlikely]] {
    return encode_error(collected.error());
  }

  if (!status_at.is_null()) {
    if (auto copied = copy_to_user(status_at, status); !copied) [[unlikely]] {
      return encode_error(copied.error());
    }
  }

  return to_rax(collected);
}

std::int64_t proc_id(const Frame& frame) noexcept {
  auto proc_cap = frame.cap_arg<0>();
  if (!proc_cap) [[unlikely]] {
    return encode_error(proc_cap.error());
  }

  if (proc_cap->is_null()) [[likely]] {
    const proc::Process* self = proc::current_process();
    if (self == nullptr) [[unlikely]] {
      return encode_error(Error::InvalidState);
    }

    return self->pid();
  }

  return to_rax(acquire_cap<ipc::ProcessCap>(*proc_cap, ipc::CapRights::Read)
                    .transform([](const auto& process) { return process.object->pid(); }));
}

std::int64_t proc_grant(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  auto cap_id = frame.cap_arg<1>();
  auto mask = rights_arg(frame.arg<2>());
  auto cspace = caller_cspace();

  Error error = first_error(proc_id, cap_id, mask, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto process = (*cspace)->acquire<ipc::ProcessCap>(*proc_id);
  if (!process) [[unlikely]] {
    return encode_error(process.error());
  }

  return to_rax(process->object->grant(process->rights, **cspace, *cap_id, *mask, frame.arg<3>()));
}
}  // namespace kernel::core::syscall::handlers
