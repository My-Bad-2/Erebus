module;

#include <uacpi/acpi.h>

#include <macros/static_call.hpp>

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
Unit* g_units = nullptr;
std::uint64_t* g_wait_page = nullptr;
std::size_t g_unit_count = 0;
klib::Vector<ReservedRegion> g_reserved{};

std::uint8_t g_levels = 0;
bool g_coherent = true;
bool g_extended_ids = false;
bool g_device_tlb = false;
std::uint32_t g_max_domains = 0;
bool g_scalable = false;
bool g_first_stage = false;
bool g_first_stages = false;
bool g_nested = false;
bool g_passthrough = false;
bool g_needs_after_map = false;
std::uint32_t g_pasid_limit = 0;
std::uint8_t g_pasid_dir_pdts = 0;
std::size_t g_pasid_dir_entries = 128;
std::uint8_t g_pasid_dir_order = 0;
std::uint64_t g_iova_limit = 0;

DEFINE_STATIC_CALL_NOP(flush_unit_mem);
DEFINE_STATIC_CALL_NOP(sync_write_buffer);
DEFINE_STATIC_CALL(attach_unit, attach_legacy_impl);
DEFINE_STATIC_CALL(detach_unit, detach_legacy_impl);

bool set_enable(const Unit& unit, std::uint32_t bit, bool on) noexcept {
  std::uint32_t enables = unit.regs.read<std::uint32_t>(regs::GSTS) & regs::ENABLES;
  unit.regs.write<std::uint32_t>(regs::GCMD, on ? enables | bit : enables & ~bit);
  return iommu::detail::spin_until(
      [&] { return ((unit.regs.read<std::uint32_t>(regs::GSTS) & bit) != 0) == on; });
}

bool latch(const Unit& unit, std::uint32_t bit) noexcept {
  std::uint32_t enables = unit.regs.read<std::uint32_t>(regs::GSTS) & regs::ENABLES;
  unit.regs.write<std::uint32_t>(regs::GCMD, enables | bit);
  return iommu::detail::spin_until(
      [&] { return (unit.regs.read<std::uint32_t>(regs::GSTS) & bit) != 0; });
}
}  // namespace detail

