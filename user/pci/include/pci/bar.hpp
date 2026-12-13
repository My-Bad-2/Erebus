#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "pci/caps.hpp"
#include "pci/ecam.hpp"
#include "pci/regs.hpp"
#include "sys/errors.hpp"

namespace user::pci {
inline constexpr std::size_t MAX_BARS = 6;

struct BarInfo {
  std::uint64_t base{0};
  std::uint64_t size{0};
  bool present{false};
  bool is_io{false};
  bool is_64bit{false};
  bool prefetchable{false};

  // True if this BAR contains either the device's MSI-X vector table or PBA.
  [[nodiscard]] constexpr bool contains_msix(std::uint8_t bar_index,
                                             const MsixCap& msix) const noexcept {
    if (!present || is_io || !msix.present()) {
      return false;
    }

    return msix.table_bir == bar_index || msix.pba_bir == bar_index;
  }
};

struct BarSet {
  std::array<BarInfo, MAX_BARS> bars{};

  // Safely probes all implemented BARs for Type 0 (6 BARs) or Type 1 (2 BARs) devices while
  // temporarily disabling MemSpace/IoSpace decode and restoring PCI_COMMAND unconditionally.
  // Host bridges (0x06.0x00) and CardBus bridges are skipped safely.
  [[nodiscard]] static sys::Result<BarSet> probe(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                                 std::uint8_t class_code,
                                                 std::uint8_t subclass) noexcept;
};
}  // namespace user::pci