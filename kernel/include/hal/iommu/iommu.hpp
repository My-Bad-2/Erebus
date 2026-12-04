#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/errors.hpp"
#include "memory/address.hpp"
#include "memory/vmm/io_pagetable.hpp"

namespace kernel::hw::iommu {
enum class Kind : std::uint8_t {
  None,
  IntelVtd,
  AmdVi,
};

inline constexpr std::uint32_t PAGE_SIZE_4K = 1u << 0;
inline constexpr std::uint32_t PAGE_SIZE_2M = 1u << 1;
inline constexpr std::uint32_t PAGE_SIZE_1G = 1u << 2;

struct Source {
  std::uint16_t segment{0};
  std::uint16_t requester_id{0};

  [[nodiscard]] friend constexpr bool operator==(Source, Source) noexcept = default;
};

struct Status {
  Kind kind{Kind::None};
  std::uint32_t units{0};     // Hardware IOMMUs.
  bool dma_remapping{false};  // DMA is translated, and denied without a domain.
  bool interrupt_remapping{false};
  bool x2apic_destinations{false};  // Remapped interrupts may name 32-bit APIC IDs.
  bool fault_interrupts{false};     // Faults raise an interrupt, rather than waiting for a look.
  std::uint32_t msi_entries{0};
  std::uint64_t iova_limit{0};   // One past the highest IOVA a second-stage domain can map.
  bool device_iotlb{false};      // Functions may cache translations (AttachOptions::device_iotlb).
  std::uint32_t pasid_limit{0};  // One past the highest PASID an attach may name; 0 for none.
  bool nested{false};            // AttachOptions::nested works.
  bool first_stage{false};       // create_domain(true) works.
  bool passthrough{false};       // create_passthrough_domain() works.
  std::uint32_t page_sizes{0};   // Bitmask of PAGE_SIZE_4K / 2M / 1G supported by hardware.
};

// The requests a function makes without a PASID.
inline constexpr std::uint32_t NO_PASID = ~std::uint32_t{0};

// How a function is attached to a domain.
struct AttachOptions {
  // The function caches translations itself (PCI ATS, which its driver turns on), and is told to
  // forget them whenever unmap() or detach() takes some away.
  bool device_iotlb{false};
  std::uint8_t ats_queue_depth{0};  // From its ATS capability: 0 means 32.

  // Only the requests tagged with this PASID, from 1 to status().pasid_limit - 1. On AMD-Vi the
  // domain has to be a first-stage one.
  std::uint32_t pasid{NO_PASID};

  // Nested translation: first_stage_root lives in the domain's IOVA space.
  bool nested{false};
  std::uint64_t first_stage_root{0};
  std::uint8_t gcr3_levels{0};
  bool untagged_first_stage{false};
};

// Requires: the VMM, the heap and PCI enumeration (drivers/pci.hpp) work; no device has been given
// DMA or an interrupt yet. Called once, by the BSP.
void initialize() noexcept;

[[nodiscard]] Status status() noexcept;
[[nodiscard]] bool is_covered(Source source) noexcept;

struct Interrupt {
  std::uint32_t destination;  // APIC ID of the CPU, physical destination mode.
  std::uint8_t vector;
  bool level_triggered{false};
  bool active_low{false};
};

struct Remapped {
  std::uint32_t unit{0};
  std::uint32_t index{0};
  std::uint32_t count{1};
};

struct IoApicRoute {
  Remapped handle;
  std::uint64_t redirection_entry;
};

struct MsiRoute {
  Remapped handle;
  std::uint64_t address;
  std::uint32_t data;
};

[[nodiscard]] std::expected<IoApicRoute, Error> remap_ioapic(std::uint8_t ioapic_id,
                                                             const Interrupt& interrupt) noexcept;
[[nodiscard]] std::expected<MsiRoute, Error> remap_msi(Source source, const Interrupt& interrupt,
                                                       std::uint32_t count = 1) noexcept;
[[nodiscard]] std::expected<void, Error> retarget(Remapped handle,
                                                  const Interrupt& interrupt) noexcept;

void release(Remapped handle) noexcept;

class Domain;

// A first-stage domain's tables are in the CPU's own format, and its IOVAs stay below 2^47. On
// AMD-Vi only those serve PASIDs.
[[nodiscard]] std::expected<Domain*, Error> create_domain(bool first_stage = false) noexcept;

// A hardware pass-through (identity bypass) domain for trusted devices.
[[nodiscard]] std::expected<Domain*, Error> create_passthrough_domain() noexcept;

// One past the highest IOVA the domain can map.
[[nodiscard]] std::uint64_t iova_limit(const Domain& domain) noexcept;

void destroy_domain(Domain* domain) noexcept;
void detach_all(Domain& domain) noexcept;

[[nodiscard]] std::expected<void, Error> attach(Domain& domain, Source source,
                                                AttachOptions options = {}) noexcept;
[[nodiscard]] std::expected<void, Error> detach(Domain& domain, Source source,
                                                std::uint32_t pasid = NO_PASID) noexcept;

// Every cached translation of the domain, gone when it returns.
void flush(Domain& domain) noexcept;

// Page-selective invalidation for [iova, iova + bytes).
void flush(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept;

[[nodiscard]] std::expected<void, Error> map(Domain& domain, std::uint64_t iova,
                                             memory::PhysicalAddress phys, std::size_t bytes,
                                             memory::vmm::IoAccess access) noexcept;

void unmap(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept;

[[nodiscard]] std::optional<memory::PhysicalAddress> translate(const Domain& domain,
                                                               std::uint64_t iova) noexcept;

struct Fault {
  Source source;
  std::uint64_t address;  // The IOVA, or the interrupt's index.
  bool write;
  std::uint16_t reason;  // The hardware's own code.
};

// Called from interrupt context when a fault is recorded; must not sleep.
using FaultCallback = void (*)(const Fault& fault) noexcept;
void set_fault_handler(FaultCallback callback) noexcept;

[[nodiscard]] std::uint64_t fault_count() noexcept;
[[nodiscard]] std::uint64_t fault_interrupts() noexcept;
[[nodiscard]] std::optional<Fault> last_fault() noexcept;
}  // namespace kernel::hw::iommu
