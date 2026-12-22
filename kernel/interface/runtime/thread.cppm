module;

#include <cstddef>
#include <macros/bitfield.hpp>

export module erebus.kernel:thread;

export import erebus.api;
export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :vm;

export namespace kernel::sched {
class RunQueue;
class Thread;

inline constexpr std::uint32_t FULL_CAPACITY = 1024;
inline constexpr std::uint32_t SMALL_CORE_PERCENT = 60;
inline constexpr std::uint32_t UNKNOWN_MHZ = 1000;

[[nodiscard]] constexpr std::uint32_t core_performance(hw::CoreType type,
                                                       std::uint32_t max_mhz) noexcept {
  std::uint32_t mhz = max_mhz != 0 ? max_mhz : UNKNOWN_MHZ;
  return mhz * (type == hw::CoreType::Atom ? SMALL_CORE_PERCENT : 100);
}

[[nodiscard]] constexpr std::uint32_t scale_capacity(std::uint32_t performance,
                                                     std::uint32_t fastest) noexcept {
  if (fastest == 0 || performance >= fastest) {
    return FULL_CAPACITY;
  }

  std::uint64_t scaled = std::uint64_t{performance} * FULL_CAPACITY / fastest;
  return scaled != 0 ? static_cast<std::uint32_t>(scaled) : 1;
}

[[nodiscard]] constexpr bool is_less_busy(std::uint32_t load_a, std::uint32_t capacity_a,
                                          std::uint32_t load_b, std::uint32_t capacity_b) noexcept {
  return std::uint64_t{load_a + 1} * capacity_b < std::uint64_t{load_b + 1} * capacity_a;
}

struct SharingShifts {
  std::uint32_t core{0};     // Within a core: SMT threads.
  std::uint32_t cluster{0};  // Within what shares a mid-level cache, or a module.
  std::uint32_t cache{0};    // Within what shares the last-level cache.
  std::uint32_t package{0};  // Within a package.
};

[[nodiscard]] SharingShifts sharing_shifts(std::span<const hw::TopologyInfo> levels,
                                           std::span<const hw::CacheInfo> caches) noexcept;

[[nodiscard]] inline SharingShifts sharing_shifts(const hw::CpuInfo& info) noexcept {
  return sharing_shifts(info.topology(), info.caches());
}

namespace balance {
void build_domains() noexcept;

// Requires: every CPU that is coming up has, and none of them went through this yet.
void publish_capacities() noexcept;
[[nodiscard]] std::uint32_t select_cpu(const Thread& thread) noexcept;
void offer_spare_work(RunQueue& rq) noexcept;
[[nodiscard]] bool steal_work(RunQueue& rq) noexcept;
}  // namespace balance
}  // namespace kernel::sched

export namespace kernel::sched {
class Dpc : public klib::SListNode<Dpc> {
 public:
  using Callback = void (*)(void* context);

 private:
  friend class DpcQueue;

  static constexpr std::uint8_t QUEUED = 1u << 0;
  static constexpr std::uint8_t RUNNING = 1u << 1;

  Callback m_callback{nullptr};
  void* m_context{nullptr};
  std::atomic<std::uint8_t> m_state{0};

 public:
  constexpr explicit Dpc(Callback callback = nullptr, void* context = nullptr) noexcept
      : m_callback(callback), m_context(context) {}

  Dpc(const Dpc&) = delete;
  Dpc& operator=(const Dpc&) = delete;

  [[nodiscard]] constexpr bool has_callback() const noexcept { return m_callback != nullptr; }
  bool queue() noexcept;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void flush() const noexcept;

  [[nodiscard]] bool is_queued() const noexcept {
    return (m_state.load(std::memory_order_acquire) & QUEUED) != 0;
  }
};

class DpcQueue {
  // Looks again this many times for calls that came in during the last ones. After that, the rest
  // goes through a timer. Something that keeps queueing itself must not keep threads off the CPU.
  static constexpr std::uint32_t MAX_PASSES = 4;

  klib::SList<Dpc> m_pending{};
  Dpc* m_last{nullptr};
  hw::timer::Timer m_retry{};
  std::uint64_t m_calls{0};
  bool m_retry_init{false};

  void add(Dpc& dpc) noexcept;
  void run(Dpc& dpc) noexcept;

  friend class Dpc;

 public:
  constexpr DpcQueue() noexcept = default;

  DpcQueue(const DpcQueue&) = delete;
  DpcQueue& operator=(const DpcQueue&) = delete;

