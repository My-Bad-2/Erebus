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
import :priv_amd_iommu;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::hw::iommu::amd {
namespace detail {
void write_irte_basic(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept {
  auto* entry = reinterpret_cast<std::uint32_t*>(table.entries) + index;
  auto val = static_cast<std::uint32_t>(
      regs::IRTE_REMAP_EN | (irq.level_triggered ? regs::IRTE_RQ_EOI : 0) |
      ((irq.destination & 0xFF) << 8) | (std::uint32_t{irq.vector} << 16));
  __atomic_store_n(entry, val, __ATOMIC_RELEASE);
}

void write_irte_wide(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept {
  std::uint64_t* entry = &table.entries[std::size_t{index} * 2];
  std::uint64_t low = regs::IRTE_REMAP_EN | (irq.level_triggered ? regs::IRTE_RQ_EOI : 0) |
                      (std::uint64_t{irq.destination & 0xFFFFFF} << 8);
  std::uint64_t high = irq.vector | (std::uint64_t{irq.destination >> 24} << 56);
  store_both(entry, low, high);
}

void move_irte_basic(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept {
  auto* entry = reinterpret_cast<std::uint32_t*>(table.entries) + index;
  std::uint32_t moved = (*entry & ~((0xFFu << 8) | (0xFFu << 16))) |
                        ((irq.destination & 0xFF) << 8) | (std::uint32_t{irq.vector} << 16);
  __atomic_store_n(entry, moved, __ATOMIC_RELEASE);
}

void move_irte_wide(const RemapTable& table, std::uint32_t index, const Interrupt& irq) noexcept {
  std::uint64_t* entry = &table.entries[std::size_t{index} * 2];
  std::uint64_t low = (entry[0] & ~(std::uint64_t{0xFFFFFF} << 8)) |
                      (std::uint64_t{irq.destination & 0xFFFFFF} << 8);
  std::uint64_t high = (entry[1] & ~(std::uint64_t{0xFF} | (std::uint64_t{0xFF} << 56))) |
                       irq.vector | (std::uint64_t{irq.destination >> 24} << 56);
  store_both(entry, low, high);
}

void clear_irte_basic(const RemapTable& table, std::uint32_t index) noexcept {
  __atomic_store_n(reinterpret_cast<std::uint32_t*>(table.entries) + index, 0u, __ATOMIC_RELEASE);
}

void clear_irte_wide(const RemapTable& table, std::uint32_t index) noexcept {
  store_both(&table.entries[std::size_t{index} * 2], 0, 0);
}

namespace {
[[nodiscard]] std::uint8_t table_bytes_log2(std::uint8_t length) noexcept {
  return static_cast<std::uint8_t>(length + (g_wide_entries ? 4 : 2));
}

[[nodiscard]] std::uint8_t table_order(std::uint8_t length) noexcept {
  std::uint8_t bytes = table_bytes_log2(length);
  return static_cast<std::uint8_t>(bytes > 12 ? bytes - 12 : 0);
}

struct Outgrown {
  std::uint64_t* entries{nullptr};
  std::uint8_t order{0};
};

void point_device_at(const RemapTable& table) noexcept {
  std::uint64_t* dte = entry_of(table.segment, table.device);
  std::uint64_t word = (dte[2] & ~((std::uint64_t{0xF} << regs::DTE_TABLE_LENGTH_SHIFT) |
                                   0x000FFFFFFFFFFFC0ul | (3ul << 60))) |
                       regs::DTE_INTERRUPTS_VALID |
                       (std::uint64_t{table.length} << regs::DTE_TABLE_LENGTH_SHIFT) |
                       phys_of(table.entries).value() | regs::DTE_REMAP;
  __atomic_store_n(&dte[2], word, __ATOMIC_RELEASE);
}

[[nodiscard]] RemapTable* table_for(std::uint16_t segment, std::uint16_t device) noexcept {
  for (std::size_t i = 0; i < g_table_count; ++i) {
    if (g_tables[i].segment == segment && g_tables[i].device == device) {
      return &g_tables[i];
    }
  }

  if (g_table_count == MAX_TABLES) [[unlikely]] {
    return nullptr;
  }

  std::uint64_t* table = new_table(table_order(g_first_irt_length));
  if (table == nullptr) [[unlikely]] {
    return nullptr;
  }

  RemapTable& made = g_tables[g_table_count++];
  made = RemapTable{
      .segment = segment,
      .device = device,
      .length = g_first_irt_length,
      .entries = table,
      .used = {},
  };

  point_device_at(made);
  return &made;
}

[[nodiscard]] std::optional<Outgrown> grow(RemapTable& table) noexcept {
  if (table.length >= g_max_irt_length) {
    return std::nullopt;
  }

  auto length = static_cast<std::uint8_t>(table.length + 1);
  std::uint64_t* bigger = new_table(table_order(length));
  if (bigger == nullptr) [[unlikely]] {
    return std::nullopt;
  }

  std::memcpy(bigger, table.entries, std::size_t{1} << table_bytes_log2(table.length));
  Outgrown old{.entries = table.entries, .order = table_order(table.length)};
  table.entries = bigger;
  table.length = length;
  point_device_at(table);
  return old;
}

void give_back(const Outgrown& old) noexcept {
  if (old.entries != nullptr) {
    memory::pmm::free_pages(phys_of(old.entries), old.order);
  }
}

[[nodiscard]] std::expected<std::uint32_t, Error> take_indices(RemapTable& table,
                                                               std::uint32_t limit,
                                                               std::uint32_t count) noexcept {
  std::uint64_t block = klib::maths::bit_mask<std::uint64_t>(count);
  for (std::uint32_t word = 0; word * 64 < limit; ++word) {
    for (std::uint32_t bit = 0; bit < 64; bit += count) {
      if ((table.used[word] & (block << bit)) == 0) {
        table.used[word] |= block << bit;
        return word * 64 + bit;
      }
    }
  }

  return std::unexpected(Error::OutOfMemory);
}

[[nodiscard]] std::expected<std::uint32_t, Error> remap(std::uint16_t segment, std::uint16_t device,
                                                        const Interrupt& irq, std::uint32_t limit,
                                                        std::uint32_t count,
                                                        std::size_t& table_index) noexcept {
  if ((!g_x2apic && irq.destination > 0xFF) || irq.vector + count - 1 > 0xFF) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::expected<std::uint32_t, Error> taken;
  std::array<Outgrown, regs::MAX_IRT_LENGTH> outgrown{};
  std::size_t grown = 0;
  {
    Guard guard{g_table_lock};
    RemapTable* table = table_for(segment, device);
    if (table == nullptr) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    while (true) {
      taken = take_indices(*table, std::min(limit, entries_of(*table)), count);
      if (taken || entries_of(*table) >= limit) {
        break;
      }

      auto old = grow(*table);
      if (!old) [[unlikely]] {
        break;
      }

      outgrown[grown++] = *old;
    }

    if (taken) {
      for (std::uint32_t i = 0; i < count; ++i) {
        Interrupt entry = irq;
        entry.vector = static_cast<std::uint8_t>(irq.vector + i);
        write_irte_sc(*table, *taken + i, entry);
      }

      table_index = static_cast<std::size_t>(table - g_tables.data());
    }
  }

  if (taken || grown != 0) {
    invalidate_everywhere(segment, device, true);
  }

  for (std::size_t i = 0; i < grown; ++i) {
    give_back(outgrown[i]);
  }

  return taken;
}

[[nodiscard]] bool point_msi(drivers::pci::Address function, std::uint32_t address,
                             std::uint16_t data) noexcept {
  constexpr std::uint8_t MSI_CAP_ID = 0x05;
  constexpr std::uint16_t MSI_ENABLE = 1u << 0;
  constexpr std::uint16_t MSI_MULTIPLE = 0x7u << 4;
  constexpr std::uint16_t MSI_64BIT = 1u << 7;

  auto at_res = drivers::pci::find_capability(function, MSI_CAP_ID);
  if (!at_res) {
    return false;
  }

  std::uint16_t at = *at_res;
  std::uint16_t control = drivers::pci::read<std::uint16_t>(function, at + 2).value_or(0);
  bool wide = (control & MSI_64BIT) != 0;
  (void)drivers::pci::write<std::uint32_t>(function, at + 4, address);
  if (wide) {
    (void)drivers::pci::write<std::uint32_t>(function, at + 8, 0);
  }

  (void)drivers::pci::write<std::uint16_t>(function, at + (wide ? 0x0Cu : 0x08u), data);
  (void)drivers::pci::write<std::uint16_t>(
      function, at + 2, static_cast<std::uint16_t>((control & ~MSI_MULTIPLE) | MSI_ENABLE));
  return true;
}
}  // namespace
}  // namespace detail

std::expected<IoApicRoute, Error> remap_ioapic(std::uint8_t ioapic_id,
                                               const Interrupt& irq) noexcept {
  for (std::size_t i = 0; i < detail::g_ioapic_count; ++i) {
    if (detail::g_ioapics[i].id != ioapic_id) {
      continue;
    }

    constexpr std::uint32_t IOAPIC_INDICES = 256;
    std::size_t table = 0;
    auto index = detail::remap(detail::g_ioapics[i].segment, detail::g_ioapics[i].device, irq,
                               IOAPIC_INDICES, 1, table);
    if (!index) {
      return std::unexpected(index.error());
    }

    std::uint64_t entry = *index | (irq.active_low ? std::uint64_t{1} << 13 : 0) |
                          (irq.level_triggered ? std::uint64_t{1} << 15 : 0);
    return IoApicRoute{
        .handle = {.unit = static_cast<std::uint32_t>(table), .index = *index},
        .redirection_entry = entry,
    };
  }

  return std::unexpected(Error::NotFound);
}

std::expected<MsiRoute, Error> remap_msi(Source source, const Interrupt& irq,
                                         std::uint32_t count) noexcept {
  if (detail::unit_for(source) == nullptr) {
    return std::unexpected(Error::NotFound);
  }

  std::size_t table = 0;
  auto index =
      detail::remap(source.segment, source.requester_id, irq, regs::MAX_IRT_ENTRIES, count, table);
  if (!index) {
    return std::unexpected(index.error());
  }

  return MsiRoute{
      .handle = {.unit = static_cast<std::uint32_t>(table), .index = *index, .count = count},
      .address = 0xFEE00000 | (detail::g_2048_entries ? regs::MSI_LOGICAL_DESTINATION : 0),
      .data = *index,
  };
}

std::expected<void, Error> retarget(Remapped handle, const Interrupt& irq) noexcept {
  if ((!detail::g_x2apic && irq.destination > 0xFF) || irq.vector + handle.count - 1 > 0xFF)
      [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::uint16_t segment;
  std::uint16_t device;
  {
    detail::Guard guard{detail::g_table_lock};
    if (handle.unit >= detail::g_table_count || handle.count == 0) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    detail::RemapTable& table = detail::g_tables[handle.unit];
    if (handle.index >= detail::entries_of(table) ||
        handle.count > detail::entries_of(table) - handle.index) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    for (std::uint32_t i = 0; i < handle.count; ++i) {
      std::uint32_t index = handle.index + i;
      if ((table.used[index / 64] & (std::uint64_t{1} << (index % 64))) == 0) [[unlikely]] {
        return std::unexpected(Error::NotFound);
      }
    }

    for (std::uint32_t i = 0; i < handle.count; ++i) {
      Interrupt entry = irq;
      entry.vector = static_cast<std::uint8_t>(irq.vector + i);
      detail::move_irte_sc(table, handle.index + i, entry);
    }

    segment = table.segment;
    device = table.device;
  }

  detail::invalidate_everywhere(segment, device, true);
  return {};
}

void release(Remapped handle) noexcept {
  std::uint16_t segment;
  std::uint16_t device;
  {
    detail::Guard guard{detail::g_table_lock};
    if (handle.unit >= detail::g_table_count || handle.count == 0 || handle.count > 32 ||
        handle.index % handle.count != 0 ||
        handle.index >= detail::entries_of(detail::g_tables[handle.unit])) [[unlikely]] {
      return;
    }

    detail::RemapTable& table = detail::g_tables[handle.unit];
    std::uint64_t bits = klib::maths::bit_mask<std::uint64_t>(handle.count) << (handle.index % 64);
    if ((table.used[handle.index / 64] & bits) != bits) [[unlikely]] {
      return;
    }

    table.used[handle.index / 64] &= ~bits;
    for (std::uint32_t i = 0; i < handle.count; ++i) {
      detail::clear_irte_sc(table, handle.index + i);
    }

    segment = table.segment;
    device = table.device;
  }

  detail::invalidate_everywhere(segment, device, true);
}

void poll_faults() noexcept {
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    utils::IrqSaveGuard guard{unit.fault_lock};
    std::uint64_t status = unit.regs.read<std::uint64_t>(regs::STATUS);
    auto tail = static_cast<std::uint32_t>(unit.regs.read<std::uint64_t>(regs::EVENT_TAIL) >> 4) %
                regs::RING_ENTRIES;

    while (unit.event_head != tail) {
      const std::uint64_t* event = &unit.events[unit.event_head * 2];
      auto d0 = static_cast<std::uint32_t>(event[0]);
      auto d1 = static_cast<std::uint32_t>(event[0] >> 32);
      std::uint32_t code = d1 >> 28;
      auto flags = static_cast<std::uint16_t>((d1 >> 16) & 0xFFF);
      constexpr std::uint16_t FLAG_WRITE = 1u << 5;

      iommu::detail::record_fault(Fault{
          .source =
              {
                  .segment = unit.segment,
                  .requester_id = static_cast<std::uint16_t>(d0 & 0xFFFF),
              },
          .address = event[1],
          .write = (flags & FLAG_WRITE) != 0,
          .reason = static_cast<std::uint16_t>(code),
      });

      unit.event_head = (unit.event_head + 1) % regs::RING_ENTRIES;
    }

    unit.regs.write<std::uint64_t>(regs::EVENT_HEAD, std::uint64_t{unit.event_head} << 4);
    std::uint64_t w1c = status & (regs::STATUS_EVENT_OVERFLOW | regs::STATUS_EVENT_LOG_INT);
    if (w1c != 0) {
      unit.regs.write<std::uint64_t>(regs::STATUS, w1c);
    }

    // Re-arm event logging if an overflow stopped EventLogRun.
    if ((status & regs::STATUS_EVENT_OVERFLOW) != 0 &&
        (unit.regs.read<std::uint64_t>(regs::STATUS) & regs::STATUS_EVENT_LOG_RUN) == 0) {
      std::uint64_t ctrl = unit.regs.read<std::uint64_t>(regs::CONTROL);
      unit.regs.write<std::uint64_t>(regs::CONTROL, ctrl & ~regs::EVENT_LOG_ENABLE);
      unit.regs.write<std::uint64_t>(regs::EVENT_HEAD, 0);
      unit.regs.write<std::uint64_t>(regs::EVENT_TAIL, 0);
      unit.event_head = 0;
      unit.regs.write<std::uint64_t>(regs::CONTROL, ctrl | regs::EVENT_LOG_ENABLE);
    }
  }
}

bool enable_fault_interrupts(std::uint32_t destination, std::uint8_t vector) noexcept {
  bool x2apic = percpu::lapic().mode() == apic::ApicMode::x2APIC;
  auto uses_xt = [x2apic](const detail::Unit& unit) {
    return x2apic && (unit.features & regs::EFR_X2APIC) != 0;
  };

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (!uses_xt(detail::g_units[i]) && destination > 0xFF) {
      return false;
    }
  }

  std::uint64_t xt = (std::uint64_t{destination & 0xFF'FFFFu} << 8) |
                     (std::uint64_t{vector} << 32) | (std::uint64_t{destination >> 24} << 56);

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    std::uint64_t control =
        unit.regs.read<std::uint64_t>(regs::CONTROL) | regs::EVENT_INTERRUPT_ENABLE;
    if (uses_xt(unit)) {
      unit.regs.write<std::uint64_t>(regs::EVENT_INTERRUPT_XT, xt);
      control |= regs::INTCAPXT_ENABLE;
    } else {
      auto function = drivers::pci::Address::from_requester_id(unit.segment, unit.device_id);
      if (!detail::point_msi(function, 0xFEE00000u | (destination << 12), vector)) {
        return false;
      }
    }

    unit.regs.write<std::uint64_t>(regs::CONTROL, control);
  }

  return true;
}
}  // namespace kernel::hw::iommu::amd
