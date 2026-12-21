module;

#include <macros/assert.hpp>

module erebus.kernel;

import :base;
import std;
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
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::ipc {
namespace {
using Guard = utils::IrqSaveGuard<utils::QSpinlock>;

struct SpawnSetup {
  CSpace* cspace;
  Endpoint* fault_endpoint;
  std::uint64_t fault_badge;
  memory::VirtualAddress user_buffer{};  // Where the thread's user code keeps its IpcBuffer.
  CapRef<ThreadCap> result{};
};

std::expected<void, Error> attach_spawned(sched::Thread& thread, void* context) noexcept {
  auto& setup = *static_cast<SpawnSetup*>(context);
  auto attached = ThreadCap::attach(thread, setup.cspace);
  if (!attached) [[unlikely]] {
    return std::unexpected(attached.error());
  }

  if (setup.fault_endpoint != nullptr) {
    (void)(*attached)->set_fault_endpoint(CapRights::Manage, setup.fault_endpoint,
                                          setup.fault_badge);
  }

  // Before the thread runs, nothing else is in its context, as set_user_buffer() wants.
  if (!setup.user_buffer.is_null()) {
    (*attached)->ipc_context().set_user_buffer(setup.user_buffer);
  }

  setup.result = std::move(*attached);
  return {};
}
}  // namespace

ThreadCap::ThreadCap(sched::Thread& thread, CSpace* cspace) noexcept
    : m_thread(&thread), m_tid(thread.tid()), m_ipc(&thread, cspace, &m_buffer) {
  m_ipc.m_owner = this;

  // User code says where its own buffer is before it can use this one (see set_user_buffer()).
  if (!thread.is_kthread()) {
    m_ipc.set_user_buffer(memory::VirtualAddress{});
  }
}

ThreadCap::~ThreadCap() noexcept {
  // The thread is gone: it held a reference until then.
  KASSERT(m_thread == nullptr);
  if (Endpoint* endpoint = std::exchange(m_fault_endpoint, nullptr)) {
    endpoint->release_ref();
  }
}

std::expected<CapRef<ThreadCap>, Error> ThreadCap::attach(sched::Thread& thread,
                                                          CSpace* cspace) noexcept {
  // A user thread's counts against its process's tree, with the rest of what the thread takes.
  const proc::Process* process = thread.process();
  auto cap = create_charged(process != nullptr ? process->quota() : nullptr, thread, cspace);
  if (!cap) [[unlikely]] {
    return cap;
  }

  ThreadCap& self = **cap;
  self.m_next_hook = thread.destroy_hook();
  self.m_next_cookie = thread.destroy_cookie();
  thread.set_destroy_hook(&ThreadCap::on_thread_destroyed, &self);
  thread.set_ipc_context(&self.m_ipc);

  self.add_ref();
  return cap;
}

void ThreadCap::on_thread_destroyed(sched::Thread* thread, void* self) noexcept {
  auto& cap = *static_cast<ThreadCap*>(self);

  // Abandon IPC state (CSpace ref, pending replies, bound notification) before clearing m_thread
  // so any caller observing !is_alive() cannot finish CSpace teardown before m_cspace is dropped.
  cap.m_ipc.abandon();

  {
    Guard guard{cap.m_lock};
    cap.m_thread = nullptr;
  }

  if (cap.m_next_hook != nullptr) {
    cap.m_next_hook(thread, cap.m_next_cookie);
  }

  cap.release_ref();
}

std::expected<CapRef<ThreadCap>, Error> ThreadCap::create_kernel_thread(
    std::string_view name, sched::Thread::RawEntryFn entry, void* arg, CSpace* cspace,
    const sched::ThreadCreateOptions& opts) noexcept {
  auto thread = sched::Thread::create_kernel(name, entry, arg, opts);
  if (!thread) [[unlikely]] {
    return std::unexpected(thread.error());
  }

  auto cap = attach(**thread, cspace);
  if (!cap) [[unlikely]] {
    (void)sched::Thread::destroy(*thread);
    return cap;
  }

  auto started = sched::Scheduler::enqueue(*thread);
  if (!started) [[unlikely]] {
    (void)sched::Thread::destroy(*thread);
    return std::unexpected(started.error());
  }

  return cap;
}

bool ThreadCap::is_alive() const noexcept {
  Guard guard{m_lock};
  return m_thread != nullptr;
}

std::expected<void, Error> ThreadCap::request_exit(CapRights rights) const noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  Guard guard{m_lock};
  if (m_thread == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  // The thread may be spinning in ring 3 on another CPU, which only an interrupt brings back in.
  sched::Scheduler::request_exit(*m_thread);
  return {};
}

std::expected<sched::ThreadStats, Error> ThreadCap::read_stats(CapRights rights) const noexcept {
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  Guard guard{m_lock};
  if (m_thread == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return m_thread->stats();
}

std::expected<void, Error> ThreadCap::bind_notification(CapRights rights,
                                                        Notification& notification) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (!is_alive()) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return notification.bind(m_ipc);
}

std::expected<void, Error> ThreadCap::unbind_notification(CapRights rights) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  utils::rcu::ReadGuard rcu;
  if (Notification* bound = m_ipc.bound_notification()) {
    bound->unbind(m_ipc);
  }

  return {};
}

