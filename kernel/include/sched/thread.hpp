#pragma once

#include <array>
#include <atomic>
#include <bitfield.hpp>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <linked_list.hpp>
#include <new>
#include <string_view>
#include <type_traits>

#include "core/errors.hpp"
#include "hal/fpu.hpp"
#include "hal/hal.hpp"
#include "memory/address.hpp"
#include "memory/quota.hpp"
#include "sched/eevdf.hpp"
#include "sched/priority.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::core::ipc {
class ThreadIpcContext;
}

namespace kernel::proc {
class Process;
}

namespace kernel::hw::user {
struct ResumeFrame;
}

namespace kernel::sched {
using ThreadId = std::uint64_t;
inline constexpr ThreadId INVALID_THREAD_ID{0};

inline constexpr std::size_t DEFAULT_KSTACK_SIZE = 32 * 1024;  // 32 KiB
inline constexpr std::size_t MIN_KSTACK_SIZE = 16 * 1024;      // 16 KiB
inline constexpr std::size_t STACK_ALIGNMENT = 16;

inline constexpr std::uint32_t NO_PREFERENCE = ~0u;

struct RunQueueTag {};
struct ReapQueueTag {};
struct ProcessThreadTag {};  // The threads of a proc::Process.

struct HeldMutexTag {};

enum class ThreadState : std::uint8_t {
  Created = 0,   // Allocated and initialized, but not yet enqueued or switched in
  Ready = 1,     // Runnable and waiting to be scheduled onto a CPU
  Running = 2,   // Currently executing on a CPU Core
  Blocked = 3,   // Waiting on a synchronization primitive
  Sleeping = 4,  // Waiting for a monotonic timer deadline
  Dead = 5,      // Finished execution. Awaiting stack/TCB reclamation
};

class ThreadFlags {
  std::uint32_t m_data{0};

 public:
  constexpr explicit ThreadFlags(const std::uint32_t raw = 0) noexcept : m_data(raw) {}

  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  constexpr void clear() noexcept { m_data = 0; }

  BF_RW(ThreadState, state, 0, 4)
  BF_RW(PriorityClass, priority_class, 4, 4)
  BF_BIT_RW(is_kthread, 8)
  BF_BIT_RW(is_idle, 9)
  BF_BIT_RW(is_pinned, 10)
  BF_BIT_RW(uses_fpu, 11)
  BF_BIT_RW(fpu_dirty, 12)
  BF_BIT_RW(on_runqueue, 13)
  BF_BIT_RW(stack_borrowed, 14)
  BF_BIT_RW(exit_requested, 15)
  BF_RW(std::uint8_t, nice_bias, 16, 8)
  BF_BIT_RW(uses_amx, 24)
  BF_BIT_RW(in_kernel_fpu, 25)
  BF_BIT_RW(scheduled, 26)
  BF_BIT_RW(migrating, 27)
  BF_BIT_RW(sleep_cancelled, 28)
  BF_BIT_RW(killable, 29)  // In a wait an exit request ends: see Scheduler::request_exit().
};

static_assert(sizeof(ThreadFlags) == sizeof(std::uint32_t));

struct SwitchContext {
  std::uint64_t r15{0};
  std::uint64_t r14{0};
  std::uint64_t r13{0};
  std::uint64_t r12{0};
  std::uint64_t rbx{0};
  std::uint64_t rbp{0};
  std::uint64_t rip{0};

