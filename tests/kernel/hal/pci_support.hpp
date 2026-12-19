// What the kernel tests need of PCI to drive a device, done the way a user-space driver does it:
// on nothing but configuration space, which is all the kernel offers (drivers/pci.hpp). Finding a
// function by its IDs, a memory BAR, the command register, and MSI.
#pragma once

#include <cstddef>
#include <cstdint>
#include <erebus/pci_regs.hpp>
#include <optional>

#include "drivers/pci.hpp"
#include "memory/address.hpp"

namespace kernel::testing::pci_support {
namespace pci = drivers::pci;

inline constexpr std::uint16_t VENDOR_ID = erebus::pci::REG_VENDOR_ID;
inline constexpr std::uint16_t COMMAND = erebus::pci::REG_COMMAND;
inline constexpr std::uint16_t STATUS = erebus::pci::REG_STATUS;
inline constexpr std::uint16_t CLASS = erebus::pci::REG_REVISION_ID;
inline constexpr std::uint16_t HEADER_TYPE = erebus::pci::REG_HEADER_TYPE;
inline constexpr std::uint16_t BAR0 = erebus::pci::REG_BAR0;
inline constexpr std::uint16_t CAPABILITIES = erebus::pci::REG_CAP_PTR;

inline constexpr std::uint16_t COMMAND_MEMORY = erebus::pci::COMMAND_MEMORY;
inline constexpr std::uint16_t COMMAND_BUS_MASTER = erebus::pci::COMMAND_BUS_MASTER;
inline constexpr std::uint16_t COMMAND_INTX_DISABLE = erebus::pci::COMMAND_INTX_DISABLE;
inline constexpr std::uint8_t CAP_MSI = erebus::pci::CAP_MSI;

// The first function of segment 0 with these IDs, by a sweep of every bus.
[[nodiscard]] inline std::optional<pci::Address> find(std::uint16_t vendor,
                                                      std::uint16_t device) noexcept {
  const std::uint32_t wanted = (std::uint32_t{device} << 16) | vendor;
  for (unsigned bus = 0; bus < 256; ++bus) {
    for (std::uint8_t slot = 0; slot < 32; ++slot) {
      pci::Address at{.bus = static_cast<std::uint8_t>(bus), .device = slot};
      const auto ids = pci::read<std::uint32_t>(at, VENDOR_ID);
      if (!ids || (*ids & 0xFFFF) == 0xFFFF) {
        continue;
      }

      const bool multi = (pci::read<std::uint8_t>(at, HEADER_TYPE).value_or(0) & 0x80) != 0;
      const unsigned functions = multi ? 8 : 1;
      for (unsigned function = 0; function < functions; ++function) {
        at.function = static_cast<std::uint8_t>(function);
        if (pci::read<std::uint32_t>(at, VENDOR_ID).value_or(0xFFFFFFFF) == wanted) {
          return at;
        }
      }
    }
  }

  return std::nullopt;
}

struct MemoryBar {
  memory::PhysicalAddress base;
  std::size_t size;
};

// Memory BAR @p index of an endpoint, sized by the usual write of all ones with decoding off.
[[nodiscard]] inline std::optional<MemoryBar> memory_bar(pci::Address function,
                                                         unsigned index) noexcept {
  const auto reg = static_cast<std::uint16_t>(BAR0 + index * 4);
  const std::uint32_t low = pci::read<std::uint32_t>(function, reg).value_or(0);
  if ((low & 1) != 0) {
    return std::nullopt;  // I/O ports.
  }

  const bool wide = ((low >> 1) & 0x3) == 0x2;
  const std::uint16_t command = pci::read<std::uint16_t>(function, COMMAND).value_or(0);
  (void)pci::write<std::uint16_t>(function, COMMAND,
                                  static_cast<std::uint16_t>(command & ~COMMAND_MEMORY));

  (void)pci::write<std::uint32_t>(function, reg, 0xFFFFFFFF);
  const std::uint32_t low_mask = pci::read<std::uint32_t>(function, reg).value_or(0);
  (void)pci::write<std::uint32_t>(function, reg, low);

  std::uint64_t high = 0;
  std::uint64_t high_mask = 0xFFFFFFFF;
  if (wide) {
    const auto upper = static_cast<std::uint16_t>(reg + 4);
    high = pci::read<std::uint32_t>(function, upper).value_or(0);
    (void)pci::write<std::uint32_t>(function, upper, 0xFFFFFFFF);
    high_mask = pci::read<std::uint32_t>(function, upper).value_or(0);
    (void)pci::write<std::uint32_t>(function, upper, static_cast<std::uint32_t>(high));
  }

  (void)pci::write<std::uint16_t>(function, COMMAND, command);

  const std::uint64_t mask = (high_mask << 32) | (low_mask & ~0xFu);
  if ((mask & ~std::uint64_t{0xF}) == 0) {
    return std::nullopt;  // Not implemented.
  }

  return MemoryBar{.base = memory::PhysicalAddress{(high << 32) | (low & ~0xFu)},
                   .size = static_cast<std::size_t>(~mask + 1)};
}

[[nodiscard]] inline bool set_command(pci::Address function, std::uint16_t bits) noexcept {
  const auto command = pci::read<std::uint16_t>(function, COMMAND);
  return command &&
         pci::write<std::uint16_t>(function, COMMAND, static_cast<std::uint16_t>(*command | bits));
}

// Where capability @p id is in the function's list.
[[nodiscard]] inline std::optional<std::uint16_t> capability(pci::Address function,
                                                             std::uint8_t id) noexcept {
  if ((pci::read<std::uint16_t>(function, STATUS).value_or(0) & erebus::pci::STATUS_CAPABILITIES) ==
      0) {
    return std::nullopt;
  }

  // At most 48 capabilities fit in the first 256 bytes, which bounds a list that loops.
  auto at = static_cast<std::uint16_t>(pci::read<std::uint8_t>(function, CAPABILITIES).value_or(0) &
                                       0xFC);
  for (int hops = 0; at != 0 && hops < 48; ++hops) {
    const std::uint16_t header = pci::read<std::uint16_t>(function, at).value_or(0);
    if ((header & 0xFF) == id) {
      return at;
    }

    at = static_cast<std::uint16_t>((header >> 8) & 0xFC);
  }

  return std::nullopt;
}

// Points the function's MSI at @p address with @p data, one vector, and turns INTx off.
[[nodiscard]] inline bool enable_msi(pci::Address function, std::uint64_t address,
                                     std::uint32_t data) noexcept {
  const auto cap = capability(function, CAP_MSI);
  if (!cap) {
    return false;
  }

  const auto reg = [at = *cap](std::uint16_t offset) {
    return static_cast<std::uint16_t>(at + offset);
  };

  constexpr std::uint16_t MSI_ENABLE = 1u << 0;
  constexpr std::uint16_t MSI_MULTIPLE = 0x7u << 4;
  constexpr std::uint16_t MSI_64BIT = 1u << 7;
  const std::uint16_t control = pci::read<std::uint16_t>(function, reg(2)).value_or(0);
  const bool wide = (control & MSI_64BIT) != 0;
  if (!wide && (address >> 32) != 0) {
    return false;
  }

  (void)pci::write<std::uint32_t>(function, reg(4), static_cast<std::uint32_t>(address));
  if (wide) {
    (void)pci::write<std::uint32_t>(function, reg(8), static_cast<std::uint32_t>(address >> 32));
  }

  (void)pci::write<std::uint16_t>(function, reg(wide ? 0x0C : 0x08),
                                  static_cast<std::uint16_t>(data));
  (void)pci::write<std::uint16_t>(
      function, reg(2), static_cast<std::uint16_t>((control & ~MSI_MULTIPLE) | MSI_ENABLE));
  return set_command(function, COMMAND_INTX_DISABLE);
}

[[nodiscard]] inline bool disable_msi(pci::Address function) noexcept {
  const auto cap = capability(function, CAP_MSI);
  if (!cap) {
    return false;
  }

  const auto control = static_cast<std::uint16_t>(*cap + 2);
  const std::uint16_t value = pci::read<std::uint16_t>(function, control).value_or(0);
  return pci::write<std::uint16_t>(function, control, static_cast<std::uint16_t>(value & ~1u))
      .has_value();
}
}  // namespace kernel::testing::pci_support
