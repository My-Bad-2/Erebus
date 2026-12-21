module;

#include <macros/static_call.hpp>

#include "hal/iommu/backend_macros.hpp"

export module erebus.kernel:priv_amd_iommu;

export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :priv_amd_regs;
export import :priv_iommu;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :sched_sync;
import std;

export namespace kernel::hw::iommu::amd::detail {
using iommu::detail::MAX_IOAPICS;
using iommu::detail::MAX_RESERVED;
using iommu::detail::MAX_UNITS;
using Range = iommu::detail::SourceRange;
inline constexpr std::size_t MAX_RANGES = 32;
inline constexpr std::size_t MAX_TABLES = 256;
inline constexpr std::size_t MAX_SEGMENTS = 4;
inline constexpr std::uint32_t MAX_PASID_BITS = 16;

struct IoApic {
  std::uint8_t id;
  std::uint16_t segment;
  std::uint16_t device;
};

struct alignas(std::hardware_destructive_interference_size) Unit {
  MmioResource regs{};
  std::uint16_t segment{0};
  std::uint16_t device_id{0};
  std::uint64_t features{0};
  std::uint64_t features_2{0};
  bool iotlb{false};
  bool efr_sup{false};
  bool enabled{false};
  std::array<Range, MAX_RANGES> ranges{};
  std::size_t range_count{0};

  alignas(std::hardware_destructive_interference_size) utils::QSpinlock lock{};
  std::uint64_t* commands{nullptr};
  std::uint32_t command_tail{0};
  std::uint32_t unwaited{0};
  volatile std::uint64_t* wait_word{nullptr};
  memory::PhysicalAddress wait_word_phys{};