namespace {
[[nodiscard]] bool take_over(detail::Unit& unit, memory::PhysicalAddress registers,
                             std::uint8_t drhd_size) noexcept {
  std::uint8_t clamped_size = std::min<std::uint8_t>(drhd_size, 12);
  std::size_t reg_bytes = std::max(regs::MIN_REGISTER_BYTES, memory::PAGE_SIZE << clamped_size);

  auto mapped = memory::vmm::map_device_registers(registers, reg_bytes);
  if (!mapped) [[unlikely]] {
    utils::logger::error("VT-d: cannot map the unit at {}\n", registers);
    return false;
  }

  unit.regs = MmioResource{*mapped};
  unit.caps = {
      .cap = unit.regs.read<std::uint64_t>(regs::CAP),
      .ecap = unit.regs.read<std::uint64_t>(regs::ECAP),
  };

  if (!unit.caps.queued()) {
    utils::logger::warn("VT-d: the unit at {} has no invalidation queue; leaving it alone\n",
                        registers);
    return false;
  }

  std::size_t fro_end =
      unit.caps.fault_records() + std::size_t{unit.caps.fault_record_count()} * 16;
  std::size_t iro_end = unit.caps.iotlb_offset() + 16;
  std::size_t needed =
      klib::maths::align_up(std::max({reg_bytes, fro_end, iro_end}), memory::PAGE_SIZE);
  if (needed > reg_bytes) {
    if (auto grown = memory::vmm::map_device_registers(registers, needed)) {
      unit.regs = MmioResource{*grown};
    } else {
      utils::logger::error("VT-d: cannot map full register block ({} bytes) at {}\n", needed,
                           registers);
      return false;
    }
  }

  std::uint32_t enabled = unit.regs.read<std::uint32_t>(regs::GSTS);
  if (((enabled & regs::TE) != 0 && !detail::set_enable(unit, regs::TE, false)) ||
      ((enabled & regs::IRE) != 0 && !detail::set_enable(unit, regs::IRE, false)) ||
      ((enabled & regs::QIE) != 0 && !detail::set_enable(unit, regs::QIE, false))) [[unlikely]] {
    utils::logger::error("VT-d: the unit at {} does not let go of what the firmware set up\n",
                         registers);
    return false;
  }

  if ((unit.regs.read<std::uint32_t>(regs::PMEN) & regs::PMEN_EPM) != 0) {
    unit.regs.write<std::uint32_t>(regs::PMEN, 0);
    (void)iommu::detail::spin_until(
        [&] { return (unit.regs.read<std::uint32_t>(regs::PMEN) & regs::PMEN_PRS) == 0; });
  }

  unit.regs.write<std::uint32_t>(regs::FECTL, regs::FECTL_IM);
  unit.regs.write<std::uint32_t>(regs::FSTS, regs::FSTS_PFO | regs::FSTS_QI_ERRORS);
  return true;
}

[[nodiscard]] bool start(detail::Unit& unit) noexcept {
  unit.root = detail::new_table();
  unit.queue = detail::new_table();
  if (unit.root == nullptr || unit.queue == nullptr || detail::g_wait_page == nullptr)
      [[unlikely]] {
    utils::logger::error("VT-d: no memory for the tables of unit {}\n", detail::index_of(unit));
    return false;
  }

  constexpr std::uint64_t SCALABLE_TABLES = 1u << 10;
  detail::flush(unit, unit.root, memory::PAGE_SIZE);
  unit.regs.write<std::uint64_t>(regs::RTADDR, detail::phys_of(unit.root).value() |
                                                   (detail::g_scalable ? SCALABLE_TABLES : 0));
  if (!detail::latch(unit, regs::SRTP)) [[unlikely]] {
    return false;
  }

  auto* word = reinterpret_cast<std::uint32_t*>(
      &detail::g_wait_page[detail::index_of(unit) * iommu::detail::WORDS_PER_LINE]);
  unit.wait_word = word;
  unit.wait_word_phys = detail::phys_of(word);

  constexpr std::uint64_t WIDE_DESCRIPTORS = 1u << 11;
  unit.wide = detail::g_scalable;
  unit.tail = 0;
  unit.unwaited = 0;
  unit.regs.write<std::uint64_t>(regs::IQT, 0);
  unit.regs.write<std::uint64_t>(
      regs::IQA, detail::phys_of(unit.queue).value() | (unit.wide ? WIDE_DESCRIPTORS : 0));
  if (!detail::set_enable(unit, regs::QIE, true)) [[unlikely]] {
    return false;
  }

  detail::Guard guard{unit.lock};
  detail::invalidate_context_global(unit);
  if (detail::g_scalable) {
    detail::invalidate_pasid_entries(unit);
  }

  detail::invalidate_iotlb_global(unit);
  return detail::wait(unit);
}
}  // namespace