  // Requires: interrupts are off, and hw::percpu::ast_pending() would say yes. On return too,
  // though they are on for most of what happens in between.
  void drain() noexcept;
  [[nodiscard]] std::uint64_t calls() const noexcept { return m_calls; }
};
}  // namespace kernel::sched

export namespace kernel::sched {
inline constexpr std::uint32_t NICE_0_WEIGHT = 1024;
inline constexpr std::uint64_t DEFAULT_SLICE_NS = 2'000'000;
inline constexpr std::uint64_t MIN_SLICE_NS = 250'000;
inline constexpr std::uint64_t MAX_SLICE_NS = 100'000'000;
inline constexpr std::uint64_t MAX_LAG_SLICES = 2;

class Entity : public klib::AvlNode {
  friend class EevdfQueue;

  // Fixed point format of m_rate.
  static constexpr std::uint32_t RATE_SHIFT = 32;

  std::uint64_t m_subtree_min_vruntime{0};

  std::uint32_t m_weight{NICE_0_WEIGHT};
  std::uint64_t m_rate{std::uint64_t{1} << RATE_SHIFT};  // 32.32 fixed point NICE_0 / weight.
  std::uint64_t m_slice_ns{DEFAULT_SLICE_NS};

  std::uint64_t m_vruntime{0};
  std::uint64_t m_vdeadline{0};
  std::int64_t m_vlag{0};  // What the entity left its last queue with.

  // A multiplication instead of a division by the weight, as this runs on every charge.
  [[nodiscard]] constexpr std::uint64_t to_virtual(std::uint64_t ns) const noexcept {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(ns) * m_rate) >> RATE_SHIFT);
  }

  [[nodiscard]] constexpr std::uint64_t to_real(std::uint64_t virtual_ns) const noexcept {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(virtual_ns) * m_weight) /
                                      NICE_0_WEIGHT);
  }

 public:
  constexpr Entity() noexcept = default;

  Entity(const Entity&) = delete;
  Entity& operator=(const Entity&) = delete;

  [[nodiscard]] constexpr std::uint32_t weight() const noexcept { return m_weight; }
  [[nodiscard]] constexpr std::uint64_t slice_ns() const noexcept { return m_slice_ns; }
  [[nodiscard]] constexpr std::uint64_t vruntime() const noexcept { return m_vruntime; }
  [[nodiscard]] constexpr std::uint64_t vdeadline() const noexcept { return m_vdeadline; }
  [[nodiscard]] constexpr std::int64_t vlag() const noexcept { return m_vlag; }

  // Requires: the entity is on no queue.
  constexpr void set_weight(std::uint32_t weight) noexcept {
    std::uint32_t next = weight != 0 ? weight : 1;

    m_vlag = static_cast<std::int64_t>(static_cast<__int128>(m_vlag) * m_weight / next);
    m_weight = next;
    m_rate = (std::uint64_t{NICE_0_WEIGHT} << RATE_SHIFT) / m_weight;
  }

  // Requires: the entity is on no queue.
  constexpr void set_slice_ns(std::uint64_t slice_ns) noexcept {
    if (slice_ns < MIN_SLICE_NS) {
      m_slice_ns = MIN_SLICE_NS;
    } else if (slice_ns > MAX_SLICE_NS) {
      m_slice_ns = MAX_SLICE_NS;
    } else {
      m_slice_ns = slice_ns;
    }
  }

  [[nodiscard]] constexpr bool is_queued() const noexcept { return in_tree(); }
};

class EevdfQueue {
  // By deadline, each node also knowing the lowest virtual runtime below it.
  struct TreeTraits {
    [[nodiscard]] static bool less(const Entity& a, const Entity& b) noexcept {
      return a.m_vdeadline < b.m_vdeadline;
    }

    static bool update(Entity& entity) noexcept;
  };

  using Tree = klib::AvlTree<Entity, TreeTraits>;

  Tree m_tree{};
  Entity* m_current{nullptr};
  Entity* m_leftmost{nullptr};  // Earliest-deadline node in m_tree for O(1) pick().

  // Sum of weight * vruntime over the tree and the current entity, the numerator of V. A full 128
  // bits, since that is what the product of a large weight and a large virtual runtime can reach.
  unsigned __int128 m_weighted_vruntime{0};
  std::uint64_t m_total_weight{0};
  std::uint32_t m_queued{0};

  // V for when nobody is here to define it, so that time does not start over on an empty queue.
  std::uint64_t m_last_virtual_time{0};

  [[nodiscard]] bool is_eligible_at(std::uint64_t vruntime) const noexcept;