  std::uint64_t* events{nullptr};
  std::uint32_t event_head{0};
  alignas(std::hardware_destructive_interference_size) utils::QSpinlock fault_lock{};
};

struct RemapTable {
  std::uint16_t segment;
  std::uint16_t device;
  std::uint8_t length;
  std::uint64_t* entries;
  std::array<std::uint64_t, regs::MAX_IRT_ENTRIES / 64> used;
};

[[nodiscard]] constexpr std::uint32_t entries_of(const RemapTable& table) noexcept {
  return std::uint32_t{1} << table.length;
}

struct DeviceTable {
  std::uint16_t segment;
  std::uint64_t* entries;
};

struct GuestDevice {
  std::uint16_t segment{0};
  std::uint16_t device{0};
  std::uint16_t domain_id{0};
  std::uint64_t* gcr3{nullptr};
  bool untagged{false};
  std::uint32_t tagged{0};
  bool device_iotlb{false};
};

using Guard = utils::PreemptGuard<utils::QSpinlock>;

extern std::array<Unit, MAX_UNITS> g_units;
extern std::size_t g_unit_count;
extern std::array<IoApic, MAX_IOAPICS> g_ioapics;
extern std::size_t g_ioapic_count;
extern std::array<ReservedRegion, MAX_RESERVED> g_reserved;
extern std::size_t g_reserved_count;
extern std::array<RemapTable, MAX_TABLES> g_tables;
extern std::size_t g_table_count;
extern std::array<DeviceTable, MAX_SEGMENTS> g_device_tables;
extern std::size_t g_device_table_count;
extern std::uint64_t* g_wait_page;
extern memory::vmm::IoPageTable* g_empty;
extern bool g_wide_entries;
extern bool g_x2apic;
extern bool g_iotlb;
extern bool g_2048_entries;
extern std::uint8_t g_max_irt_length;
extern std::uint8_t g_first_irt_length;
extern bool g_guest_tables;
extern bool g_nesting;
extern std::uint8_t g_gcr3_levels;
extern std::uint8_t g_max_glx;
extern std::uint32_t g_pasid_limit;
extern GuestDevice* g_guests;
extern std::uint32_t g_guest_count;
extern std::uint32_t g_guest_capacity;
extern utils::QSpinlock g_table_lock;

[[nodiscard]] inline std::uint32_t index_of(const Unit& unit) noexcept {
  return static_cast<std::uint32_t>(&unit - g_units.data());
}

[[nodiscard]] inline std::uint64_t* new_table(std::uint8_t order = 0) noexcept {
  auto table = memory::pmm::alloc_pages_zeroed(memory::pmm::PageMobility::Unmovable, order);
  return table ? memory::DirectMap::phys_to_virt(*table).as<std::uint64_t>() : nullptr;
}

[[nodiscard]] inline memory::PhysicalAddress phys_of(const volatile void* virt) noexcept {
  return memory::DirectMap::virt_to_phys(memory::VirtualAddress{const_cast<const void*>(virt)})
      .value_or(memory::PhysicalAddress{});
}

[[nodiscard]] inline std::uint64_t* device_table(std::uint16_t segment) noexcept {
  for (std::size_t i = 0; i < g_device_table_count; ++i) {
    if (g_device_tables[i].segment == segment) {
      return g_device_tables[i].entries;
    }
  }

  return nullptr;
}

[[nodiscard]] inline std::uint64_t* entry_of(std::uint16_t segment, std::uint16_t device) noexcept {
  return &device_table(segment)[std::size_t{device} * regs::DTE_WORDS];
}

[[nodiscard]] inline std::uint64_t denied_entry() noexcept {
  return regs::DTE_VALID | regs::DTE_TRANSLATE |
         (std::uint64_t{regs::LEVELS} << regs::DTE_MODE_SHIFT) | g_empty->root().value() |
         regs::DTE_READ | regs::DTE_WRITE;
}

// One locked cmpxchg16b so the hardware never reads a torn 128-bit pair. Requires 16B alignment.
inline void store_both(std::uint64_t* at, std::uint64_t low, std::uint64_t high) noexcept {
  auto* both = reinterpret_cast<__uint128_t*>(at);
  auto wanted = (static_cast<__uint128_t>(high) << 64) | low;
  auto seen = (static_cast<__uint128_t>(at[1]) << 64) | at[0];

  for (__uint128_t was = __sync_val_compare_and_swap(both, seen, wanted); was != seen;
       was = __sync_val_compare_and_swap(both, seen, wanted)) {
    seen = was;
  }
}

[[nodiscard]] inline std::uint32_t pasid_of(const AttachOptions& options) noexcept {
  return options.pasid == NO_PASID ? 0 : options.pasid;
}

DECLARE_STATIC_CALL(void, write_irte_sc, const RemapTable&, std::uint32_t, const Interrupt&);
DECLARE_STATIC_CALL(void, move_irte_sc, const RemapTable&, std::uint32_t, const Interrupt&);
DECLARE_STATIC_CALL(void, clear_irte_sc, const RemapTable&, std::uint32_t);
DECLARE_STATIC_CALL(void, invalidate_all_or_domain_sc, Unit&, const Domain*);

[[nodiscard]] bool covers(const Unit& unit, Source source) noexcept;
[[nodiscard]] Unit* unit_for(Source source) noexcept;
[[nodiscard]] bool capability_says_iotlb(const Unit& unit) noexcept;
[[nodiscard]] bool capability_says_efr(const Unit& unit) noexcept;
void read_devices(Unit& unit, const std::uint8_t* at, const std::uint8_t* end) noexcept;
void read_memory_definition(const std::uint8_t* block) noexcept;

void submit(Unit& unit, std::uint32_t d0, std::uint32_t d1, std::uint32_t d2,
            std::uint32_t d3) noexcept;
[[nodiscard]] bool wait(Unit& unit) noexcept;
void invalidate_device(Unit& unit, std::uint16_t device) noexcept;
void invalidate_device_iotlb(Unit& unit, Source source, const AttachOptions& options) noexcept;
void invalidate_interrupts(Unit& unit, std::uint16_t device) noexcept;
void invalidate_domain(Unit& unit, std::uint16_t domain) noexcept;
void invalidate_pasid(Unit& unit, std::uint16_t domain, std::uint32_t pasid) noexcept;
void invalidate_page(Unit& unit, std::uint16_t domain, std::uint64_t iova, std::uint32_t pasid,
                     bool guest) noexcept;
void invalidate_range(Unit& unit, std::uint16_t domain, std::uint64_t base, std::uint64_t pages,
                      std::uint32_t pasid, bool guest) noexcept;
void invalidate_all_fast(Unit& unit, const Domain* domain) noexcept;
void invalidate_all_or_domain_fallback(Unit& unit, const Domain* domain) noexcept;
inline void invalidate_all_or_domain(Unit& unit, const Domain* domain) noexcept {
  invalidate_all_or_domain_sc(unit, domain);
}
void invalidate_everywhere(std::uint16_t segment, std::uint16_t device, bool interrupts) noexcept;

void write_irte_basic(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept;
void write_irte_wide(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept;
void move_irte_basic(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept;
void move_irte_wide(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept;
void clear_irte_basic(const RemapTable& table, std::uint32_t index) noexcept;
void clear_irte_wide(const RemapTable& table, std::uint32_t index) noexcept;
}  // namespace kernel::hw::iommu::amd::detail