static std::expected<void, Error> swap_fault_endpoint(utils::QSpinlock& lock, Endpoint*& slot,
                                                      std::uint64_t& slot_badge, CapRights rights,
                                                      Endpoint* endpoint,
                                                      std::uint64_t badge) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (endpoint != nullptr) {
    endpoint->add_ref();
  }

  Endpoint* previous;
  {
    Guard guard{lock};
    previous = std::exchange(slot, endpoint);
    slot_badge = badge;
  }

  if (previous != nullptr) {
    previous->release_ref();
  }

  return {};
}

std::expected<void, Error> ThreadCap::set_fault_endpoint(CapRights rights, Endpoint* endpoint,
                                                         std::uint64_t badge) noexcept {
  return swap_fault_endpoint(m_lock, m_fault_endpoint, m_fault_badge, rights, endpoint, badge);
}

std::expected<void, Error> ThreadCap::send_fault(FaultMsgLabel label, std::uint64_t arg0,
                                                 std::uint64_t arg1, std::uint64_t rip) noexcept {
  KASSERT(m_ipc.thread() == sched::current());

  CapRef<Endpoint> endpoint;
  std::uint64_t badge;
  {
    Guard guard{m_lock};
    endpoint = CapRef<Endpoint>::share(m_fault_endpoint);
    badge = m_fault_badge;
  }

  if (!endpoint) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  Message request{std::to_underlying(label), arg0, arg1, rip, m_tid};
  Message answer{};
  if (auto called = endpoint->call(m_ipc, request, answer, badge, CapRights::Write); !called)
      [[unlikely]] {
    return called;
  }

  if (has_msg_flag(answer.tag.get_flags(), MsgFlags::KernelError) ||
      answer.tag.error() != Error::Success) [[unlikely]] {
    return std::unexpected(answer.tag.error() != Error::Success ? answer.tag.error()
                                                                : Error::PageFault);
  }

  return {};
}

