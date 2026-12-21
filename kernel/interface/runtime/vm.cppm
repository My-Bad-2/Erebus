module;

#include <boot/limine.h>

#include <cstddef>
#include <macros/bitfield.hpp>

export module erebus.kernel:vm;

export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;

export namespace kernel::hw {
struct PerCpu;
struct PerNumaNode;
}  // namespace kernel::hw

export namespace kernel::hw::smp {
inline constexpr std::uint32_t MAX_CPUS = 1 << 16;
inline constexpr std::uint32_t MAX_NUMA_NODES = 1 << 12;
inline constexpr std::uint32_t INVALID_CPU = ~0u;

enum class CpuState : std::uint8_t {
  Offline,  // Not started yet.
  Booting,  // Started by the BSP and setting itself up.
  Online,   // Takes interrupts and IPIs.
  Failed,   // Did not come up in time. It is left alone, and parks itself if it ever wakes.
  Stopped,  // Parked for good by stop_other_cpus().
};

struct CpuEntry {
  PerCpu* area{nullptr};
  std::uint32_t apic_id{0};        // Physical (x2)APIC ID.
  std::uint32_t logical_dest{0};   // x2APIC logical ID, `cluster << 16 | bit`. 0 in xAPIC mode.
  std::uint32_t acpi_uid{0};       // ACPI processor UID, as found in the MADT.
  std::uint32_t numa_node{0};      // Dense node ID, as used by the PMM.
  std::uint32_t node_slot{0};      // Position among the CPUs of the node, see sched::NumaDomain.
  std::uint8_t nmi_lints{0};       // Bit n set: the MADT wires LINTn to NMI on this CPU.
  std::uint8_t nmi_active_low{0};  // Bit n set: that NMI line is active low.
  std::atomic<CpuState> state{CpuState::Offline};
};

namespace detail {
extern CpuEntry* g_cpus;
extern std::atomic<std::uint64_t>* g_online_mask;
extern std::uint32_t g_mask_words;
extern std::atomic<std::uint32_t> g_online_count;
extern PerNumaNode** g_nodes;
extern std::uint32_t g_node_count;
}  // namespace detail

[[nodiscard]] inline std::uint32_t possible_cpus() noexcept {
  const auto* resp = boot::mp_request.response;
  if (!resp || resp->cpu_count == 0) {
    return 1;
  }

  return resp->cpu_count < MAX_CPUS ? static_cast<std::uint32_t>(resp->cpu_count) : MAX_CPUS;
}

[[nodiscard]] inline std::uint32_t online_cpus() noexcept {
  std::uint32_t count = detail::g_online_count.load(std::memory_order_acquire);
  return count != 0 ? count : 1;
}

// Requires: `cpu < possible_cpus()` and initialize() has run.
[[nodiscard]] inline CpuEntry& entry(std::uint32_t cpu) noexcept { return detail::g_cpus[cpu]; }

[[nodiscard]] inline std::uint32_t node_count() noexcept { return detail::g_node_count; }

// Requires: `node < node_count()`.
[[nodiscard]] inline PerNumaNode* node_area(std::uint32_t node) noexcept {
  return detail::g_nodes[node];
}

[[nodiscard]] inline bool is_online(std::uint32_t cpu) noexcept {
  if (cpu / 64 >= detail::g_mask_words) {
    return false;
  }

  return (detail::g_online_mask[cpu / 64].load(std::memory_order_acquire) >> (cpu % 64)) & 1;
}

template <typename Fn>
void for_each_online(Fn&& fn) noexcept {
  for (std::uint32_t word = 0; word < detail::g_mask_words; ++word) {
    std::uint64_t bits = detail::g_online_mask[word].load(std::memory_order_acquire);

    while (bits != 0) {
      fn(word * 64 + static_cast<std::uint32_t>(std::countr_zero(bits)));
      bits &= bits - 1;
    }
  }
}

[[nodiscard]] bool all_online() noexcept;
[[nodiscard]] bool uses_cluster_destinations() noexcept;
void set_ap_main(void (*main)() noexcept) noexcept;
void initialize(memory::VirtualAddress bsp_stack_top) noexcept;
void stop_other_cpus() noexcept;
bool handle_stop_nmi() noexcept;
}  // namespace kernel::hw::smp

export namespace kernel::hw::timer {
class TimerQueue;

enum class TimerAction : std::uint8_t {
  Done,     // Nothing more: it stays stopped unless somebody starts it.
  Restart,  // Go again at the deadline it has now, which Timer::forward() is for.
};

enum class TimerPrecision : std::uint8_t {
  Normal,  // Runs as soon as the interrupt arrives, which is after the deadline.
  Exact,   // Runs at the deadline, spinning for the last stretch. See docs/timers.md.
};

class Timer {
 public:
  using Callback = TimerAction (*)(Timer& timer, void* context) noexcept;

 private:
  friend class TimerQueue;