bool initialize(Status& status) noexcept {
  auto table = drivers::acpi::Table::find<"DMAR">();
  if (!table) {
    return false;
  }

  auto dmar = table->as<acpi_dmar>();
  if (!dmar) [[unlikely]] {
    utils::logger::error("VT-d: malformed DMAR table\n");
    return false;
  }

  const auto* bytes = reinterpret_cast<const std::uint8_t*>(*dmar);
  const std::uint8_t* end = bytes + table->length();
  bool platform_remaps = ((*dmar)->flags & ACPI_DMAR_INTR_REMAP) != 0;

  std::size_t drhd_count = 0;
  for (const std::uint8_t* at = bytes + sizeof(acpi_dmar);
       end - at >= static_cast<std::ptrdiff_t>(sizeof(acpi_dmar_entry_hdr));) {
    const auto* header = reinterpret_cast<const acpi_dmar_entry_hdr*>(at);
    if (header->length < sizeof(acpi_dmar_entry_hdr) || header->length > end - at) [[unlikely]] {
      break;
    }

    if (header->type == ACPI_DMAR_ENTRY_TYPE_DRHD && header->length >= sizeof(acpi_dmar_drhd)) {
      ++drhd_count;
    }

    at += header->length;
  }

  if (drhd_count == 0) {
    utils::logger::warn("VT-d: a DMAR table, but no unit that could be used\n");
    return false;
  }

  auto* units = static_cast<detail::Unit*>(
      memory::heap::kmalloc(drhd_count * sizeof(detail::Unit), alignof(detail::Unit)));
  if (units == nullptr) [[unlikely]] {
    utils::logger::error("VT-d: no memory for {} unit(s)\n", drhd_count);
    return false;
  }

  detail::g_units = units;
  detail::g_unit_count = 0;

  for (const std::uint8_t* at = bytes + sizeof(acpi_dmar);
       end - at >= static_cast<std::ptrdiff_t>(sizeof(acpi_dmar_entry_hdr));) {
    const auto* header = reinterpret_cast<const acpi_dmar_entry_hdr*>(at);
    if (header->length < sizeof(acpi_dmar_entry_hdr) || header->length > end - at) [[unlikely]] {
      break;
    }

    const std::uint8_t* entry_end = at + header->length;
    if (header->type == ACPI_DMAR_ENTRY_TYPE_DRHD && header->length >= sizeof(acpi_dmar_drhd)) {
      const auto* drhd = reinterpret_cast<const acpi_dmar_drhd*>(at);
      detail::Unit& unit = detail::g_units[detail::g_unit_count];
      std::construct_at(&unit);
      unit.segment = drhd->segment;
      unit.include_all = (drhd->flags & ACPI_INCLUDE_PCI_ALL) != 0;
      detail::add_scopes(unit, *drhd, entry_end);
      if (take_over(unit, memory::PhysicalAddress{drhd->address}, drhd->size)) {
        ++detail::g_unit_count;
      } else {
        std::destroy_at(&unit);
      }
    } else if (header->type == ACPI_DMAR_ENTRY_TYPE_RMRR &&
               header->length >= sizeof(acpi_dmar_rmrr)) {
      detail::add_reserved(*reinterpret_cast<const acpi_dmar_rmrr*>(at), entry_end);
    }

    at = entry_end;
  }

  if (detail::g_unit_count == 0) {
    memory::heap::kfree(detail::g_units);
    detail::g_units = nullptr;
    utils::logger::warn("VT-d: a DMAR table, but no unit that could be used\n");
    return false;
  }

  std::uint32_t sagaw = 0x1F;
  std::uint32_t sllps = 0xF;
  std::uint32_t mgaw = 64;
  bool remaps = platform_remaps;
  bool extended = hw::percpu::lapic().mode() == apic::ApicMode::x2APIC;
  detail::g_max_domains = 1u << 16;
  bool scalable = true;
  bool second_stage = true;
  bool first_stage = true;
  bool nests = true;
  bool passthrough = true;
  bool coherent = true;
  bool scalable_coherent = true;
  bool any_rwbf = false;
  bool any_cm = false;
  std::uint32_t pasid_bits = regs::MAX_PASID_BITS;

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    const Caps& caps = detail::g_units[i].caps;
    sagaw &= caps.sagaw();
    sllps &= caps.sllps();
    mgaw = std::min(mgaw, caps.mgaw());
    remaps = remaps && caps.remaps_interrupts();
    extended = extended && caps.extended_ids();
    detail::g_device_tlb = (i == 0 || detail::g_device_tlb) && caps.device_tlb();
    coherent = coherent && caps.coherent();
    detail::g_max_domains = std::min(detail::g_max_domains, caps.domains());
    scalable = scalable && caps.scalable();
    second_stage = second_stage && caps.second_stage();
    first_stage = first_stage && caps.first_stage();
    nests = nests && caps.nests();
    passthrough = passthrough && caps.passthrough();
    scalable_coherent = scalable_coherent && caps.scalable_coherent();
    any_rwbf = any_rwbf || caps.rwbf();
    any_cm = any_cm || caps.caching_mode();
    pasid_bits = std::min(pasid_bits, caps.pasid_bits());
  }

  detail::g_scalable = scalable && (second_stage || first_stage);
  detail::g_first_stage = detail::g_scalable && !second_stage;
  detail::g_first_stages = detail::g_scalable && first_stage;
  detail::g_nested = detail::g_scalable && second_stage && first_stage && nests;
  detail::g_passthrough = passthrough;
  detail::g_pasid_limit = detail::g_scalable && pasid_bits != 0 ? 1u << pasid_bits : 0;
  std::uint8_t pdts =
      pasid_bits > 13 ? static_cast<std::uint8_t>(std::min(pasid_bits - 13, 7u)) : 0;
  detail::g_pasid_dir_pdts = pdts;
  detail::g_pasid_dir_entries = std::size_t{128} << pdts;
  detail::g_pasid_dir_order = pdts > 2 ? static_cast<std::uint8_t>(pdts - 2) : 0;
  detail::g_coherent = detail::g_scalable ? scalable_coherent : coherent;
  detail::g_needs_after_map = any_rwbf || any_cm;

  bool all_coherent = true;
  bool any_coherent = false;
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::Unit& unit = detail::g_units[i];
    unit.coherent_walks = detail::g_scalable ? unit.caps.scalable_coherent() : unit.caps.coherent();
    all_coherent = all_coherent && unit.coherent_walks;
    any_coherent = any_coherent || unit.coherent_walks;
  }

  std::array mode_ops{
      all_coherent ? patch::make_nop_op(&detail::flush_unit_mem)
                   : (any_coherent ? patch::make_patch_op(&detail::flush_unit_mem,
                                                          &detail::flush_unit_mem_per_unit)
                                   : patch::make_patch_op(&detail::flush_unit_mem,
                                                          &detail::flush_unit_mem_noncoherent)),
      any_rwbf ? patch::make_patch_op(&detail::sync_write_buffer, &detail::sync_write_buffer_impl)
               : patch::make_nop_op(&detail::sync_write_buffer),
      detail::g_scalable ? patch::make_patch_op(&detail::attach_unit, &detail::attach_scalable_impl)
                         : patch::make_patch_op(&detail::attach_unit, &detail::attach_legacy_impl),
      detail::g_scalable ? patch::make_patch_op(&detail::detach_unit, &detail::detach_scalable_impl)
                         : patch::make_patch_op(&detail::detach_unit, &detail::detach_legacy_impl),
      detail::g_scalable ? patch::make_patch_op(&detail::qi_enqueue_sc, &detail::qi_enqueue_32)
                         : patch::make_patch_op(&detail::qi_enqueue_sc, &detail::qi_enqueue_16),
      detail::g_scalable ? patch::make_patch_op(&detail::qi_commit_sc, &detail::qi_commit_32)
                         : patch::make_patch_op(&detail::qi_commit_sc, &detail::qi_commit_16),
  };

  (void)patch::StaticCallPatcher::patch(mode_ops);

  constexpr std::uint32_t SAGAW_39 = 1u << 1;
  constexpr std::uint32_t SAGAW_48 = 1u << 2;
  constexpr std::uint32_t SAGAW_57 = 1u << 3;

  detail::g_levels = detail::g_first_stage     ? 4
                     : (sagaw & SAGAW_57) != 0 ? 5
                     : (sagaw & SAGAW_48) != 0 ? 4
                     : (sagaw & SAGAW_39) != 0 ? 3
                                               : 0;
  detail::g_extended_ids = extended;

  std::size_t wait_pages = klib::maths::div_round_up(detail::g_unit_count * 64, memory::PAGE_SIZE);
  auto wait_order =
      wait_pages <= 1 ? std::uint8_t{0} : static_cast<std::uint8_t>(std::bit_width(wait_pages - 1));
  detail::g_wait_page = detail::new_table(wait_order);
  if (detail::g_wait_page == nullptr) [[unlikely]] {
    utils::logger::error("VT-d: no memory for the wait words\n");
    return false;
  }

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (!start(detail::g_units[i])) [[unlikely]] {
      utils::logger::error("VT-d: unit {} does not start; leaving VT-d off\n", i);
      for (std::size_t k = 0; k <= i; ++k) {
        (void)detail::set_enable(detail::g_units[k], regs::QIE, false);
      }

      return false;
    }
  }

  if (detail::g_scalable) {
    utils::logger::info("VT-d: scalable mode, {}-stage tables, {} PASIDs{}\n",
                        detail::g_first_stage ? "first" : "second", detail::g_pasid_limit,
                        detail::g_nested ? ", nesting" : "");
  }

  if (remaps) {
    for (std::size_t i = 0; i < detail::g_unit_count && remaps; ++i) {
      remaps = detail::enable_interrupt_remapping(detail::g_units[i], extended);
    }

    if (!remaps) [[unlikely]] {
      utils::logger::error("VT-d: interrupt remapping did not come up; interrupts stay direct\n");
      std::size_t wait_pages =
          klib::maths::div_round_up(detail::g_unit_count * 64, memory::PAGE_SIZE);
      auto wait_order = wait_pages <= 1 ? std::uint8_t{0}
                                        : static_cast<std::uint8_t>(std::bit_width(wait_pages - 1));
      detail::g_wait_page = detail::new_table(wait_order);
      if (detail::g_wait_page == nullptr) [[unlikely]] {
        utils::logger::error("VT-d: no memory for the wait words\n");
        return false;
      }

      for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
        (void)detail::set_enable(detail::g_units[i], regs::IRE, false);
      }
    } else {
      utils::logger::info("VT-d: {} interrupt remapping entries per unit\n",
                          detail::g_units[0].irt_entries);
    }
  }

  status.units = static_cast<std::uint32_t>(detail::g_unit_count);
  status.interrupt_remapping = remaps;
  if (remaps) {
    status.msi_entries = detail::g_units[0].irt_entries;
    for (std::size_t i = 1; i < detail::g_unit_count; ++i) {
      status.msi_entries = std::min(status.msi_entries, detail::g_units[i].irt_entries);
    }
  }

  status.x2apic_destinations = remaps && extended;
  status.dma_remapping = detail::g_levels != 0;
  status.device_iotlb = status.dma_remapping && detail::g_device_tlb;
  status.pasid_limit = status.dma_remapping ? detail::g_pasid_limit : 0;
  status.nested = status.dma_remapping && detail::g_nested;
  status.first_stage = status.dma_remapping && detail::g_first_stages;
  status.passthrough = status.dma_remapping && detail::g_passthrough;
  status.page_sizes =
      PAGE_SIZE_4K | ((sllps & 1) ? PAGE_SIZE_2M : 0) | ((sllps & 2) ? PAGE_SIZE_1G : 0);

  detail::g_iova_limit = detail::g_levels == 0 ? 0
                         : detail::g_first_stage
                             ? std::uint64_t{1} << 47
                             : std::min(std::uint64_t{1} << (12 + 9 * detail::g_levels),
                                        mgaw >= 64 ? ~0ul : std::uint64_t{1} << mgaw);
  status.iova_limit = detail::g_iova_limit;
  return true;
}