bool ThreadCap::forward_fault(const hw::interrupts::Event& event) noexcept {
  using hw::interrupts::InterruptVector;

  // Page fault error code bits: the access was a "write", or an "instruction fetch".
  constexpr std::uint16_t PF_WRITE = 1u << 1;
  constexpr std::uint16_t PF_FETCH = 1u << 4;

  ThreadCap* self = current();
  if (self == nullptr) [[unlikely]] {
    return false;
  }

  auto label = FaultMsgLabel::UserException;
  std::uint64_t what = event.vector;
  std::uint64_t detail = event.error_code;
  if (event.vector == std::to_underlying(InterruptVector::PageFault)) {
    using memory::vmm::AccessFlags;
    label = FaultMsgLabel::PageFault;
    what = event.payload;
    AccessFlags access = (event.error_code & PF_WRITE) != 0   ? AccessFlags::Write
                         : (event.error_code & PF_FETCH) != 0 ? AccessFlags::Execute
                                                              : AccessFlags::Read;
    detail = std::to_underlying(access);
  }

  // Exceptions come in with interrupts off. User code always runs with them on, and holds
  // nothing, so the thread may block here as it would in a system call.
  hw::irq::enable();
  KASSERT(hw::percpu::can_sleep());
  auto answered = self->send_fault(label, what, detail, event.rip);
  hw::irq::disable();

  return answered.has_value();
}

class ProcessCap::SpaceLoan {
  proc::Process& m_process;
  memory::vmm::AddressSpace* m_space;

 public:
  explicit SpaceLoan(proc::Process& process) noexcept
      : m_process(process), m_space(process.acquire_address_space()) {}

  ~SpaceLoan() noexcept {
    if (m_space != nullptr) {
      m_process.release_address_space();
    }
  }

  SpaceLoan(const SpaceLoan&) = delete;
  SpaceLoan& operator=(const SpaceLoan&) = delete;

  [[nodiscard]] memory::vmm::AddressSpace* get() const noexcept { return m_space; }
};

ProcessCap::ProcessCap(proc::Process& process, CapRef<CSpace> cspace) noexcept
    : m_process(&process), m_pid(process.pid()), m_cspace(std::move(cspace)) {
  m_process->retain();
}

ProcessCap::~ProcessCap() noexcept {
  if (Endpoint* endpoint = std::exchange(m_fault_endpoint, nullptr)) {
    endpoint->release_ref();
  }

  m_process->release();
}

std::expected<CapRef<ProcessCap>, Error> ProcessCap::create(std::string_view name,
                                                            proc::Process* parent) noexcept {
  auto process = proc::Process::create(name, parent);
  if (!process) [[unlikely]] {
    return std::unexpected(process.error());
  }

  auto cap = wrap(**process);
  if (!cap) [[unlikely]] {
    (*process)->discard();
  }

  return cap;
}

std::expected<CapRef<ProcessCap>, Error> ProcessCap::wrap(proc::Process& process,
                                                          CSpace* cspace) noexcept {
  CapRef<CSpace> space;
  if (cspace != nullptr) {
    space = CapRef<CSpace>::share(cspace);
  } else if (auto made = CSpace::create_charged(process.quota())) [[likely]] {
    space = std::move(*made);
  } else {
    return std::unexpected(made.error());
  }

  return create_charged(process.quota(), process, std::move(space));
}

std::expected<CapRef<ThreadCap>, Error> ThreadCap::spawn_user(
    proc::Process& process, CSpace* cspace, std::string_view name, memory::VirtualAddress entry,
    std::uint64_t arg, const sched::UserThreadCreateOptions& opts, Endpoint* fault_endpoint,
    std::uint64_t fault_badge) noexcept {
  SpawnSetup setup{
      .cspace = cspace,
      .fault_endpoint = fault_endpoint,
      .fault_badge = fault_badge,
  };

  auto thread = process.spawn_thread(name, entry, arg, opts, &attach_spawned, &setup);
  if (!thread) [[unlikely]] {
    return std::unexpected(thread.error());
  }

  return std::move(setup.result);
}

std::expected<CapRef<ThreadCap>, Error> ProcessCap::spawn_thread(
    CapRights rights, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg,
    const sched::UserThreadCreateOptions& opts) const noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  CapRef<Endpoint> fault_endpoint;
  std::uint64_t fault_badge;
  {
    Guard guard{m_lock};
    fault_endpoint = CapRef<Endpoint>::share(m_fault_endpoint);
    fault_badge = m_fault_badge;
  }

  return ThreadCap::spawn_user(*m_process, m_cspace.get(), name, entry, arg, opts,
                               fault_endpoint.get(), fault_badge);
}