  void account_join(const Entity& entity) noexcept;

  // Where a joining entity starts: its lag back, and into the average.
  void place(Entity& entity) noexcept;
  void account_leave(Entity& entity) noexcept;

  void insert_tree(Entity& entity) noexcept {
    m_tree.insert(entity);
    if (m_leftmost == nullptr || TreeTraits::less(entity, *m_leftmost)) {
      m_leftmost = &entity;
    }
  }

  void erase_tree(Entity& entity) noexcept {
    if (m_leftmost == &entity) {
      m_leftmost = Tree::next(entity);
    }

    m_tree.erase(entity);
  }

 public:
  constexpr EevdfQueue() noexcept = default;

  EevdfQueue(const EevdfQueue&) = delete;
  EevdfQueue& operator=(const EevdfQueue&) = delete;

  [[nodiscard]] std::uint64_t virtual_time() const noexcept;
  [[nodiscard]] bool is_eligible(const Entity& entity) const noexcept;
  void enqueue(Entity& entity) noexcept;

  // What enqueue() and then set_current() do, without the trip through the tree, if the entity is
  // eligible once it's in; if not, it's just enqueued. Requires: nothing is running.
  [[nodiscard]] bool enqueue_as_current(Entity& entity) noexcept;
  void dequeue(Entity& entity) noexcept;

  // Requires: nothing is running.
  void set_current(Entity& entity) noexcept;
  void requeue_current() noexcept;
  void retire_current() noexcept;
  bool charge(std::uint64_t delta_ns) noexcept;
  void yield_current() const noexcept;
  void reweight(Entity& entity, std::uint32_t weight) noexcept;

  [[nodiscard]] Entity* pick() noexcept;
  [[nodiscard]] bool preempts_current(const Entity& entity) const noexcept;
  [[nodiscard]] std::uint64_t slice_left_ns() const noexcept;
  [[nodiscard]] Entity* current() const noexcept { return m_current; }
  [[nodiscard]] std::uint32_t queued() const noexcept { return m_queued; }
  [[nodiscard]] std::uint64_t total_weight() const noexcept { return m_total_weight; }

  template <typename Self>
  [[nodiscard]] auto* latest(this Self& self) noexcept {
    return self.m_tree.last();
  }

  [[nodiscard]] static Entity* before(Entity* entity) noexcept { return Tree::prev(*entity); }
  [[nodiscard]] static const Entity* before(const Entity* entity) noexcept {
    return Tree::prev(*entity);
  }

  template <typename Self, typename Pred>
    requires requires(Pred& pred, const Entity& e) {
      { pred(e) } -> std::convertible_to<bool>;
    }
  [[nodiscard]] auto find_latest(this Self& self, Pred&& pred, std::uint32_t budget) noexcept
      -> std::conditional_t<std::is_const_v<Self>, const Entity*, Entity*> {
    for (auto* entity = self.latest(); entity != nullptr && budget > 0;
         entity = before(entity), --budget) {
      if (pred(*entity)) {
        return entity;
      }
    }

    return nullptr;
  }

  [[nodiscard]] bool is_consistent() const noexcept;
};
}  // namespace kernel::sched

export namespace kernel::sched {
enum class Sharing : std::uint8_t {
  Core,     // One core: SMT siblings.
  Cluster,  // A mid-level cache, or a module.
  Cache,    // The last-level cache.
  Package,  // The same chip.
};

inline constexpr std::uint32_t SHARING_LEVELS = 4;

struct CpuPlacement {
  std::uint32_t cpu;
  std::uint32_t core;
  std::uint32_t cluster{0};
  std::uint32_t cache{0};
  std::uint32_t package{0};
};

struct SlotSpan {
  std::uint32_t first{0};
  std::uint32_t count{0};

  [[nodiscard]] constexpr bool contains(std::uint32_t slot) const noexcept {
    return slot - first < count;
  }

  [[nodiscard]] constexpr bool operator==(const SlotSpan&) const noexcept = default;
};

class NumaDomain {
  static constexpr std::uint32_t BITS_PER_WORD = 64;

  struct Slot {
    std::uint32_t cpu;
    std::uint32_t core;
    std::uint32_t capacity;
    std::array<SlotSpan, SHARING_LEVELS> groups;
  };

  struct alignas(std::hardware_destructive_interference_size) Core {
    std::atomic<std::uint32_t> busy;  // Siblings that are not idle.
    std::uint32_t first_slot;
    std::uint32_t siblings;
  };

