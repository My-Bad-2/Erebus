module;

#include "hal/iommu/backend_macros.hpp"

module erebus.kernel;

import :base;
import std;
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

namespace kernel::hw::iommu::amd::detail {
namespace {
static_assert((regs::RING_ENTRIES & (regs::RING_ENTRIES - 1)) == 0);

void enqueue(Unit& unit, std::uint32_t d0, std::uint32_t d1, std::uint32_t d2,
             std::uint32_t d3) noexcept {
  std::uint64_t* slot = &unit.commands[unit.command_tail * 2];
  slot[0] = d0 | (std::uint64_t{d1} << 32);
  slot[1] = d2 | (std::uint64_t{d3} << 32);
  unit.command_tail = (unit.command_tail + 1) & (regs::RING_ENTRIES - 1);
}

void commit(const Unit& unit) noexcept {
  unit.regs.write<std::uint64_t>(regs::COMMAND_TAIL, std::uint64_t{unit.command_tail} << 4);
}
}  // namespace

void submit(Unit& unit, std::uint32_t d0, std::uint32_t d1, std::uint32_t d2,
            std::uint32_t d3) noexcept {
  if (unit.unwaited + 2 >= regs::RING_ENTRIES) [[unlikely]] {
    (void)wait(unit);
  }

  enqueue(unit, d0, d1, d2, d3);
  ++unit.unwaited;
}

bool wait(Unit& unit) noexcept {
  constexpr std::uint32_t COMPLETION_WAIT = 0x1u << 28;
  constexpr std::uint32_t STORE = 1u << 0;
  *unit.wait_word = 0;
  std::uint64_t at = unit.wait_word_phys.value();
  enqueue(unit, static_cast<std::uint32_t>(at) | STORE,
          static_cast<std::uint32_t>(at >> 32) | COMPLETION_WAIT, 1, 0);
  unit.unwaited = 0;
  commit(unit);

  if (!iommu::detail::spin_until([&] { return *unit.wait_word == 1; })) [[unlikely]] {
    utils::logger::error("AMD-Vi: a completion wait never completed; IOMMU caches may be stale\n");
    return false;
  }

  return true;
}

void invalidate_device(Unit& unit, std::uint16_t device) noexcept {
  submit(unit, device, 0x2u << 28, 0, 0);
}

void invalidate_device_iotlb(Unit& unit, Source source, const AttachOptions& options) noexcept {
  constexpr std::uint32_t INVALIDATE_IOTLB_PAGES = 0x4u << 28;
  constexpr std::uint32_t SIZE = 1u << 0;
  std::uint16_t device = source.requester_id;
  if (options.pasid == NO_PASID) {
    submit(unit, device | (std::uint32_t{options.ats_queue_depth} << 24),
           device | INVALIDATE_IOTLB_PAGES, 0xFFFFF000u | SIZE, 0x7FFFFFFFu);
  } else {
    constexpr std::uint32_t GUEST = 1u << 2;
    submit(unit,
           device | (((options.pasid >> 8) & 0xFFu) << 16) |
               (std::uint32_t{options.ats_queue_depth} << 24),
           device | ((options.pasid & 0xFFu) << 16) | INVALIDATE_IOTLB_PAGES,
           0xFFFFF000u | SIZE | GUEST, 0x7FFFFFFFu);
  }
}

void invalidate_interrupts(Unit& unit, std::uint16_t device) noexcept {
  submit(unit, device, 0x5u << 28, 0, 0);
}

void invalidate_domain(Unit& unit, std::uint16_t domain) noexcept {
  constexpr std::uint32_t SIZE = 1u << 0;
  constexpr std::uint32_t PDE = 1u << 1;
  submit(unit, 0, domain | (0x3u << 28), 0xFFFFF000u | SIZE | PDE, 0x7FFFFFFFu);
}

void invalidate_pasid(Unit& unit, std::uint16_t domain, std::uint32_t pasid) noexcept {
  constexpr std::uint32_t SIZE = 1u << 0;
  constexpr std::uint32_t PDE = 1u << 1;
  constexpr std::uint32_t GUEST = 1u << 2;
  submit(unit, pasid, domain | (0x3u << 28), 0xFFFFF000u | SIZE | PDE | GUEST, 0x7FFFFFFFu);
}

void invalidate_page(Unit& unit, std::uint16_t domain, std::uint64_t iova, std::uint32_t pasid,
                     bool guest) noexcept {
  constexpr std::uint32_t PDE = 1u << 1;
  constexpr std::uint32_t GUEST = 1u << 2;
  auto d2 = (static_cast<std::uint32_t>(iova) & 0xFFFFF000) | PDE | (guest ? GUEST : 0);
  submit(unit, guest ? pasid : 0, domain | (0x3u << 28), d2,
         static_cast<std::uint32_t>(iova >> 32));
}

void invalidate_range(Unit& unit, std::uint16_t domain, std::uint64_t base, std::uint64_t pages,
                      std::uint32_t pasid, bool guest) noexcept {
  constexpr std::uint64_t SIZE = 1ul << 0;
  constexpr std::uint32_t PDE = 1u << 1;
  constexpr std::uint32_t GUEST = 1u << 2;
  std::uint32_t d0 = guest ? pasid : 0;
  std::uint32_t d1 = domain | (0x3u << 28);
  std::uint32_t extra = PDE | (guest ? GUEST : 0);

  std::uint64_t cur = base;
  std::uint64_t rem = pages;
  while (rem != 0) {
    auto page_align = static_cast<std::uint32_t>(std::countr_zero(cur >> memory::PAGE_SHIFT_4KB));
    std::uint32_t size_bits = static_cast<std::uint32_t>(std::bit_width(rem) - 1);
    std::uint32_t am = std::min(page_align, size_bits);
    std::uint64_t step = std::uint64_t{1} << am;
    auto encoded =
        (cur & ~0xFFFul) | (am == 0 ? 0 : (((step >> 1) - 1) << memory::PAGE_SHIFT_4KB) | SIZE);
    submit(unit, d0, d1, static_cast<std::uint32_t>(encoded) | extra,
           static_cast<std::uint32_t>(encoded >> 32));
    cur += step << memory::PAGE_SHIFT_4KB;
    rem -= step;
  }
}

void invalidate_all_fast(Unit& unit, const Domain*) noexcept { submit(unit, 0, 0x8u << 28, 0, 0); }

void invalidate_all_or_domain_fallback(Unit& unit, const Domain* domain) noexcept {
  if ((unit.features & regs::EFR_INVALIDATE_ALL) != 0) {
    submit(unit, 0, 0x8u << 28, 0, 0);
    return;
  }

  if (domain != nullptr) {
    invalidate_domain(unit, domain->id);
    for (const Attachment& attachment : domain->attached) {
      if (covers(unit, attachment.source)) {
        invalidate_device(unit, attachment.source.requester_id);
        if (attachment.options.nested) {
          invalidate_domain(unit, attachment.tag);
        }
      }
    }
  }
}

void invalidate_everywhere(std::uint16_t segment, std::uint16_t device, bool interrupts) noexcept {
  for (std::size_t i = 0; i < g_unit_count; ++i) {
    Unit& unit = g_units[i];
    if (unit.segment != segment || !unit.enabled) {
      continue;
    }

    Guard guard{unit.lock};
    invalidate_device(unit, device);
    if (interrupts) {
      invalidate_interrupts(unit, device);
    }

    (void)wait(unit);
  }
}
}  // namespace kernel::hw::iommu::amd::detail