std::span<const ReservedRegion> reserved() noexcept {
  return std::span{detail::g_reserved.data(), detail::g_reserved.size()};
}

bool enable_dma() noexcept {
  std::size_t wait_pages = klib::maths::div_round_up(detail::g_unit_count * 64, memory::PAGE_SIZE);
  auto wait_order =
      wait_pages <= 1 ? std::uint8_t{0} : static_cast<std::uint8_t>(std::bit_width(wait_pages - 1));
  detail::g_wait_page = detail::new_table(wait_order);
  if (detail::g_wait_page == nullptr) [[unlikely]] {
    utils::logger::error("VT-d: no memory for the wait words\n");
    return false;
  }

  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    detail::flush_write_buffer(detail::g_units[i]);
    if (!detail::set_enable(detail::g_units[i], regs::TE, true)) [[unlikely]] {
      utils::logger::error("VT-d: unit {} does not turn translation on\n", i);
      for (std::size_t k = 0; k <= i; ++k) {
        (void)detail::set_enable(detail::g_units[k], regs::TE, false);
      }

      return false;
    }
  }

  return true;
}

bool needs_after_map() noexcept { return detail::g_needs_after_map; }
memory::vmm::IoPteFormat format(bool first_stage) noexcept {
  return first_stage || detail::g_first_stage ? memory::vmm::IoPteFormat::FirstStage
                                              : memory::vmm::IoPteFormat::IntelSecondLevel;
}

std::uint8_t levels(bool first_stage) noexcept { return first_stage ? 4 : detail::g_levels; }
std::uint64_t iova_limit(bool first_stage) noexcept {
  return first_stage ? std::uint64_t{1} << 47 : detail::g_iova_limit;
}

bool coherent() noexcept { return detail::g_coherent; }
std::uint32_t max_domains() noexcept { return detail::g_max_domains; }
}  // namespace kernel::hw::iommu::vtd