  std::uint32_t m_node_id{0};
  std::uint32_t m_cpu_count{0};
  std::uint32_t m_core_count{0};
  std::uint32_t m_words{0};
  std::uint32_t m_neighbor_count{0};
  std::atomic<std::uint32_t> m_top_capacity{0};
  std::atomic<bool> m_mixed_capacity{false};

  Slot* m_slots{nullptr};
  Core* m_cores{nullptr};
  klib::BmiWord* m_idle_cpus{nullptr};   // By slot. Set: idle, and up for grabs.
  klib::BmiWord* m_idle_cores{nullptr};  // By core. Set: every sibling is idle.
  klib::BmiWord* m_overloaded{nullptr};  // By slot. Set: has a thread to spare.
  const std::uint32_t* m_neighbors{nullptr};

  std::size_t m_storage_order{0};
  void* m_storage{nullptr};

  [[nodiscard]] static constexpr std::uint32_t word_of(std::uint32_t index) noexcept {
    return index / BITS_PER_WORD;
  }

  [[nodiscard]] static constexpr std::uint32_t bit_of(std::uint32_t index) noexcept {
    return index % BITS_PER_WORD;
  }

  void note_busy(std::uint32_t slot) const noexcept;

  [[nodiscard]] std::uint32_t claim_idle_core_in(SlotSpan span, bool fast_only) noexcept;
  [[nodiscard]] std::uint32_t claim_idle_cpu_in(SlotSpan span, bool fast_only) noexcept;

  [[nodiscard]] SlotSpan whole_node() const noexcept { return {0, m_cpu_count}; }

  [[nodiscard]] bool is_fast(std::uint32_t slot) const noexcept {
    return m_slots[slot].capacity == m_top_capacity.load(std::memory_order_relaxed);
  }

  // Calls `fn(index)` for the bits set in a range of bitmap until it returns true, which it then
  // returns as well.
  template <typename Fn>
  static bool for_each_bit(const klib::BmiWord* bitmap, std::uint32_t first, std::uint32_t end,
                           Fn&& fn) noexcept {
    if (first >= end) {
      return false;
    }

    for (std::uint32_t word = word_of(first); word * BITS_PER_WORD < end; ++word) {
      std::uint32_t base = word * BITS_PER_WORD;
      std::uint64_t bits = bitmap[word].snapshot();

      if (first > base) {
        bits &= ~0ul << (first - base);
      }

      if (end - base < BITS_PER_WORD) {
        bits &= (std::uint64_t{1} << (end - base)) - 1;
      }

      for (; bits != 0; bits &= bits - 1) {
        if (fn(base + static_cast<std::uint32_t>(std::countr_zero(bits)))) {
          return true;
        }
      }
    }

    return false;
  }

 public:
  static constexpr std::uint32_t NO_CPU = ~0u;

  constexpr NumaDomain() noexcept = default;

  NumaDomain(const NumaDomain&) = delete;
  NumaDomain& operator=(const NumaDomain&) = delete;

  [[nodiscard]] auto initialize(std::uint32_t node_id, std::span<const CpuPlacement> cpus,
                                std::span<const std::uint32_t> neighbors) noexcept
      -> std::expected<void, Error>;

  void release() noexcept;

  [[nodiscard]] std::uint32_t node_id() const noexcept { return m_node_id; }

  [[nodiscard]] bool has_idle_cpus() const noexcept {
    for (std::uint32_t word = 0; word < m_words; ++word) {
      if (m_idle_cpus[word].snapshot() != 0) {
        return true;
      }
    }

    return false;
  }

  [[nodiscard]] std::uint32_t cpu_count() const noexcept { return m_cpu_count; }
  [[nodiscard]] std::uint32_t core_count() const noexcept { return m_core_count; }
  [[nodiscard]] std::uint32_t cpu_at(std::uint32_t slot) const noexcept {
    return m_slots[slot].cpu;
  }

  [[nodiscard]] SlotSpan group_of(std::uint32_t slot, Sharing level) const noexcept {
    return m_slots[slot].groups[static_cast<std::uint32_t>(level)];
  }

  [[nodiscard]] std::uint32_t capacity_of(std::uint32_t slot) const noexcept {
    return m_slots[slot].capacity;
  }

  void set_capacity(std::uint32_t slot, std::uint32_t capacity) noexcept;
  [[nodiscard]] std::span<const std::uint32_t> neighbors() const noexcept {
    return {m_neighbors, m_neighbor_count};
  }