  [[nodiscard]] constexpr bool operator==(const SwitchContext&) const noexcept = default;
};

static_assert(sizeof(SwitchContext) == 7 * sizeof(std::uint64_t), "SwitchContext must be 56 bytes");
static_assert(offsetof(SwitchContext, r15) == 0x00);
static_assert(offsetof(SwitchContext, r14) == 0x08);
static_assert(offsetof(SwitchContext, r13) == 0x10);
static_assert(offsetof(SwitchContext, r12) == 0x18);
static_assert(offsetof(SwitchContext, rbx) == 0x20);
static_assert(offsetof(SwitchContext, rbp) == 0x28);
static_assert(offsetof(SwitchContext, rip) == 0x30);

struct ArchitecturalState {
  std::uint64_t fs_base{0};  // User TLS base
  std::uint64_t user_gs_base{0};
  std::uint64_t xsave_mask{0};                // What fpu_storage holds, as hw::fpu::state_mask()
  hw::fpu::Ia32Xfd xfd{hw::fpu::XFD_NO_AMX};  // IA32_XFD MSR state
  std::uint32_t pkru{0};                      // Protection Key Rights for User pages
  std::size_t fpu_buffer_size{0};             // Allocated size
  void* fpu_storage{nullptr};                 // Save area, see hal/fpu.hpp
};

struct ThreadStats {
  std::uint64_t switch_count{0};          // Total times scheduled onto a CPU
  std::uint64_t voluntary_switches{0};    // Cooperative yields / blocks
  std::uint64_t involuntary_switches{0};  // Preemptions
  std::uint64_t total_runtime_ns{0};      // Cumulative CPU execution time
  std::uint64_t last_switch_in_ns{0};     // Timestamp of last switch-in
  std::uint64_t creation_time_ns{0};      // Timestamp when TCB was constructed
};
static_assert(sizeof(ThreadStats) == 48);

struct ThreadCreateOptions {
  std::size_t stack_size{DEFAULT_KSTACK_SIZE};  // A multiple of STACK_ALIGNMENT; rounded up to
                                                // whole pages.
  PriorityClass priority{PriorityClass::Normal};
  std::uint32_t preferred_cpu{NO_PREFERENCE};        // Starts here; the creator's CPU if none.
  std::uint32_t preferred_numa_node{NO_PREFERENCE};  // Stays near here; near its last CPU if none.
  std::uint64_t slice_ns{DEFAULT_SLICE_NS};          // Requested EEVDF time slice.
  bool pinned{false};        // Only ever runs on `preferred_cpu`, which has to be set then.
  bool allocate_fpu{false};  // Gives the thread a save area from the start
  bool allocate_amx{false};  // The same with room for Intel AMX tile data; fails without AMX
  std::uint64_t initial_fs_base{0};
};

struct UserThreadCreateOptions {
  std::size_t kernel_stack_size{DEFAULT_KSTACK_SIZE};  // As ThreadCreateOptions::stack_size.
  std::size_t user_stack_size{2 * 1024 * 1024};        // Demand paged, and it can grow.
  PriorityClass priority{PriorityClass::Normal};
  std::uint32_t preferred_cpu{NO_PREFERENCE};
  std::uint32_t preferred_numa_node{NO_PREFERENCE};
  std::uint64_t slice_ns{DEFAULT_SLICE_NS};
  bool pinned{false};
  bool allocate_amx{false};
  std::uint64_t initial_fs_base{0};
  std::uint64_t initial_gs_base{0};
};

struct StackCacheStats {
  std::uint32_t cached;  // Stacks kept for the next threads.
  std::uint64_t reused;  // Threads that got one, so far.
};

enum class SwitchReason : std::uint8_t {
  Voluntary,  // It asked to: it blocked, yielded or finished.
  Preempted,  // An interrupt took the CPU away.
};

enum class KernelFpuSection : std::uint8_t {
  Nested,  // Inside another section, which takes care of everything.
  Direct,  // Outermost, on a kernel thread: the section works on the thread's own registers.
  Saved,   // Outermost. The thread's state went to its save area and comes back at the end.
};

template <typename Callable>
concept StatelessThreadLambda = std::is_empty_v<std::decay_t<Callable>> &&
                                std::is_default_constructible_v<std::decay_t<Callable>> &&
                                std::is_nothrow_invocable_r_v<void, std::decay_t<Callable>>;

class Thread;
class Mutex;
class WakeList;
struct MutexWaiter;

[[nodiscard]] Thread* current() noexcept;

// Requires: prev is the calling thread and outside any FpuGuard. next is not running anywhere.
void switch_to(Thread* prev, Thread* next, SwitchReason reason = SwitchReason::Voluntary,
               std::uint64_t now_ns = 0) noexcept;
// Requires: interrupts are already disabled and now_ns was read by the scheduler.
void switch_to_locked(Thread* prev, Thread* next, SwitchReason reason,
                      std::uint64_t now_ns) noexcept;

class alignas(std::hardware_destructive_interference_size) Thread
    : public Entity,
      public klib::SListNode<Thread, RunQueueTag>,
      public klib::SListNode<Thread, ReapQueueTag>,
      public klib::SListNode<Thread, ProcessThreadTag> {
 public:
  using RawEntryFn = void (*)(void* arg) noexcept;
  using ExitHookFn = void (*)(Thread* self, void* cookie) noexcept;
  using DestroyHookFn = void (*)(Thread* thread, void* cookie) noexcept;
  static constexpr std::size_t MAX_NAME_LEN{24};

  static constexpr std::uint32_t STACK_CACHE_SIZE{32};

 private:
  using ErasedEntryFn = void (*)() noexcept;

  memory::VirtualAddress m_rsp{};
  memory::VirtualAddress m_stack_top{};
  memory::VirtualAddress m_stack_base{};
  std::size_t m_stack_size{0};
  std::uint64_t m_expected_canary{0};
  ThreadId m_tid{INVALID_THREAD_ID};
  std::atomic<std::uint32_t> m_flags{0};
  std::atomic<std::uint32_t> m_cpu_id{0};       // Where it runs or last ran. See Scheduler::wake().
  core::ipc::ThreadIpcContext* m_ipc{nullptr};  // See ipc_context().
  std::uint64_t m_fpu_seq{0};
  ArchitecturalState m_arch{};

  RawEntryFn m_entry{nullptr};
  ErasedEntryFn m_typed_entry{nullptr};  // What spawn_kernel() was given, see run_typed_entry().
  void* m_arg{nullptr};
  ExitHookFn m_on_exit{nullptr};
  void* m_exit_cookie{nullptr};
  DestroyHookFn m_on_destroy{nullptr};
  void* m_destroy_cookie{nullptr};
  proc::Process* m_process{nullptr};

  // What a user thread takes of the kernel, counted against its process's quota until it is
  // destroyed. Nothing for a kernel thread.
  memory::QuotaCharge m_charge{};

  // Where a thread made by create_user_copy() carries on, until it does. Heap memory.
  hw::user::ResumeFrame* m_resume{nullptr};
  std::uint32_t m_preferred_numa_node{NO_PREFERENCE};

  // Where a user thread starts in ring 3, and its stack there, in its process's address space.
  memory::VirtualAddress m_user_entry{};
  std::uint64_t m_user_arg{0};
  memory::VirtualAddress m_user_stack_base{};
  memory::VirtualAddress m_user_stack_top{};

  ThreadStats m_stats{};
  std::array<char, MAX_NAME_LEN> m_name{};

  std::atomic<std::uint32_t> m_retained{0};   // See retain().
  std::atomic<Thread*> m_wake_next{nullptr};  // Next on a WakeList; null if on none.

  // Priority inheritance, all of it under m_pi_lock. See mutex.hpp for how that fits in.
  utils::QSpinlock m_pi_lock{};
  Priority m_base_priority{};          // What the thread is by itself.
  Priority m_effective_priority{};     // That, or what it inherited if that is more.
  MutexWaiter* m_blocked_on{nullptr};  // Its place in line for a Mutex, if it is in one.
  klib::SList<Mutex, HeldMutexTag> m_contended_mutexes{};  // Held, and someone is in line.

  friend void switch_to_locked(Thread* prev, Thread* next, SwitchReason reason,
                               std::uint64_t now_ns) noexcept;
  friend class Mutex;
  friend class WakeList;

  template <typename Mutator>
    requires std::invocable<Mutator, ThreadFlags>
  void update_flags(Mutator&& fn) noexcept {
    std::uint32_t cur = m_flags.load(std::memory_order_relaxed);
    while (true) {
      const ThreadFlags next = fn(ThreadFlags{cur});
      if (next.raw() == cur) [[unlikely]] {
        return;
      }

      if (m_flags.compare_exchange_weak(cur, next.raw(), std::memory_order_acq_rel,
                                        std::memory_order_relaxed)) {
        break;
      }
    }
  }

  // Calling a function through a pointer to another type is undefined, even one that only differs
  // in a parameter's pointee. A cast there and back is not, so this is what actually runs.
  template <typename Payload>
  static void run_typed_entry(void* payload) noexcept {
    const auto entry = reinterpret_cast<void (*)(Payload*) noexcept>(current()->m_typed_entry);
    entry(static_cast<Payload*>(payload));
  }

  void prepare_initial_stack() noexcept;
  void release_fpu_storage() noexcept;
  void release_user_stack() noexcept;
  void set_name(std::string_view name) noexcept;

  [[noreturn]] static void user_thread_start(void* self) noexcept;

  // What both kinds of user thread start as: a kernel thread whose entry goes to ring 3 for good,
  // charged to process's tree together with extra_charge bytes.
  [[nodiscard]] static auto create_user_half(std::string_view name, proc::Process* process,
                                             const UserThreadCreateOptions& opts,
                                             std::size_t extra_charge) noexcept
      -> std::expected<Thread*, Error>;

 public:
  Thread() noexcept = default;
  ~Thread() noexcept;

  Thread(const Thread&) = delete;
  Thread& operator=(const Thread&) = delete;
  Thread(Thread&&) = delete;
  Thread& operator=(Thread&&) = delete;

  // Requires: the heap works and hw::fpu::initialize() ran on the BSP. Called once on the BSP,
  // before anything else here.
  static void initialize_subsystem() noexcept;

  // The thread does not run until it goes to Scheduler::enqueue().
  [[nodiscard]] static auto create_kernel(std::string_view name, RawEntryFn entry,
                                          void* arg = nullptr,
                                          const ThreadCreateOptions& opts = {}) noexcept
      -> std::expected<Thread*, Error>;

  template <typename Payload>
  [[nodiscard]] static auto spawn_kernel(std::string_view name, void (*entry)(Payload*) noexcept,
                                         Payload* payload,
                                         const ThreadCreateOptions& opts = {}) noexcept
      -> std::expected<Thread*, Error> {
    if (!entry) {
      return std::unexpected(Error::InvalidArgument);
    }

    auto thread = create_kernel(name, &run_typed_entry<Payload>, payload, opts);
    if (thread) {
      (*thread)->m_typed_entry = reinterpret_cast<ErasedEntryFn>(entry);
    }

    return thread;
  }

  template <StatelessThreadLambda Callable>
  [[nodiscard]] static auto spawn_kernel(std::string_view name, Callable&&,
                                         const ThreadCreateOptions& opts = {}) noexcept
      -> std::expected<Thread*, Error> {
    using Decayed = std::decay_t<Callable>;
    return create_kernel(name, [](void*) noexcept { Decayed{}(); }, nullptr, opts);
  }

  [[nodiscard]] static auto create_user(std::string_view name, proc::Process* process,
                                        memory::VirtualAddress entry, std::uint64_t arg = 0,
                                        const UserThreadCreateOptions& opts = {}) noexcept
      -> std::expected<Thread*, Error>;

  // Requires: the calling thread is a user thread, outside any kernel FPU section.
  [[nodiscard]] static auto create_user_copy(std::string_view name, proc::Process* process,
                                             const hw::user::ResumeFrame& at) noexcept
      -> std::expected<Thread*, Error>;

  [[nodiscard]] static StackCacheStats stack_cache_stats() noexcept;
  [[nodiscard]] static auto adopt_boot_thread(std::uint32_t cpu_id,
                                              memory::VirtualAddress stack_base,
                                              std::size_t stack_size,
                                              std::string_view name = "idle") noexcept
      -> std::expected<Thread*, Error>;

  [[nodiscard]] static auto destroy(Thread* thread) noexcept -> std::expected<void, Error>;
  [[nodiscard]] auto enable_fpu_context() noexcept -> std::expected<void, Error>;
  [[nodiscard]] auto request_amx_context() noexcept -> std::expected<void, Error>;

  // Requires: preemption is off and the CPU is not in an interrupt handler, which would have no way
  // of knowing what it was about to trample. Only the calling thread may do this.
  [[nodiscard]] KernelFpuSection begin_kernel_fpu() noexcept;
  void end_kernel_fpu(KernelFpuSection section) noexcept;

  [[nodiscard]] constexpr ThreadId tid() const noexcept { return m_tid; }
  [[nodiscard]] constexpr std::string_view name() const noexcept {
    return std::string_view{m_name.data()};
  }

  [[nodiscard]] ThreadFlags flags() const noexcept {
    return ThreadFlags{m_flags.load(std::memory_order_acquire)};
  }

  [[nodiscard]] ThreadState state() const noexcept { return flags().get_state(); }
  void set_state(ThreadState new_state) noexcept {
    update_flags([new_state](ThreadFlags f) { return f.with_state(new_state); });
  }

  [[nodiscard]] PriorityClass priority_class() const noexcept {
    return flags().get_priority_class();
  }

  [[nodiscard]] constexpr Priority base_priority() const noexcept { return m_base_priority; }

  // Requires: the thread is neither running nor on a run queue, and nobody waits for a Mutex it
  // holds.
  void set_priority_class(PriorityClass prio) noexcept {
    m_base_priority = Priority::of(prio);
    m_effective_priority = m_base_priority;
    adopt_priority(m_base_priority);
  }

  // Requires: the thread is on no queue. It goes by the lock of the queue it last ran on.
  void adopt_priority(const Priority priority) noexcept {
    adopt_priority_class(priority.priority_class);
    set_weight(priority.weight);
  }

  void adopt_priority_class(const PriorityClass prio) noexcept {
    update_flags([prio](ThreadFlags f) { return f.with_priority_class(prio); });
  }

  [[nodiscard]] bool is_kthread() const noexcept { return flags().get_is_kthread(); }
  [[nodiscard]] bool is_idle() const noexcept { return flags().get_is_idle(); }
  [[nodiscard]] bool is_pinned() const noexcept { return flags().get_is_pinned(); }
  [[nodiscard]] bool uses_fpu() const noexcept { return flags().get_uses_fpu(); }
  [[nodiscard]] bool uses_amx() const noexcept { return flags().get_uses_amx(); }
  [[nodiscard]] bool in_kernel_fpu() const noexcept { return flags().get_in_kernel_fpu(); }
  [[nodiscard]] bool on_runqueue() const noexcept { return flags().get_on_runqueue(); }
  [[nodiscard]] bool exit_requested() const noexcept { return flags().get_exit_requested(); }
  [[nodiscard]] bool migrating() const noexcept { return flags().get_migrating(); }

  [[nodiscard]] bool holds_contended_mutex() const noexcept { return !m_contended_mutexes.empty(); }
  void set_on_runqueue(bool on_rq) noexcept {
    update_flags([on_rq](ThreadFlags f) { return f.with_on_runqueue(on_rq); });
  }

  void mark_queued() noexcept {
    update_flags([](ThreadFlags f) {
      return f.with_on_runqueue().without_migrating().with_state(ThreadState::Ready);
    });
  }

  void mark_migrating() noexcept {
    update_flags([](ThreadFlags f) {
      return f.with_migrating().without_on_runqueue().with_state(ThreadState::Ready);
    });
  }

  [[nodiscard]] bool try_unblock(const ThreadState next) noexcept {
    std::uint32_t cur = m_flags.load(std::memory_order_relaxed);

    while (true) {
      const ThreadFlags flags{cur};
      const ThreadState state = flags.get_state();
      if (state != ThreadState::Blocked && state != ThreadState::Sleeping) {
        return false;
      }

      const ThreadFlags wanted =
          next == ThreadState::Running
              ? flags.with_state(ThreadState::Running)
              : flags.with_migrating().without_on_runqueue().with_state(ThreadState::Ready);

      if (m_flags.compare_exchange_weak(cur, wanted.raw(), std::memory_order_acq_rel,
                                        std::memory_order_relaxed)) {
        return true;
      }
    }
  }

  void request_sleep_cancel() noexcept {
    update_flags([](ThreadFlags f) { return f.with_sleep_cancelled(); });
  }

  [[nodiscard]] bool take_sleep_cancel() noexcept {
    const std::uint32_t mask = ThreadFlags{}.with_sleep_cancelled().raw();
    return (m_flags.fetch_and(~mask, std::memory_order_acq_rel) & mask) != 0;
  }

  void retain() noexcept { m_retained.fetch_add(1, std::memory_order_relaxed); }

  void release() noexcept { m_retained.fetch_sub(1, std::memory_order_release); }

  [[nodiscard]] bool try_hand_to_scheduler() noexcept {
    std::uint32_t cur = m_flags.load(std::memory_order_relaxed);
    do {
      if (ThreadFlags{cur}.get_scheduled()) {
        return false;
      }
    } while (!m_flags.compare_exchange_weak(cur, ThreadFlags{cur}.with_scheduled().raw(),
                                            std::memory_order_acq_rel, std::memory_order_relaxed));

    return true;
  }

  void revoke_from_scheduler() noexcept {
    update_flags([](ThreadFlags f) { return f.without_scheduled(); });
  }

  // Returns whether the thread was in a killable wait, which whoever asked then has to wake. One
  // atomic step with setting the flag, so the thread either sees the request or gets the wake.
  [[nodiscard]] bool request_exit() noexcept {
    const std::uint32_t mask = ThreadFlags{}.with_exit_requested().raw();
    return ThreadFlags{m_flags.fetch_or(mask, std::memory_order_acq_rel)}.get_killable();
  }

  // Set before the thread checks for an exit request and blocks, cleared once it stops waiting.
  void set_killable(const bool killable) noexcept {
    const std::uint32_t mask = ThreadFlags{}.with_killable().raw();
    if (killable) {
      m_flags.fetch_or(mask, std::memory_order_acq_rel);
    } else {
      m_flags.fetch_and(~mask, std::memory_order_acq_rel);
    }
  }

  void set_exit_hook(ExitHookFn hook, void* cookie = nullptr) noexcept {
    m_on_exit = hook;
    m_exit_cookie = cookie;
  }

  void set_destroy_hook(DestroyHookFn hook, void* cookie = nullptr) noexcept {
    m_on_destroy = hook;
    m_destroy_cookie = cookie;
  }

  [[nodiscard]] DestroyHookFn destroy_hook() const noexcept { return m_on_destroy; }
  [[nodiscard]] void* destroy_cookie() const noexcept { return m_destroy_cookie; }

  [[nodiscard]] core::ipc::ThreadIpcContext* ipc_context() const noexcept { return m_ipc; }
  void set_ipc_context(core::ipc::ThreadIpcContext* ctx) noexcept { m_ipc = ctx; }

  [[nodiscard]] constexpr memory::VirtualAddress saved_rsp() const noexcept { return m_rsp; }
  [[nodiscard]] constexpr memory::VirtualAddress* saved_rsp_ptr() noexcept { return &m_rsp; }
  [[nodiscard]] constexpr memory::VirtualAddress stack_base() const noexcept {
    return m_stack_base;
  }

  [[nodiscard]] constexpr memory::VirtualAddress stack_top() const noexcept { return m_stack_top; }
  [[nodiscard]] constexpr std::size_t stack_size() const noexcept { return m_stack_size; }

  [[nodiscard]] std::uint32_t cpu_id() const noexcept {
    return m_cpu_id.load(std::memory_order_acquire);
  }

  void set_cpu_id(const std::uint32_t cpu) noexcept {
    m_cpu_id.store(cpu, std::memory_order_release);
  }

  [[nodiscard]] constexpr std::uint32_t preferred_numa_node() const noexcept {
    return m_preferred_numa_node;
  }

  constexpr void set_preferred_numa_node(std::uint32_t node) noexcept {
    m_preferred_numa_node = node;
  }

  [[nodiscard]] constexpr proc::Process* process() const noexcept { return m_process; }
  constexpr void set_process(proc::Process* proc) noexcept { m_process = proc; }

  [[nodiscard]] bool is_user() const noexcept { return !is_kthread(); }

  void set_user_argument(const std::uint64_t arg) noexcept { m_user_arg = arg; }

  [[nodiscard]] constexpr memory::VirtualAddress user_entry() const noexcept {
    return m_user_entry;
  }

  [[nodiscard]] constexpr memory::VirtualAddress user_stack_base() const noexcept {
    return m_user_stack_base;
  }

  [[nodiscard]] constexpr memory::VirtualAddress user_stack_top() const noexcept {
    return m_user_stack_top;
  }

  [[nodiscard]] constexpr ArchitecturalState& arch_state() noexcept { return m_arch; }
  [[nodiscard]] constexpr const ArchitecturalState& arch_state() const noexcept { return m_arch; }

  [[nodiscard]] constexpr ThreadStats& stats() noexcept { return m_stats; }
  [[nodiscard]] constexpr const ThreadStats& stats() const noexcept { return m_stats; }

  [[nodiscard]] bool verify_stack_canary() const noexcept {
    if (m_stack_base.value() == 0) {
      return false;
    }

    const auto* canary_slot = m_stack_base.as<const volatile std::uint64_t>();
    return *canary_slot == m_expected_canary;
  }

  [[nodiscard]] constexpr bool is_stack_pointer_valid(memory::VirtualAddress sp) const noexcept {
    const std::uint64_t addr = sp.value();
    const std::uint64_t low = m_stack_base.value() + sizeof(std::uint64_t);
    const std::uint64_t high = m_stack_top.value();
    return (addr >= low) && (addr <= high) && ((addr & 0x7ul) == 0);
  }

  [[nodiscard]] constexpr std::size_t stack_usage_bytes() const noexcept {
    if (m_rsp.value() == 0 || m_rsp.value() > m_stack_top.value()) {
      return 0;
    }

    return (m_stack_top.value() - m_rsp.value());
  }

  [[nodiscard]] constexpr std::size_t stack_free_bytes() const noexcept {
    const std::size_t used = stack_usage_bytes();
    const std::size_t usable =
        m_stack_size > sizeof(std::uint64_t) ? (m_stack_size - sizeof(std::uint64_t)) : 0;
    return (used < usable) ? (usable - used) : 0;
  }

  [[nodiscard]] const SwitchContext* inspect_switch_context() const noexcept {
    if (!is_stack_pointer_valid(m_rsp)) {
      return nullptr;
    }

    return m_rsp.as<const SwitchContext>();
  }

  [[noreturn, gnu::used]] static void entry_launchpad(Thread* self) noexcept
      asm("sched_entry_launchpad");
};

static_assert(alignof(Thread) == std::hardware_destructive_interference_size);

[[gnu::naked, gnu::noinline]] void switch_context(std::uint64_t* prev_rsp,
                                                  std::uint64_t next_rsp) noexcept;
}  // namespace kernel::sched
