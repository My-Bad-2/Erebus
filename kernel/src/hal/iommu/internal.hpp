#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <containers/vector.hpp>

#include "hal/iommu/iommu.hpp"
#include "memory/vmm/io_pagetable.hpp"
#include "utils/lock.hpp"

namespace kernel::hw::iommu {
struct Attachment {
  Source source;
  AttachOptions options;
  std::uint16_t tag{0};  // A domain ID of the attachment's own, for a backend that needs one.
};

class Domain {
 public:
  memory::vmm::IoPageTable* table{nullptr};
  std::uint16_t id{0};  // The hardware's domain ID, the same on every unit.
  bool first_stage{false};
  bool passthrough{false};
  std::uint64_t iova_limit{0};
  std::uint32_t unit_mask{0};  // Bitmask of hardware units with at least one attachment.

  klib::Vector<Attachment> attached{};
  utils::QSpinlock lock{};
};

struct ReservedRegion {
  Source source;
  std::uint64_t base;
  std::uint64_t limit;  // The last byte, inclusive.
};

namespace detail {
inline constexpr std::size_t MAX_UNITS = 8;
inline constexpr std::size_t MAX_IOAPICS = 8;
inline constexpr std::size_t MAX_RESERVED = 16;
inline constexpr std::size_t WORDS_PER_LINE = 64 / sizeof(std::uint64_t);
inline constexpr std::size_t FLUSH_RANGE_MAX_PAGES = 32;

struct SourceRange {
  std::uint16_t first;
  std::uint16_t last;
};

void record_fault(const Fault& fault) noexcept;

// Domain IDs below limit, never 0, shared with the domains: 0 when there are none left.
[[nodiscard]] std::uint16_t take_domain_id(std::uint32_t limit) noexcept;
void give_domain_id(std::uint16_t id) noexcept;

template <typename Done>
[[nodiscard]] bool spin_until(Done&& done) noexcept {
  // Hardware answers in microseconds; this is the bound for hardware that never does.
  for (std::uint64_t i = 0; i < 50'000'000; ++i) {
    if (done()) {
      return true;
    }

    asm volatile("pause" ::: "memory");
  }

  return done();
}
}  // namespace detail

#define EREBUS_IOMMU_BACKEND_DECLS                                                             \
  [[nodiscard]] bool initialize(Status& status) noexcept;                                      \
  [[nodiscard]] std::span<const ReservedRegion> reserved() noexcept;                           \
  [[nodiscard]] bool enable_dma() noexcept;                                                    \
  [[nodiscard]] bool is_covered(Source source) noexcept;                                       \
  [[nodiscard]] memory::vmm::IoPteFormat format(bool first_stage) noexcept;                    \
  [[nodiscard]] std::uint8_t levels(bool first_stage) noexcept;                                \
  [[nodiscard]] std::uint64_t iova_limit(bool first_stage) noexcept;                           \
  [[nodiscard]] bool coherent() noexcept;                                                      \
  [[nodiscard]] std::uint32_t max_domains() noexcept;                                          \
  [[nodiscard]] std::expected<void, Error> attach(Domain& domain, Source source,               \
                                                  const AttachOptions& options) noexcept;      \
  [[nodiscard]] std::expected<void, Error> detach(Domain& domain, Source source,               \
                                                  std::uint32_t pasid) noexcept;               \
  void flush_domain(Domain& domain) noexcept;                                                  \
  void flush_range(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept;            \
  void after_map(Domain& domain) noexcept;                                                     \
  [[nodiscard]] std::expected<IoApicRoute, Error> remap_ioapic(std::uint8_t ioapic_id,         \
                                                               const Interrupt& irq) noexcept; \
  [[nodiscard]] std::expected<MsiRoute, Error> remap_msi(Source source, const Interrupt& irq,  \
                                                         std::uint32_t count) noexcept;        \
  [[nodiscard]] std::expected<void, Error> retarget(Remapped handle,                           \
                                                    const Interrupt& irq) noexcept;            \
  void release(Remapped handle) noexcept;                                                      \
  void poll_faults() noexcept;                                                                 \
  [[nodiscard]] bool enable_fault_interrupts(std::uint32_t destination,                        \
                                             std::uint8_t vector) noexcept;

namespace vtd {
EREBUS_IOMMU_BACKEND_DECLS
[[nodiscard]] bool needs_after_map() noexcept;
}  // namespace vtd

namespace amd {
EREBUS_IOMMU_BACKEND_DECLS
}  // namespace amd

#undef EREBUS_IOMMU_BACKEND_DECLS
}  // namespace kernel::hw::iommu
