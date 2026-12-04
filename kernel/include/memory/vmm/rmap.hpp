#pragma once

#include <cstddef>
#include <expected>

#include "core/errors.hpp"
#include "memory/address.hpp"

namespace kernel::memory::vmm::rmap {
struct Avoid {
  PhysicalAddress start{};
  std::size_t bytes{0};

  [[nodiscard]] constexpr bool overlaps(const PhysicalAddress at,
                                        const std::size_t length) const noexcept {
    return bytes != 0 && at.value() < start.value() + bytes && start.value() < at.value() + length;
  }
};

// Requires: the caller is not in a read section.
[[nodiscard]] std::expected<PhysicalAddress, Error> migrate(PhysicalAddress frame,
                                                            Avoid avoid = {}) noexcept;
[[nodiscard]] std::expected<void, Error> pin(PhysicalAddress frame) noexcept;
[[nodiscard]] std::expected<std::size_t, Error> count_mappings(PhysicalAddress frame) noexcept;
void initialize() noexcept;
}  // namespace kernel::memory::vmm::rmap
