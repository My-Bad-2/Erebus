module;

#include <uacpi/acpi.h>

#include <macros/static_call.hpp>

#include "hal/iommu/backend_macros.hpp"

export module erebus.kernel:priv_vtd_iommu;

export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :priv_iommu;
export import :priv_vtd_regs;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :sched_sync;
import std;

export namespace kernel::hw::iommu::vtd::detail {
using iommu::detail::MAX_IOAPICS;
using iommu::detail::MAX_RESERVED;
using iommu::detail::MAX_UNITS;
using Range = iommu::detail::SourceRange;
inline constexpr std::size_t MAX_SCOPES = 32;

struct IoApicScope {
  std::uint8_t id;
  std::uint16_t source;
};

struct Function {
  std::uint16_t source{0};
  bool untagged{false};
  std::uint32_t tagged{0};
};

struct alignas(std::hardware_destructive_interference_size) Unit {
  MmioResource regs{};
  std::uint16_t segment{0};
  bool include_all{false};
  bool coherent_walks{true};
  Caps caps{};

  std::array<Range, MAX_SCOPES> scopes{};
  std::size_t scope_count{0};
  std::array<IoApicScope, MAX_IOAPICS> ioapics{};
  std::size_t ioapic_count{0};

  std::uint64_t* root{nullptr};
  std::array<std::uint64_t*, 512> contexts{};
  Function* functions{nullptr};
  std::uint32_t function_count{0};
  std::uint32_t function_capacity{0};

  alignas(std::hardware_destructive_interference_size) utils::QSpinlock lock{};
  std::uint64_t* queue{nullptr};
  std::uint32_t tail{0};
  std::uint32_t unwaited{0};
  bool wide{false};
  volatile std::uint32_t* wait_word{nullptr};
  memory::PhysicalAddress wait_word_phys{};

  std::uint64_t* irt{nullptr};
  std::uint32_t irt_entries{0};
  std::uint64_t* irt_used{nullptr};

