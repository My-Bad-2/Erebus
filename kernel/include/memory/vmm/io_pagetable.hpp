#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>

#include "core/errors.hpp"
#include "memory/address.hpp"
#include "utils/lock.hpp"

namespace kernel::memory::vmm {
enum class IoPteFormat : std::uint8_t {
  IntelSecondLevel,
  FirstStage,  // The CPU's own format: VT-d first stage, AMD-Vi guest (v2) tables.
  AmdV1,
};

enum class IoAccess : std::uint8_t {
  Read = 1u << 0,
  Write = 1u << 1,
  ReadWrite = Read | Write,
};

class IoPageTable {
  PhysicalAddress m_root{};
  IoPteFormat m_format;
  std::uint8_t m_levels;
  bool m_coherent;
  mutable utils::QSpinlock m_lock{};

  template <IoPteFormat Fmt, bool Coherent>
  friend struct IoPageTableOps;

  IoPageTable(IoPteFormat format, std::uint8_t levels, bool coherent) noexcept
      : m_format(format), m_levels(levels), m_coherent(coherent) {}

  void free_tree(PhysicalAddress table, std::uint8_t level) noexcept;

 public:
  [[nodiscard]] static std::expected<IoPageTable*, Error> create(IoPteFormat format,
                                                                 std::uint8_t levels,
                                                                 bool coherent) noexcept;

  // Requires: no IOMMU walks the tree anymore.
  ~IoPageTable() noexcept;

  IoPageTable(const IoPageTable&) = delete;
  IoPageTable& operator=(const IoPageTable&) = delete;

  [[nodiscard]] PhysicalAddress root() const noexcept { return m_root; }
  [[nodiscard]] std::uint8_t levels() const noexcept { return m_levels; }
  [[nodiscard]] std::uint64_t limit() const noexcept {
    return std::uint64_t{1} << (12 + 9 * m_levels);
  }

  [[nodiscard]] std::expected<void, Error> map(std::uint64_t iova, PhysicalAddress phys,
                                               std::size_t bytes, IoAccess access) noexcept;
  std::size_t unmap(std::uint64_t iova, std::size_t bytes) noexcept;
  [[nodiscard]] std::optional<PhysicalAddress> translate(std::uint64_t iova) const noexcept;
};
}  // namespace kernel::memory::vmm
