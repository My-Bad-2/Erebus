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
import :priv_vtd_iommu;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::hw::iommu::vtd::detail {
namespace {
constexpr std::uint32_t QUEUE_ENTRIES_16 = regs::QUEUE_BYTES / 16;
constexpr std::uint32_t QUEUE_ENTRIES_32 = regs::QUEUE_BYTES / 32;
static_assert((QUEUE_ENTRIES_16 & (QUEUE_ENTRIES_16 - 1)) == 0);
static_assert((QUEUE_ENTRIES_32 & (QUEUE_ENTRIES_32 - 1)) == 0);

[[nodiscard]] std::uint32_t queue_entries(const Unit& unit) noexcept {
  return unit.wide ? QUEUE_ENTRIES_32 : QUEUE_ENTRIES_16;
}

void submit(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept {
  if (unit.unwaited + 2 >= queue_entries(unit)) [[unlikely]] {
    (void)wait(unit);
  }

  qi_enqueue_sc(unit, low, high);
  ++unit.unwaited;
}

[[nodiscard]] std::uint64_t throttle_id(const Unit& unit, std::uint64_t rid) noexcept {
  return unit.caps.throttles_device_tlb() ? ((rid & 0xF) << 12) | ((rid >> 4) << 52) : 0;
}
}  // namespace

void qi_enqueue_16(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept {
  std::uint64_t* slot = &unit.queue[std::size_t{unit.tail} * 2];
  slot[0] = low;
  slot[1] = high;
  flush(unit, slot, 16);
  unit.tail = (unit.tail + 1) & (QUEUE_ENTRIES_16 - 1);
}

void qi_enqueue_32(Unit& unit, std::uint64_t low, std::uint64_t high) noexcept {
  std::uint64_t* slot = &unit.queue[std::size_t{unit.tail} * 4];
  slot[0] = low;
  slot[1] = high;
  slot[2] = 0;
  slot[3] = 0;
  flush(unit, slot, 32);
  unit.tail = (unit.tail + 1) & (QUEUE_ENTRIES_32 - 1);
}

void qi_commit_16(Unit& unit) noexcept {
  unit.regs.write<std::uint64_t>(regs::IQT, std::uint64_t{unit.tail} << 4);
}

void qi_commit_32(Unit& unit) noexcept {
  unit.regs.write<std::uint64_t>(regs::IQT, std::uint64_t{unit.tail} << 5);
}

DEFINE_STATIC_CALL(qi_enqueue_sc, qi_enqueue_16);
DEFINE_STATIC_CALL(qi_commit_sc, qi_commit_16);

void flush_unit_mem_noncoherent(const Unit&, const void* at, std::size_t bytes) noexcept {
  cache_flush_range(at, bytes);
}

void flush_unit_mem_per_unit(const Unit& unit, const void* at, std::size_t bytes) noexcept {
  if (!unit.coherent_walks) {
    cache_flush_range(at, bytes);
  }
}

void sync_write_buffer_impl(const Unit& unit) noexcept {
  if (unit.caps.rwbf()) {
    std::uint32_t enables = unit.regs.read<std::uint32_t>(regs::GSTS) & regs::ENABLES;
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
  qi_enqueue_sc(unit, WAIT | STATUS_WRITE | FENCE | (std::uint64_t{1} << 32),
                unit.wait_word_phys.value());
  unit.unwaited = 0;
  qi_commit_sc(unit);

  std::uint32_t poll_count = 0;
  bool done = iommu::detail::spin_until([&] {
    if (*unit.wait_word == 1) [[likely]] {
      return true;
    }

    return (++poll_count & 63u) == 0 &&
           (unit.regs.read<std::uint32_t>(regs::FSTS) & regs::FSTS_QI_ERRORS) != 0;
  });

  if (*unit.wait_word == 1) [[likely]] {
    return true;
  }

  std::uint32_t errors = unit.regs.read<std::uint32_t>(regs::FSTS) & regs::FSTS_QI_ERRORS;
  utils::logger::error("VT-d: invalidation failed (status {:#x}); IOMMU caches may be stale\n",
                       errors);
  if (errors != 0) {
    unit.regs.write<std::uint32_t>(regs::FSTS, errors);
  }

  (void)done;
  return false;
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
         (addr & ~0xFFFul) | (am & 0x3Fu));
}

void invalidate_device_tlb(Unit& unit, Source source, const AttachOptions& options) noexcept {
  std::uint64_t rid = source.requester_id;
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
  std::uint64_t pages = std::uint64_t{1} << am;
  std::uint64_t aligned = addr & ~((pages << 12) - 1);
  std::uint64_t mask = (pages - 1) << 12;
  std::uint64_t rid = source.requester_id;
  std::uint64_t encoded =
      am == 0 ? (aligned & ~0xFFFul)
              : ((aligned & ~0xFFFul) | ((mask >> 1) & 0xFFFF'FFFF'FFFF'F000ull) | 1);
  if (options.pasid == NO_PASID) {
    submit(unit,
           0x3 | (std::uint64_t{options.ats_queue_depth & 0x1Fu} << 16) | (rid << 32) |
               throttle_id(unit, rid),
           encoded);
  } else {
    std::uint64_t s = am == 0 ? 0 : (std::uint64_t{1} << 11);
    submit(unit,
           0x8 | (std::uint64_t{options.ats_queue_depth & 0x1Fu} << 4) | (rid << 16) |
               (std::uint64_t{options.pasid & 0xFFFFFu} << 32) | throttle_id(unit, rid),
           (encoded & ~1ul) | s);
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
         (addr & ~0xFFFul) | (am & 0x3Fu));
}
}  // namespace kernel::hw::iommu::vtd::detail
