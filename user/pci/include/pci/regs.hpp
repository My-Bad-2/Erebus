#pragma once

#include <bit/bitfield.hpp>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <erebus/pci_regs.hpp>
#include <string_view>

#include "sys/syscalls.hpp"

namespace user::pci {
inline constexpr std::size_t CONFIG_SPACE_BYTES = erebus::pci::CONFIG_SPACE_BYTES;
inline constexpr std::uint16_t INVALID_VENDOR_ID = erebus::pci::INVALID_VENDOR_ID;

struct Bdf {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};
  std::uint8_t function{0};

  [[nodiscard]] constexpr std::uint64_t packed() const noexcept {
    return sys::dev::pci_function(segment, bus, device, function);
  }

  [[nodiscard]] constexpr std::uint8_t ari_function() const noexcept {
    return static_cast<std::uint8_t>((device << 3) | (function & 0x7));
  }

  [[nodiscard]] static constexpr Bdf from_ari(std::uint16_t seg, std::uint8_t bus,
                                              std::uint8_t function) noexcept {
    return {
        .segment = seg,
        .bus = bus,
        .device = static_cast<std::uint8_t>(function >> 3),
        .function = static_cast<std::uint8_t>(function & 0x7),
    };
  }

  [[nodiscard]] friend constexpr auto operator<=>(const Bdf& a, const Bdf& b) noexcept {
    return a.packed() <=> b.packed();
  }

  [[nodiscard]] friend constexpr bool operator==(const Bdf&, const Bdf&) noexcept = default;
};

namespace reg {
inline constexpr std::uint16_t VENDOR_ID = erebus::pci::REG_VENDOR_ID;
inline constexpr std::uint16_t DEVICE_ID = erebus::pci::REG_DEVICE_ID;
inline constexpr std::uint16_t COMMAND = erebus::pci::REG_COMMAND;
inline constexpr std::uint16_t STATUS = erebus::pci::REG_STATUS;
inline constexpr std::uint16_t REVISION_ID = erebus::pci::REG_REVISION_ID;
inline constexpr std::uint16_t PROG_IF = erebus::pci::REG_PROG_IF;
inline constexpr std::uint16_t SUBCLASS = erebus::pci::REG_SUBCLASS;
inline constexpr std::uint16_t CLASS_CODE = erebus::pci::REG_CLASS_CODE;
inline constexpr std::uint16_t CACHE_LINE_SIZE = erebus::pci::REG_CACHE_LINE_SIZE;
inline constexpr std::uint16_t HEADER_TYPE = erebus::pci::REG_HEADER_TYPE;
inline constexpr std::uint16_t BAR0 = erebus::pci::REG_BAR0;
inline constexpr std::uint16_t BAR1 = erebus::pci::REG_BAR1;
inline constexpr std::uint16_t BAR2 = erebus::pci::REG_BAR2;
inline constexpr std::uint16_t BAR3 = erebus::pci::REG_BAR3;
inline constexpr std::uint16_t BAR4 = erebus::pci::REG_BAR4;
inline constexpr std::uint16_t BAR5 = erebus::pci::REG_BAR5;

// Type 0 (Endpoint)
inline constexpr std::uint16_t SUBSYSTEM_VENDOR_ID = erebus::pci::REG_SUBSYSTEM_VENDOR_ID;
inline constexpr std::uint16_t SUBSYSTEM_ID = erebus::pci::REG_SUBSYSTEM_ID;
inline constexpr std::uint16_t CAP_PTR = erebus::pci::REG_CAP_PTR;
inline constexpr std::uint16_t INTERRUPT_LINE = erebus::pci::REG_INTERRUPT_LINE;
inline constexpr std::uint16_t INTERRUPT_PIN = erebus::pci::REG_INTERRUPT_PIN;

// Type 1 (PCI-to-PCI Bridge)
inline constexpr std::uint16_t PRIMARY_BUS = erebus::pci::REG_PRIMARY_BUS;
inline constexpr std::uint16_t SECONDARY_BUS = erebus::pci::REG_SECONDARY_BUS;
inline constexpr std::uint16_t SUBORDINATE_BUS = erebus::pci::REG_SUBORDINATE_BUS;

// Type 2 (PCI-to-CARD Bridge)
inline constexpr std::uint16_t CARDBUS_CAP_PTR = erebus::pci::REG_CARDBUS_CAP_PTR;

// PCIe Extended Capability header start
inline constexpr std::uint16_t EXT_CAP_START = erebus::pci::EXT_CAP_START;
inline constexpr std::uint16_t EXT_CAP_ARI = erebus::pci::EXT_CAP_ARI;
}  // namespace reg

class CommandReg {
  std::uint16_t m_data{0};

 public:
  constexpr explicit CommandReg(std::uint16_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint16_t raw() const noexcept { return m_data; }

  BF_BIT_RW(io_space, 0)
  BF_BIT_RW(memory_space, 1)
  BF_BIT_RW(bus_master, 2)
  BF_BIT_RW(special_cycle, 3)
  BF_BIT_RW(memory_write_invalidate_enable, 4)
  BF_BIT_RW(vga_paletter_snoop, 5)
  BF_BIT_RW(parity_error_response, 6)
  BF_BIT_RW(serr_enable, 8)
  BF_BIT_RW(fast_b2b_enable, 9)
  BF_BIT_RW(interrupt_disable, 10)
};

class StatusReg {
  std::uint16_t m_data{0};

 public:
  constexpr explicit StatusReg(std::uint16_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint16_t raw() const noexcept { return m_data; }

  BF_BIT_RW(interrupt_status, 3)
  BF_BIT_RW(capabilities_list, 4)
  BF_BIT_RW(mhz_66_capable, 5)
  BF_BIT_RW(fast_b2b_capable, 7)
  BF_BIT_RW(master_data_parity_error, 8)
  BF_RW(std::uint8_t, devsel_timing, 9, 2)
  BF_BIT_RW(signaled_target_abort, 11)
  BF_BIT_RW(received_target_abort, 12)
  BF_BIT_RW(received_master_abort, 13)
  BF_BIT_RW(signaled_system_error, 14)
  BF_BIT_RW(detected_parity_error, 15)
};

enum class HeaderKind : std::uint8_t {
  Endpoint = 0x00,
  PciBridge = 0x01,
  CardBusBridge = 0x02,
};

[[nodiscard]] constexpr HeaderKind header_kind(std::uint8_t raw_header_type) noexcept {
  return static_cast<HeaderKind>(raw_header_type & 0x7F);
}

[[nodiscard]] constexpr bool is_multifunction(std::uint8_t raw_header_type) noexcept {
  return (raw_header_type & 0x80) != 0;
}

[[nodiscard]] constexpr std::string_view class_name(std::uint8_t base_class) noexcept {
  switch (base_class) {
    case 0x01:
      return "Mass Storage";
    case 0x02:
      return "Network";
    case 0x03:
      return "Display";
    case 0x04:
      return "Multimedia";
    case 0x05:
      return "Memory";
    case 0x06:
      return "Bridge";
    case 0x07:
      return "Simple Comm";
    case 0x08:
      return "Base System";
    case 0x09:
      return "Input";
    case 0x0C:
      return "Serial Bus";
    case 0x0D:
      return "Wireless";
    case 0x10:
      return "Encryption";
    case 0x12:
      return "Processing Accel";
    default:
      return "Other";
  }
}
}  // namespace user::pci