std::expected<CapRef<ProcessCap>, Error> ProcessCap::fork_from(
    proc::Process& parent, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg,
    const sched::UserThreadCreateOptions& opts, Endpoint* fault_endpoint,
    std::uint64_t fault_badge) noexcept {
  // The CSpace comes first: the child's thread needs it for its IPC context before it may run.
  auto cspace = CSpace::create_charged(parent.quota());
  if (!cspace) [[unlikely]] {
    return std::unexpected(cspace.error());
  }

  SpawnSetup setup{
      .cspace = cspace->get(),
      .fault_endpoint = fault_endpoint,
      .fault_badge = fault_badge,
  };

  auto child = parent.fork(name, entry, arg, opts, &attach_spawned, &setup);
  if (!child) [[unlikely]] {
    return std::unexpected(child.error());
  }

  return wrap_forked(**child, *cspace->get(), fault_endpoint, fault_badge);
}

std::expected<CapRef<ProcessCap>, Error> ProcessCap::fork_here(
    proc::Process& parent, std::string_view name, const hw::user::ResumeFrame& at,
    const ThreadIpcContext& caller, Endpoint* fault_endpoint, std::uint64_t fault_badge) noexcept {
  // The child carries on as the caller was, so it has the caller's capabilities, under the IDs it
  // knows them by, before its thread may run.
  auto cspace = CSpace::create_charged(parent.quota());
  if (!cspace) [[unlikely]] {
    return std::unexpected(cspace.error());
  }

  if (caller.cspace() != nullptr) {
    if (auto copied = caller.cspace()->copy_into(**cspace); !copied) [[unlikely]] {
      return std::unexpected(copied.error());
    }
  }

  // And its IpcBuffer, which the address space has a copy of where it was.
  SpawnSetup setup{
      .cspace = cspace->get(),
      .fault_endpoint = fault_endpoint,
      .fault_badge = fault_badge,
      .user_buffer = caller.user_buffer(),
  };

  auto child = parent.fork_here(name, at, &attach_spawned, &setup);
  if (!child) [[unlikely]] {
    return std::unexpected(child.error());
  }

  return wrap_forked(**child, *cspace->get(), fault_endpoint, fault_badge);
}

std::expected<CapRef<ProcessCap>, Error> ProcessCap::wrap_forked(
    proc::Process& child, CSpace& cspace, Endpoint* fault_endpoint,
    std::uint64_t fault_badge) noexcept {
  auto cap = wrap(child, &cspace);
  if (!cap) [[unlikely]] {
    child.exit(proc::EXIT_FAULT);
    return cap;
  }

  // Nobody else has the new capability yet, so no lock.
  if (fault_endpoint != nullptr) {
    fault_endpoint->add_ref();
    (*cap)->m_fault_endpoint = fault_endpoint;
    (*cap)->m_fault_badge = fault_badge;
  }

  return cap;
}

std::expected<CapRef<ProcessCap>, Error> ProcessCap::fork(
    CapRights rights, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg,
    const sched::UserThreadCreateOptions& opts) const noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  // The address space is copied, so it has to stay while that happens.
  SpaceLoan loan{*m_process};
  if (loan.get() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  CapRef<Endpoint> fault_endpoint;
  std::uint64_t fault_badge;
  {
    Guard guard{m_lock};
    fault_endpoint = CapRef<Endpoint>::share(m_fault_endpoint);
    fault_badge = m_fault_badge;
  }

  return fork_from(*m_process, name, entry, arg, opts, fault_endpoint.get(), fault_badge);
}

std::expected<void, Error> ProcessCap::terminate(CapRights rights, int status) const noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (m_pid == proc::KERNEL_PID) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  m_process->exit(status);
  return {};
}

