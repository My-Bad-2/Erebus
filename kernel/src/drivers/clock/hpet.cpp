module;

#include <uacpi/acpi.h>
#include <uacpi/tables.h>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :percpu;
import :pmm;
import :priv_hpet;
import :sched_core;
import :thread;
import :vm;
import :vma;

namespace kernel::drivers {
namespace {
constexpr std::size_t HPET_REGISTER_BYTES = 0x400;
}  // namespace

std::uint64_t SystemClock::initialize_hpet() noexcept {
  using namespace acpi;

  auto hpet_res = Table::find<ACPI_HPET_SIGNATURE>();
  if (!hpet_res) {
    utils::logger::info("No HPET table.\n");
    return 0;
  }

  const Table& hpet_tbl = *hpet_res;
  auto hpet_hdr_res = hpet_tbl.as<acpi_hpet>();
  if (!hpet_hdr_res) {
    utils::logger::warn("HPET table invalid: {}\n", hpet_hdr_res.error());
    return 0;
  }

  // Copy packed GAS by value to avoid binding a reference to a packed member.
  acpi_gas base_addr = (*hpet_hdr_res)->address;
  if (base_addr.address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_MEMORY || base_addr.address == 0) {
    utils::logger::warn("HPET is not in system memory (address space {}); ignoring it.\n",
                        base_addr.address_space_id);
    return 0;
  }

  auto mapped = memory::vmm::map_device_registers(memory::PhysicalAddress{base_addr.address},
                                                  HPET_REGISTER_BYTES);
  if (!mapped) {
    utils::logger::warn("Could not map the HPET at {:#x}: {}\n", base_addr.address,
                        std::to_underlying(mapped.error()));
    return 0;
  }

  s_hpet.set_base(*mapped);

  hpet::GeneralCap cap{s_hpet.read<std::uint64_t>(hpet::GENERAL_CAP_AND_ID_OFFSET)};
  std::uint8_t rev_id = cap.get_rev_id();
  std::uint32_t period_fs = cap.get_counter_clk_period_fs();

  // IA-PC HPET 1.0a requires 0 < period <= 100 ns, i.e. 100,000,000 fs.
  if (rev_id == 0 || rev_id == 0xFF || period_fs == 0 || period_fs > 100'000'000) {
    utils::logger::warn("HPET at {:#x} looks bogus (revision {}, period {} fs); ignoring it.\n",
                        base_addr.address, rev_id, period_fs);
    s_hpet.set_base(memory::VirtualAddress{});
    return 0;
  }

  s_hpet_64bit = cap.get_counter_64bit_cap();
  s_hpet_mask = s_hpet_64bit ? std::numeric_limits<std::uint64_t>::max()
                             : std::numeric_limits<std::uint32_t>::max();

  hpet::GeneralConfig cfg{s_hpet.read<std::uint64_t>(hpet::GENERAL_CONFIG_OFFSET)};
  if (!cfg.get_enable_cnf() || cfg.get_legacy_replacement_cnf()) {
    s_hpet.write<std::uint64_t>(hpet::GENERAL_CONFIG_OFFSET,
                                cfg.without_legacy_replacement_cnf().with_enable_cnf().raw());
  }

  return period_fs;
}

std::uint64_t SystemClock::read_hpet() noexcept {
  return s_hpet_64bit ? s_hpet.read<std::uint64_t>(hpet::MAIN_COUNTER_OFFSET)
                      : s_hpet.read<std::uint32_t>(hpet::MAIN_COUNTER_OFFSET);
}

bool SystemClock::initialize_pm_timer() noexcept {
  acpi_fadt* fadt = nullptr;
  if (uacpi_table_fadt(&fadt) != UACPI_STATUS_OK || !fadt) {
    return false;
  }

  if (fadt->flags & ACPI_HW_REDUCED_ACPI) {
    return false;
  }

  // 32-bit I/O port occupies 4 consecutive port addresses (port..port+3).
  constexpr std::uint64_t MAX_PMIO_32_PORT = 0xFFFF - 3;

  std::uint64_t port = 0;
  acpi_gas blk = fadt->x_pm_tmr_blk;
  if (blk.address != 0) {
    bool width_ok =
        blk.register_bit_width == 0 ? fadt->pm_tmr_len >= 4 : blk.register_bit_width >= 24;
    if (blk.address_space_id != UACPI_ADDRESS_SPACE_SYSTEM_IO || blk.address > MAX_PMIO_32_PORT ||
        !width_ok) {
      return false;
    }

    port = blk.address;
  } else if (fadt->pm_tmr_blk != 0 && fadt->pm_tmr_blk <= MAX_PMIO_32_PORT &&
             fadt->pm_tmr_len >= 4) {
    port = fadt->pm_tmr_blk;
  } else {
    return false;
  }

  s_pm_timer = hw::PmioResource{static_cast<std::uint16_t>(port)};
  s_pm_timer_mask = (fadt->flags & ACPI_TMR_VAL_EXT) ? 0xFFFF'FFFFul : 0xFF'FFFFul;
  return true;
}

std::uint64_t SystemClock::read_pm_timer() noexcept {
  return s_pm_timer.read<std::uint32_t>(0) & s_pm_timer_mask;
}
}  // namespace kernel::drivers