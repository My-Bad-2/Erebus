#include "internal.hpp"
#include "utils/logger.hpp"

namespace kernel::hw::iommu::amd::detail {
namespace {
void push(Unit& unit, const std::uint32_t d0, const std::uint32_t d1, const std::uint32_t d2,
          const std::uint32_t d3) noexcept {
  std::uint64_t* const slot = &unit.commands[unit.command_tail * 2];
  slot[0] = d0 | (std::uint64_t{d1} << 32);
  slot[1] = d2 | (std::uint64_t{d3} << 32);
  unit.command_tail = (unit.command_tail + 1) % regs::RING_ENTRIES;
  unit.regs.write<std::uint64_t>(regs::COMMAND_TAIL, std::uint64_t{unit.command_tail} << 4);
}
}  // namespace

void submit(Unit& unit, const std::uint32_t d0, const std::uint32_t d1, const std::uint32_t d2,
            const std::uint32_t d3) noexcept {
  if (unit.unwaited + 2 >= regs::RING_ENTRIES) {
    (void)wait(unit);
  }

  push(unit, d0, d1, d2, d3);
  ++unit.unwaited;
}

bool wait(Unit& unit) noexcept {
  constexpr std::uint32_t COMPLETION_WAIT = 0x1u << 28;
  constexpr std::uint32_t STORE = 1u << 0;
  *unit.wait_word = 0;
  const std::uint64_t at = phys_of(unit.wait_word).value();
  push(unit, static_cast<std::uint32_t>(at) | STORE,
       static_cast<std::uint32_t>(at >> 32) | COMPLETION_WAIT, 1, 0);
  unit.unwaited = 0;

  if (!iommu::detail::spin_until([&] { return *unit.wait_word == 1; })) [[unlikely]] {
    utils::logger::error("AMD-Vi: a completion wait never completed; IOMMU caches may be stale\n");
    return false;
  }

  return true;
}

void invalidate_device(Unit& unit, const std::uint16_t device) noexcept {
  submit(unit, device, 0x2u << 28, 0, 0);
}

void invalidate_device_iotlb(Unit& unit, const Source source,
                             const AttachOptions& options) noexcept {
  constexpr std::uint32_t INVALIDATE_IOTLB_PAGES = 0x4u << 28;
  constexpr std::uint32_t SIZE = 1u << 0;
  const std::uint16_t device = source.requester_id;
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

void invalidate_interrupts(Unit& unit, const std::uint16_t device) noexcept {
  submit(unit, device, 0x5u << 28, 0, 0);
}

void invalidate_domain(Unit& unit, const std::uint16_t domain) noexcept {
  constexpr std::uint32_t SIZE = 1u << 0;
  constexpr std::uint32_t PDE = 1u << 1;
  submit(unit, 0, domain | (0x3u << 28), 0xFFFFF000u | SIZE | PDE, 0x7FFFFFFFu);
}

void invalidate_pasid(Unit& unit, const std::uint16_t domain, const std::uint32_t pasid) noexcept {
  constexpr std::uint32_t SIZE = 1u << 0;
  constexpr std::uint32_t PDE = 1u << 1;
  constexpr std::uint32_t GUEST = 1u << 2;
  submit(unit, pasid, domain | (0x3u << 28), 0xFFFFF000u | SIZE | PDE | GUEST, 0x7FFFFFFFu);
}

void invalidate_page(Unit& unit, std::uint16_t domain, std::uint64_t iova, std::uint32_t pasid,
                     bool guest) noexcept {
  constexpr std::uint32_t PDE = 1u << 1;
  constexpr std::uint32_t GUEST = 1u << 2;
  const auto d2 = (static_cast<std::uint32_t>(iova) & 0xFFFFF000) | PDE | (guest ? GUEST : 0);
  submit(unit, guest ? pasid : 0, domain | (0x3u << 28), d2,
         static_cast<std::uint32_t>(iova >> 32));
}

void invalidate_all_fast(Unit& unit, const Domain*) noexcept { submit(unit, 0, 0x8u << 28, 0, 0); }

void invalidate_all_or_domain_fallback(Unit& unit, const Domain* const domain) noexcept {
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

void invalidate_everywhere(const std::uint16_t segment, const std::uint16_t device,
                           const bool interrupts) noexcept {
  for (std::size_t i = 0; i < g_unit_count; ++i) {
    Unit& unit = g_units[i];
    if (unit.segment != segment || !unit.enabled) {
      continue;
    }

    const Guard guard{unit.lock};
    invalidate_device(unit, device);
    if (interrupts) {
      invalidate_interrupts(unit, device);
    }

    (void)wait(unit);
  }
}
}  // namespace kernel::hw::iommu::amd::detail
