#include "memory/vmm/pagemap/tlb.hpp"

#include "hal/smp/ipi.hpp"
#include "hal/smp/percpu.hpp"
#include "memory/vmm/pagemap/active_pcid.hpp"
#include "patch/static_call.hpp"
#include "utils/assert.hpp"
#include "utils/lock.hpp"

namespace kernel::memory::vmm::tlb {
namespace detail {
DECLARE_STATIC_CALL(void, tlb_load_pagemap, PcidManager&, PageMap*);
DECLARE_STATIC_CALL(void, tlb_flush_everything);
DECLARE_STATIC_CALL(bool, tlb_flush_pcid, std::uint16_t);
DECLARE_STATIC_CALL(bool, tlb_flush_pcid_range, std::uint16_t, VirtualAddress, std::size_t,
                    std::size_t);
DECLARE_STATIC_CALL(void, tlb_remote_shootdown, PageMap*, VirtualAddress, std::size_t, PageSize,
                    std::uint32_t);

struct PcidAccess {
  static void load_legacy(PcidManager& mgr, PageMap* pagemap) noexcept {
    const std::uint32_t my_cpu = hw::percpu::id();
    mgr.m_active = pagemap;
    pagemap->cpu_tracker().mark(my_cpu, 0);
    hw::write::cr3(hw::CR3::build_legacy(pagemap->root_phys()));
  }

