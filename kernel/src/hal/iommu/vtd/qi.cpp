#include "internal.hpp"
#include "utils/logger.hpp"

namespace kernel::hw::iommu::vtd::detail {
namespace {
[[nodiscard]] std::uint32_t queue_entries(const Unit& unit) noexcept {
  return regs::QUEUE_BYTES / (unit.wide ? 32 : 16);
}

void push(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept {
  const std::uint32_t words = unit.wide ? 4 : 2;
  std::uint64_t* slot = &unit.queue[std::size_t{unit.tail} * words];
  slot[0] = low;
  slot[1] = high;
  if (unit.wide) {
    slot[2] = 0;
    slot[3] = 0;
  }

  flush(unit, slot, words * sizeof(std::uint64_t));
  unit.tail = (unit.tail + 1) % queue_entries(unit);
  unit.regs.write<std::uint64_t>(regs::IQT,
                                 std::uint64_t{unit.tail} * words * sizeof(std::uint64_t));
}

void submit(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept {
  if (unit.unwaited + 2 >= queue_entries(unit)) {
    (void)wait(unit);
  }

  push(unit, low, high);
  ++unit.unwaited;
}

[[nodiscard]] std::uint64_t throttle_id(const Unit& unit, std::uint64_t rid) noexcept {
  return unit.caps.throttles_device_tlb() ? ((rid & 0xF) << 12) | ((rid >> 4) << 52) : 0;
}
}  // namespace

void flush_unit_mem_noncoherent(const Unit&, const void* at, std::size_t bytes) noexcept {
  cache_flush_range(at, bytes);
}

void flush_unit_mem_per_unit(const Unit& unit, const void* at, const std::size_t bytes) noexcept {
  if (!unit.coherent_walks) {
    cache_flush_range(at, bytes);
  }
}

void sync_write_buffer_impl(const Unit& unit) noexcept {
  if (unit.caps.rwbf()) {
    const std::uint32_t enables = unit.regs.read<std::uint32_t>(regs::GSTS) & regs::ENABLES;
    unit.regs.write<std::uint32_t>(regs::GCMD, enables | regs::WBF);
    (void)iommu::detail::spin_until(
        [&] { return (unit.regs.read<std::uint32_t>(regs::GSTS) & regs::WBF) == 0; });
  }
}

bool wait(Unit& unit) noexcept {
  *unit.wait_word = 0;
  constexpr std::uint64_t WAIT = 0x5;
  constexpr std::uint64_t STATUS_WRITE = 1u << 5;
  constexpr std::uint64_t FENCE = 1u << 6;  // FN: order wait after prior invalidation descriptors.
  push(unit, WAIT | STATUS_WRITE | FENCE | (std::uint64_t{1} << 32), unit.wait_word_phys.value());
  unit.unwaited = 0;

  const bool done = iommu::detail::spin_until([&] {
    return *unit.wait_word == 1 ||
           (unit.regs.read<std::uint32_t>(regs::FSTS) & regs::FSTS_QI_ERRORS) != 0;
  });

  if (const std::uint32_t errors = unit.regs.read<std::uint32_t>(regs::FSTS) & regs::FSTS_QI_ERRORS;
      errors != 0 || !done) [[unlikely]] {
    utils::logger::error("VT-d: invalidation failed (status {:#x}); IOMMU caches may be stale\n",
                         errors);
    if (errors != 0) {
      unit.regs.write<std::uint32_t>(regs::FSTS, errors);
    }

    return false;
  }

  return true;
}

void invalidate_context_global(Unit& unit) noexcept { submit(unit, 0x1 | (1u << 4), 0); }
void invalidate_context_device(Unit& unit, std::uint16_t domain, std::uint16_t source) noexcept {
  submit(unit, 0x1 | (3u << 4) | (std::uint64_t{domain} << 16) | (std::uint64_t{source} << 32), 0);
}

void invalidate_iotlb_global(Unit& unit) noexcept {
  submit(unit, 0x2 | (1u << 4) | unit.caps.drain(), 0);
}

void invalidate_iotlb_domain(Unit& unit, std::uint16_t domain) noexcept {
  submit(unit, 0x2 | (2u << 4) | unit.caps.drain() | (std::uint64_t{domain} << 16), 0);
}

void invalidate_iotlb_page(Unit& unit, std::uint16_t domain, std::uint64_t addr,
                           std::uint8_t am) noexcept {
  submit(unit, 0x2 | (3u << 4) | unit.caps.drain() | (std::uint64_t{domain} << 16),
         (addr & ~std::uint64_t{0xFFF}) | (am & 0x3Fu));
}

void invalidate_device_tlb(Unit& unit, Source source, const AttachOptions& options) noexcept {
  const std::uint64_t rid = source.requester_id;
  if (options.pasid == NO_PASID) {
    constexpr std::uint64_t EVERYTHING = 0x7FFF'FFFF'FFFF'F000ul | 1;
    submit(unit,
           0x3 | (std::uint64_t{options.ats_queue_depth & 0x1Fu} << 16) | (rid << 32) |
               throttle_id(unit, rid),
           EVERYTHING);
  } else {
    constexpr std::uint64_t EVERYTHING = 0x7FFF'FFFF'FFFF'F000ul | (1u << 11);
    submit(unit,
           0x8 | (std::uint64_t{options.ats_queue_depth & 0x1Fu} << 4) | (rid << 16) |
               (std::uint64_t{options.pasid & 0xFFFFFu} << 32) | throttle_id(unit, rid),
           EVERYTHING);
  }
}

void invalidate_device_tlb_range(Unit& unit, Source source, const AttachOptions& options,
                                 std::uint64_t addr, std::uint8_t am) noexcept {
  const std::uint64_t pages = std::uint64_t{1} << am;
  const std::uint64_t aligned = addr & ~((pages << 12) - 1);
  const std::uint64_t mask = (pages - 1) << 12;
  const std::uint64_t rid = source.requester_id;
  const std::uint64_t encoded =
      am == 0 ? (aligned & ~std::uint64_t{0xFFF})
              : ((aligned & ~std::uint64_t{0xFFF}) | ((mask >> 1) & 0xFFFF'FFFF'FFFF'F000ull) | 1);
  if (options.pasid == NO_PASID) {
    submit(unit,
           0x3 | (std::uint64_t{options.ats_queue_depth & 0x1Fu} << 16) | (rid << 32) |
               throttle_id(unit, rid),
           encoded);
  } else {
    const std::uint64_t s = am == 0 ? 0 : (std::uint64_t{1} << 11);
    submit(unit,
           0x8 | (std::uint64_t{options.ats_queue_depth & 0x1Fu} << 4) | (rid << 16) |
               (std::uint64_t{options.pasid & 0xFFFFFu} << 32) | throttle_id(unit, rid),
           (encoded & ~std::uint64_t{1}) | s);
  }
}

void invalidate_interrupts(Unit& unit) noexcept { submit(unit, 0x4, 0); }
void invalidate_interrupt(Unit& unit, std::uint32_t index) noexcept {
  submit(unit, 0x4 | (1u << 4) | (std::uint64_t{index} << 32), 0);
}

void invalidate_pasid_entry(Unit& unit, std::uint16_t domain, std::uint32_t pasid) noexcept {
  submit(unit, 0x7 | (1u << 4) | (std::uint64_t{domain} << 16) | (std::uint64_t{pasid} << 32), 0);
}

void invalidate_pasid_entries(Unit& unit) noexcept { submit(unit, 0x7 | (3u << 4), 0); }
void invalidate_pasid_iotlb(Unit& unit, std::uint16_t domain, std::uint32_t pasid) noexcept {
  submit(unit, 0x6 | (2u << 4) | (std::uint64_t{domain} << 16) | (std::uint64_t{pasid} << 32), 0);
}

void invalidate_pasid_iotlb_page(Unit& unit, std::uint16_t domain, std::uint32_t pasid,
                                 std::uint64_t addr, std::uint8_t am) noexcept {
  submit(unit, 0x6 | (3u << 4) | (std::uint64_t{domain} << 16) | (std::uint64_t{pasid} << 32),
         (addr & ~std::uint64_t{0xFFF}) | (am & 0x3Fu));
}
}  // namespace kernel::hw::iommu::vtd::detail
