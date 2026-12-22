module;

#include <macros/static_call.hpp>

#include "hal/iommu/backend_macros.hpp"

module erebus.kernel;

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
Unit* g_units = nullptr;
std::size_t g_unit_count = 0;
klib::Vector<IoApic> g_ioapics{};

klib::Vector<ReservedRegion> g_reserved{};
klib::Vector<RemapTable> g_tables{};

klib::Vector<DeviceTable> g_device_tables{};
std::uint64_t* g_wait_page = nullptr;
memory::vmm::IoPageTable* g_empty = nullptr;

bool g_wide_entries = false;
bool g_x2apic = false;
bool g_iotlb = false;
bool g_2048_entries = false;

std::uint8_t g_max_irt_length = regs::PLAIN_IRT_LENGTH;
std::uint8_t g_first_irt_length = 8;
bool g_guest_tables = false;
bool g_nesting = false;

std::uint8_t g_gcr3_levels = 0;
std::uint8_t g_max_glx = 0;
std::uint32_t g_pasid_limit = 0;

GuestDevice* g_guests = nullptr;
std::uint32_t g_guest_count = 0;
std::uint32_t g_guest_capacity = 0;
utils::QSpinlock g_table_lock{};

DEFINE_STATIC_CALL(write_irte_sc, write_irte_basic);
DEFINE_STATIC_CALL(move_irte_sc, move_irte_basic);
DEFINE_STATIC_CALL(clear_irte_sc, clear_irte_basic);
DEFINE_STATIC_CALL(invalidate_all_or_domain_sc, invalidate_all_or_domain_fallback);

namespace {
[[nodiscard]] std::uint64_t* device_table_for(std::uint16_t segment) noexcept {
  if (std::uint64_t* known = device_table(segment)) {
    return known;
  }

  std::uint64_t* entries = new_table(regs::DEVICE_TABLE_ORDER);
  if (entries == nullptr) [[unlikely]] {
    return nullptr;
  }

  for (std::size_t device = 0; device < regs::DEVICES; ++device) {
    entries[device * regs::DTE_WORDS] = denied_entry();
    entries[device * regs::DTE_WORDS + 2] = regs::DTE_INTERRUPTS_VALID;
  }

  if (!g_device_tables.push_back(DeviceTable{segment, entries})) [[unlikely]] {
    memory::pmm::free_pages(phys_of(entries), regs::DEVICE_TABLE_ORDER);
    return nullptr;
  }

  return entries;
}

[[nodiscard]] bool bring_up(Unit& unit, memory::PhysicalAddress registers) noexcept {
  auto mapped = memory::vmm::map_device_registers(registers, regs::REGISTER_BYTES);
  if (!mapped) [[unlikely]] {
    utils::logger::error("AMD-Vi: cannot map the unit at {}\n", registers);
    return false;
  }

  unit.regs = MmioResource{*mapped};
  if (unit.efr_sup) {
    unit.features = unit.regs.read<std::uint64_t>(regs::EXTENDED_FEATURES);
    unit.features_2 = unit.regs.read<std::uint64_t>(regs::EXTENDED_FEATURES_2);
  }

  unit.regs.write<std::uint64_t>(regs::CONTROL, 0);

  unit.commands = new_table();
  unit.events = new_table();
  if (unit.commands == nullptr || unit.events == nullptr) [[unlikely]] {
    return false;
  }

  unit.wait_word = &g_wait_page[index_of(unit) * iommu::detail::WORDS_PER_LINE];
  unit.wait_word_phys = phys_of(unit.wait_word);

  const std::uint64_t* devices = device_table_for(unit.segment);
  if (devices == nullptr) [[unlikely]] {
    return false;
  }

  constexpr std::uint64_t pages =
      (regs::DEVICES * regs::DTE_WORDS * sizeof(std::uint64_t)) / memory::PAGE_SIZE;
  unit.regs.write<std::uint64_t>(regs::DEVICE_TABLE_BASE, phys_of(devices).value() | (pages - 1));
  unit.regs.write<std::uint64_t>(regs::COMMAND_BASE,
                                 phys_of(unit.commands).value() | regs::RING_LENGTH);
  unit.regs.write<std::uint64_t>(regs::EVENT_LOG_BASE,
                                 phys_of(unit.events).value() | regs::RING_LENGTH);
  unit.regs.write<std::uint64_t>(regs::COMMAND_HEAD, 0);
  unit.regs.write<std::uint64_t>(regs::COMMAND_TAIL, 0);
  unit.regs.write<std::uint64_t>(regs::EVENT_HEAD, 0);
  unit.regs.write<std::uint64_t>(regs::EVENT_TAIL, 0);
  unit.command_tail = 0;
  unit.event_head = 0;

  unit.regs.write<std::uint64_t>(regs::CONTROL, regs::COMMAND_ENABLE | regs::EVENT_LOG_ENABLE |
                                                    regs::COHERENT | regs::INV_TIMEOUT_1S);
  return true;
}
}  // namespace
}  // namespace detail