  // First member, not a base: keeps Timer standard-layout for the per-CPU area's offsetof()
  // accessors, and makes the links and the timer the same address.
  klib::AvlNode m_node{};

  std::uint64_t m_fire_ns{0};      // Order in the queue: when the hardware has to go off.
  std::uint64_t m_earliest_ns{0};  // Does not run before this, whatever else is going on.
  std::uint64_t m_deadline_ns{0};  // What was asked for.
  std::uint64_t m_slack_ns{0};

  Callback m_callback{nullptr};
  void* m_context{nullptr};
  TimerPrecision m_precision{TimerPrecision::Normal};

  std::atomic<TimerQueue*> m_queue{nullptr};       // Waiting on it. Null when not.
  std::atomic<TimerQueue*> m_running_on{nullptr};  // Whose CPU has the callback going.

 public:
  constexpr Timer() noexcept = default;
  constexpr explicit Timer(Callback callback, void* context = nullptr,
                           TimerPrecision precision = TimerPrecision::Normal) noexcept
      : m_callback(callback), m_context(context), m_precision(precision) {}

  // Requires: the timer has not been started.
  constexpr void set_callback(Callback callback, void* context = nullptr,
                              TimerPrecision precision = TimerPrecision::Normal) noexcept {
    m_callback = callback;
    m_context = context;
    m_precision = precision;
  }

  bool start_at(klib::TimePoint deadline, klib::Duration slack = {}) noexcept;
  bool start_after(klib::Duration delay, klib::Duration slack = {}) noexcept;
  auto start_on(std::uint32_t cpu, klib::TimePoint deadline, klib::Duration slack = {}) noexcept
      -> std::expected<bool, Error>;

  bool cancel() noexcept;

  // Requires: interrupts are on, or the callback must not be waiting for this CPU to do something.
  void cancel_sync() noexcept;

  std::uint64_t forward(klib::Duration period) noexcept;
  std::uint64_t forward(klib::Duration period, klib::TimePoint now) noexcept;
  [[nodiscard]] bool is_pending() const noexcept {
    return m_queue.load(std::memory_order_acquire) != nullptr;
  }

  [[nodiscard]] klib::TimePoint deadline() const noexcept { return klib::TimePoint{m_deadline_ns}; }
};

class LatencyEstimator {
  std::uint64_t m_mean_ns{DEFAULT_MEAN_NS};
  std::uint64_t m_deviation_ns{DEFAULT_DEVIATION_NS};
  std::uint64_t m_samples{0};

 public:
  static constexpr std::uint64_t DEFAULT_MEAN_NS = 1000;
  static constexpr std::uint64_t DEFAULT_DEVIATION_NS = 250;
  static constexpr std::uint64_t MAX_LATENCY_NS = 50'000;

  constexpr void observe(std::uint64_t latency_ns) noexcept {
    if (latency_ns > MAX_LATENCY_NS) {
      return;
    }

    auto error = static_cast<std::int64_t>(latency_ns) - static_cast<std::int64_t>(m_mean_ns);
    std::int64_t size = error < 0 ? -error : error;

    m_mean_ns = static_cast<std::uint64_t>(static_cast<std::int64_t>(m_mean_ns) + error / 8);
    m_deviation_ns =
        static_cast<std::uint64_t>(static_cast<std::int64_t>(m_deviation_ns) +
                                   (size - static_cast<std::int64_t>(m_deviation_ns)) / 4);
    ++m_samples;
  }

  [[nodiscard]] constexpr std::uint64_t samples() const noexcept { return m_samples; }
  [[nodiscard]] constexpr std::uint64_t advance_ns() const noexcept {
    std::uint64_t advance = m_mean_ns + 4 * m_deviation_ns;
    return advance < MAX_LATENCY_NS ? advance : MAX_LATENCY_NS;
  }
};

struct TimerStats {
  std::uint64_t expired{0};        // Callbacks run.
  std::uint64_t hardware_arms{0};  // Writes to the hardware timer.
  std::uint64_t idle_wakeups{0};   // Interrupts that found nothing to do.
  std::uint64_t max_late_ns{0};    // The latest a callback has started after its deadline.
};

class TimerQueue {
  struct Order {
    [[nodiscard]] static bool less(const Timer& a, const Timer& b) noexcept {
      return a.m_fire_ns < b.m_fire_ns;
    }

    static void update(Timer&) noexcept {}
    [[nodiscard]] static const klib::AvlNode& node(const Timer& timer) noexcept {
      return timer.m_node;
    }

    // The links are the first member of a standard-layout class, so the two pointers are
    // interconvertible.
    [[nodiscard]] static const Timer* item(const klib::AvlNode* node) noexcept {
      return reinterpret_cast<const Timer*>(node);
    }
  };

  static_assert(std::is_standard_layout_v<Timer> && offsetof(Timer, m_node) == 0);
  using Tree = klib::AvlTree<Timer, Order>;
  static constexpr std::uint64_t NOT_ARMED = ~0ul;