std::expected<proc::ProcessId, Error> ProcessCap::wait_child(CapRights rights,
                                                             proc::ProcessId target,
                                                             int* status) const noexcept {
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return m_process->wait_child(target, status);
}

std::expected<proc::ProcessId, Error> ProcessCap::wait_child_for(CapRights rights,
                                                                 proc::ProcessId target,
                                                                 klib::Duration timeout,
                                                                 int* status) const noexcept {
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return m_process->wait_child_for(target, timeout, status);
}

std::expected<void, Error> ProcessCap::set_fault_endpoint(CapRights rights, Endpoint* endpoint,
                                                          std::uint64_t badge) noexcept {
  return swap_fault_endpoint(m_lock, m_fault_endpoint, m_fault_badge, rights, endpoint, badge);
}

std::expected<memory::VirtualAddress, Error> ProcessCap::allocate(
    CapRights rights, std::size_t size, memory::vmm::AccessFlags access,
    memory::vmm::PageSize page_size, memory::VirtualAddress hint) const noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  SpaceLoan loan{*m_process};
  if (loan.get() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return loan.get()->alloc(size, access, memory::vmm::CacheMode::WriteBack, page_size,
                           memory::vmm::VMAType::Anonymous, 0, hint);
}

std::expected<memory::VirtualAddress, Error> ProcessCap::map_shared(
    CapRights rights, const CSpace& source, CapId object, memory::vmm::AccessFlags access,
    std::size_t first_page, std::size_t pages, memory::VirtualAddress hint) const noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  auto held = source.acquire<SharedVmObject>(object);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  SpaceLoan loan{*m_process};
  if (loan.get() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return held->object->map_into(*loan.get(), held->rights, access, first_page, pages, hint);
}

std::expected<memory::VirtualAddress, Error> ProcessCap::map_mmio(
    CapRights rights, const CSpace& source, CapId region, std::size_t offset, std::size_t length,
    memory::VirtualAddress hint) const noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  auto held = source.acquire<MmioRegion>(region);
  if (!held) [[unlikely]] {
    return std::unexpected(held.error());
  }

  SpaceLoan loan{*m_process};
  if (loan.get() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return held->object->map_into(*loan.get(), held->rights, offset, length, true, hint);
}

std::expected<void, Error> ProcessCap::protect(CapRights rights, memory::VirtualAddress address,
                                               std::size_t size,
                                               memory::vmm::AccessFlags access) const noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  SpaceLoan loan{*m_process};
  if (loan.get() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return loan.get()->protect(address, size, access);
}

std::expected<void, Error> ProcessCap::unmap(CapRights rights,
                                             memory::VirtualAddress address) const noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  SpaceLoan loan{*m_process};
  if (loan.get() == nullptr) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  return loan.get()->free(address);
}

std::expected<CapId, Error> ProcessCap::grant(CapRights rights, const CSpace& source, CapId cap,
                                              CapRights mask, std::uint64_t badge) const noexcept {
  if (!has_rights(rights, CapRights::Grant)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (badge == 0) {
    return source.copy(cap, *m_cspace, mask);
  }

  return source.mint_with_mask(cap, *m_cspace, mask, badge);
}

std::expected<void, Error> ThreadCap::set_priority(CapRights rights,
                                                   sched::PriorityClass prio) const noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  sched::Thread* thread;
  {
    Guard guard{m_lock};
    if (m_thread == nullptr) [[unlikely]] {
      return std::unexpected(Error::InvalidState);
    }

    m_thread->retain();
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (m_thread->state() == sched::ThreadState::Dead) [[unlikely]] {
      m_thread->release();
      return std::unexpected(Error::InvalidState);
    }

    thread = m_thread;
  }

  sched::Mutex::set_base_priority(*thread, sched::Priority::of(prio));
  thread->release();
  return {};
}
}  // namespace kernel::core::ipc
