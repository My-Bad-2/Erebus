module;

#include <boot/limine.h>

export module erebus.kernel:pmm;

export import erebus.containers;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;

export namespace kernel::memory::pmm {
struct ZoneWatermarks {
  std::uint64_t min;   // Emergency reserve.
  std::uint64_t low;   // Below this, reclaim is kicked.
  std::uint64_t high;  // Reclaim stops once the zone is back above this.
};

class NumaNode;

class alignas(std::hardware_destructive_interference_size) MobilityZone {
  friend NumaNode;
  friend class Router;

  mutable utils::QSpinlock m_lock;
  std::atomic<std::uint32_t> m_active_orders_bitmap{0};
  FreeArea m_areas[MAX_ORDER + 1];

  alignas(
      std::hardware_destructive_interference_size) std::atomic<std::uint64_t> m_total_free_pages{0};

  alignas(std::hardware_destructive_interference_size) PageMobility m_mobility;
  NumaNode* m_parent_node;
  ZoneWatermarks m_watermarks{};
  PcpCache* m_pcp_cache{nullptr};

  alignas(std::hardware_destructive_interference_size)
      klib::MpscRingBuffer<Page*, 512> m_deferred_frees;

  [[nodiscard]] Page* extract_block_internal(std::uint8_t requested_order) noexcept;
  void buddy_merge_internal(Page* page, std::uint8_t order) noexcept;

  void flush_deferred_frees_internal() noexcept;
  void evaluate_watermarks(std::uint64_t curr_free, std::uint8_t requested_order,
                           bool alloc_failed) const noexcept;

  [[nodiscard]] Page* alloc_pages_locked(std::uint8_t requested_order) noexcept;
  void free_page_locked(Page* page, std::uint8_t order) noexcept;

  [[nodiscard]] bool batch_refill_pcp(PcpList& list, std::uint8_t order) noexcept;
  void batch_drain_pcp(PcpList& list, std::uint8_t order) noexcept;

  [[nodiscard]] Page* adopt_stolen_block(Page* block, std::uint8_t block_order,
                                         std::uint8_t requested_order) noexcept;

 public:
  MobilityZone(NumaNode* parent, PageMobility mobility) noexcept
      : m_mobility{mobility}, m_parent_node{parent} {}

  MobilityZone(const MobilityZone&) = delete;
  MobilityZone& operator=(const MobilityZone&) = delete;

  [[nodiscard]] PageMobility get_mobility() const noexcept { return m_mobility; }
  [[nodiscard]] utils::QSpinlock& get_lock() noexcept { return m_lock; }
  [[nodiscard]] ZoneWatermarks get_watermarks() const noexcept { return m_watermarks; }