bool initialize(Status& status) noexcept {
  auto table = drivers::acpi::Table::find<"IVRS">();
  if (!table) {
    return false;
  }

  constexpr std::size_t IVRS_HEADER = 48;
  if (table->length() < IVRS_HEADER) [[unlikely]] {
    utils::logger::error("AMD-Vi: malformed IVRS table\n");
    return false;
  }

  const auto* bytes = reinterpret_cast<const std::uint8_t*>(table->header());
  const std::uint8_t* end = bytes + table->length();

  std::size_t max_units = 0;
  for (const std::uint8_t* at = bytes + IVRS_HEADER; end - at >= 4;) {
    auto length = static_cast<std::size_t>(at[2] | (at[3] << 8));
    if (length < 4 || static_cast<std::ptrdiff_t>(length) > end - at) [[unlikely]] {
      break;
    }

    std::uint8_t type = at[0];
    std::size_t header = type == 0x10 ? 24 : (type == 0x11 || type == 0x40) ? 40 : 0;
    if (header != 0 && length >= header) {
      ++max_units;
    }

    at += length;
  }

  if (max_units == 0) {
    utils::logger::warn("AMD-Vi: an IVRS table, but no unit that could be used\n");
    return false;
  }

  std::size_t wait_pages = klib::maths::div_round_up(max_units * 64, memory::PAGE_SIZE);
  auto wait_order =
      wait_pages <= 1 ? std::uint8_t{0} : static_cast<std::uint8_t>(std::bit_width(wait_pages - 1));
  detail::g_wait_page = detail::new_table(wait_order);
  auto empty =
      memory::vmm::IoPageTable::create(memory::vmm::IoPteFormat::AmdV1, regs::LEVELS, true);
  auto* units = static_cast<detail::Unit*>(
      memory::heap::kmalloc(max_units * sizeof(detail::Unit), alignof(detail::Unit)));
  if (detail::g_wait_page == nullptr || !empty || units == nullptr) [[unlikely]] {
    if (detail::g_wait_page != nullptr) {
      memory::pmm::free_pages(detail::phys_of(detail::g_wait_page), wait_order);
      detail::g_wait_page = nullptr;
    }
    if (empty) {
      delete *empty;
    }
    memory::heap::kfree(units);
    utils::logger::error("AMD-Vi: no memory to start with\n");
    return false;
  }

  detail::g_empty = *empty;
  detail::g_units = units;
  detail::g_unit_count = 0;

  for (const std::uint8_t* at = bytes + IVRS_HEADER; end - at >= 4;) {
    auto length = static_cast<std::size_t>(at[2] | (at[3] << 8));
    if (length < 4 || static_cast<std::ptrdiff_t>(length) > end - at) [[unlikely]] {
      break;
    }

    std::uint8_t type = at[0];
    std::size_t header = type == 0x10 ? 24 : (type == 0x11 || type == 0x40) ? 40 : 0;
    if (header != 0 && length >= header) {
      auto device_id = static_cast<std::uint16_t>(at[4] | (at[5] << 8));
      auto segment = static_cast<std::uint16_t>(at[16] | (at[17] << 8));
      std::uint64_t base = 0;
      std::memcpy(&base, at + 8, sizeof(base));

      detail::Unit* known = nullptr;
      for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
        if (detail::g_units[i].device_id == device_id && detail::g_units[i].segment == segment) {
          known = &detail::g_units[i];
        }
      }

      bool iotlb = (at[1] & (1u << 4)) != 0;
      bool ivhd_efr = (type == 0x11 || type == 0x40);
      if (known != nullptr) {
        bool had_efr = known->efr_sup;
        known->iotlb = known->iotlb || iotlb;
        known->efr_sup = known->efr_sup || ivhd_efr;
        if (!had_efr && known->efr_sup) {
          known->features = known->regs.read<std::uint64_t>(regs::EXTENDED_FEATURES);
          known->features_2 = known->regs.read<std::uint64_t>(regs::EXTENDED_FEATURES_2);
        }

        known->ranges.clear();
        std::size_t keep = 0;
        for (std::size_t i = 0; i < detail::g_ioapics.size(); ++i) {
          if (detail::g_ioapics[i].segment != known->segment) {
            detail::g_ioapics[keep++] = detail::g_ioapics[i];
          }
        }

        while (detail::g_ioapics.size() > keep) {
          detail::g_ioapics.pop_back();
        }
        detail::read_devices(*known, at + header, at + length);
      } else {
        detail::Unit& unit = detail::g_units[detail::g_unit_count];
        std::construct_at(&unit);
        unit.segment = segment;
        unit.device_id = device_id;
        unit.iotlb = iotlb;
        unit.efr_sup = ivhd_efr || detail::capability_says_efr(unit);
        detail::read_devices(unit, at + header, at + length);

        bool kept =
            drivers::pci::reserve(drivers::pci::Address::from_requester_id(segment, device_id))
                .has_value();
        if (kept && detail::bring_up(unit, memory::PhysicalAddress{base})) {
          ++detail::g_unit_count;
        } else {
          std::destroy_at(&unit);
        }
      }
    }

    at += length;
  }

  if (detail::g_unit_count == 0) {
    memory::heap::kfree(detail::g_units);
    detail::g_units = nullptr;
    utils::logger::warn("AMD-Vi: an IVRS table, but no unit that could be used\n");
    return false;
  }

  for (const std::uint8_t* at = bytes + IVRS_HEADER; end - at >= 4;) {
    auto length = static_cast<std::size_t>(at[2] | (at[3] << 8));
    if (length < 4 || static_cast<std::ptrdiff_t>(length) > end - at) [[unlikely]] {
      break;
    }

    if ((at[0] == 0x20 || at[0] == 0x21 || at[0] == 0x22) && length >= 32) {
      detail::read_memory_definition(at);
    }

    at += length;
  }

  bool wide = true;
  bool x2apic = hw::percpu::lapic().mode() == apic::ApicMode::x2APIC;
  bool all_invalidate_all = true;
  bool all_2048 = true;
  bool guest_tables = true;
  bool nesting = true;

  std::uint32_t pasid_bits = detail::MAX_PASID_BITS;
  std::uint32_t max_glx = 2;

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    const detail::Unit& unit = detail::g_units[i];
    wide = wide && (unit.features & regs::EFR_GUEST_APIC) != 0;
    x2apic = x2apic && (unit.features & regs::EFR_X2APIC) != 0;
    all_invalidate_all = all_invalidate_all && (unit.features & regs::EFR_INVALIDATE_ALL) != 0;
    all_2048 = all_2048 && ((unit.features_2 >> regs::EFR2_REMAP_SHIFT) & 3) == 1;
    guest_tables = guest_tables && (unit.features & regs::EFR_GUEST_TRANSLATION) != 0 &&
                   (unit.features & regs::EFR_GUEST_IO) != 0;
    nesting = nesting && (unit.features_2 & regs::EFR2_GCR3_IS_GPA) != 0 &&
              (unit.features & regs::EFR_INVALIDATE_ALL) != 0;
    pasid_bits =
        std::min(pasid_bits,
                 static_cast<std::uint32_t>((unit.features >> regs::EFR_PASMAX_SHIFT) & 0x1F) + 1);
    max_glx =
        std::min(max_glx, static_cast<std::uint32_t>((unit.features >> regs::EFR_GLX_SHIFT) & 3));
  }

  pasid_bits = std::min(pasid_bits, 9 * (max_glx + 1));
  detail::g_guest_tables = guest_tables;
  detail::g_nesting = guest_tables && nesting;
  detail::g_max_glx = static_cast<std::uint8_t>(max_glx);
  detail::g_gcr3_levels = static_cast<std::uint8_t>((pasid_bits + 8) / 9 - 1);
  detail::g_pasid_limit = guest_tables ? std::uint32_t{1} << pasid_bits : 0;

  detail::g_wide_entries = wide;
  detail::g_x2apic = wide && x2apic;
  detail::g_2048_entries = all_2048;
  detail::g_max_irt_length = all_2048 ? regs::MAX_IRT_LENGTH : regs::PLAIN_IRT_LENGTH;
  detail::g_first_irt_length = std::min<std::uint8_t>(detail::g_max_irt_length, wide ? 8 : 10);

  if (detail::g_wide_entries && all_invalidate_all) {
    std::array ops{
        patch::make_patch_op(&detail::write_irte_sc, &detail::write_irte_wide),
        patch::make_patch_op(&detail::move_irte_sc, &detail::move_irte_wide),
        patch::make_patch_op(&detail::clear_irte_sc, &detail::clear_irte_wide),
        patch::make_patch_op(&detail::invalidate_all_or_domain_sc, &detail::invalidate_all_fast),
    };

    (void)patch::StaticCallPatcher::patch(ops);
  } else if (detail::g_wide_entries) {
    std::array irte_ops{
        patch::make_patch_op(&detail::write_irte_sc, &detail::write_irte_wide),
        patch::make_patch_op(&detail::move_irte_sc, &detail::move_irte_wide),
        patch::make_patch_op(&detail::clear_irte_sc, &detail::clear_irte_wide),
    };

    (void)patch::StaticCallPatcher::patch(irte_ops);
  } else if (all_invalidate_all) {
    std::array inv_ops{
        patch::make_patch_op(&detail::invalidate_all_or_domain_sc, &detail::invalidate_all_fast),
    };

    (void)patch::StaticCallPatcher::patch(inv_ops);
  }

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    std::uint64_t control =
        unit.regs.read<std::uint64_t>(regs::CONTROL) &
        ~(regs::GUEST_APIC_ENABLE | regs::X2APIC_ENABLE | regs::REMAP_MODE_MASK |
          regs::GUEST_TRANSLATION_ENABLE | regs::GCR3_IS_GPA);
    unit.regs.write<std::uint64_t>(
        regs::CONTROL, control | (detail::g_wide_entries ? regs::GUEST_APIC_ENABLE : 0) |
                           (detail::g_x2apic ? regs::X2APIC_ENABLE : 0) |
                           (detail::g_2048_entries ? regs::REMAP_MODE_2048 : 0) |
                           (detail::g_guest_tables ? regs::GUEST_TRANSLATION_ENABLE : 0) |
                           (detail::g_nesting ? regs::GCR3_IS_GPA : 0));
  }

  utils::logger::info("AMD-Vi: up to {} interrupt remapping entries per device\n",
                      std::uint32_t{1} << detail::g_max_irt_length);
  if (detail::g_guest_tables) {
    utils::logger::info("AMD-Vi: guest translation, {} PASIDs{}\n", detail::g_pasid_limit,
                        detail::g_nesting ? ", nesting" : "");
  }

  status.units = static_cast<std::uint32_t>(detail::g_unit_count);
  status.dma_remapping = true;
  status.interrupt_remapping = true;
  status.x2apic_destinations = detail::g_x2apic;
  detail::g_iotlb = detail::g_unit_count != 0;
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::g_iotlb = detail::g_iotlb && (detail::g_units[i].iotlb ||
                                          detail::capability_says_iotlb(detail::g_units[i]));
  }

  status.passthrough = true;
  status.device_iotlb = detail::g_iotlb;
  status.msi_entries = std::uint32_t{1} << detail::g_max_irt_length;
  status.iova_limit = detail::g_empty->limit();
  status.first_stage = detail::g_guest_tables;
  status.pasid_limit = detail::g_pasid_limit;
  status.nested = detail::g_nesting;
  status.page_sizes = PAGE_SIZE_4K | PAGE_SIZE_2M | PAGE_SIZE_1G;
  return true;
}

