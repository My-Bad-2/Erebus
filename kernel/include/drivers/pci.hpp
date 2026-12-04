#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "core/errors.hpp"
#include "memory/address.hpp"

namespace kernel::drivers::pci {
struct Address {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};    // 0-31.
  std::uint8_t function{0};  // 0-7.

  [[nodiscard]] constexpr std::uint16_t requester_id() const noexcept {
    return static_cast<std::uint16_t>((bus << 8) | (device << 3) | function);
  }

  [[nodiscard]] static constexpr Address from_requester_id(const std::uint16_t segment,
                                                           const std::uint16_t rid) noexcept {
    return Address{
        .segment = segment,
        .bus = static_cast<std::uint8_t>(rid >> 8),
        .device = static_cast<std::uint8_t>((rid >> 3) & 0x1F),
        .function = static_cast<std::uint8_t>(rid & 0x7),
    };
  }

  [[nodiscard]] friend constexpr bool operator==(Address, Address) noexcept = default;
};

// Requires: the VMM works and the ACPI tables are loaded. Called once, by the BSP.
void initialize() noexcept;

template <typename T>
[[nodiscard]] std::expected<T, Error> read(Address function, std::uint16_t offset) noexcept;

template <typename T>
[[nodiscard]] std::expected<void, Error> write(Address function, std::uint16_t offset,
                                               T value) noexcept;

[[nodiscard]] std::expected<std::uint8_t, Error> find_capability(Address function,
                                                                 std::uint8_t cap_id) noexcept;
[[nodiscard]] std::expected<std::uint16_t, Error> find_ext_capability(
    Address function, std::uint16_t ext_cap_id) noexcept;

// Requires: before user_config() is first called; by the BSP.
[[nodiscard]] std::expected<void, Error> reserve(Address function) noexcept;

struct EcamWindow {
  memory::PhysicalAddress base;
  std::uint16_t segment;
  std::uint8_t start_bus;
  std::uint8_t end_bus;
};

struct ConfigPiece {
  memory::PhysicalAddress base;  // Of the piece. Page aligned.
  std::size_t bytes;             // A multiple of 4 KiB.
  std::size_t offset;            // Where the piece starts in its window.
  std::uint16_t segment;         // Of the window.
  std::uint8_t start_bus;        // The window's first bus, which offsets count from.
  std::uint8_t end_bus;          // The window's last bus.
};

[[nodiscard]] std::size_t cut_config(std::span<const EcamWindow> windows,
                                     std::span<const Address> kept,
                                     std::span<ConfigPiece> out) noexcept;

[[nodiscard]] std::size_t user_config(std::span<ConfigPiece> out) noexcept;
}  // namespace kernel::drivers::pci