  [[nodiscard]] std::uint64_t get_free_pages() const noexcept {
    return m_total_free_pages.load(std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void add_free_pages(std::uint64_t count) noexcept {
    // All runtime writers hold m_lock; release the updated count with a plain relaxed store.
    m_total_free_pages.store(m_total_free_pages.load(std::memory_order_relaxed) + count,
                             std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void sub_free_pages(std::uint64_t count) noexcept {
    m_total_free_pages.store(m_total_free_pages.load(std::memory_order_relaxed) - count,
                             std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] bool is_order_active(std::uint8_t order) const noexcept {
    return (m_active_orders_bitmap.load(std::memory_order_relaxed) & (1u << order)) != 0;
  }

  [[gnu::always_inline]] void set_order_active(std::uint8_t order) noexcept {
    m_active_orders_bitmap.store(
        m_active_orders_bitmap.load(std::memory_order_relaxed) | (1u << order),
        std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void clear_order_active(std::uint8_t order) noexcept {
    m_active_orders_bitmap.store(
        m_active_orders_bitmap.load(std::memory_order_relaxed) & ~(1u << order),
        std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] std::uint32_t get_active_orders_bitmap() const noexcept {
    return m_active_orders_bitmap.load(std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] FreeArea& get_area(std::uint8_t order) noexcept {
    return m_areas[order];
  }

  [[nodiscard, gnu::always_inline]] const FreeArea& get_area(std::uint8_t order) const noexcept {
    return m_areas[order];
  }

  // Requires: the block's head descriptor was set up with PageState::Free and this zone's mobility.
  [[gnu::always_inline]] void inject_free_page_cold(Page* page, std::uint8_t order) noexcept {
    m_areas[order].push_cold(page);
    set_order_active(order);
    add_free_pages(1ul << order);
  }

  void set_watermarks(std::uint64_t total_present_pages) noexcept {
    m_watermarks.min = total_present_pages / 100;
    m_watermarks.low = (total_present_pages * 3) / 100;
    m_watermarks.high = (total_present_pages * 5) / 100;
  }

  void allocate_pcp(void* pcp_memory) noexcept { m_pcp_cache = static_cast<PcpCache*>(pcp_memory); }
  void tune_pcp(std::uint32_t total_cpus) const noexcept {
    if (!m_pcp_cache) {
      return;
    }

    std::uint64_t zone_pages = get_free_pages();

    for (std::uint32_t c = 0; c < total_cpus; ++c) {
      for (std::uint8_t order = 0; order <= PCP_MAX_ORDER; ++order) {
        m_pcp_cache[c].lists[order].tune(zone_pages >> order, order);
      }
    }
  }

  [[nodiscard]] Page* alloc_pages(std::uint8_t requested_order) noexcept;
  [[nodiscard]] std::size_t alloc_bulk(std::uint8_t requested_order, std::span<Page*> out) noexcept;
  void free_page(Page* page, std::uint8_t order) noexcept;
  void free_page_irq_disabled(Page* page, std::uint8_t order, std::uint32_t cpu,
                              std::uint32_t local_node) noexcept;

  // Requires: interrupts are off: the lists belong to the CPU, which uses them with interrupts off.
  std::uint64_t drain_pcp_local() noexcept;
  [[nodiscard]] Page* extract_largest_block_for_steal(std::uint8_t min_order) noexcept;
  [[nodiscard]] bool has_free_block(std::uint8_t order) const noexcept;
  [[nodiscard]] std::size_t compaction_candidate_bound(std::uint8_t order) const noexcept;
  [[nodiscard]] std::size_t compaction_candidates(std::uint8_t order,
                                                  std::span<std::uint64_t> out) const noexcept;
  [[nodiscard]] bool isolate(Page* head, std::uint8_t order) noexcept;

  // Requires: every frame in the block is the caller's, and no head inside it is PageState::Free.
  void release_isolated(Page* head, std::uint8_t order) noexcept;
  [[nodiscard]] std::uint32_t calculate_fragmentation_index() const noexcept;
};

inline std::atomic g_daemons_active{false};
}  // namespace kernel::memory::pmm

export namespace kernel::memory::pmm {
enum class MemoryTier : std::uint8_t {
  HBM = 0,        // High bandwidth memory
  DDR = 1,        // Standard main memory
  CXL_LOCAL = 2,  // PCIe-attached Compute Express Link memory
  PMEM = 3,       // Persistent memory
};

class alignas(std::hardware_destructive_interference_size) NumaNode {
  std::uint32_t m_node_id;
  MemoryTier m_tier;
  std::uint32_t m_bandwidth_mbps;
  std::uint32_t m_latency_ns;

  static constexpr std::array<std::array<PageMobility, 2>, 3> s_fallback_hierarchy = {{
      {PageMobility::Reclaimable, PageMobility::Movable},    // Unmovable starved
      {PageMobility::Reclaimable, PageMobility::Unmovable},  // Movable starved
      {PageMobility::Unmovable, PageMobility::Movable},      // Reclaimable starved
  }};

  MobilityZone m_zones[3];
  std::uint64_t m_managed_pages{0};

 public:
  explicit NumaNode(std::uint32_t id, MemoryTier tier, std::uint32_t bandwidth_mbps,
                    std::uint32_t latency_ns) noexcept
      : m_node_id(id),
        m_tier(tier),
        m_bandwidth_mbps(bandwidth_mbps),
        m_latency_ns(latency_ns),
        m_zones{
            MobilityZone(this, PageMobility::Unmovable),
            MobilityZone(this, PageMobility::Movable),
            MobilityZone(this, PageMobility::Reclaimable),
        } {}

  NumaNode(const NumaNode&) = delete;
  NumaNode& operator=(const NumaNode&) = delete;

  [[nodiscard]] std::uint32_t get_id() const noexcept { return m_node_id; }
  [[nodiscard]] MemoryTier get_tier() const noexcept { return m_tier; }
  [[nodiscard]] std::uint32_t get_bandwidth() const noexcept { return m_bandwidth_mbps; }
  [[nodiscard]] std::uint32_t get_latency() const noexcept { return m_latency_ns; }
  [[nodiscard]] MobilityZone& get_zone(PageMobility m) noexcept {
    return m_zones[std::to_underlying(m)];
  }

  [[nodiscard]] const MobilityZone& get_zone(PageMobility m) const noexcept {
    return m_zones[std::to_underlying(m)];
  }

  [[nodiscard]] std::uint64_t managed_pages() const noexcept { return m_managed_pages; }
  void add_managed_pages(std::uint64_t pages) noexcept { m_managed_pages += pages; }

  [[nodiscard]] std::uint64_t free_pages() const noexcept {
    std::uint64_t free = 0;
    for (const MobilityZone& zone : m_zones) {
      free += zone.get_free_pages();
    }

    return free;
  }

  [[nodiscard]] Page* alloc_pages(PageMobility requested_mobility,
                                  std::uint8_t requested_order) noexcept;
};
}  // namespace kernel::memory::pmm

export namespace kernel::memory::pmm {
using EarlyAllocFn = VirtualAddress (*)(std::size_t count, std::size_t alignment);

struct MemoryDomain {
  PhysicalAddress base;
  PhysicalAddress end;
  std::uint32_t node_id;  // Dense internal ID in `[0, active_nodes)`.
};

struct NodeMetrics {
  MemoryTier tier{MemoryTier::DDR};
  std::uint32_t bandwidth_mbps{64000};
  std::uint32_t base_latency_ns{80};
};

class TopologyParser {
  std::size_t m_domain_count{0};
  MemoryDomain* m_domains{nullptr};

  std::uint32_t m_active_nodes{0};
  std::uint32_t* m_acpi_to_internal_map{nullptr};

  std::uint32_t* m_latencies{nullptr};
  NodeMetrics* m_node_metrics{nullptr};

  void parse_srat(EarlyAllocFn alloc) noexcept;
  void parse_slit(EarlyAllocFn alloc) noexcept;
  void process_hmat_locality(const void* slb) const noexcept;
  void parse_hmat() const noexcept;

 public:
  static constexpr std::uint32_t INVALID_NODE = 0xFFFFFFFF;
  TopologyParser() = default;

  [[nodiscard]] std::uint32_t active_nodes() const noexcept { return m_active_nodes; }
  [[nodiscard]] std::uint32_t get_internal_node_id(std::uint32_t acpi_domain) const noexcept {
    if (!m_acpi_to_internal_map) {
      return 0;
    }

    auto span = std::span{m_acpi_to_internal_map, m_active_nodes};
    auto it = std::ranges::lower_bound(span, acpi_domain);
    if (it != span.end() && *it == acpi_domain) {
      return static_cast<std::uint32_t>(std::distance(span.begin(), it));
    }

    return INVALID_NODE;
  }

  [[nodiscard]] std::size_t domain_count() const noexcept { return m_domain_count; }
  [[nodiscard]] std::span<const MemoryDomain> domains() const noexcept {
    return {m_domains, m_domain_count};
  }

  [[nodiscard]] std::uint32_t get_latency(std::uint32_t src, std::uint32_t tgt) const noexcept {
    if (!m_latencies || src >= m_active_nodes || tgt >= m_active_nodes) {
      return (src == tgt) ? 10 : 20;
    }

    return m_latencies[src * m_active_nodes + tgt];
  }

  [[nodiscard]] const NodeMetrics& get_node_metrics(std::uint32_t node_id) const noexcept {
    return m_node_metrics[node_id];
  }

  [[nodiscard]] static std::uint32_t estimate_max_nodes() noexcept;
  void parse(EarlyAllocFn alloc) noexcept;
};

inline TopologyParser g_topology;
}  // namespace kernel::memory::pmm

export namespace kernel::memory::pmm {
class Router {
 public:
  struct FallbackRoute {
    std::uint32_t target_node;
    MemoryTier tier;
    std::uint32_t latency_ns;
    std::uint32_t bandwidth_mbps;
  };

 private:
  struct RoutingTableEntry {
    NumaNode* node;
    FallbackRoute* fallbacks;
    std::uint32_t fallback_count;
  };

  std::uint32_t m_num_active_nodes{0};
  RoutingTableEntry* m_routing_table{nullptr};
  FallbackRoute* m_fallback_matrix{nullptr};
  mutable std::atomic<std::uint64_t>* m_starved_nodes{nullptr};

  [[nodiscard, gnu::always_inline]] bool is_node_starved(std::uint32_t node_id) const noexcept {
    std::uint64_t mask = m_starved_nodes[node_id / 64].load(std::memory_order_relaxed);
    return (mask & (1ul << (node_id % 64))) != 0;
  }

  [[gnu::always_inline]] void mark_node_starved(std::uint32_t node_id) const noexcept {
    m_starved_nodes[node_id / 64].fetch_or(1ul << (node_id % 64), std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void clear_node_starved(std::uint32_t node_id) const noexcept {
    m_starved_nodes[node_id / 64].fetch_and(~(1ul << (node_id % 64)), std::memory_order_release);
  }

  [[nodiscard]] Page* try_node(std::uint32_t node_id, PageMobility mobility,
                               std::uint8_t order) const noexcept;
  std::size_t fill_from_node(std::uint32_t node_id, PageMobility mobility, std::uint8_t order,
                             std::span<Page*> out) const noexcept;

 public:
  Router() = default;

  void initialize(std::uint32_t active_nodes, NumaNode** nodes_array,
                  const std::uint32_t* slit_latencies, EarlyAllocFn alloc) noexcept;

  [[nodiscard]] std::uint32_t get_active_nodes() const noexcept { return m_num_active_nodes; }
  [[nodiscard]] NumaNode& get_node(std::uint32_t node_id) const noexcept {
    return *m_routing_table[node_id].node;
  }

  [[nodiscard]] Page* alloc_single(std::uint32_t preferred_node, PageMobility mobility,
                                   std::uint8_t order) const noexcept;
  std::size_t alloc_bulk(std::uint32_t preferred_node, PageMobility mobility, std::uint8_t order,
                         std::span<Page*> out_span) const noexcept;

  void free_single(Page* page, std::uint8_t order) const noexcept;
  void free_bulk(std::span<Page*> pages, std::uint8_t order) const noexcept;
};

inline Router g_router;
}  // namespace kernel::memory::pmm

export namespace kernel::memory::pmm {
using AllocResult = std::optional<PhysicalAddress>;

namespace detail {
extern Page* g_vmemmap_base;
extern std::uint64_t g_max_pfn;
}  // namespace detail

[[nodiscard, gnu::always_inline]] inline bool pfn_valid(std::uint64_t pfn) noexcept {
  return pfn < detail::g_max_pfn;
}

[[nodiscard, gnu::always_inline]] inline std::uint64_t page_to_pfn(const Page* page) noexcept {
  return static_cast<std::uint64_t>(page - detail::g_vmemmap_base);
}

[[nodiscard, gnu::always_inline]] inline Page* pfn_to_page(std::uint64_t pfn) noexcept {
  if (!pfn_valid(pfn)) [[unlikely]] {
    utils::logger::fatal("PMM: pfn_to_page out of bounds (PFN: {}, MAX: {})\n", pfn,
                         detail::g_max_pfn);
  }

  return detail::g_vmemmap_base + pfn;
}

[[nodiscard, gnu::always_inline]] inline PhysicalAddress page_to_phys(const Page* pg) noexcept {
  return PhysicalAddress{page_to_pfn(pg) * PAGE_SIZE};
}

[[nodiscard, gnu::always_inline]] inline Page* phys_to_page(PhysicalAddress phys) noexcept {
  return pfn_to_page(phys.value() / PAGE_SIZE);
}

[[nodiscard]] AllocResult alloc_pages(PageMobility mobility, std::uint8_t order = 0) noexcept;
[[nodiscard]] AllocResult alloc_pages_zeroed(PageMobility mobility,
                                             std::uint8_t order = 0) noexcept;
[[nodiscard]] AllocResult alloc_pages_on_node(std::uint32_t target_node, PageMobility mobility,
                                              std::uint8_t order = 0) noexcept;
std::size_t alloc_pages_bulk(PageMobility mobility, std::uint8_t order,
                             std::span<PhysicalAddress> out_buffer) noexcept;

// Freeing a block that has no references left is a fatal error (double free).
void free_pages(PhysicalAddress phys, std::uint8_t order = 0) noexcept;
void free_pages_bulk(std::span<const PhysicalAddress> addresses, std::uint8_t order = 0) noexcept;

// Requires: the calling thread can wait for other CPUs.
std::size_t drain_cpu_caches(std::uint32_t node_id) noexcept;

using Migrator = void (*)(std::span<const PhysicalAddress> frames, std::span<Error> results,
                          PhysicalAddress avoid_start, std::size_t avoid_bytes) noexcept;

inline constexpr std::size_t MIGRATION_BATCH = 32;
inline constexpr std::size_t MIGRATION_BATCH_BYTES = std::size_t{2} << 20;

void set_migrator(Migrator migrator) noexcept;

// Requires: no allocation larger than the block covers it: it holds a free block, or allocations of
// its own. The caller can sleep and is not in a read section.
[[nodiscard]] std::expected<void, Error> evacuate_block(PhysicalAddress block,
                                                        std::uint8_t order) noexcept;

// Requires: as for evacuate_block().
[[nodiscard]] bool compact(std::uint32_t node_id, std::uint8_t order) noexcept;

struct MemoryInfo {
  std::uint64_t total_pages{0};  // Usable RAM the PMM manages, free or not.
  std::uint64_t free_pages{0};

  [[nodiscard]] constexpr std::uint64_t total_bytes() const noexcept {
    return total_pages * PAGE_SIZE;
  }

  [[nodiscard]] constexpr std::uint64_t free_bytes() const noexcept {
    return free_pages * PAGE_SIZE;
  }

  [[nodiscard]] constexpr std::uint64_t used_pages() const noexcept {
    return free_pages < total_pages ? total_pages - free_pages : 0;
  }
};

[[nodiscard]] std::uint64_t total_pages() noexcept;
[[nodiscard]] inline std::uint64_t total_bytes() noexcept { return total_pages() * PAGE_SIZE; }
[[nodiscard]] std::uint32_t node_count() noexcept;
[[nodiscard]] MemoryInfo memory_info() noexcept;
[[nodiscard]] MemoryInfo node_memory_info(std::uint32_t node_id) noexcept;
void print_stats() noexcept;

void initialize(std::span<limine_memmap_entry*> memmap, std::uint32_t total_cpus) noexcept;
}  // namespace kernel::memory::pmm
