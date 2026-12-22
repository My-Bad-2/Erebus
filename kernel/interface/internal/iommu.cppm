module;

#include "hal/iommu/backend_macros.hpp"

export module erebus.kernel:priv_iommu;

export import :devices;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :sched_sync;
export import erebus.containers;
import std;

export namespace kernel::hw::iommu {
struct Attachment {
  Source source;
  AttachOptions options;
  std::uint16_t tag{0};  // A domain ID of the attachment's own, for a backend that needs one.
};

struct UnitMask {
  std::uint64_t inline_bits{0};
  klib::Vector<std::uint64_t> extra_bits{};
  bool overflow{false};

  void clear() noexcept {
    inline_bits = 0;
    extra_bits.clear();
    overflow = false;
  }

  void set(std::uint32_t idx) noexcept {
    if (idx < 64) [[likely]] {
      inline_bits |= std::uint64_t{1} << idx;
      return;
    }

    std::size_t word = static_cast<std::size_t>(idx / 64) - 1;
    while (extra_bits.size() <= word) {
      if (!extra_bits.push_back(0)) [[unlikely]] {
        overflow = true;
        return;
      }
    }

    extra_bits[word] |= std::uint64_t{1} << (idx % 64);
  }

  [[nodiscard]] bool test(std::uint32_t idx) const noexcept {
    if (overflow) [[unlikely]] {
      return true;
    }

    if (idx < 64) [[likely]] {
      return (inline_bits & (std::uint64_t{1} << idx)) != 0;
    }

    std::size_t word = static_cast<std::size_t>(idx / 64) - 1;
    return word < extra_bits.size() && (extra_bits[word] & (std::uint64_t{1} << (idx % 64))) != 0;
  }

  [[nodiscard]] bool any() const noexcept {
    if (overflow || inline_bits != 0) {
      return true;
    }

    for (std::uint64_t w : extra_bits) {
      if (w != 0) {
        return true;
      }
    }

    return false;
  }
};

class Domain {
 public:
  memory::vmm::IoPageTable* table{nullptr};
  std::uint16_t id{0};  // The hardware's domain ID, the same on every unit.
  bool first_stage{false};
  bool passthrough{false};
  std::uint64_t iova_limit{0};
  UnitMask unit_mask{};  // Bitmask of hardware units with at least one attachment.

  klib::Vector<Attachment> attached{};
  utils::QSpinlock lock{};
};

struct ReservedRegion {
  Source source;
  std::uint64_t base;
  std::uint64_t limit;  // The last byte, inclusive.
};

namespace detail {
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
