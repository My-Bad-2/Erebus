module;

#include <uacpi/acpi.h>
#include <uacpi/uacpi.h>

#include <cstddef>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::drivers::acpi {
namespace {
alignas(std::max_align_t) std::array<std::byte, 8192> early_buf{};

[[nodiscard]] constexpr bool is_16550_compatible(std::uint8_t revision,
                                                 std::uint8_t interface_type) noexcept {
  if (interface_type == 0x00 || interface_type == 0x01) {
    return true;
  }

  // DBG2 subtype 0x12 (16550 with GAS parameters) is only defined in SPCR Rev 2+.
  return revision >= 2 && interface_type == 0x12;
}

// Returns 0 for "keep firmware baud as-is", concrete baud rate for valid codes,
// or std::nullopt for reserved/invalid encodings.
[[nodiscard]] constexpr std::optional<std::uint32_t> decode_baud(std::uint8_t code) noexcept {
  switch (code) {
    case 0:
      return 0;
    case 3:
      return 9600;
    case 4:
      return 19200;
    case 6:
      return 57600;
    case 7:
      return 115200;
    default:
      return std::nullopt;
  }
}

[[nodiscard]] constexpr std::uint8_t gas_reg_stride(std::uint8_t interface_type,
                                                    std::uint8_t access_size) noexcept {
  if (interface_type != 0x12 || access_size <= 1) {
    return 1;
  }

  if (access_size <= 3) {
    return static_cast<std::uint8_t>(1u << (access_size - 1u));
  }

  return 0;  // Unsupported access size
}

void setup_spcr() noexcept {
  auto spcr_res = Table::find<"SPCR">();
  if (!spcr_res) [[unlikely]] {
    utils::logger::info("No SPCR table, keeping the console on COM1.\n");
    return;
  }

  const Table& spcr_table = *spcr_res;
  auto spcr_copy = spcr_table.read_partial<acpi_spcr>(offsetof(acpi_spcr, uart_clock_frequency));
  if (!spcr_copy) [[unlikely]] {
    utils::logger::error("Malformed SPCR table (length {}).\n", spcr_table.length());
    return;
  }

  const acpi_spcr& spcr = *spcr_copy;
  std::uint8_t rev = spcr_table.revision();

  if (!is_16550_compatible(rev, spcr.interface_type)) {
    utils::logger::info("SPCR rev {} console is interface type {:#x}, not a 16550; ignoring.\n",
                        rev, spcr.interface_type);
    return;
  }

  // Copy GAS by value to avoid binding a reference to a packed member.
  acpi_gas gas = spcr.base_address;
  if (gas.address == 0) {
    utils::logger::info("SPCR console redirection is disabled by firmware.\n");
    return;
  }

  // A 16550 occupies 8 consecutive I/O ports (base..base+7); prevent 16-bit wraparound.
  constexpr std::uint64_t kMaxPmioBase = 0xFFFF - 7;
  if (gas.address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_IO || gas.address > kMaxPmioBase) {
    utils::logger::warn(
        "SPCR console at {:#x} (address space {}) is not a valid I/O port; ignoring.\n",
        gas.address, gas.address_space_id);
    return;
  }

  std::uint8_t stride = gas_reg_stride(spcr.interface_type, gas.access_size);
  if (stride != 1) {
    utils::logger::warn("SPCR console at {:#x} uses unsupported PMIO access size {}; ignoring.\n",
                        gas.address, gas.access_size);
    return;
  }

  std::uint32_t clock_hz = 0;
  if (rev >= 3 &&
      spcr_table.length() >= offsetof(acpi_spcr, uart_clock_frequency) + sizeof(std::uint32_t)) {
    clock_hz = spcr.uart_clock_frequency;
  }

  std::uint32_t baud = 0;
  bool has_precise_baud =
      rev >= 4 &&
      spcr_table.length() >= offsetof(acpi_spcr, precise_baud_rate) + sizeof(std::uint32_t) &&
      spcr.precise_baud_rate != 0;

  if (has_precise_baud) {
    baud = spcr.precise_baud_rate;
  } else if (auto decoded = decode_baud(spcr.configured_baud_rate)) {
    baud = *decoded;
  } else {
    utils::logger::warn("SPCR console has reserved baud code {}; keeping firmware rate.\n",
                        spcr.configured_baud_rate);
  }

  uart::SerialPort port{hw::IoResource{hw::IoType::PMIO, gas.address, stride}};
  if (auto res = port.initialize(baud, clock_hz); !res) {
    utils::logger::warn("SPCR console at {:#x} is unusable: {}\n", gas.address, res.error());
    return;
  }

  utils::logger::initialize(port);
}
}  // namespace

void early_initialize() noexcept {
  if (uacpi_table_subsystem_available()) [[unlikely]] {
    return;
  }

  Status st = uacpi_setup_early_table_access(early_buf.data(), early_buf.size());
  if (st != UACPI_STATUS_OK) [[unlikely]] {
    utils::logger::error("ACPI tables unavailable: {}\n", uacpi_status_to_string(st));
    return;
  }

  setup_spcr();
}
}  // namespace kernel::drivers::acpi
