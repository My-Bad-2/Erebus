module;

#include "hal/iommu/backend_macros.hpp"

export module erebus.kernel:priv_iommu;

export import :devices;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :sched_sync;
import erebus.containers;
import std;

export namespace kernel::hw::iommu {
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

namespace vtd {
EREBUS_IOMMU_BACKEND_DECLS
[[nodiscard]] bool needs_after_map() noexcept;
}  // namespace vtd

namespace amd {
EREBUS_IOMMU_BACKEND_DECLS
}  // namespace amd
}  // namespace kernel::hw::iommu
