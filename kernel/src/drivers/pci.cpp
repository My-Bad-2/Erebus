#include "drivers/pci.hpp"

#include <array>
#include <cstddef>
#include <erebus/pci_regs.hpp>
#include <math/maths.hpp>
#include <memory>
#include <optional>

#include "drivers/acpi/table.hpp"
#include "hal/io.hpp"
#include "memory/heap.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "utils/logger.hpp"

namespace kernel::drivers::pci {
namespace {
constexpr std::size_t CONFIG_BYTES = erebus::pci::CONFIG_SPACE_BYTES;

// The MCFG's windows, as many as it lists, and where each is mapped: arrays of g_window_count,
// written once, by the BSP at boot, before anything reads them.
EcamWindow* g_windows = nullptr;
hw::MmioResource* g_registers = nullptr;
std::size_t g_window_count = 0;

// The functions reserve() keeps for the kernel (e.g. IOMMU units). Written by the BSP at boot.
Address* g_reserved = nullptr;
std::size_t g_reserved_count = 0;
std::size_t g_reserved_capacity = 0;

[[nodiscard]] constexpr std::size_t window_bytes(const EcamWindow& window) noexcept {
  return static_cast<std::size_t>(window.end_bus - window.start_bus + 1) << 20;
}

// Where function's 4 KiB are in window, if they are.
[[nodiscard]] constexpr std::optional<std::size_t> offset_in(const EcamWindow& window,
                                                             Address function) noexcept {
  if (window.segment != function.segment || function.bus < window.start_bus ||
      function.bus > window.end_bus || function.device > 31 || function.function > 7) {
    return std::nullopt;
  }

  return (static_cast<std::size_t>(function.bus - window.start_bus) << 20) |
         (static_cast<std::size_t>(function.device) << 15) |
         (static_cast<std::size_t>(function.function) << 12);
}

// A register: the mapping of the window it is in, and where in it.
struct Register {
  const hw::MmioResource* registers;
  std::size_t offset;
};

[[nodiscard]] std::expected<Register, Error> locate(Address function, std::uint16_t offset,
                                                    std::size_t width) noexcept {
  if (offset + width > CONFIG_BYTES || offset % width != 0) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  for (std::size_t i = 0; i < g_window_count; ++i) {
    if (const auto at = offset_in(g_windows[i], function)) {
      return Register{.registers = &g_registers[i], .offset = *at | offset};
    }
  }

  return std::unexpected(Error::OutOfBounds);
}
}  // namespace

void initialize() noexcept {
  const auto table = acpi::Table::find<"MCFG">();
  if (!table) {
    utils::logger::info("PCI: no MCFG table, so no configuration space\n");
    return;
  }

  const auto mcfg = table->as<acpi_mcfg>();
  if (!mcfg) [[unlikely]] {
    utils::logger::error("PCI: malformed MCFG table\n");
    return;
  }

  const std::size_t count = (table->length() - sizeof(acpi_mcfg)) / sizeof(acpi_mcfg_allocation);
  if (count == 0) {
    utils::logger::info("PCI: an MCFG table with no window in it\n");
    return;
  }

  g_windows = static_cast<EcamWindow*>(
      memory::heap::kmalloc(count * sizeof(EcamWindow), alignof(EcamWindow)));
  g_registers = static_cast<hw::MmioResource*>(
      memory::heap::kmalloc(count * sizeof(hw::MmioResource), alignof(hw::MmioResource)));

  if (g_windows == nullptr || g_registers == nullptr) [[unlikely]] {
    utils::logger::error("PCI: no memory for {} ECAM windows\n", count);
    memory::heap::kfree(g_windows);
    memory::heap::kfree(g_registers);
    g_windows = nullptr;
    g_registers = nullptr;
    return;
  }

  for (std::size_t i = 0; i < count; ++i) {
    const acpi_mcfg_allocation& entry = (*mcfg)->entries[i];
    if (entry.end_bus < entry.start_bus) [[unlikely]] {
      utils::logger::error("PCI: an ECAM window from bus {} to bus {}\n", entry.start_bus,
                           entry.end_bus);
      continue;
    }

    const auto start_offset = klib::maths::checked_mul<std::uint64_t>(entry.start_bus, 1ull << 20);
    const auto base_addr =
        start_offset ? klib::maths::checked_add<std::uint64_t>(entry.address, *start_offset)
                     : std::nullopt;
    if (!base_addr) [[unlikely]] {
      utils::logger::error("PCI: ECAM window address overflow at {:#x} (start bus {})\n",
                           entry.address, entry.start_bus);
      continue;
    }

    const EcamWindow window{
        .base = memory::PhysicalAddress{*base_addr},
        .segment = entry.segment,
        .start_bus = entry.start_bus,
        .end_bus = entry.end_bus,
    };

    const auto mapped = memory::vmm::map_device_registers(window.base, window_bytes(window));
    if (!mapped) [[unlikely]] {
      utils::logger::error("PCI: cannot map ECAM at {:#x}: {}\n", entry.address, mapped.error());
      continue;
    }

    std::construct_at(&g_windows[g_window_count], window);
    std::construct_at(&g_registers[g_window_count], *mapped);
    ++g_window_count;
  }

  utils::logger::info("PCI: {} ECAM window(s)\n", g_window_count);
}

template <typename T>
std::expected<T, Error> read(Address function, std::uint16_t offset) noexcept {
  return locate(function, offset, sizeof(T)).transform([](Register at) {
    return at.registers->read<T>(at.offset);
  });
}

template <typename T>
std::expected<void, Error> write(Address function, std::uint16_t offset, T value) noexcept {
  return locate(function, offset, sizeof(T)).transform([&](Register at) {
    at.registers->write<T>(at.offset, value);
  });
}

std::expected<std::uint8_t, Error> find_capability(Address function, std::uint8_t cap_id) noexcept {
  constexpr std::uint16_t STATUS_OFFSET = 0x06;
  constexpr std::uint16_t STATUS_CAP_LIST = 1u << 4;
  constexpr std::uint16_t CAP_PTR_OFFSET = 0x34;
  constexpr std::uint16_t CARDBUS_CAP_PTR_OFFSET = 0x14;
  constexpr std::uint16_t HEADER_TYPE_OFFSET = 0x0E;
  constexpr std::uint8_t MAX_CAPS = 48;

  const auto status = read<std::uint16_t>(function, STATUS_OFFSET);
  if (!status) {
    return std::unexpected(status.error());
  }

  if ((*status & STATUS_CAP_LIST) == 0) {
    return std::unexpected(Error::NotFound);
  }

  const auto hdr_type = read<std::uint8_t>(function, HEADER_TYPE_OFFSET);
  if (!hdr_type) {
    return std::unexpected(hdr_type.error());
  }

  const std::uint16_t ptr_reg = (*hdr_type & 0x7Fu) == 2 ? CARDBUS_CAP_PTR_OFFSET : CAP_PTR_OFFSET;
  auto ptr_res = read<std::uint8_t>(function, ptr_reg);
  if (!ptr_res) {
    return std::unexpected(ptr_res.error());
  }

  auto pos = static_cast<std::uint8_t>(*ptr_res & 0xFCu);
  for (std::uint8_t step = 0; step < MAX_CAPS && pos >= 0x40; ++step) {
    const auto header = read<std::uint16_t>(function, pos);
    if (!header) {
      return std::unexpected(header.error());
    }

    const auto id = static_cast<std::uint8_t>(*header & 0xFFu);
    if (id == cap_id) {
      return pos;
    }

    pos = static_cast<std::uint8_t>((*header >> 8) & 0xFCu);
  }

  return std::unexpected(Error::NotFound);
}

std::expected<std::uint16_t, Error> find_ext_capability(Address function,
                                                        std::uint16_t ext_cap_id) noexcept {
  constexpr std::uint16_t MAX_EXT_CAPS = 960;

  std::uint16_t pos = erebus::pci::EXT_CAP_START;
  for (std::uint16_t step = 0; step < MAX_EXT_CAPS && pos >= erebus::pci::EXT_CAP_START; ++step) {
    const auto header = read<std::uint32_t>(function, pos);
    if (!header) {
      return std::unexpected(header.error());
    }

    if (*header == 0 || *header == 0xFFFF'FFFFu) {
      break;
    }

    if (static_cast<std::uint16_t>(*header & 0xFFFFu) == ext_cap_id) {
      return pos;
    }

    const auto next = static_cast<std::uint16_t>((*header >> 20) & 0xFFCu);
    if (next <= pos && next != 0) {
      break;  // Guard against malformed loops.
    }

    pos = next;
  }

  return std::unexpected(Error::NotFound);
}

std::expected<void, Error> reserve(Address function) noexcept {
  if (function.device > 31 || function.function > 7) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  for (std::size_t i = 0; i < g_reserved_count; ++i) {
    if (g_reserved[i] == function) {
      return {};
    }
  }

  if (g_reserved_count == g_reserved_capacity) [[unlikely]] {
    const std::size_t new_cap = g_reserved_capacity == 0 ? 16 : g_reserved_capacity * 2;
    const auto alloc_bytes = klib::maths::checked_mul<std::size_t>(new_cap, sizeof(Address));
    if (!alloc_bytes) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    auto* grown = static_cast<Address*>(memory::heap::kmalloc(*alloc_bytes, alignof(Address)));
    if (grown == nullptr) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    for (std::size_t i = 0; i < g_reserved_count; ++i) {
      grown[i] = g_reserved[i];
    }

    if (g_reserved != nullptr) {
      memory::heap::kfree(g_reserved);
    }

    g_reserved = grown;
    g_reserved_capacity = new_cap;
  }

  g_reserved[g_reserved_count++] = function;
  return {};
}

std::size_t cut_config(std::span<const EcamWindow> windows, std::span<const Address> kept,
                       std::span<ConfigPiece> out) noexcept {
  std::size_t count = 0;
  const auto emit = [&](const EcamWindow& window, std::size_t from, std::size_t to) {
    if (from == to) {
      return;
    }

    if (count < out.size()) {
      out[count] = ConfigPiece{
          .base = window.base + static_cast<memory::PhysicalAddress::OffsetType>(from),
          .bytes = to - from,
          .offset = from,
          .segment = window.segment,
          .start_bus = window.start_bus,
          .end_bus = window.end_bus,
      };
    }

    ++count;
  };

  for (const EcamWindow& window : windows) {
    if (window.end_bus < window.start_bus) [[unlikely]] {
      continue;
    }

    // The window between the functions kept in it, which are few: the lowest one left each time.
    // One kept twice is behind `from` the second time.
    const std::size_t bytes = window_bytes(window);
    std::size_t from = 0;
    while (true) {
      std::size_t next = bytes;
      for (const Address function : kept) {
        if (const auto at = offset_in(window, function); at && *at >= from && *at < next) {
          next = *at;
        }
      }

      emit(window, from, next);
      if (next == bytes) {
        break;
      }

      from = next + CONFIG_BYTES;
    }
  }

  return count;
}

std::size_t user_config(std::span<ConfigPiece> out) noexcept {
  return cut_config(std::span{g_windows, g_window_count}, std::span{g_reserved, g_reserved_count},
                    out);
}

template std::expected<std::uint8_t, Error> read(Address, std::uint16_t) noexcept;
template std::expected<std::uint16_t, Error> read(Address, std::uint16_t) noexcept;
template std::expected<std::uint32_t, Error> read(Address, std::uint16_t) noexcept;
template std::expected<void, Error> write(Address, std::uint16_t, std::uint8_t) noexcept;
template std::expected<void, Error> write(Address, std::uint16_t, std::uint16_t) noexcept;
template std::expected<void, Error> write(Address, std::uint16_t, std::uint32_t) noexcept;
}  // namespace kernel::drivers::pci