  alignas(std::hardware_destructive_interference_size) utils::QSpinlock fault_lock{};
};

using Guard = utils::PreemptGuard<utils::QSpinlock>;

extern std::array<Unit, MAX_UNITS> g_units;
extern std::uint64_t* g_wait_page;
extern std::size_t g_unit_count;
extern std::array<ReservedRegion, MAX_RESERVED> g_reserved;
extern std::size_t g_reserved_count;

extern std::uint8_t g_levels;
extern bool g_coherent;
extern bool g_extended_ids;
extern bool g_device_tlb;
extern std::uint32_t g_max_domains;
extern bool g_scalable;
extern bool g_first_stage;
extern bool g_first_stages;
extern bool g_nested;
extern bool g_passthrough;
extern bool g_needs_after_map;
extern std::uint32_t g_pasid_limit;
extern std::uint64_t g_iova_limit;

[[nodiscard]] inline std::uint32_t index_of(const Unit& unit) noexcept {
  return static_cast<std::uint32_t>(&unit - g_units.data());
}

[[nodiscard]] inline std::uint64_t* new_table(std::uint8_t order = 0) noexcept {
  auto table = memory::pmm::alloc_pages_zeroed(memory::pmm::PageMobility::Unmovable, order);
  return table ? memory::DirectMap::phys_to_virt(*table).as<std::uint64_t>() : nullptr;
}

[[nodiscard]] inline memory::PhysicalAddress phys_of(const void* virt) noexcept {
  return memory::DirectMap::virt_to_phys(memory::VirtualAddress{virt})
      .value_or(memory::PhysicalAddress{});
}

[[nodiscard]] inline Stage stage_of(const Domain& domain, const AttachOptions& options) noexcept {
  if (domain.passthrough) {
    return Stage::PassThrough;
  }
  return options.nested ? Stage::Nested : domain.first_stage ? Stage::First : Stage::Second;
}

[[nodiscard]] inline std::uint32_t pasid_of(const AttachOptions& options) noexcept {
  return options.pasid == NO_PASID ? 0 : options.pasid;
}

using VoidResult = std::expected<void, Error>;

DECLARE_STATIC_CALL(void, flush_unit_mem, const Unit&, const void*, std::size_t);
DECLARE_STATIC_CALL(void, sync_write_buffer, const Unit&);
DECLARE_STATIC_CALL(VoidResult, attach_unit, Unit&, Domain&, Source, const AttachOptions&);
DECLARE_STATIC_CALL(void, detach_unit, Unit&, const Domain&, Source, const AttachOptions&);
DECLARE_STATIC_CALL(void, qi_enqueue_sc, Unit&, std::uint64_t, std::uint64_t);
DECLARE_STATIC_CALL(void, qi_commit_sc, Unit&);

void qi_enqueue_16(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept;
void qi_enqueue_32(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept;
void qi_commit_16(Unit& unit) noexcept;
void qi_commit_32(Unit& unit) noexcept;

inline void flush(const Unit& unit, const void* at, std::size_t bytes) noexcept {
  flush_unit_mem(unit, at, bytes);
}

inline void flush_write_buffer(Unit& unit) noexcept { sync_write_buffer(unit); }

[[nodiscard]] bool set_enable(const Unit& unit, std::uint32_t bit, bool on) noexcept;
[[nodiscard]] bool latch(const Unit& unit, std::uint32_t bit) noexcept;

void invalidate_context_global(Unit& unit) noexcept;
void invalidate_context_device(Unit& unit, std::uint16_t domain, std::uint16_t source) noexcept;
void invalidate_iotlb_global(Unit& unit) noexcept;
void invalidate_iotlb_domain(Unit& unit, std::uint16_t domain) noexcept;
void invalidate_iotlb_page(Unit& unit, std::uint16_t domain, std::uint64_t addr,
                           std::uint8_t am) noexcept;
void invalidate_device_tlb(Unit& unit, Source source, const AttachOptions& options) noexcept;
void invalidate_device_tlb_range(Unit& unit, Source source, const AttachOptions& options,
                                 std::uint64_t addr, std::uint8_t am) noexcept;
void invalidate_interrupts(Unit& unit) noexcept;
void invalidate_interrupt(Unit& unit, std::uint32_t index) noexcept;
void invalidate_pasid_entry(Unit& unit, std::uint16_t domain, std::uint32_t pasid) noexcept;
void invalidate_pasid_entries(Unit& unit) noexcept;
void invalidate_pasid_iotlb(Unit& unit, std::uint16_t domain, std::uint32_t pasid) noexcept;
void invalidate_pasid_iotlb_page(Unit& unit, std::uint16_t domain, std::uint32_t pasid,
                                 std::uint64_t addr, std::uint8_t am) noexcept;
[[nodiscard]] bool wait(Unit& unit) noexcept;

[[nodiscard]] Unit* unit_for(Source source) noexcept;
void add_scopes(Unit& unit, const acpi_dmar_drhd& drhd, const std::uint8_t* end) noexcept;
void add_reserved(const acpi_dmar_rmrr& rmrr, const std::uint8_t* end) noexcept;

[[nodiscard]] bool enable_interrupt_remapping(Unit& unit, bool extended) noexcept;

[[nodiscard]] std::expected<void, Error> attach_legacy_impl(Unit& unit, Domain& domain,
                                                            Source source,
                                                            const AttachOptions& options) noexcept;
void detach_legacy_impl(Unit& unit, const Domain& domain, Source source,
                        const AttachOptions& options) noexcept;
[[nodiscard]] std::expected<void, Error> attach_scalable_impl(
    Unit& unit, Domain& domain, Source source, const AttachOptions& options) noexcept;
void detach_scalable_impl(Unit& unit, const Domain& domain, Source source,
                          const AttachOptions& options) noexcept;
void flush_unit_mem_noncoherent(const Unit&, const void* at, std::size_t bytes) noexcept;
void flush_unit_mem_per_unit(const Unit& unit, const void* at, std::size_t bytes) noexcept;
void sync_write_buffer_impl(const Unit& unit) noexcept;
}  // namespace kernel::hw::iommu::vtd::detail