  // A pass ends here and the rest goes through another interrupt, so that a timer whose callback
  // keeps restarting it in the past cannot keep the CPU from everything else.
  static constexpr std::uint32_t MAX_EXPIRIES_PER_PASS = 64;

  utils::QSpinlock m_lock{};
  Tree m_tree{};
  Timer* m_first{nullptr};
  bool m_expiring{false};  // In a pass, which programs the hardware when it is done.

  bool m_has_hardware{false};
  std::uint32_t m_cpu{0};
  std::atomic<std::uint64_t> m_armed_ns{NOT_ARMED};  // When the hardware goes off.
  std::uint64_t m_hardware_limit_ns{~0ul};

  LatencyEstimator m_latency{};
  TimerStats m_stats{};

  void link_locked(Timer& timer) noexcept;
  void unlink_locked(Timer& timer) noexcept;
  void reprogram_locked() noexcept;
  std::uint32_t expire_locked(std::uint64_t now_ns) noexcept;
  void run(Timer& timer, std::uint64_t& now_ns) noexcept;

  friend class Timer;

 public:
  constexpr TimerQueue() noexcept = default;
  TimerQueue(const TimerQueue&) = delete;
  TimerQueue& operator=(const TimerQueue&) = delete;

  void attach(std::uint32_t cpu, std::uint64_t limit_ns) noexcept;
  void limit_hardware_wait(std::uint64_t limit_ns) noexcept;

  void lock() noexcept { m_lock.lock(); }
  void unlock() noexcept { m_lock.unlock(); }

  bool add(Timer& timer, klib::TimePoint deadline, klib::Duration slack = {}) noexcept;
  std::uint32_t expire(std::uint64_t now_ns) noexcept;

  // Requires: on the queue's CPU, with interrupts off.
  void on_interrupt() noexcept;

  // Requires: on the queue's CPU.
  void reprogram() noexcept;

  // Requires: on the queue's CPU.
  void prepare_for_idle() noexcept;

  [[nodiscard]] const Timer* first() const noexcept { return m_first; }
  [[nodiscard]] std::uint64_t advance_ns() const noexcept { return m_latency.advance_ns(); }
  [[nodiscard]] std::uint64_t latency_samples() const noexcept { return m_latency.samples(); }
  [[nodiscard]] TimerStats stats() const noexcept { return m_stats; }
  [[nodiscard]] bool is_consistent() const noexcept;
};

void initialize() noexcept;

// Requires: its local APIC is up, and the clock is calibrated.
void initialize_cpu() noexcept;
}  // namespace kernel::hw::timer

export namespace kernel::memory::heap {
struct SlabState {
  std::uint16_t remote_head_idx;  // First object on the remote free list, or 0xFFFF if empty.
  std::uint16_t in_use;           // Objects not on the remote free list (live or CPU-owned).
  std::uint16_t frozen : 1;       // Set while a CPU owns the slab (active or CPU-partial).
  std::uint16_t total : 15;       // Number of objects the slab holds.
  std::uint16_t generation;       // ABA tag, bumped by every successful update.
};
static_assert(sizeof(SlabState) == sizeof(std::uint64_t));

class KmemCache;
}  // namespace kernel::memory::heap

export namespace kernel::memory::vmm {
class VMObject;
}  // namespace kernel::memory::vmm

export namespace kernel::memory::pmm {
inline constexpr std::uint8_t MAX_ORDER = 18;

enum class PageState : std::uint8_t {
  Active = 0,
  Standby = 1,
  Modified = 2,
  Free = 3,
  Zeroed = 4,
  Bad = 5,
  Isolated = 6,
};

enum class PageMobility : std::uint8_t {
  Unmovable = 0,
  Movable = 1,
  Reclaimable = 2,
};

class Flags {
  std::uint32_t m_data;

 public:
  constexpr explicit Flags(std::uint32_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(PageState, state, 0, 3)
  BF_RW(PageMobility, mobility, 3, 2)
  BF_RW(std::uint8_t, order, 5, 5)  // Buddy order of the block this frame heads (0-18)
  BF_BIT_RW(object, 10)             // Heads a page of a VM object: the `object` union is valid
};

class Topology {
  std::uint64_t m_data;

 public:
  constexpr explicit Topology(std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint32_t, numa_node, 0, 32)
  BF_RW(std::uint32_t, cpu_id, 32, 32)
};

struct alignas(64) Page {
  std::atomic<std::uint32_t> ref_count;
  std::atomic<std::uint32_t> flags;
  std::atomic<std::uint64_t> topology;

  union {
    struct {
      std::atomic<std::uint64_t> state;  // Packed heap::SlabState.
      heap::KmemCache* cache;            // Owning cache. Valid in *every* frame of a slab.
      Page* prev_partial;                // Node partial list linkage (head frame only).
      Page* next_partial;                // Node or CPU partial list linkage (head frame only).
      bool on_node_list;                 // Linked into a node partial list (node lock held).
    } slub;

