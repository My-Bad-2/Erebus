module;

#include "hal/iommu/backend_macros.hpp"

module erebus.kernel;

import erebus.base;
import std;
import :base;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :priv_vtd_iommu;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::hw::iommu::vtd {
namespace detail {
namespace {
[[nodiscard]] std::expected<std::uint32_t, Error> take_entries(const Unit& unit,
                                                               std::uint32_t count) noexcept {
  auto block = klib::maths::bit_mask<std::uint64_t>(count);
  for (std::uint32_t word = 0; word < unit.irt_entries / 64; ++word) {
    for (std::uint32_t bit = 0; bit < 64; bit += count) {
      if ((unit.irt_used[word] & (block << bit)) == 0) {
        unit.irt_used[word] |= block << bit;
        return word * 64 + bit;
      }
    }
  }

  return std::unexpected(Error::OutOfMemory);
}

void give_back_entries(const Unit& unit, std::uint32_t index, std::uint32_t count) noexcept {
  unit.irt_used[index / 64] &= ~(klib::maths::bit_mask<std::uint64_t>(count) << (index % 64));
}

[[nodiscard]] std::expected<std::uint32_t, Error> write_entries(Unit& unit, std::uint16_t source,
                                                                const Interrupt& irq,
                                                                std::uint32_t count) noexcept {
  if ((!g_extended_ids && irq.destination > 0xFF) || irq.vector + count - 1 > 0xFF) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  auto index = take_entries(unit, count);
  if (!index) [[unlikely]] {
    return index;
  }

  constexpr std::uint64_t LEVEL = 1u << 4;
  constexpr std::uint64_t VERIFY_SOURCE = 1u << 18;
  std::uint64_t destination =
      g_extended_ids ? irq.destination : (std::uint64_t{irq.destination & 0xFF} << 8);

  std::uint64_t* entries = &unit.irt[std::size_t{*index} * 2];
  for (std::uint32_t i = 0; i < count; ++i) {
    entries[i * 2 + 1] = source | VERIFY_SOURCE;
    __atomic_store_n(&entries[i * 2],
                     regs::PRESENT | (irq.level_triggered ? LEVEL : 0) |
                         (std::uint64_t{irq.vector + i} << 16) | (destination << 32),
                     __ATOMIC_RELEASE);
  }

  flush(unit, entries, std::size_t{count} * 16);
  for (std::uint32_t i = 0; i < count; ++i) {
    invalidate_interrupt(unit, *index + i);
  }

  if (!wait(unit)) [[unlikely]] {
    std::memset(entries, 0, std::size_t{count} * 16);
    give_back_entries(unit, *index, count);
    return std::unexpected(Error::HardwareError);
  }

  return index;
}
}  // namespace

bool enable_interrupt_remapping(Unit& unit, bool extended) noexcept {
  std::uint64_t wanted =
      std::uint64_t{smp::possible_cpus()} * regs::IRT_ENTRIES_PER_CPU + regs::IRT_ENTRIES_FOR_PINS;
  auto entries = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
      std::bit_ceil(wanted), regs::MIN_IRT_ENTRIES, regs::MAX_IRT_ENTRIES));
  auto order = static_cast<std::uint8_t>(std::countr_zero(entries) - 8);
  auto size_field = static_cast<std::uint64_t>(std::countr_zero(entries) - 1);

  unit.irt = new_table(order);
  unit.irt_used =
      static_cast<std::uint64_t*>(memory::heap::kmalloc(entries / 8, alignof(std::uint64_t)));
  if (unit.irt == nullptr || unit.irt_used == nullptr) [[unlikely]] {
    return false;
  }

  std::memset(unit.irt_used, 0, entries / 8);
  unit.irt_entries = entries;

  constexpr std::uint64_t EIME = 1u << 11;
  flush(unit, unit.irt, memory::PAGE_SIZE << order);
  unit.regs.write<std::uint64_t>(regs::IRTA,
                                 phys_of(unit.irt).value() | (extended ? EIME : 0) | size_field);
  if (!latch(unit, regs::SIRTP)) [[unlikely]] {
    return false;
  }

  {
    Guard guard{unit.lock};
    invalidate_interrupts(unit);
    if (!wait(unit)) [[unlikely]] {
      return false;
    }
  }

  return set_enable(unit, regs::IRE, true);
}
}  // namespace detail

std::expected<IoApicRoute, Error> remap_ioapic(std::uint8_t ioapic_id,
                                               const Interrupt& irq) noexcept {
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    for (std::size_t k = 0; k < unit.ioapic_count; ++k) {
      if (unit.ioapics[k].id != ioapic_id) {
        continue;
      }

      detail::Guard guard{unit.lock};
      auto index = detail::write_entries(unit, unit.ioapics[k].source, irq, 1);
      if (!index) {
        return std::unexpected(index.error());
      }

      std::uint64_t entry = irq.vector | (std::uint64_t{(*index >> 15) & 1} << 11) |
                            (irq.active_low ? std::uint64_t{1} << 13 : 0) |
                            (irq.level_triggered ? std::uint64_t{1} << 15 : 0) |
                            (std::uint64_t{1} << 48) | (std::uint64_t{*index & 0x7FFF} << 49);
      return IoApicRoute{
          .handle = {.unit = detail::index_of(unit), .index = *index},
          .redirection_entry = entry,
      };
    }
  }

  return std::unexpected(Error::NotFound);
}