std::span<const ReservedRegion> reserved() noexcept {
  return std::span{detail::g_reserved.data(), detail::g_reserved.size()};
}

bool enable_dma() noexcept {
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    auto control = unit.regs.read<std::uint64_t>(regs::CONTROL);
    unit.regs.write<std::uint64_t>(regs::CONTROL, control | regs::IOMMU_ENABLE);
    unit.enabled = true;

    bool ok;
    {
      detail::Guard guard{unit.lock};
      detail::invalidate_all_or_domain(unit, nullptr);
      ok = detail::wait(unit);
    }

    if (!ok) [[unlikely]] {
      for (std::size_t k = 0; k <= i; ++k) {
        detail::Unit& revert = detail::g_units[k];
        revert.enabled = false;
        auto cur = revert.regs.read<std::uint64_t>(regs::CONTROL);
        revert.regs.write<std::uint64_t>(regs::CONTROL, cur & ~regs::IOMMU_ENABLE);
      }

      return false;
    }
  }

  return true;
}

memory::vmm::IoPteFormat format(bool first_stage) noexcept {
  return first_stage ? memory::vmm::IoPteFormat::FirstStage : memory::vmm::IoPteFormat::AmdV1;
}

std::uint8_t levels(bool) noexcept { return regs::LEVELS; }
std::uint64_t iova_limit(bool first_stage) noexcept {
  return first_stage ? std::uint64_t{1} << 47 : detail::g_empty->limit();
}

bool coherent() noexcept { return true; }
std::uint32_t max_domains() noexcept { return 1u << 16; }
}  // namespace kernel::hw::iommu::amd
