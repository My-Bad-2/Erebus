#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "pci/bar.hpp"
#include "pci/caps.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::pci {
struct GrantedBar {
  sys::CapId mmio{sys::NULL_CAP};  // Derived cap ready to grant/reply to the driver.
  std::uint64_t offset{0};         // Byte offset of the requested range inside the mapped page.
  std::uint64_t size{0};           // Accessible byte length of the granted range.
  bool write_combining{false};
};

// Tracks root BAR MmioRegion caps owned by pci.elf for a single claimed device so all derived
// driver BAR caps can be revoked atomically on release or crash.
class DeviceBarRegions {
  std::array<sys::CapId, MAX_BARS> m_roots{};
  std::array<std::optional<sys::CacheMode>, MAX_BARS> m_cache_modes{};

 public:
  struct PhysRange {
    std::uint64_t start{0};
    std::uint64_t end{0};
  };

  DeviceBarRegions() noexcept = default;
  DeviceBarRegions(const DeviceBarRegions&) = delete;
  DeviceBarRegions& operator=(const DeviceBarRegions&) = delete;
  DeviceBarRegions(DeviceBarRegions&& other) noexcept;
  DeviceBarRegions& operator=(DeviceBarRegions&& other) noexcept;
  ~DeviceBarRegions() noexcept;

  // Computes the page-aligned physical address range [start, end) covered by a BAR request.
  [[nodiscard]] static sys::Result<PhysRange> requested_phys_pages(
      const BarSet& bars, std::uint8_t bar_index, std::uint64_t sub_offset = 0,
      std::uint64_t sub_length = 0) noexcept;

  // Creates/derives a scoped MMIO capability for BAR `bar_index` (or sub-range [sub_offset,
  // sub_offset + sub_length) when sub_length != 0). Rejects ranges overlapping MSI-X table/PBA
  // pages with SecurityViolation so drivers cannot forge MSI-X interrupt targets.
  [[nodiscard]] sys::Result<GrantedBar> acquire(sys::CapId device_memory, const BarSet& bars,
                                                const MsixCap& msix, std::uint8_t bar_index,
                                                std::uint64_t sub_offset = 0,
                                                std::uint64_t sub_length = 0,
                                                bool want_wc = false) noexcept;

  // Revokes every derived BAR capability and removes all root BAR caps.
  void revoke_all() noexcept;
};
}  // namespace user::pci