  void mark_idle(std::uint32_t slot) const noexcept;
  void mark_busy(std::uint32_t slot) noexcept { (void)claim_cpu(slot); }
  [[nodiscard]] bool claim_cpu(std::uint32_t slot) noexcept;
  [[nodiscard]] std::uint32_t claim_idle_core() noexcept;
  [[nodiscard]] std::uint32_t claim_idle_cpu() noexcept;
  [[nodiscard]] std::uint32_t claim_near(std::uint32_t slot) noexcept;
  [[nodiscard]] std::uint32_t idle_cpu_count() const noexcept;
  void set_overloaded(std::uint32_t slot, bool overloaded) const noexcept;

  template <typename Fn>
  void for_each_overloaded(std::uint32_t start_slot, Fn&& fn) const noexcept {
    for (std::uint32_t step = 0; step < m_words; ++step) {
      std::uint32_t word = (word_of(start_slot) + step) % m_words;

      for (std::uint64_t bits = m_overloaded[word].snapshot(); bits != 0; bits &= bits - 1) {
        auto bit = static_cast<std::uint32_t>(std::countr_zero(bits));
        if (fn(cpu_at(word * BITS_PER_WORD + bit))) {
          return;
        }
      }
    }
  }

  template <typename Fn>
  void for_each_overloaded_near(std::uint32_t slot, Fn&& fn) const noexcept {
    SlotSpan seen{.first = slot, .count = 1};

    auto visit = [&](std::uint32_t candidate) {
      return !seen.contains(candidate) && fn(cpu_at(candidate));
    };

    auto look_in = [&](SlotSpan span) {
      std::uint32_t end = span.first + span.count;
      return for_each_bit(m_overloaded, slot, end, visit) ||
             for_each_bit(m_overloaded, span.first, slot, visit);
    };

    for (SlotSpan group : m_slots[slot].groups) {
      if (group != seen) {
        if (look_in(group)) {
          return;
        }

        seen = group;
      }
    }

    (void)look_in(whole_node());
  }
};
}  // namespace kernel::sched

export namespace kernel::sched {
enum class PriorityClass : std::uint8_t {
  Idle = 0,        // Per-CPU idle thread
  Background = 1,  // Low-Priority background maintenance / compaction daemons
  Normal = 2,      // Standard Kernel and User Threads (EEVDF baseline weight = 1024)
  High = 3,        // Latency-sensitive kernel worker / bottom-half threads
  RealTime = 4,    // Fixed-priority / immediate preemption threads
  TestRunner = 5,  // Pinned in-kernel ktest runner threads
};

[[nodiscard]] constexpr std::uint32_t priority_to_weight(PriorityClass prio) noexcept {
  switch (prio) {
    case PriorityClass::Idle:
      return 1;
    case PriorityClass::Background:
      return 256;
    case PriorityClass::Normal:
      return 1024;
    case PriorityClass::High:
      return 4096;
    case PriorityClass::RealTime:
      return 32768;
    case PriorityClass::TestRunner:
      return 65536;
  }

  return 1024;
}

struct Priority {
  PriorityClass priority_class{PriorityClass::Normal};
  std::uint32_t weight{priority_to_weight(PriorityClass::Normal)};

  [[nodiscard]] static constexpr Priority of(PriorityClass prio) noexcept {
    return {.priority_class = prio, .weight = priority_to_weight(prio)};
  }

  [[nodiscard]] constexpr auto operator<=>(const Priority&) const noexcept = default;
};
}  // namespace kernel::sched

export namespace kernel::core::ipc {
class ThreadIpcContext;
}

export namespace kernel::proc {
class Process;
}

export namespace kernel::sched {
using ::erebus::abi::INVALID_THREAD_ID;
using ::erebus::abi::ThreadId;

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
  constexpr explicit ThreadFlags(std::uint32_t raw = 0) noexcept : m_data(raw) {}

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
  void* fpu_storage{nullptr};                 // Save area
};