std::expected<MsiRoute, Error> remap_msi(Source source, const Interrupt& irq,
                                         std::uint32_t count) noexcept {
  detail::Unit* unit = detail::unit_for(source);
  if (unit == nullptr) {
    return std::unexpected(Error::NotFound);
  }

  detail::Guard guard{unit->lock};
  auto index = detail::write_entries(*unit, source.requester_id, irq, count);
  if (!index) {
    return std::unexpected(index.error());
  }

  constexpr std::uint64_t SUBHANDLE_VALID = 1u << 3;
  std::uint64_t address = 0xFEE00000u | (std::uint64_t{*index & 0x7FFF} << 5) | (1u << 4) |
                          (count > 1 ? SUBHANDLE_VALID : 0) |
                          (std::uint64_t{(*index >> 15) & 1} << 2);
  return MsiRoute{
      .handle = {.unit = detail::index_of(*unit), .index = *index, .count = count},
      .address = address,
      .data = 0,
  };
}

std::expected<void, Error> retarget(Remapped handle, const Interrupt& irq) noexcept {
  if (handle.unit >= detail::g_unit_count || handle.count == 0) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  detail::Unit& unit = detail::g_units[handle.unit];
  if (handle.index >= unit.irt_entries || handle.count > unit.irt_entries - handle.index)
      [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  if ((!detail::g_extended_ids && irq.destination > 0xFF) || irq.vector + handle.count - 1 > 0xFF)
      [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  constexpr std::uint64_t TARGET = (std::uint64_t{0xFF} << 16) | (std::uint64_t{0xFFFFFFFF} << 32);
  std::uint64_t destination =
      detail::g_extended_ids ? irq.destination : (std::uint64_t{irq.destination & 0xFF} << 8);

  detail::Guard guard{unit.lock};
  std::uint64_t* entries = &unit.irt[std::size_t{handle.index} * 2];
  for (std::uint32_t i = 0; i < handle.count; ++i) {
    if ((entries[i * 2] & regs::PRESENT) == 0) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }
  }

  for (std::uint32_t i = 0; i < handle.count; ++i) {
    std::uint64_t moved =
        (entries[i * 2] & ~TARGET) | (std::uint64_t{irq.vector + i} << 16) | (destination << 32);
    __atomic_store_n(&entries[i * 2], moved, __ATOMIC_RELEASE);
  }

  detail::flush(unit, entries, std::size_t{handle.count} * 16);
  for (std::uint32_t i = 0; i < handle.count; ++i) {
    detail::invalidate_interrupt(unit, handle.index + i);
  }

  if (!detail::wait(unit)) [[unlikely]] {
    return std::unexpected(Error::HardwareError);
  }

  return {};
}

void release(Remapped handle) noexcept {
  if (handle.unit >= detail::g_unit_count || handle.count == 0) [[unlikely]] {
    return;
  }

  detail::Unit& unit = detail::g_units[handle.unit];
  if (handle.index >= unit.irt_entries || handle.count > unit.irt_entries - handle.index)
      [[unlikely]] {
    return;
  }

  detail::Guard guard{unit.lock};
  std::uint64_t* entries = &unit.irt[handle.index * 2];
  std::memset(entries, 0, handle.count * 16);
  detail::flush(unit, entries, handle.count * 16);
  for (std::uint32_t i = 0; i < handle.count; ++i) {
    detail::invalidate_interrupt(unit, handle.index + i);
  }

  (void)detail::wait(unit);
  detail::give_back_entries(unit, handle.index, handle.count);
}

void poll_faults() noexcept {
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    utils::IrqSaveGuard guard{unit.fault_lock};
    std::uint32_t status = unit.regs.read<std::uint32_t>(regs::FSTS);
    if ((status & (regs::FSTS_PPF | regs::FSTS_PFO)) == 0) {
      continue;
    }

    std::uint32_t count = unit.caps.fault_record_count();
    std::uint32_t index = (status >> 8) & 0xFF;
    for (std::uint32_t seen = 0; seen < count; ++seen, index = (index + 1) % count) {
      std::size_t at = unit.caps.fault_records() + index * 16;
      auto high = unit.regs.read<std::uint64_t>(at + 8);
      if ((high >> 63) == 0) {
        continue;
      }

      auto low = unit.regs.read<std::uint64_t>(at);
      iommu::detail::record_fault(Fault{
          .source = {unit.segment, static_cast<std::uint16_t>(high & 0xFFFF)},
          .address = low & ~0xFFFul,
          .write = ((high >> 62) & 1) == 0,
          .reason = static_cast<std::uint16_t>((high >> 32) & 0xFF),
      });

      unit.regs.write<std::uint32_t>(at + 12, 1u << 31);
    }

    unit.regs.write<std::uint32_t>(regs::FSTS, regs::FSTS_PFO);
  }
}

bool enable_fault_interrupts(std::uint32_t destination, std::uint8_t vector) noexcept {
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (destination > 0xFF && !detail::g_units[i].caps.extended_ids()) {
      return false;
    }
  }

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    unit.regs.write<std::uint32_t>(regs::FEDATA, vector);
    unit.regs.write<std::uint32_t>(regs::FEADDR, 0xFEE00000u | ((destination & 0xFF) << 12));
    unit.regs.write<std::uint32_t>(regs::FEUADDR, destination & ~0xFFu);
    unit.regs.write<std::uint32_t>(regs::FECTL, 0);
  }

  return true;
}
}  // namespace kernel::hw::iommu::vtd