    struct {
      Page* next;
      Page* prev;
    } buddy;

    struct {
      vmm::VMObject* owner;  // The object whose page this is.
      std::uint64_t index;   // Which page of it.
    } object;
  };

  void inc_ref() noexcept { ref_count.fetch_add(1, std::memory_order_relaxed); }

  [[nodiscard]] bool try_get_ref() noexcept {
    std::uint32_t current = ref_count.load(std::memory_order_relaxed);
    while (current != 0) {
      if (ref_count.compare_exchange_weak(current, current + 1, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
        return true;
      }
    }

    return false;
  }

  void set_object(vmm::VMObject* owner, std::uint64_t index) noexcept {
    object.owner = owner;
    object.index = index;
    update<Flags>(flags, [](Flags& f) { f.set_object(); });
  }

  void clear_object() noexcept {
    update<Flags>(flags, [](Flags& f) { f.set_object(false); });
  }

  [[nodiscard]] bool is_object() const noexcept {
    return Flags{flags.load(std::memory_order_acquire)}.get_object();
  }

  [[nodiscard]] bool dec_ref_and_test() noexcept {
    return ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1;
  }

  [[nodiscard]] std::uint32_t get_ref() const noexcept {
    return ref_count.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint8_t get_order() const noexcept {
    return Flags{flags.load(std::memory_order_relaxed)}.get_order();
  }

  void set_order(std::uint8_t order) noexcept {
    update<Flags>(flags, [order](Flags& f) { f.set_order(order); });
  }

  [[nodiscard]] PageState get_state() const noexcept {
    return Flags{flags.load(std::memory_order_relaxed)}.get_state();
  }

  void set_state(PageState new_state) noexcept {
    update<Flags>(flags, [new_state](Flags& f) { f.set_state(new_state); });
  }

  [[nodiscard]] PageMobility get_mobility() const noexcept {
    return Flags{flags.load(std::memory_order_relaxed)}.get_mobility();
  }

  void set_mobility(PageMobility mobility) noexcept {
    update<Flags>(flags, [mobility](Flags& f) { f.set_mobility(mobility); });
  }

  [[nodiscard]] std::uint32_t get_numa_node() const noexcept {
    return Topology{topology.load(std::memory_order_relaxed)}.get_numa_node();
  }

  void set_numa_node(std::uint32_t numa_id) noexcept {
    update<Topology>(topology, [numa_id](Topology& t) { t.set_numa_node(numa_id); });
  }

  void set_cpu_owner(std::uint32_t cpu_id) noexcept {
    update<Topology>(topology, [cpu_id](Topology& t) { t.set_cpu_id(cpu_id); });
  }

  void setup_buddy_metadata(PageState state, PageMobility mobility, std::uint8_t order,
                            std::uint32_t node) noexcept {
    Flags f{};
    f.set_state(state);
    f.set_mobility(mobility);
    f.set_order(order);
    flags.store(f.raw(), std::memory_order_release);

    Topology t{};
    t.set_numa_node(node);
    topology.store(t.raw(), std::memory_order_release);
  }

  [[nodiscard]] bool try_update_slub_state(heap::SlabState& expected,
                                           heap::SlabState desired) noexcept {
    auto old_val = std::bit_cast<std::uint64_t>(expected);
    auto new_val = std::bit_cast<std::uint64_t>(desired);
    if (slub.state.compare_exchange_weak(old_val, new_val, std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) [[likely]] {
      return true;
    }

    expected = std::bit_cast<heap::SlabState>(old_val);
    return false;
  }

  [[nodiscard]] heap::SlabState read_slub_state() const noexcept {
    return std::bit_cast<heap::SlabState>(slub.state.load(std::memory_order_acquire));
  }

 private:
  // Writers to page flags/topology are externally serialized (zone lock, boot, or exclusive frame
  // ownership); a release store publishes updates to lock-free acquire readers without a CAS loop.
  template <typename Schema, typename Word, typename Fn>
  static void update(std::atomic<Word>& word, Fn&& fn) noexcept {
    Schema schema{word.load(std::memory_order_relaxed)};
    fn(schema);
    word.store(schema.raw(), std::memory_order_release);
  }
};
static_assert(sizeof(Page) == 64, "the vmemmap layout assumes 64-byte page descriptors");
}  // namespace kernel::memory::pmm

export namespace kernel::memory::pmm {
// Not thread-safe: the owning MobilityZone serialises access with its lock.
class alignas(32) FreeArea {
  Page* m_hot_head{nullptr};
  Page* m_cold_tail{nullptr};
  std::uint32_t m_nr_free{0};

 public:
  constexpr FreeArea() noexcept = default;
  ~FreeArea() noexcept = default;

  FreeArea(const FreeArea&) noexcept = delete;
  FreeArea& operator=(const FreeArea&) = delete;

  [[nodiscard]] bool is_empty() const noexcept { return m_nr_free == 0; }
  [[nodiscard]] std::uint32_t count() const noexcept { return m_nr_free; }

  template <typename Fn>
  void for_each(Fn&& fn) const noexcept {
    for (const Page* page = m_hot_head; page != nullptr; page = page->buddy.next) {
      if (!fn(page)) {
        return;
      }
    }
  }

  void push_hot(Page* page) noexcept {
    page->buddy.next = m_hot_head;
    page->buddy.prev = nullptr;

    if (m_hot_head) [[likely]] {
      m_hot_head->buddy.prev = page;
    } else [[unlikely]] {
      m_cold_tail = page;
    }

    m_hot_head = page;
    m_nr_free++;
  }

  void push_cold(Page* page) noexcept {
    page->buddy.next = nullptr;
    page->buddy.prev = m_cold_tail;

    if (m_cold_tail) [[likely]] {
      m_cold_tail->buddy.next = page;
    } else [[unlikely]] {
      m_hot_head = page;
    }

    m_cold_tail = page;
    m_nr_free++;
  }

  [[nodiscard]] Page* pop_hot() noexcept {
    Page* page = m_hot_head;

    if (page) [[likely]] {
      m_hot_head = page->buddy.next;

      if (m_hot_head) [[likely]] {
        m_hot_head->buddy.prev = nullptr;
        __builtin_prefetch(m_hot_head, 1, 3);
      } else [[unlikely]] {
        m_cold_tail = nullptr;
      }

      page->buddy.next = nullptr;
      page->buddy.prev = nullptr;
      m_nr_free--;
    }

    return page;
  }

  // Requires: page is linked into *this* list.
  void remove(Page* page) noexcept {
    if (page->buddy.prev) [[likely]] {
      page->buddy.prev->buddy.next = page->buddy.next;
    } else {
      m_hot_head = page->buddy.next;
    }

    if (page->buddy.next) [[likely]] {
      page->buddy.next->buddy.prev = page->buddy.prev;
    } else {
      m_cold_tail = page->buddy.prev;
    }

    page->buddy.next = nullptr;
    page->buddy.prev = nullptr;
    m_nr_free--;
  }
};
}  // namespace kernel::memory::pmm

export namespace kernel::memory::pmm {
inline constexpr std::uint8_t PCP_MAX_ORDER = 3;

class PcpList {
  std::uint16_t m_head{0};
  std::uint16_t m_tail{0};
  std::uint16_t m_count{0};

  std::uint16_t m_high{0};
  std::uint16_t m_batch{0};

  static constexpr std::uint16_t MAX_CAPACITY = 256;
  static constexpr std::uint16_t MASK = MAX_CAPACITY - 1;

  Page* m_pages[MAX_CAPACITY]{};

 public:
  void tune(std::uint64_t zone_free_pages, std::uint8_t order) noexcept {
    std::uint16_t base_high = MAX_CAPACITY >> order;
    std::uint16_t base_batch = 32 >> order;

    std::uint16_t divisor = 1;
    if (zone_free_pages < 1024) {
      divisor = 4;
    } else if (zone_free_pages < 8192) {
      divisor = 2;
    }

    m_high = std::clamp<std::uint16_t>(base_high / divisor, 1, MAX_CAPACITY);
    m_batch = std::clamp<std::uint16_t>(base_batch / divisor, 1, m_high);
  }

  [[nodiscard]] constexpr std::uint16_t size() const noexcept { return m_count; }
  [[nodiscard]] constexpr bool empty() const noexcept { return m_count == 0; }
  [[nodiscard]] constexpr bool needs_drain() const noexcept { return m_count >= m_high; }
  [[nodiscard]] constexpr std::uint16_t batch_size() const noexcept { return m_batch; }

  // Requires: the list has room, i.e. the caller drained it once needs_drain() became true.
  [[gnu::always_inline]] void push_hot(Page* p) noexcept {
    m_pages[m_tail] = p;
    m_tail = (m_tail + 1) & MASK;
    m_count++;
  }

  [[nodiscard, gnu::always_inline]] Page* pop_hot() noexcept {
    if (m_count == 0) [[unlikely]] {
      return nullptr;
    }

    m_tail = (m_tail - 1) & MASK;
    m_count--;
    return m_pages[m_tail];
  }

  [[nodiscard, gnu::always_inline]] Page* pop_cold() noexcept {
    if (m_count == 0) [[unlikely]] {
      return nullptr;
    }

    Page* p = m_pages[m_head];
    m_head = (m_head + 1) & MASK;
    m_count--;
    return p;
  }
};

struct alignas(std::hardware_destructive_interference_size) PcpCache {
  std::array<PcpList, PCP_MAX_ORDER + 1> lists;
};
}  // namespace kernel::memory::pmm

export namespace kernel::hw {
class ActivePcidTracker {
  std::uint32_t m_blocks{};
  std::unique_ptr<std::atomic<std::uint64_t>[]> m_mask;
  std::unique_ptr<std::atomic<std::uint16_t>[]> m_cpu_pcids;

 public:
  ActivePcidTracker() noexcept {
    std::size_t total_cpus = smp::possible_cpus();
    m_blocks = klib::maths::div_round_up(total_cpus, 64u);
    m_mask.reset(new std::atomic<std::uint64_t>[m_blocks] {});
    m_cpu_pcids.reset(new std::atomic<std::uint16_t>[total_cpus] {});
  }

  ~ActivePcidTracker() noexcept = default;
  ActivePcidTracker(const ActivePcidTracker&) = delete;
  ActivePcidTracker& operator=(const ActivePcidTracker&) = delete;

  [[nodiscard]] bool valid() const noexcept { return m_mask && m_cpu_pcids; }

  void mark(std::uint32_t cpu_id, std::uint16_t pcid) noexcept {
    m_cpu_pcids[cpu_id].store(pcid, std::memory_order_relaxed);
    m_mask[cpu_id / 64].fetch_or(1ul << (cpu_id % 64), std::memory_order_release);
  }

  void unmark(std::uint32_t cpu_id) noexcept {
    m_mask[cpu_id / 64].fetch_and(~(1ul << (cpu_id % 64)), std::memory_order_release);
  }

  [[nodiscard]] bool test(std::uint32_t cpu_id) const noexcept {
    return (m_mask[cpu_id / 64].load(std::memory_order_acquire) & (1ul << (cpu_id % 64))) != 0;
  }

  [[nodiscard]] bool has_other_cpus(std::uint32_t my_cpu) const noexcept {
    std::uint32_t my_block = my_cpu / 64;
    std::uint64_t self_bit = 1ul << (my_cpu % 64);

    for (std::uint32_t i = 0; i < m_blocks; ++i) {
      std::uint64_t block = m_mask[i].load(std::memory_order_acquire);
      if (i == my_block) {
        block &= ~self_bit;
      }

      if (block != 0) {
        return true;
      }
    }

    return false;
  }

  template <typename Func>
  void for_each_active_cpu(Func&& callback) const noexcept {
    for (std::uint32_t i = 0; i < m_blocks; ++i) {
      std::uint64_t block = m_mask[i].load(std::memory_order_acquire);

      while (block != 0) {
        std::uint32_t bit = std::countr_zero(block);
        std::uint32_t target_cpu = (i * 64) + bit;
        std::uint16_t target_pcid = m_cpu_pcids[target_cpu].load(std::memory_order_relaxed);

        callback(target_cpu, target_pcid);
        block &= (block - 1);
      }
    }
  }
};
}  // namespace kernel::hw

export namespace kernel::memory::vmm {
namespace detail {
struct PageMap1G;
struct WalkOps;
}  // namespace detail

struct TranslationResult {
  PhysicalAddress phys_address;  // Physical address of the byte that was looked up.
  AccessFlags flags;
  CacheMode cache;
  PageSize mapped_size;  // Size of the leaf that maps it.
  std::uint8_t pkey;
};

class PageMap {
  friend struct RollbackGuard;
  friend struct detail::PageMap1G;
  friend struct detail::WalkOps;

  PhysicalAddress m_root_phys;
  hw::ActivePcidTracker m_cpu_tracker;
  std::uint64_t m_generation;
  utils::TicketSpinlock m_shatter_lock{};
  std::uint8_t m_lvls{0};

  static inline PhysicalAddress s_kernel_root{};
  static inline PageMap* s_kernel_map{nullptr};
  static inline std::atomic<std::uint64_t> s_next_generation{1};

  static constexpr std::uint32_t MAX_PAGE_ENTRIES = 512;
  static constexpr std::uint32_t KERNEL_HALF_START = MAX_PAGE_ENTRIES / 2;

  // Frees a table that is out of the tree once no walker can still be in it.
  static void free_table_later(PhysicalAddress table) noexcept;

  static constexpr std::size_t level_coverage(std::uint8_t lvl) noexcept {
    return PAGE_SIZE << ((lvl - 1) * 9);
  }

  struct Probe {
    PageTableEntry* entry;
    std::uint8_t level;
    PTEntry value;
  };

  static AccessFlags extract_flags(const PTEntry& schema) noexcept;
  static CacheMode extract_cache(const PTEntry& schema, bool is_huge) noexcept;

  [[nodiscard]] static AccessFlags leaf_flags(VirtualAddress virt, AccessFlags flags) noexcept;
  [[nodiscard]] bool is_valid_range(VirtualAddress virt, std::size_t size_bytes) const noexcept;

  template <std::uint8_t Levels>
  [[nodiscard]] Probe probe_impl(VirtualAddress virt) const noexcept;
  [[nodiscard]] Probe probe(VirtualAddress virt) const noexcept;

  std::expected<void, Error> shatter_huge_page(PageTableEntry* pte, VirtualAddress virt,
                                               std::uint8_t curr_lvl) noexcept;
  template <std::uint8_t Levels>
  [[nodiscard]] std::expected<PageTableEntry*, Error> walk_impl(VirtualAddress virt, bool alloc,
                                                                PageSize target_size) noexcept;
  [[nodiscard]] std::expected<PageTableEntry*, Error> walk(VirtualAddress virt, bool alloc,
                                                           PageSize target_size) noexcept;

  [[nodiscard]] bool clear_if_leaf(VirtualAddress virt, PhysicalAddress phys,
                                   PageSize size) noexcept;
  [[nodiscard]] bool clear_if_1gb_emulated(VirtualAddress virt, PhysicalAddress phys) noexcept;
  [[nodiscard]] std::expected<void, Error> map_1gb_as_2mb(VirtualAddress virt, PhysicalAddress phys,
                                                          AccessFlags flags, CacheMode cache,
                                                          std::uint8_t pkey) noexcept;
  [[nodiscard]] std::expected<void, Error> map_1gb_native(VirtualAddress virt, PhysicalAddress phys,
                                                          AccessFlags flags, CacheMode cache,
                                                          std::uint8_t pkey) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> unmap_1gb_as_2mb(
      VirtualAddress virt) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> unmap_1gb_native(
      VirtualAddress virt) noexcept;
  [[nodiscard]] std::expected<void, Error> remap_1gb_as_2mb(VirtualAddress virt,
                                                            PhysicalAddress new_phys,
                                                            AccessFlags flags, CacheMode cache,
                                                            std::uint8_t pkey) noexcept;
  [[nodiscard]] std::expected<void, Error> remap_1gb_native(VirtualAddress virt,
                                                            PhysicalAddress new_phys,
                                                            AccessFlags flags, CacheMode cache,
                                                            std::uint8_t pkey) noexcept;

 public:
  [[nodiscard]] PhysicalAddress root_phys() const noexcept { return m_root_phys; }
  [[nodiscard]] std::uint64_t cr3_base() const noexcept { return m_root_phys.value(); }

  [[nodiscard]] hw::ActivePcidTracker& cpu_tracker() noexcept { return m_cpu_tracker; }
  [[nodiscard]] const hw::ActivePcidTracker& cpu_tracker() const noexcept { return m_cpu_tracker; }

  [[nodiscard]] std::uint64_t generation() const noexcept { return m_generation; }

  [[nodiscard]] bool is_kernel() const noexcept {
    return has_root() && m_root_phys == s_kernel_root;
  }

  // False if the constructor found no memory for the top-level table. Such a map maps nothing
  // and may only be destroyed: AddressSpace::create() turns it into OutOfMemory.
  [[nodiscard]] bool has_root() const noexcept {
    return m_root_phys.value() != 0 && m_cpu_tracker.valid();
  }

  [[nodiscard]] static PageMap* kernel() noexcept { return s_kernel_map; }

  explicit PageMap() noexcept;

  // Requires: the calling thread can wait for other CPUs.
  ~PageMap() noexcept;

  PageMap(const PageMap&) = delete;
  PageMap& operator=(const PageMap&) = delete;

  [[nodiscard]] std::expected<void, Error> map(VirtualAddress virt, PhysicalAddress phys,
                                               AccessFlags flags,
                                               CacheMode cache = CacheMode::WriteBack,
                                               std::uint8_t pkey = 0,
                                               PageSize size = PageSize::Size4K) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> unmap(
      VirtualAddress virt, PageSize size = PageSize::Size4K) noexcept;

  [[nodiscard]] bool unmap_if(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept;
  [[nodiscard]] bool clear_if(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept;
  [[nodiscard]] std::expected<void, Error> remap(VirtualAddress virt, PhysicalAddress new_phys,
                                                 AccessFlags flags,
                                                 CacheMode cache = CacheMode::WriteBack,
                                                 std::uint8_t pkey = 0,
                                                 PageSize size = PageSize::Size4K) noexcept;
  [[nodiscard]] std::optional<TranslationResult> translate(VirtualAddress virt) const noexcept;

  [[nodiscard]] std::expected<void, Error> map_range(VirtualAddress start_virt,
                                                     PhysicalAddress start_phys,
                                                     std::size_t size_bytes, AccessFlags flags,
                                                     CacheMode cache = CacheMode::WriteBack,
                                                     std::uint8_t pkey = 0) noexcept;
  [[nodiscard]] std::expected<void, Error> unmap_range(VirtualAddress start_virt,
                                                       std::size_t size_bytes) noexcept;
  [[nodiscard]] std::expected<void, Error> remap_range(VirtualAddress start_virt,
                                                       PhysicalAddress start_phys,
                                                       std::size_t size_bytes, AccessFlags flags,
                                                       CacheMode cache = CacheMode::WriteBack,
                                                       std::uint8_t pkey = 0) noexcept;

  [[nodiscard]] std::expected<void, Error> protect_virtual_range(VirtualAddress start_virt,
                                                                 std::size_t size_bytes,
                                                                 AccessFlags flags,
                                                                 bool flush = true) noexcept;
  void write_protect_range(VirtualAddress start_virt, std::size_t size_bytes) noexcept;
  [[nodiscard]] std::expected<void, Error> alias_virtual_range(VirtualAddress src_virt,
                                                               VirtualAddress dest_virt,
                                                               std::size_t size_bytes) noexcept;
  [[nodiscard]] std::expected<void, Error> move_virtual_range(VirtualAddress src_virt,
                                                              VirtualAddress dest_virt,
                                                              std::size_t size_bytes) noexcept;
};

void early_initialize_hw() noexcept;
void initialize_hw() noexcept;
void patch_static_calls() noexcept;
}  // namespace kernel::memory::vmm

export namespace kernel::memory::vmm {
void initialize(std::span<limine_memmap_entry*> memmap) noexcept;
}  // namespace kernel::memory::vmm

export namespace kernel::memory::vmm::tlb {
inline constexpr std::size_t FLUSH_ALL = std::numeric_limits<std::size_t>::max();

namespace detail {
struct PcidAccess;
}  // namespace detail

class PcidManager {
  friend struct detail::PcidAccess;

  struct Slot {
    std::uint64_t key;    // PageMap generation, or DEAD_KEY.
    std::uint32_t epoch;  // Slot is live only if this matches the current epoch.
    std::uint16_t pcid;
  };

  static constexpr std::size_t TABLE_SIZE = 8192;
  static constexpr std::size_t TABLE_MASK = TABLE_SIZE - 1;
  static constexpr std::uint16_t MAX_PCID = 4095;
  static constexpr std::uint64_t DEAD_KEY = 0;

  std::array<Slot, TABLE_SIZE> m_table{};
  std::uint32_t m_curr_epoch{1};
  std::uint16_t m_next_pcid{1};
  PageMap* m_active{nullptr};  // What load() put in CR3 last.

  void rollover_epoch() noexcept;
  [[nodiscard]] static constexpr std::size_t hash(std::uint64_t key) noexcept {
    constexpr std::uint64_t GOLDEN_RATIO = 11400714819323198485ul;
    return (key * GOLDEN_RATIO) >> (64 - std::countr_zero(TABLE_SIZE));
  }

 public:
  PcidManager() noexcept = default;
  PcidManager(const PcidManager&) = delete;
  PcidManager& operator=(const PcidManager&) = delete;

  void load(PageMap* pagemap) noexcept;
  [[nodiscard]] PageMap* active() const noexcept { return m_active; }
  [[nodiscard]] std::uint16_t get_active_pcid(const PageMap* pagemap) const noexcept;
  void invalidate_active_pcid(const PageMap* pagemap) noexcept;
};

struct ShootdownRequest {
  const PageMap* pmap;
  VirtualAddress base_virt;
  std::size_t size_bytes;
  PageSize stride;
};

class ShootdownCoordinator {
 public:
  ShootdownCoordinator() noexcept = default;
  static void cpu_online() noexcept;
  static void broadcast(PageMap* pmap, VirtualAddress virt, std::size_t size_bytes,
                        PageSize stride = PageSize::Size4K) noexcept;
  static void local_invalidate(const PageMap* pmap, VirtualAddress virt, std::size_t size,
                               PageSize stride) noexcept;

  // Requires: the calling thread can wait for other CPUs.
  static void retire(PageMap* pmap) noexcept;
  static void queue_invlpgb(VirtualAddress virt, std::size_t size_bytes, std::uint16_t target_pcid,
                            PageSize stride, bool global = false) noexcept;
};
}  // namespace kernel::memory::vmm::tlb

export namespace kernel::memory::vmm {
class RefCount {
  std::atomic<std::uint64_t> m_count;

 public:
  constexpr explicit RefCount(std::uint64_t initial = 1) noexcept : m_count{initial} {}
  RefCount(const RefCount&) = delete;
  RefCount& operator=(const RefCount&) = delete;

  // Requires: the caller already holds a reference.
  void add_ref() noexcept { m_count.fetch_add(1, std::memory_order_relaxed); }

  [[nodiscard]] bool try_add_ref() noexcept {
    std::uint64_t current = m_count.load(std::memory_order_relaxed);
    while (current != 0) {
      if (m_count.compare_exchange_weak(current, current + 1, std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
        return true;
      }
    }

    return false;
  }

  [[nodiscard]] bool drop_ref() noexcept {
    std::uint64_t prev = m_count.fetch_sub(1, std::memory_order_release);
    if (prev == 1) {
      // Make every other owner's writes visible before the object is torn down.
      std::atomic_thread_fence(std::memory_order_acquire);
      return true;
    }

    if (prev == 0) [[unlikely]] {
      utils::logger::fatal("RefCount: dropped a reference that was never taken\n");
    }

    return false;
  }

  [[nodiscard]] std::uint64_t count() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }
};
}  // namespace kernel::memory::vmm