  static void load_pcid(PcidManager& mgr, PageMap* pagemap) noexcept {
    const std::uint32_t my_cpu = hw::percpu::id();
    mgr.m_active = pagemap;

    const std::uint64_t key = pagemap->generation();
    std::size_t idx = PcidManager::hash(key);

    while (true) {
      PcidManager::Slot& slot = mgr.m_table[idx];

      if (slot.epoch == mgr.m_curr_epoch && slot.key == key) [[likely]] {
        // Everything that changed since this PCID was last loaded has been invalidated, either by
        // local_invalidate() or by a remote shootdown, so its TLB entries can be kept.
        hw::write::cr3(hw::CR3::build_pcid(pagemap->root_phys(), slot.pcid, true));
        return;
      }

      if (slot.epoch != mgr.m_curr_epoch) {
        if (mgr.m_next_pcid > PcidManager::MAX_PCID) [[unlikely]] {
          mgr.rollover_epoch();
          idx = PcidManager::hash(key);
          continue;
        }

        slot = {.key = key, .epoch = mgr.m_curr_epoch, .pcid = mgr.m_next_pcid++};
        pagemap->cpu_tracker().mark(my_cpu, slot.pcid);
        hw::write::cr3(hw::CR3::build_pcid(pagemap->root_phys(), slot.pcid, false));
        return;
      }

      idx = (idx + 1) & PcidManager::TABLE_MASK;
    }
  }
};
}  // namespace detail

namespace {
constexpr std::size_t SINGLE_PAGE_FLUSH_CEILING = 32;
constexpr std::size_t INVLPGB_FULL_PCID_THRESHOLD = 128;

// Drops every non-global TLB entry when neither PGE nor INVPCID is present.
void flush_everything_cr3() noexcept { hw::write::cr3(hw::read::cr3()); }

// Drops every TLB entry of every PCID, global ones included.
void flush_everything_pge() noexcept {
  const hw::CR4 cr4 = hw::read::cr4();
  if (cr4.get_pge()) {
    hw::write::cr4(cr4.with_pge(false));
    hw::write::cr4(cr4);
  } else {
    hw::write::cr3(hw::read::cr3());
  }
}

void flush_everything_invpcid() noexcept {
  hw::invpcid(hw::InvpcidType::AllContexts, hw::InvpcidDescriptor{});
}

// Flushing a PCID that is not loaded needs INVPCID. Without it the caller retires the PCID.
bool flush_pcid_unsupported(std::uint16_t) noexcept { return false; }

bool flush_pcid_invpcid(std::uint16_t pcid) noexcept {
  hw::InvpcidDescriptor desc;
  desc.set_pcid(pcid);
  hw::invpcid(hw::InvpcidType::SingleContext, desc);
  return true;
}

bool flush_pcid_range_unsupported(std::uint16_t, VirtualAddress, std::size_t,
                                  std::size_t) noexcept {
  return false;
}

bool flush_pcid_range_invpcid(std::uint16_t pcid, VirtualAddress start, std::size_t pages,
                              std::size_t step) noexcept {
  hw::InvpcidDescriptor desc;
  desc.set_pcid(pcid);

  for (std::size_t i = 0; i < pages; ++i) {
    desc.set_address(start + static_cast<VirtualAddress::OffsetType>(i * step));
    hw::invpcid(hw::InvpcidType::IndividualAddress, desc);
  }

  return true;
}

// Kernel translations can be cached anywhere; user ones only where the map was loaded.
bool is_shootdown_target(const std::uint32_t cpu, const void* ctx) noexcept {
  const auto* req = static_cast<const ShootdownRequest*>(ctx);
  return req->pmap->is_kernel() || req->base_virt.is_upper_half() ||
         req->pmap->cpu_tracker().test(cpu);
}

void run_shootdown(void* arg) noexcept {
  const auto* req = static_cast<const ShootdownRequest*>(arg);
  ShootdownCoordinator::local_invalidate(req->pmap, req->base_virt, req->size_bytes, req->stride);
}

void remote_shootdown_ipi(PageMap* pmap, const VirtualAddress virt, const std::size_t size_bytes,
                          const PageSize stride, std::uint32_t) noexcept {
  ShootdownCoordinator::local_invalidate(pmap, virt, size_bytes, stride);

  // The request lives on our stack: call_many() does not return before every target is done.
  ShootdownRequest req{
      .pmap = pmap,
      .base_virt = virt,
      .size_bytes = size_bytes,
      .stride = stride,
  };

  (void)hw::ipi::call_many(&is_shootdown_target, &req, &run_shootdown, &req, hw::ipi::Wait::Yes);
}

void remote_shootdown_invlpgb(PageMap* pmap, const VirtualAddress virt,
                              const std::size_t size_bytes, const PageSize stride,
                              const std::uint32_t my_cpu) noexcept {
  const bool global = pmap->is_kernel() || virt.is_upper_half();
  if (global) {
    // Kernel translations are global and INVLPGB reaches the issuing CPU too.
    ShootdownCoordinator::queue_invlpgb(virt, size_bytes, 0, stride, true);
    hw::tlbsync();
    return;
  }

  ShootdownCoordinator::local_invalidate(pmap, virt, size_bytes, stride);

  // PCIDs are per CPU, so the same map can have a different one everywhere. Broadcast once per
  // distinct PCID using a small inline set before falling back to a bitset.
  constexpr std::size_t INLINE_PCID_CAP = 8;
  std::uint16_t inline_pcids[INLINE_PCID_CAP];
  std::size_t inline_count = 0;
  std::uint64_t spilled_pcids[64];
  bool using_bitset = false;
  bool sent_broadcast = false;

  pmap->cpu_tracker().for_each_active_cpu(
      [&](std::uint32_t cpu, std::uint16_t remote_pcid) noexcept {
        if (cpu == my_cpu) {
          return;
        }

        if (!using_bitset) {
          for (std::size_t i = 0; i < inline_count; ++i) {
            if (inline_pcids[i] == remote_pcid) {
              return;
            }
          }

          if (inline_count < INLINE_PCID_CAP) {
            inline_pcids[inline_count++] = remote_pcid;
            ShootdownCoordinator::queue_invlpgb(virt, size_bytes, remote_pcid, stride, false);
            sent_broadcast = true;
            return;
          }

          std::fill_n(spilled_pcids, std::size(spilled_pcids), std::uint64_t{0});
          for (std::size_t i = 0; i < inline_count; ++i) {
            const std::uint16_t seen = inline_pcids[i];
            spilled_pcids[seen / 64] |= std::uint64_t{1} << (seen % 64);
          }

          using_bitset = true;
        }

        const std::size_t word = remote_pcid / 64;
        const std::uint64_t bit = std::uint64_t{1} << (remote_pcid % 64);

        if ((spilled_pcids[word] & bit) == 0) {
          ShootdownCoordinator::queue_invlpgb(virt, size_bytes, remote_pcid, stride, false);
          spilled_pcids[word] |= bit;
          sent_broadcast = true;
        }
      });

  if (sent_broadcast) {
    hw::tlbsync();
  }
}
}  // namespace

namespace detail {
DEFINE_STATIC_CALL(tlb_load_pagemap, detail::PcidAccess::load_legacy);
REGISTER_STATIC_CALL_ALT(tlb_load_pagemap, detail::PcidAccess::load_pcid, hw::Feature::PCID,
                         hw::Feature::PGE);

DEFINE_STATIC_CALL(tlb_flush_everything, flush_everything_cr3);
REGISTER_STATIC_CALL_ALT_PRIO(tlb_flush_everything, flush_everything_pge, 100, hw::Feature::PGE);
REGISTER_STATIC_CALL_ALT_PRIO(tlb_flush_everything, flush_everything_invpcid, 200,
                              hw::Feature::INVPCID);

DEFINE_STATIC_CALL(tlb_flush_pcid, flush_pcid_unsupported);
REGISTER_STATIC_CALL_ALT(tlb_flush_pcid, flush_pcid_invpcid, hw::Feature::INVPCID,
                         hw::Feature::PCID);

DEFINE_STATIC_CALL(tlb_flush_pcid_range, flush_pcid_range_unsupported);
REGISTER_STATIC_CALL_ALT(tlb_flush_pcid_range, flush_pcid_range_invpcid, hw::Feature::INVPCID,
                         hw::Feature::PCID);

DEFINE_STATIC_CALL(tlb_remote_shootdown, remote_shootdown_ipi);
REGISTER_STATIC_CALL_ALT(tlb_remote_shootdown, remote_shootdown_invlpgb, hw::Feature::INVLPGB,
                         hw::Feature::PCID, !hw::Feature::HYPERVISOR);
}  // namespace detail

void PcidManager::rollover_epoch() noexcept {
  // Bumping the epoch turns every slot stale at once, and the flush guarantees no PCID number
  // carries translations into the new epoch, so they can all be handed out again.
  ++m_curr_epoch;
  if (m_curr_epoch == 0) [[unlikely]] {
    m_table.fill({});
    m_curr_epoch = 1;
  }

  m_next_pcid = 1;
  detail::tlb_flush_everything();
}

void PcidManager::load(PageMap* pagemap) noexcept {
  KASSERT(!hw::irq::is_enabled());
  detail::tlb_load_pagemap(*this, pagemap);
}

std::uint16_t PcidManager::get_active_pcid(const PageMap* pagemap) const noexcept {
  const std::uint64_t key = pagemap->generation();
  std::size_t idx = hash(key);

  while (true) {
    const Slot& slot = m_table[idx];
    if (slot.epoch != m_curr_epoch) {
      return 0;
    }

    if (slot.key == key) {
      return slot.pcid;
    }

    idx = (idx + 1) & TABLE_MASK;
  }
}

void PcidManager::invalidate_active_pcid(const PageMap* pagemap) noexcept {
  const std::uint64_t key = pagemap->generation();
  std::size_t idx = hash(key);

  while (true) {
    Slot& slot = m_table[idx];
    if (slot.epoch != m_curr_epoch) {
      return;
    }

    if (slot.key == key) {
      // Keep the slot live so probe chains running through it stay intact.
      slot.key = DEAD_KEY;
      return;
    }

    idx = (idx + 1) & TABLE_MASK;
  }
}

void ShootdownCoordinator::local_invalidate(const PageMap* pmap, VirtualAddress virt,
                                            std::size_t size, PageSize stride) noexcept {
  PcidManager& pcids = hw::percpu::pcid_manager();

  // The kernel half is present in every map and its leaves are global, so INVLPG reaches it
  // whatever this CPU has loaded. For user maps it matters whether the map is the live one.
  const bool kernel = pmap->is_kernel() || virt.is_upper_half();
  const bool current = kernel || pcids.active() == pmap;
  const std::uint16_t pcid = current ? 0 : pcids.get_active_pcid(pmap);

  if (!current && pcid == 0) {
    return;  // this CPU holds no translations for the map
  }

  const std::size_t step = get_page_bytes(stride);
  const std::size_t pages = (size == FLUSH_ALL) ? FLUSH_ALL : klib::maths::div_round_up(size, step);

  if (pages > SINGLE_PAGE_FLUSH_CEILING) {
    if (kernel) {
      detail::tlb_flush_everything();
    } else if (current) {
      // Reloading CR3 without NOFLUSH drops the current PCID's non-global entries.
      hw::write::cr3(hw::read::cr3());
    } else if (!detail::tlb_flush_pcid(pcid)) {
      pcids.invalidate_active_pcid(pmap);
    }

    return;
  }

  if (current) {
    for (std::size_t i = 0; i < pages; ++i) {
      hw::invlpg(virt + static_cast<VirtualAddress::OffsetType>(i * step));
    }
  } else if (!detail::tlb_flush_pcid_range(pcid, virt, pages, step)) {
    pcids.invalidate_active_pcid(pmap);
  }
}

void ShootdownCoordinator::queue_invlpgb(VirtualAddress virt, std::size_t size_bytes,
                                         std::uint16_t target_pcid, PageSize stride,
                                         bool global) noexcept {
  // INVLPGB only knows 4 KiB and 2 MiB strides. 1 GiB pages get a 2 MiB stride, which simply
  // invalidates each of them several times.
  const bool large = stride != PageSize::Size4K;
  const std::size_t step = large ? PAGE_SIZE_2MB : PAGE_SIZE;
  const std::size_t pages =
      (size_bytes == FLUSH_ALL) ? FLUSH_ALL : klib::maths::div_round_up(size_bytes, step);

  hw::InvlpgbContext edx{0};
  edx.set_pcid(global ? 0 : target_pcid);

  if (size_bytes == FLUSH_ALL || pages > INVLPGB_FULL_PCID_THRESHOLD) {
    auto rax = hw::InvlpgbAddress{};
    if (global) {
      rax.set_include_global(true);
    } else {
      rax.set_pcid_valid(true);
    }

    hw::invlpgb(rax, hw::InvlpgbCount{0}, edx);
    return;
  }

  auto rax = hw::InvlpgbAddress{}.with_va_valid();
  if (global) {
    rax.set_include_global(true);
  } else {
    rax.set_pcid_valid(true);
  }

  hw::InvlpgbCount ecx{0};
  ecx.set_large_page_stride(large);

  const std::size_t max_chunk =
      static_cast<std::size_t>(g_paging_features.invlpgb_max_count) + 1;  // count is "extra"

  std::size_t remaining = pages;
  std::uintptr_t curr_virt = virt.value();

  while (remaining > 0) {
    const std::size_t chunk = std::min(remaining, max_chunk);

    rax.set_virt_addr(curr_virt >> PAGE_SHIFT_4KB);
    ecx.set_extra_count(static_cast<std::uint16_t>(chunk - 1));
    hw::invlpgb(rax, ecx, edx);

    remaining -= chunk;
    curr_virt += chunk * step;
  }
}

void ShootdownCoordinator::broadcast(PageMap* pmap, VirtualAddress virt, std::size_t size_bytes,
                                     PageSize stride) noexcept {
  if (size_bytes == 0) [[unlikely]] {
    return;
  }

  if (hw::smp::online_cpus() <= 1) {
    local_invalidate(pmap, virt, size_bytes, stride);
    return;
  }

  // The fence pairs with PcidManager::load() (writing CR3 / marking tracker) before checking active
  // CPUs.
  hw::percpu::preempt_disable();
  std::atomic_thread_fence(std::memory_order_seq_cst);
  const std::uint32_t my_cpu = hw::percpu::id();

  if (!pmap->is_kernel() && !virt.is_upper_half() && !pmap->cpu_tracker().has_other_cpus(my_cpu)) {
    local_invalidate(pmap, virt, size_bytes, stride);
    hw::percpu::preempt_enable();
    return;
  }

  detail::tlb_remote_shootdown(pmap, virt, size_bytes, stride, my_cpu);

  hw::percpu::preempt_enable();
}

void ShootdownCoordinator::retire(PageMap* pmap) noexcept {
  if (pmap->is_kernel()) [[unlikely]] {
    return;
  }

  // Only a CPU that loaded the map can have it loaded now, and those are all in its tracker.
  const auto loaded_it = [](const std::uint32_t cpu, const void* map) noexcept {
    return static_cast<const PageMap*>(map)->cpu_tracker().test(cpu);
  };

  const auto leave_it = [](void* map) noexcept {
    auto* pmap = static_cast<PageMap*>(map);
    PcidManager& pcids = hw::percpu::pcid_manager();
    if (pcids.active() == pmap) {
      pcids.load(PageMap::kernel());
    }

    if (const std::uint16_t pcid = pcids.get_active_pcid(pmap); pcid != 0) {
      (void)detail::tlb_flush_pcid(pcid);
      pcids.invalidate_active_pcid(pmap);
    }

    pmap->cpu_tracker().unmark(hw::percpu::id());
  };

  hw::percpu::preempt_disable();
  (void)hw::ipi::call_many(loaded_it, pmap, leave_it, pmap, hw::ipi::Wait::Yes);
  {
    utils::IrqDisableGuard irq_guard;
    leave_it(pmap);
  }
  hw::percpu::preempt_enable();
}

void ShootdownCoordinator::cpu_online() noexcept {
  // Nobody could shoot at us until now, so anything already in the TLB may be stale.
  detail::tlb_flush_everything();
}
}  // namespace kernel::memory::vmm::tlb
