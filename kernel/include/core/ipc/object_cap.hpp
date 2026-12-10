#pragma once

#include <chrono.hpp>
#include <cstdint>
#include <expected>
#include <string_view>

#include "core/cap.hpp"
#include "core/cspace.hpp"
#include "core/errors.hpp"
#include "core/ipc/driver_caps.hpp"
#include "core/ipc/endpoint.hpp"
#include "core/ipc/message.hpp"
#include "core/ipc/notification.hpp"
#include "hal/user.hpp"
#include "memory/address.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "proc/process.hpp"
#include "sched/thread.hpp"

namespace kernel::hw::interrupts {
struct Event;
}  // namespace kernel::hw::interrupts

namespace kernel::core::ipc {
enum class FaultMsgLabel : std::uint32_t {
  PageFault = 0xFA01u,      // regs: address, access, RIP, thread ID.
  UserException = 0xFA02u,  // regs: vector, error code, RIP, thread ID.
  CapFault = 0xFA03u,       // regs: the CapId, the error, RIP, thread ID.
};

class alignas(std::hardware_destructive_interference_size) ThreadCap final
    : public TypedCapObject<ThreadCap, CapType::Thread> {
 public:
  ThreadCap(sched::Thread& thread, CSpace* cspace) noexcept;
  ~ThreadCap() noexcept;

  // Requires: thread has not been handed to the scheduler, so that it cannot be gone meanwhile.
  [[nodiscard]] static std::expected<CapRef<ThreadCap>, Error> attach(sched::Thread& thread,
                                                                      CSpace* cspace) noexcept;

  [[nodiscard]] static std::expected<CapRef<ThreadCap>, Error> spawn_user(
      proc::Process& process, CSpace* cspace, std::string_view name, memory::VirtualAddress entry,
      std::uint64_t arg = 0, const sched::UserThreadCreateOptions& opts = {},
      Endpoint* fault_endpoint = nullptr, std::uint64_t fault_badge = 0) noexcept;

  [[nodiscard]] static std::expected<CapRef<ThreadCap>, Error> create_kernel_thread(
      std::string_view name, sched::Thread::RawEntryFn entry, void* arg, CSpace* cspace,
      const sched::ThreadCreateOptions& opts = {}) noexcept;

  [[nodiscard]] static ThreadIpcContext* current_context() noexcept {
    return sched::current()->ipc_context();
  }

  // The calling thread's, or null for a thread without one. The thread keeps it alive.
  [[nodiscard]] static ThreadCap* current() noexcept {
    const ThreadIpcContext* const ctx = current_context();
    return ctx != nullptr ? ctx->owner() : nullptr;
  }

  // Offers a fault from ring 3 that nothing resolved to the calling thread's fault endpoint, and
  // waits for the answer. True if the handler answered: the thread tries the instruction again.
  // Requires: on the faulting thread, from proc's user fault handler (docs/processes.md).
  [[nodiscard]] static bool forward_fault(const hw::interrupts::Event& event) noexcept;
  [[nodiscard]] bool is_alive() const noexcept;
  [[nodiscard]] sched::ThreadId tid() const noexcept { return m_tid; }
  [[nodiscard]] ThreadIpcContext& ipc_context() noexcept { return m_ipc; }
  [[nodiscard]] std::expected<void, Error> request_exit(CapRights rights) const noexcept;

  [[nodiscard]] std::expected<sched::ThreadStats, Error> read_stats(
      CapRights rights) const noexcept;

  [[nodiscard]] std::expected<void, Error> bind_notification(CapRights rights,
                                                             Notification& notification) noexcept;
  [[nodiscard]] std::expected<void, Error> unbind_notification(CapRights rights) noexcept;

  [[nodiscard]] std::expected<void, Error> set_fault_endpoint(CapRights rights, Endpoint* endpoint,
                                                              std::uint64_t badge) noexcept;

  // Requires: the calling thread is this one, and can sleep.
  [[nodiscard]] std::expected<void, Error> send_fault(FaultMsgLabel label, std::uint64_t arg0,
                                                      std::uint64_t arg1,
                                                      std::uint64_t rip) noexcept;

  [[nodiscard]] std::expected<void, Error> set_priority(CapRights rights,
                                                        sched::PriorityClass prio) const noexcept;

 private:
  static void on_thread_destroyed(sched::Thread* thread, void* self) noexcept;

  mutable utils::QSpinlock m_lock{};
  sched::Thread* m_thread;  // Null once destroyed. Under the lock.
  sched::ThreadId m_tid;
  sched::Thread::DestroyHookFn m_next_hook{nullptr};
  void* m_next_cookie{nullptr};

  Endpoint* m_fault_endpoint{nullptr};  // With a reference. Under the lock.
  std::uint64_t m_fault_badge{0};

  IpcBuffer m_buffer{};
  ThreadIpcContext m_ipc;
};

class alignas(std::hardware_destructive_interference_size) ProcessCap final
    : public TypedCapObject<ProcessCap, CapType::Process> {
 public:
  // Requires: the caller holds a reference to process, which this takes one of its own of.
  ProcessCap(proc::Process& process, CapRef<CSpace> cspace) noexcept;
  ~ProcessCap() noexcept;

  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> create(
      std::string_view name, proc::Process* parent = nullptr) noexcept;

  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> wrap(
      proc::Process& process, CSpace* cspace = nullptr) noexcept;

  [[nodiscard]] std::expected<CapRef<ThreadCap>, Error> spawn_thread(
      CapRights rights, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg = 0,
      const sched::UserThreadCreateOptions& opts = {}) const noexcept;

  // Requires: the caller keeps parent's address space there while it runs.
  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> fork_from(
      proc::Process& parent, std::string_view name, memory::VirtualAddress entry,
      std::uint64_t arg = 0, const sched::UserThreadCreateOptions& opts = {},
      Endpoint* fault_endpoint = nullptr, std::uint64_t fault_badge = 0) noexcept;

  // Requires: the calling thread is a user thread of parent, and caller is its IPC context.
  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> fork_here(
      proc::Process& parent, std::string_view name, const hw::user::ResumeFrame& at,
      const ThreadIpcContext& caller, Endpoint* fault_endpoint = nullptr,
      std::uint64_t fault_badge = 0) noexcept;

  [[nodiscard]] std::expected<CapRef<ProcessCap>, Error> fork(
      CapRights rights, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg = 0,
      const sched::UserThreadCreateOptions& opts = {}) const noexcept;

  [[nodiscard]] std::expected<void, Error> terminate(CapRights rights, int status) const noexcept;

  [[nodiscard]] std::expected<proc::ProcessId, Error> wait_child(
      CapRights rights, proc::ProcessId target = proc::ANY_CHILD,
      int* status = nullptr) const noexcept;

  [[nodiscard]] std::expected<proc::ProcessId, Error> wait_child_for(
      CapRights rights, proc::ProcessId target, klib::Duration timeout,
      int* status = nullptr) const noexcept;

  [[nodiscard]] std::expected<void, Error> set_fault_endpoint(CapRights rights, Endpoint* endpoint,
                                                              std::uint64_t badge) noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> allocate(
      CapRights rights, std::size_t size, memory::vmm::AccessFlags access,
      memory::vmm::PageSize page_size = memory::vmm::PageSize::Size4K,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> map_shared(
      CapRights rights, const CSpace& source, CapId object, memory::vmm::AccessFlags access,
      std::size_t first_page = 0, std::size_t pages = 0,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> map_mmio(
      CapRights rights, const CSpace& source, CapId region, std::size_t offset = 0,
      std::size_t length = 0,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<void, Error> protect(CapRights rights, memory::VirtualAddress address,
                                                   std::size_t size,
                                                   memory::vmm::AccessFlags access) const noexcept;

  [[nodiscard]] std::expected<void, Error> unmap(CapRights rights,
                                                 memory::VirtualAddress address) const noexcept;

  [[nodiscard]] std::expected<CapId, Error> grant(CapRights rights, const CSpace& source, CapId cap,
                                                  CapRights mask = CapRights::All,
                                                  std::uint64_t badge = 0) const noexcept;

  [[nodiscard]] proc::ProcessId pid() const noexcept { return m_pid; }
  [[nodiscard]] proc::Process& process() const noexcept { return *m_process; }
  [[nodiscard]] CSpace& cspace() const noexcept { return *m_cspace; }

 private:
  // The address space, borrowed for as long as this lives.
  class SpaceLoan;

  // The ProcessCap for a child just forked, with cspace and the fault endpoint its thread has.
  // A child that cannot have one is ended.
  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> wrap_forked(
      proc::Process& child, CSpace& cspace, Endpoint* fault_endpoint,
      std::uint64_t fault_badge) noexcept;

  proc::Process* m_process;  // With a reference.
  proc::ProcessId m_pid;
  CapRef<CSpace> m_cspace;

  mutable utils::QSpinlock m_lock{};
  Endpoint* m_fault_endpoint{nullptr};  // With a reference. Under the lock.
  std::uint64_t m_fault_badge{0};
};
}  // namespace kernel::core::ipc
