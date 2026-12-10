#include "memory/pmm/mobility-zone.hpp"

#include <algorithm>
#include <atomic>

#include "memory/pmm.hpp"
#include "memory/pmm/daemon.hpp"
#include "memory/pmm/numa-node.hpp"

namespace kernel::memory::pmm {
namespace {
// Descriptors inside a block we own are always in range, so skip pfn_to_page()'s bounds check.
[[gnu::always_inline]] Page* page_at(std::uint64_t pfn) noexcept {
  return detail::g_vmemmap_base + pfn;
}
}  // namespace

void MobilityZone::evaluate_watermarks(std::uint64_t curr_free, std::uint8_t requested_order,
                                       bool alloc_failed) const noexcept {
  if (!g_daemons_active.load(std::memory_order_relaxed)) {
    return;
  }

  if (alloc_failed) {
    // Enough memory but no block big enough means fragmentation, not pressure.
    if (curr_free >= (1ul << requested_order)) {
      wake_compaction_daemon(m_parent_node->get_id(), requested_order);
    } else {
      wake_reclaim_daemon(m_parent_node->get_id());
    }
  } else if (curr_free < m_watermarks.low) [[unlikely]] {
    wake_reclaim_daemon(m_parent_node->get_id());
  }
}

void MobilityZone::flush_deferred_frees_internal() noexcept {
  if (m_deferred_frees.empty_approx()) {
    return;
  }

  std::uint64_t pages_freed = 0;
  Page* p = nullptr;
  while (m_deferred_frees.try_dequeue(p)) {
    const std::uint8_t order = p->get_order();
    buddy_merge_internal(p, order);
    pages_freed += 1ul << order;
  }

  add_free_pages(pages_freed);
}

void MobilityZone::buddy_merge_internal(Page* page, std::uint8_t order) noexcept {
  const std::uint32_t node_id = m_parent_node->get_id();
  std::uint64_t pfn = page_to_pfn(page);

  while (order < MAX_ORDER) {
    const std::uint64_t buddy_pfn = pfn ^ (1ul << order);

    // A block at the very top of memory may have a buddy that has no descriptor at all.
    if (buddy_pfn >= detail::g_max_pfn) {
      break;
    }

    // A free buddy of the same order may be in another zone's list. Mobility and node say whether
    // it's ours; unlinking someone else's would corrupt both lists.
    Page* buddy = page_at(buddy_pfn);
    const Flags buddy_flags{buddy->flags.load(std::memory_order_acquire)};
    if (buddy_flags.get_state() != PageState::Free || buddy_flags.get_order() != order ||
        buddy_flags.get_mobility() != m_mobility || buddy->get_numa_node() != node_id) {
      break;
    }

    m_areas[order].remove(buddy);
    if (m_areas[order].is_empty()) {
      clear_order_active(order);
    }

    // The buddy is no longer a block head. If it turns out to be the lower half it becomes the
    // head of the merged block and is marked Free again below.
    buddy->set_state(PageState::Active);

    if (buddy_pfn < pfn) {
      page = buddy;
      pfn = buddy_pfn;
    }

    ++order;
  }

  page->setup_buddy_metadata(PageState::Free, m_mobility, order, node_id);
  m_areas[order].push_hot(page);
  set_order_active(order);
}

Page* MobilityZone::extract_block_internal(std::uint8_t requested_order) noexcept {
  const std::uint32_t order = m_active_orders_bitmap.load(std::memory_order_relaxed);
  const std::uint32_t available = klib::maths::align_down(order, (1u << requested_order));
  if (available == 0) {
    return nullptr;
  }

  auto curr_order = static_cast<std::uint8_t>(std::countr_zero(available));
  Page* page = m_areas[curr_order].pop_hot();
  if (m_areas[curr_order].is_empty()) {
    clear_order_active(curr_order);
  }

  const std::uint32_t node_id = m_parent_node->get_id();
  const std::uint64_t pfn = page_to_pfn(page);

  // Keep the lower-half each time and give the upper-half back.
  while (curr_order > requested_order) {
    --curr_order;
    Page* upper = page_at(pfn + (1ul << curr_order));
    upper->setup_buddy_metadata(PageState::Free, m_mobility, curr_order, node_id);
    m_areas[curr_order].push_hot(upper);
    set_order_active(curr_order);
  }

  page->setup_buddy_metadata(PageState::Active, m_mobility, requested_order, node_id);
  return page;
}

std::uint32_t MobilityZone::calculate_fragmentation_index() const noexcept {
  const std::uint64_t free = get_free_pages();
  if (free == 0) {
    return 0;
  }

  const std::uint64_t superpage_pages = static_cast<std::uint64_t>(m_areas[MAX_ORDER].count())
                                        << MAX_ORDER;
  if (superpage_pages >= free) {
    return 0;
  }

  // e.g. 25% of free memory in MAX_ORDER blocks reads as 75% fragmented.
  return static_cast<std::uint32_t>(100 - ((superpage_pages * 100) / free));
}

bool MobilityZone::has_free_block(std::uint8_t order) const noexcept {
  // A relaxed look: the bitmap only changes under the lock, and a stale answer costs a retry.
  return order <= MAX_ORDER &&
         (m_active_orders_bitmap.load(std::memory_order_relaxed) >> order) != 0;
}

std::size_t MobilityZone::compaction_candidates(std::uint8_t order,
                                                std::span<std::uint64_t> out) const noexcept {
  if (order == 0 || order > MAX_ORDER || out.empty()) {
    return 0;
  }

  const std::uint64_t mask = ~((std::uint64_t{1} << order) - 1);
  std::size_t found = 0;

  // Interrupts off, as everywhere this lock is taken. The walk stops once `out` is full.
  utils::IrqSaveGuard guard{m_lock};
  for (std::uint8_t k = order; k-- > 0 && found < out.size();) {
    m_areas[k].for_each([&](const Page* block) {
      const std::uint64_t parent = page_to_pfn(block) & mask;
      if (std::find(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(found), parent) ==
          out.begin() + static_cast<std::ptrdiff_t>(found)) {
        out[found++] = parent;
      }

      return found < out.size();
    });
  }

  return found;
}

bool MobilityZone::isolate(Page* head, std::uint8_t order) noexcept {
  utils::IrqSaveGuard guard{m_lock};

  // Free heads only come and go under this lock, so what the descriptor says now is true.
  const Flags flags{head->flags.load(std::memory_order_acquire)};
  if (flags.get_state() != PageState::Free || flags.get_order() != order ||
      flags.get_mobility() != m_mobility || head->get_numa_node() != m_parent_node->get_id()) {
    return false;
  }

  m_areas[order].remove(head);
  if (m_areas[order].is_empty()) {
    clear_order_active(order);
  }

  head->set_state(PageState::Isolated);
  sub_free_pages(1ul << order);
  return true;
}

void MobilityZone::release_isolated(Page* head, std::uint8_t order) noexcept {
  utils::IrqSaveGuard guard{m_lock};
  head->set_state(PageState::Active);
  free_page_locked(head, order);
}

Page* MobilityZone::alloc_pages_locked(const std::uint8_t requested_order) noexcept {
  flush_deferred_frees_internal();

  if (Page* page = extract_block_internal(requested_order)) [[likely]] {
    sub_free_pages(1ul << requested_order);
    return page;
  }

  return nullptr;
}

void MobilityZone::free_page_locked(Page* page, std::uint8_t order) noexcept {
  flush_deferred_frees_internal();
  buddy_merge_internal(page, order);
  add_free_pages(1ul << order);
}

bool MobilityZone::batch_refill_pcp(PcpList& list, std::uint8_t order) noexcept {
  std::uint32_t refilled = 0;
  std::uint64_t free_after;

  {
    utils::NakedGuard guard{m_lock};
    flush_deferred_frees_internal();

    // Only called on an empty list, and batch <= high <= capacity, so this cannot overflow it.
    const std::uint16_t batch = list.batch_size();
    while (refilled < batch) {
      Page* p = extract_block_internal(order);
      if (!p) {
        break;
      }

      list.push_hot(p);
      ++refilled;
    }

    if (refilled > 0) [[likely]] {
      const std::uint64_t pages_allocated = static_cast<std::uint64_t>(refilled) << order;
      free_after = m_total_free_pages.load(std::memory_order_relaxed) - pages_allocated;
      m_total_free_pages.store(free_after, std::memory_order_relaxed);
    } else {
      free_after = get_free_pages();
    }
  }

  evaluate_watermarks(free_after, order, refilled == 0);
  return refilled > 0;
}

void MobilityZone::batch_drain_pcp(PcpList& list, std::uint8_t order) noexcept {
  utils::NakedGuard guard{m_lock};
  flush_deferred_frees_internal();

  const std::uint16_t count = std::min(list.batch_size(), list.size());
  for (std::uint16_t i = 0; i < count; ++i) {
    buddy_merge_internal(list.pop_cold(), order);
  }

  add_free_pages(static_cast<std::uint64_t>(count) << order);
}

std::uint64_t MobilityZone::drain_pcp_local() noexcept {
  utils::NakedGuard guard{m_lock};
  flush_deferred_frees_internal();

  if (m_pcp_cache == nullptr) {
    return 0;
  }

  std::uint64_t pages = 0;
  for (std::uint8_t order = 0; order <= PCP_MAX_ORDER; ++order) {
    PcpList& list = m_pcp_cache[hw::percpu::id()].lists[order];

    while (Page* p = list.pop_cold()) {
      buddy_merge_internal(p, order);
      pages += 1ul << order;
    }
  }

  add_free_pages(pages);
  return pages;
}

Page* MobilityZone::alloc_pages(std::uint8_t requested_order) noexcept {
  if (requested_order > PCP_MAX_ORDER || m_pcp_cache == nullptr) [[unlikely]] {
    Page* page;
    std::uint64_t free_after;
    {
      utils::IrqSaveGuard guard{m_lock};
      page = alloc_pages_locked(requested_order);
      free_after = get_free_pages();
    }

    evaluate_watermarks(free_after, requested_order, page == nullptr);
    return page;
  }

  utils::IrqDisableGuard irq_guard;
  PcpList& list = m_pcp_cache[hw::percpu::id()].lists[requested_order];

  if (list.empty() && !batch_refill_pcp(list, requested_order)) [[unlikely]] {
    return nullptr;
  }

  return list.pop_hot();
}

std::size_t MobilityZone::alloc_bulk(const std::uint8_t requested_order,
                                     const std::span<Page*> out) noexcept {
  std::size_t filled = 0;
  if (requested_order <= PCP_MAX_ORDER && m_pcp_cache != nullptr) [[likely]] {
    utils::IrqDisableGuard irq_guard;
    PcpList& list = m_pcp_cache[hw::percpu::id()].lists[requested_order];
    while (filled < out.size() && !list.empty()) {
      out[filled++] = list.pop_hot();
    }

    if (filled == out.size()) [[likely]] {
      return filled;
    }
  }

  std::size_t from_buddy = 0;
  std::uint64_t free_after;
  {
    utils::IrqSaveGuard guard{m_lock};
    flush_deferred_frees_internal();
    while (filled < out.size()) {
      Page* page = extract_block_internal(requested_order);
      if (!page) {
        break;
      }
      out[filled++] = page;
      ++from_buddy;
    }

    if (from_buddy > 0) [[likely]] {
      sub_free_pages(static_cast<std::uint64_t>(from_buddy) << requested_order);
    }

    free_after = get_free_pages();
  }

  evaluate_watermarks(free_after, requested_order, filled == 0);
  return filled;
}

void MobilityZone::free_page_irq_disabled(Page* page, const std::uint8_t order,
                                          const std::uint32_t cpu,
                                          const std::uint32_t local_node) noexcept {
  if (local_node != m_parent_node->get_id()) [[unlikely]] {
    // The deferred ring only carries the descriptor, so the order has to travel inside it.
    page->set_order(order);
    if (m_deferred_frees.try_enqueue(page)) {
      return;
    }

    utils::NakedGuard guard{m_lock};
    free_page_locked(page, order);
    return;
  }

  if (order > PCP_MAX_ORDER || m_pcp_cache == nullptr) [[unlikely]] {
    utils::NakedGuard guard{m_lock};
    free_page_locked(page, order);
    return;
  }

  PcpList& list = m_pcp_cache[cpu].lists[order];
  if (list.needs_drain()) [[unlikely]] {
    batch_drain_pcp(list, order);
  }

  list.push_hot(page);
}

void MobilityZone::free_page(Page* page, std::uint8_t order) noexcept {
  utils::IrqDisableGuard irq_guard;
  free_page_irq_disabled(page, order, hw::percpu::id(), hw::percpu::numa_node_id());
}

Page* MobilityZone::extract_largest_block_for_steal(std::uint8_t min_order) noexcept {
  utils::IrqSaveGuard guard{m_lock};
  flush_deferred_frees_internal();

  const std::uint32_t available =
      m_active_orders_bitmap.load(std::memory_order_relaxed) & ~((1u << min_order) - 1);
  if (available == 0) {
    return nullptr;
  }

  // Stealing the biggest block moves a whole region to the other mobility class at once, which
  // fragments both zones much less than nibbling small blocks off the victim.
  const auto order = static_cast<std::uint8_t>(std::bit_width(available) - 1);

  Page* page = m_areas[order].pop_hot();
  if (m_areas[order].is_empty()) {
    clear_order_active(order);
  }

  // Clear the Free mark while we still hold the lock: until the thief relabels the block, a
  // concurrent merge in this zone must not mistake it for a free buddy.
  page->set_state(PageState::Active);
  sub_free_pages(1ul << order);
  return page;
}

Page* MobilityZone::adopt_stolen_block(Page* block, std::uint8_t block_order,
                                       std::uint8_t requested_order) noexcept {
  utils::IrqSaveGuard guard{m_lock};

  const std::uint32_t node_id = m_parent_node->get_id();
  const std::uint64_t pfn = page_to_pfn(block);

  for (std::uint8_t order = block_order; order > requested_order;) {
    --order;
    Page* upper = page_at(pfn + (1ul << order));
    upper->setup_buddy_metadata(PageState::Free, m_mobility, order, node_id);
    m_areas[order].push_hot(upper);
    set_order_active(order);
  }

  block->setup_buddy_metadata(PageState::Active, m_mobility, requested_order, node_id);
  add_free_pages((1ul << block_order) - (1ul << requested_order));
  return block;
}
}  // namespace kernel::memory::pmm