using ::erebus::abi::ThreadStats;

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

  [[nodiscard]] static std::uint32_t stack_cache_limit() noexcept {
    return std::max<std::uint32_t>(32u, hw::smp::possible_cpus() * 2u);
  }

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

  // Priority inheritance, all of it under m_pi_lock.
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
      ThreadFlags next = fn(ThreadFlags{cur});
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
    auto entry = reinterpret_cast<void (*)(Payload*) noexcept>(current()->m_typed_entry);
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
  void adopt_priority(Priority priority) noexcept {
    adopt_priority_class(priority.priority_class);
    set_weight(priority.weight);
  }

  void adopt_priority_class(PriorityClass prio) noexcept {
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

  [[nodiscard]] bool try_unblock(ThreadState next) noexcept {
    std::uint32_t cur = m_flags.load(std::memory_order_relaxed);

    while (true) {
      ThreadFlags flags{cur};
      ThreadState state = flags.get_state();
      if (state != ThreadState::Blocked && state != ThreadState::Sleeping) {
        return false;
      }

      ThreadFlags wanted =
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
    std::uint32_t mask = ThreadFlags{}.with_sleep_cancelled().raw();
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
    std::uint32_t mask = ThreadFlags{}.with_exit_requested().raw();
    return ThreadFlags{m_flags.fetch_or(mask, std::memory_order_acq_rel)}.get_killable();
  }

  // Set before the thread checks for an exit request and blocks, cleared once it stops waiting.
  void set_killable(bool killable) noexcept {
    std::uint32_t mask = ThreadFlags{}.with_killable().raw();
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

  void set_cpu_id(std::uint32_t cpu) noexcept { m_cpu_id.store(cpu, std::memory_order_release); }

  [[nodiscard]] constexpr std::uint32_t preferred_numa_node() const noexcept {
    return m_preferred_numa_node;
  }

  constexpr void set_preferred_numa_node(std::uint32_t node) noexcept {
    m_preferred_numa_node = node;
  }

  [[nodiscard]] constexpr proc::Process* process() const noexcept { return m_process; }
  constexpr void set_process(proc::Process* proc) noexcept { m_process = proc; }

  [[nodiscard]] bool is_user() const noexcept { return !is_kthread(); }

  void set_user_argument(std::uint64_t arg) noexcept { m_user_arg = arg; }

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
    std::uint64_t addr = sp.value();
    std::uint64_t low = m_stack_base.value() + sizeof(std::uint64_t);
    std::uint64_t high = m_stack_top.value();
    return (addr >= low) && (addr <= high) && ((addr & 0x7ul) == 0);
  }

  [[nodiscard]] constexpr std::size_t stack_usage_bytes() const noexcept {
    if (m_rsp.value() == 0 || m_rsp.value() > m_stack_top.value()) {
      return 0;
    }

    return (m_stack_top.value() - m_rsp.value());
  }

  [[nodiscard]] constexpr std::size_t stack_free_bytes() const noexcept {
    std::size_t used = stack_usage_bytes();
    std::size_t usable =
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

export namespace kernel::sched::reaper {
// Requires: the scheduler runs. Called once.
void initialize() noexcept;

// Requires: every thread on it is `Dead` and has left its CPU for good.
void enqueue_dead(klib::SList<Thread, ReapQueueTag>& dead) noexcept;
void enqueue_dead(Thread* thread) noexcept;
[[nodiscard]] std::uint64_t reaped_count() noexcept;
[[nodiscard]] std::uint32_t pending_count() noexcept;
}  // namespace kernel::sched::reaper

export namespace kernel::sched {
class Thread;
class NumaDomain;

struct RunQueueTag;
struct ReapQueueTag;

enum class PickMode : std::uint8_t {
  Voluntary,  // It is blocking or leaving, or just wants the decision taken again.
  Yield,      // It would like the others to go first, but stays runnable.
  Preempted,  // An interrupt caught it. It stays runnable, whatever state it was preparing for.
};

class alignas(std::hardware_destructive_interference_size) RunQueue {
  // TestRunner -> RealTime.
  static constexpr std::uint32_t RT_LEVELS = 2;

  // While fair threads wait, RealTime threads get RT_RUNTIME_NS of every RT_PERIOD_NS, as in
  // Linux. With nothing else to run they keep the CPU. TestRunner is the kernel's own, and goes
  // unchecked. See docs/scheduler.md.
  static constexpr std::uint32_t BUDGETED_RT_LEVEL = 1;
  static constexpr std::uint64_t RT_PERIOD_NS = 1'000'000'000;
  static constexpr std::uint64_t RT_RUNTIME_NS = 950'000'000;

  // How many threads a thief looks at. Pinned ones cannot be taken, and a queue full of them
  // should not hold the victim's lock for long.
  static constexpr std::uint32_t STEAL_SCAN_LIMIT = 8;

  struct RtFifo {
    klib::SList<Thread, RunQueueTag> list{};
    Thread* tail{nullptr};
  };

  // Read by other CPUs all the time, and written on every change of the queue. The idle loop
  // monitors the first of these, which is why nothing else that changes often shares its line.
  std::atomic<std::uint32_t> m_waiting{0};    // Threads queued, not counting the running one.
  std::atomic<std::uint32_t> m_stealable{0};  // The queued ones that are not pinned.
  std::atomic<Thread*> m_current{nullptr};
  std::atomic<bool> m_running_realtime{false};  // Says so without touching a thread from afar.
  Thread* m_idle_thread{nullptr};
  NumaDomain* m_domain{nullptr};
  std::uint32_t m_cpu_id{0};
  std::uint32_t m_slot{0};
  std::uint32_t m_capacity{1};  // What the CPU gets done.

  alignas(std::hardware_destructive_interference_size) utils::QSpinlock m_lock{};
  bool m_lock_handed_over{false};  // The next thread to run has to release m_lock.

  std::uint64_t m_charged_until_ns{0};  // The running thread has paid for its time until then.
  std::uint64_t m_rt_period_end_ns{0};
  std::uint64_t m_rt_used_ns{0};  // By RealTime threads in this period.

  // A fair thread just woken by one about to block on it (Scheduler::wake(), sync), to pick next
  // if EEVDF allows. Only ever a thread queued here: leaving the queue clears it, and so does the
  // next pick, taken or not.
  Thread* m_next_hint{nullptr};
  std::uint64_t m_switches{0};
  std::atomic<std::uint64_t> m_rng_state{1};

  hw::timer::Timer m_slice_timer{};
  EevdfQueue m_fair{};
  std::array<RtFifo, RT_LEVELS> m_realtime{};
  klib::SList<Thread, ReapQueueTag> m_dead{};
  std::atomic<std::uint32_t> m_dead_count{0};

  // The first RT level that ranks below fair threads right now: RT_LEVELS, or RealTime's once
  // it has used up its budget while fair threads wait.
  [[nodiscard]] std::uint32_t rt_limit_locked() const noexcept;
  [[nodiscard]] std::uint32_t highest_rt_level(std::uint32_t limit = RT_LEVELS) const noexcept;

  void account_added(const Thread& thread) noexcept;
  void account_removed(const Thread& thread) noexcept;

  void push_realtime(Thread& thread, bool at_front) noexcept;
  [[nodiscard]] Thread* pop_realtime(std::uint32_t level) noexcept;
  [[nodiscard]] bool remove_realtime(Thread& thread) noexcept;
  void requeue_current_fair() noexcept;
  void requeue_realtime(Thread& thread, bool at_front) noexcept;

  [[nodiscard]] Thread* find_stealable() noexcept;
  [[nodiscard]] Thread* switch_in(Thread& next, const Thread& prev) noexcept;

 public:
  [[nodiscard]] static constexpr std::uint32_t rt_level(PriorityClass prio) noexcept {
    switch (prio) {
      case PriorityClass::TestRunner:
        return 0;
      case PriorityClass::RealTime:
        return 1;
      default:
        return RT_LEVELS;
    }
  }

  [[nodiscard]] static std::uint32_t rt_level(const Thread& thread) noexcept;

  constexpr RunQueue() noexcept = default;

  RunQueue(const RunQueue&) = delete;
  RunQueue& operator=(const RunQueue&) = delete;

  void initialize(std::uint32_t cpu_id, NumaDomain* domain, std::uint32_t slot,
                  Thread* idle_thread) noexcept;

  void lock() noexcept { m_lock.lock(); }
  void unlock() noexcept { m_lock.unlock(); }
  void hand_over_lock() noexcept { m_lock_handed_over = true; }

  [[nodiscard]] bool take_lock_handover() noexcept {
    bool handed_over = m_lock_handed_over;
    m_lock_handed_over = false;
    return handed_over;
  }

  void update_clock_locked(std::uint64_t now_ns) noexcept;

  // Requires: the thread is not on any queue, and has left whatever CPU it was on.
  bool enqueue_locked(Thread& thread) noexcept;
  bool remove_locked(Thread& thread) noexcept;
  void hint_next_locked(Thread& thread) noexcept;

  // Requires: the thread last ran here, and is not on its way somewhere: see
  // Thread::mark_migrating(). The clock is up to date.
  void set_priority_locked(Thread& thread, Priority priority) noexcept;

  // prev has blocked, and next, woken just now (unblocked to Ready, cpu_id here), takes its place
  // straight away if it's fair and eligible, without going through the queue: an IPC partner's
  // direct switch. Otherwise next is enqueued and the queue picks. Returns what runs next.
  [[nodiscard]] Thread* hand_over_locked(Thread& prev, Thread& next) noexcept;
  [[nodiscard]] Thread* pick_next_locked(Thread& prev,
                                         PickMode mode = PickMode::Voluntary) noexcept;
  [[nodiscard]] bool should_switch_locked() noexcept;

  // Requires: interrupts are off.
  [[nodiscard]] Thread* try_steal(std::uint32_t enough, std::uint32_t thief) noexcept;
  std::size_t drain_dead() noexcept;

  // Requires: the lock is held, by the thread that a switch handed it to: every thread on the list
  // has left its CPU then.
  [[nodiscard]] klib::SList<Thread, ReapQueueTag> take_dead_locked() noexcept {
    m_dead_count.store(0, std::memory_order_relaxed);
    return std::move(m_dead);
  }

  [[nodiscard]] bool has_dead_threads() const noexcept {
    return m_dead_count.load(std::memory_order_acquire) != 0;
  }

  // When the slice timer should go off, from the queue's clock: the end of a fair slice while
  // others wait, the end of RealTime's budget while fair threads wait, or the end of the period
  // that holds RealTime back. Nothing if none of that applies.
  [[nodiscard]] std::optional<std::uint64_t> timer_delay_locked() const noexcept;
  [[nodiscard]] bool wants_timer_locked() noexcept { return timer_delay_locked().has_value(); }
  [[nodiscard]] hw::timer::Timer& slice_timer() noexcept { return m_slice_timer; }
  [[nodiscard]] bool is_ready() const noexcept { return m_idle_thread != nullptr; }
  [[nodiscard]] Thread* current() const noexcept {
    return m_current.load(std::memory_order_acquire);
  }

  [[nodiscard]] Thread* idle_thread() const noexcept { return m_idle_thread; }
  [[nodiscard]] std::uint32_t waiting() const noexcept {
    return m_waiting.load(std::memory_order_acquire);
  }

  [[nodiscard]] std::uint32_t spare() const noexcept {
    std::uint32_t stealable = m_stealable.load(std::memory_order_acquire);
    return stealable + (stealable != 0 && m_running_realtime.load(std::memory_order_acquire));
  }

  [[nodiscard]] const std::atomic<std::uint32_t>* idle_word() const noexcept { return &m_waiting; }
  [[nodiscard]] std::uint32_t load() const noexcept {
    return waiting() + (current() != m_idle_thread ? 1 : 0);
  }

  [[nodiscard]] std::uint32_t capacity() const noexcept { return m_capacity; }
  void set_capacity(std::uint32_t capacity) noexcept { m_capacity = capacity; }
  void publish_idle() const noexcept;

  [[nodiscard]] std::uint64_t next_random() noexcept;
  [[nodiscard]] std::uint32_t cpu_id() const noexcept { return m_cpu_id; }
  [[nodiscard]] std::uint32_t slot() const noexcept { return m_slot; }
  [[nodiscard]] NumaDomain* domain() const noexcept { return m_domain; }
  [[nodiscard]] std::uint64_t switches() const noexcept { return m_switches; }
  [[nodiscard]] const EevdfQueue& fair() const noexcept { return m_fair; }
};
}  // namespace kernel::sched

export namespace kernel::sched {
class Thread;

class Alarm {
  hw::timer::Timer m_timer{};
  Thread* m_thread{nullptr};
  std::atomic<bool> m_rang{false};

  static hw::timer::TimerAction ring(hw::timer::Timer& timer, void* alarm) noexcept;

 public:
  Alarm() noexcept = default;
  explicit Alarm(klib::TimePoint deadline, klib::Duration slack = {}) noexcept {
    set(deadline, slack);
  }

  Alarm(const Alarm&) = delete;
  Alarm& operator=(const Alarm&) = delete;
  ~Alarm() noexcept { m_timer.cancel_sync(); }

  // Requires: it was not set before.
  void set(klib::TimePoint deadline, klib::Duration slack = {}) noexcept;
  [[nodiscard]] bool rang() const noexcept { return m_rang.load(std::memory_order_acquire); }
};

// Whether an exit request ends a user thread's sleep early. System calls ask for that; the
// kernel's own back-offs, which user threads run too, must not be cut short.
enum class SleepMode : bool { Plain, Killable };

// False if the sleep was cut short. Requires: the thread can sleep (hw::percpu::can_sleep()).
bool sleep_until(klib::TimePoint deadline, klib::Duration slack = {},
                 SleepMode mode = SleepMode::Plain) noexcept;
bool sleep_for(klib::Duration duration, klib::Duration slack = {},
               SleepMode mode = SleepMode::Plain) noexcept;

// Requires: thread is not gone yet.
void cancel_sleep(Thread* thread) noexcept;
}  // namespace kernel::sched
