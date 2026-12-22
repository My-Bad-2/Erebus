module;

#include <macros/assert.hpp>

module erebus.kernel;

import :base;
import std;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::memory::vmm {
namespace {
constexpr bool enable_aslr = true;
}  // namespace

AddressSpace::WriteGuard::WriteGuard(AddressSpace& space) noexcept : m_space(space) {
  KASSERT(!hw::percpu::in_rcu_read());

  hw::percpu::preempt_disable();
  m_space.m_writers.lock();

  if (m_space.m_fast_faults.load(std::memory_order_relaxed)) {
    m_space.m_fast_faults.store(false, std::memory_order_relaxed);
    utils::rcu::synchronize();
  }

  m_space.m_as_lock.write_lock();
}

AddressSpace::WriteGuard::~WriteGuard() noexcept {
  m_space.m_as_lock.write_unlock();
  m_space.m_writers.unlock();
  hw::percpu::preempt_enable();
}

void AddressSpace::open_fast_faults() noexcept {
  if (!m_fast_faults.load(std::memory_order_relaxed) && m_writers.try_lock()) {
    m_fast_faults.store(true, std::memory_order_release);
    m_writers.unlock();
  }
}

VMArea* AddressSpace::allocate_vma() noexcept {
  auto mem = s_vma_cache->alloc();
  return mem ? new (*mem) VMArea() : nullptr;
}

void AddressSpace::release_vma(VMArea* vma) noexcept { s_vma_cache->free(vma); }

VMArea* AddressSpace::find_vma(VirtualAddress addr) const noexcept {
  std::uint64_t key;
  VMArea* vma = nullptr;
  if (m_vma_tree.get_floor(addr.value(), key, vma) && vma->contains(addr)) {
    return vma;
  }

  return nullptr;
}

bool AddressSpace::range_is_free(VirtualAddress start, VirtualAddress end) const noexcept {
  if (end <= start) {
    return false;
  }

  if (m_heap_region.start.is_upper_half()) {
    if (start.value() < 0 - hw::user::lower_half_end()) {
      return false;
    }
  } else if (end.value() > hw::user::user_space_end()) {
    return false;
  }

  // VMAs do not overlap, so the last one starting before `end` is the only one that can reach
  // into the range.
  std::uint64_t key;
  VMArea* vma = nullptr;
  return !m_vma_tree.get_floor(end.value() - 1, key, vma) || vma->end <= start;
}

VirtualAddress AddressSpace::first_fit(VirtualAddress from, VirtualAddress limit,
                                       std::size_t size_bytes,
                                       std::size_t alignment) const noexcept {
  auto start_opt = from.align_up_checked(alignment);
  if (!start_opt) [[unlikely]] {
    return VirtualAddress{};
  }

  VirtualAddress candidate = *start_opt;
  while (true) {
    auto end_opt = candidate.checked_add(size_bytes);
    if (!end_opt || *end_opt <= candidate || *end_opt > limit) {
      return VirtualAddress{};
    }

    // Only the last VMA starting below `end` can overlap. If it does, the hole in front of it
    // is too small by construction, so skip past it, keeping an unmapped guard gap.
    std::uint64_t key;
    VMArea* blocker = nullptr;
    if (!m_vma_tree.get_floor(end_opt->value() - 1, key, blocker) || blocker->end <= candidate) {
      return candidate;
    }

    auto next_raw = blocker->end.checked_add(alignment);
    auto next_aligned = next_raw ? next_raw->align_up_checked(alignment) : std::nullopt;
    if (!next_aligned) [[unlikely]] {
      return VirtualAddress{};
    }

    candidate = *next_aligned;
  }
}

VirtualAddress AddressSpace::find_free_gap(std::size_t size_bytes, std::size_t alignment,
                                           bool is_heap) noexcept {
  Region& region = is_heap ? m_heap_region : m_mmap_region;

  // Fresh addresses first, then wrap around and reuse the first hole that fits.
  VirtualAddress found = first_fit(region.bump, region.limit, size_bytes, alignment);
  if (!found) {
    found = first_fit(region.start, region.limit, size_bytes, alignment);
    if (!found) [[unlikely]] {
      return VirtualAddress{};
    }
  }

  // Leave an unmapped guard gap after the range, plus a little randomness for the next one.
  std::size_t entropy = enable_aslr ? crypto::random::below(16) * alignment : 0;
  auto next1 = found.checked_add(size_bytes);
  auto next2 = next1 ? next1->checked_add(alignment) : std::nullopt;
  auto next3 = next2 ? next2->checked_add(entropy) : std::nullopt;
  region.bump = (next3 && *next3 < region.limit) ? *next3 : region.limit;
  return found;
}

void AddressSpace::link_vma(VMArea* new_vma) noexcept {
  if (!m_vma_list_head) {
    m_vma_list_head = m_vma_list_tail = new_vma;
    new_vma->prev_vma = new_vma->next_vma = nullptr;
    return;
  }

  if (new_vma->start > m_vma_list_tail->start) {
    new_vma->prev_vma = m_vma_list_tail;
    new_vma->next_vma = nullptr;
    m_vma_list_tail->next_vma = new_vma;
    m_vma_list_tail = new_vma;
    return;
  }

  VMArea* curr = m_vma_list_head;
  while (curr && curr->start < new_vma->start) {
    curr = curr->next_vma;
  }

  new_vma->next_vma = curr;
  new_vma->prev_vma = curr ? curr->prev_vma : m_vma_list_tail;

  if (new_vma->prev_vma) {
    new_vma->prev_vma->next_vma = new_vma;
  } else {
    m_vma_list_head = new_vma;
  }

  if (curr) {
    curr->prev_vma = new_vma;
  }
}

void AddressSpace::unlink_vma(VMArea* vma) noexcept {
  if (vma->prev_vma) {
    vma->prev_vma->next_vma = vma->next_vma;
  } else {
    m_vma_list_head = vma->next_vma;
  }

  if (vma->next_vma) {
    vma->next_vma->prev_vma = vma->prev_vma;
  } else {
    m_vma_list_tail = vma->prev_vma;
  }

  vma->prev_vma = vma->next_vma = nullptr;
}

std::expected<VMArea*, Error> AddressSpace::split_vma(VMArea* vma,
                                                      VirtualAddress split_point) noexcept {
  if (split_point <= vma->start || split_point >= vma->end) {
    return vma;
  }

  VMArea* upper = allocate_vma();
  if (!upper) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  *upper = *vma;
  upper->start = split_point;
  upper->object_offset += (split_point - vma->start) / vma->page_bytes();
  upper->next_mapping = upper->prev_mapping = nullptr;

  // Only the writer looks at the tree, so it may hold the two overlapping for a moment.
  if (!m_vma_tree.insert(upper->start.value(), upper)) [[unlikely]] {
    release_vma(upper);
    return std::unexpected(Error::OutOfMemory);
  }

  // A walker sees the range whole either way: in one VMA, or in the two halves.
  if (upper->vm_object) {
    upper->vm_object->add_ref();
    upper->vm_object->split_mapping(vma, upper, split_point);
  } else {
    vma->end = split_point;
  }

  upper->prev_vma = vma;
  upper->next_vma = vma->next_vma;
  if (vma->next_vma) {
    vma->next_vma->prev_vma = upper;
  } else {
    m_vma_list_tail = upper;
  }
  vma->next_vma = upper;

  return upper;
}

std::expected<VMArea*, Error> AddressSpace::isolate_range(VirtualAddress start,
                                                          VirtualAddress end) noexcept {
  if (end <= start) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  VMArea* first = find_vma(start);
  if (!first) {
    return std::unexpected(Error::NotMapped);
  }

  // The whole range must be covered, without holes, and both ends have to fall on a page
  // boundary of the VMAs they cut through. Check everything before changing anything.
  VirtualAddress covered = start;
  for (const VMArea* vma = first; covered < end; vma = vma->next_vma) {
    if (!vma || vma->start > covered) {
      return std::unexpected(Error::NotMapped);
    }

    std::size_t bpp = vma->page_bytes();
    VirtualAddress chunk_end = std::min(vma->end, end);
    if (!covered.is_aligned(bpp) || !chunk_end.is_aligned(bpp)) {
      return std::unexpected(Error::InvalidAlignment);
    }

    covered = chunk_end;
  }

  if (first->start < start) {
    auto upper = split_vma(first, start);
    if (!upper) [[unlikely]] {
      return std::unexpected(upper.error());
    }

    first = *upper;
  }

  if (VMArea* last = find_vma(end - 1); last->end > end) {
    if (auto res = split_vma(last, end); !res) [[unlikely]] {
      return std::unexpected(res.error());
    }
  }

  return first;
}

bool AddressSpace::can_merge(const VMArea* left, const VMArea* right) noexcept {
  // Wired VMAs have no object to keep the offsets consistent, and their physical backing need
  // not be contiguous, so they are never merged.
  if (!left || !right || !left->vm_object || left->vm_object != right->vm_object) {
    return false;
  }

  return left->end == right->start && left->flags.raw() == right->flags.raw() &&
         left->preferred_numa_node == right->preferred_numa_node &&
         left->object_offset + (left->size_bytes() / left->page_bytes()) == right->object_offset;
}

void AddressSpace::absorb_next(VMArea* left) noexcept {
  VMArea* right = left->next_vma;

  // Both have the same object (can_merge()). Left grows over right before right goes, so a walker
  // finds the range covered all along, twice for a moment, which only costs it a second look.
  left->vm_object->move_mapping(left, left->start, right->end, left->object_offset);
  left->vm_object->detach(right);

  unlink_vma(right);
  [[maybe_unused]] bool erased = m_vma_tree.erase(right->start.value());

  right->vm_object->drop_ref();
  release_vma(right);
}

void AddressSpace::coalesce_range(VMArea* last, VirtualAddress start) noexcept {
  if (!last) {
    return;
  }

  if (can_merge(last, last->next_vma)) {
    absorb_next(last);
  }

  // Walk back over the range, folding each VMA into its predecessor where possible. The one in
  // front of the range is included, which is why the loop stops only once it is left behind.
  for (VMArea* curr = last; curr && curr->start >= start;) {
    VMArea* prev = curr->prev_vma;
    if (can_merge(prev, curr)) {
      absorb_next(prev);
    }

    curr = prev;
  }
}

void AddressSpace::initialize() noexcept {
  auto vma_res = heap::KmemCache::create(sizeof(VMArea), alignof(VMArea));
  if (!vma_res) {
    utils::logger::fatal("Unable to allocate memory for VMA cache!\n");
  }

  s_vma_cache = *vma_res;
  VMObject::initialize_cache();
}

AddressSpace::AddressSpace(VirtualAddress base_addr) noexcept {
  // A random number of pages, below `limit`, to slide a region by.
  auto get_entropy = [](std::uint64_t limit) -> std::uint64_t {
    return enable_aslr ? crypto::random::below(limit) * PAGE_SIZE : 0;
  };

  constexpr VirtualAddress KERNEL_UPPER_LIMIT{0xFFFFFFFF00000000ul};
  VirtualAddress max_limit =
      base_addr.is_upper_half() ? KERNEL_UPPER_LIMIT : VirtualAddress{hw::user::user_space_end()};
  std::size_t avail =
      max_limit > base_addr ? static_cast<std::size_t>(max_limit.value() - base_addr.value()) : 0;
  std::size_t region_bytes = klib::maths::align_down(avail / 2, PAGE_SIZE_1GB);
  if (region_bytes == 0) {
    region_bytes = avail / 2;
  }

  // Cap strictly within this half so kernel VMAs never collide with the kernel image or wrap.
  auto offset = [base_addr, max_limit](std::size_t bytes) {
    auto addr = base_addr.checked_add(bytes);
    return (addr && *addr <= max_limit) ? *addr : max_limit;
  };

  VirtualAddress heap_start = offset(get_entropy(1024));
  VirtualAddress mmap_start = offset(region_bytes + get_entropy(4096));

  m_heap_region = {.start = heap_start, .limit = offset(region_bytes), .bump = heap_start};
  m_mmap_region = {.start = mmap_start, .limit = offset(2 * region_bytes), .bump = mmap_start};
}

std::expected<AddressSpace*, Error> AddressSpace::create(VirtualAddress base_addr) noexcept {
  void* memory = heap::kmalloc(sizeof(AddressSpace), alignof(AddressSpace));
  if (memory == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  AddressSpace* space = std::construct_at(static_cast<AddressSpace*>(memory), base_addr);
  if (!space->m_pagemap.has_root()) [[unlikely]] {
    destroy(space);
    return std::unexpected(Error::OutOfMemory);
  }

  return space;
}

void AddressSpace::destroy(AddressSpace* space) noexcept {
  if (space != nullptr) {
    std::destroy_at(space);
    heap::kfree(space);
  }
}

AddressSpace::~AddressSpace() noexcept {
  // Switch every CPU off this page map once so per-VMA unmaps below do not shoot down remotely.
  if (!m_pagemap.is_kernel() && m_pagemap.has_root()) {
    tlb::ShootdownCoordinator::retire(&m_pagemap);
  }

  VMArea* curr = m_vma_list_head;
  while (curr) {
    VMArea* next = curr->next_vma;

    // Unmap first, since dropping the object may free its pages. The VMA leaves the object's list
    // before the page tables go, so a walker never meets a half torn-down space.
    [[maybe_unused]] auto _ = m_pagemap.unmap_range(curr->start, curr->size_bytes());
    if (curr->vm_object) {
      curr->vm_object->detach(curr);
      curr->vm_object->drop_ref();
    }

    release_vma(curr);
    curr = next;
  }
}

std::expected<void, Error> AddressSpace::clone_into(AddressSpace& child) noexcept {
  if (&child == this) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // It is new, so nothing can be faulting in it, and its guard waits for no one. The parent's grace
  // period then holds up no one who wants the child.
  WriteGuard child_guard{child};
  WriteGuard parent_guard{*this};

  std::size_t vma_count = 0;
  for (const VMArea* vma = m_vma_list_head; vma; vma = vma->next_vma) {
    ++vma_count;
  }

  if (vma_count == 0) {
    return {};
  }

  // Allocate everything the clone needs while leaving the parent untouched. The new
  // parent-side shadows are parked here, by VMA index, until the commit.
  auto* parent_shadows = static_cast<VMObject**>(heap::kmalloc(sizeof(VMObject*) * vma_count));
  if (!parent_shadows) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  std::fill_n(parent_shadows, vma_count, nullptr);

  auto abort = [&](Error error = Error::OutOfMemory) -> std::expected<void, Error> {
    for (VMArea* c = child.m_vma_list_head; c;) {
      VMArea* next = c->next_vma;
      [[maybe_unused]] auto _ = child.m_pagemap.unmap_range(c->start, c->size_bytes());
      [[maybe_unused]] bool erased = child.m_vma_tree.erase(c->start.value());
      if (c->vm_object) {
        c->vm_object->detach(c);
        c->vm_object->drop_ref();
      }

      release_vma(c);
      c = next;
    }

    child.m_vma_list_head = child.m_vma_list_tail = nullptr;

    for (std::size_t i = 0; i < vma_count; ++i) {
      if (parent_shadows[i]) {
        parent_shadows[i]->drop_ref();
      }
    }

    heap::kfree(parent_shadows);
    return std::unexpected(error);
  };

  std::size_t idx = 0;
  for (const VMArea* curr = m_vma_list_head; curr; curr = curr->next_vma, ++idx) {
    VMArea* child_vma = allocate_vma();
    if (!child_vma) [[unlikely]] {
      return abort();
    }

    *child_vma = *curr;
    child_vma->vm_object = nullptr;  // set below, together with the reference it needs
    child_vma->space = &child;
    child_vma->next_mapping = child_vma->prev_mapping = nullptr;
    child_vma->fault_count = 0;

    if (!child.m_vma_tree.insert(child_vma->start.value(), child_vma)) [[unlikely]] {
      release_vma(child_vma);
      return abort();
    }

    child.link_vma(child_vma);

    // Wired VMAs have no object to fault from, so the child gets the same translations now.
    if (!curr->vm_object) {
      std::size_t bpp = curr->page_bytes();
      for (VirtualAddress page = curr->start; page < curr->end;
           page += static_cast<VirtualAddress::OffsetType>(bpp)) {
        auto trans = m_pagemap.translate(page);
        if (!trans) {
          continue;
        }

        if (!child.m_pagemap.map(page, trans->phys_address, curr->flags.get_access(), trans->cache,
                                 trans->pkey, curr->flags.get_page_size())) {
          return abort();
        }
      }

      continue;
    }

    AccessFlags access = curr->flags.get_access();
    if (has_flag(access, AccessFlags::Shared) || has_flag(access, AccessFlags::Mmio)) {
      curr->vm_object->add_ref();
      child_vma->vm_object = curr->vm_object;
      child_vma->vm_object->attach(child_vma);
      continue;
    }

    // Either side may come to copy every page, so each shadow charges all of it to its own quota.
    auto child_commit = QuotaCharge::take(child.m_quota.get(), curr->size_bytes());
    auto parent_commit = QuotaCharge::take(m_quota.get(), curr->size_bytes());
    if (!child_commit || !parent_commit) [[unlikely]] {
      return abort(!child_commit ? child_commit.error() : parent_commit.error());
    }

    VMObject* child_shadow = curr->vm_object->create_shadow_clone();
    if (!child_shadow) [[unlikely]] {
      return abort();
    }

    child_shadow->adopt_commit(std::move(*child_commit));
    child_vma->vm_object = child_shadow;
    child_shadow->attach(child_vma);
    child_vma->flags.set_access(access | AccessFlags::CopyOnWrite);

    parent_shadows[idx] = curr->vm_object->create_shadow_clone();
    if (!parent_shadows[idx]) [[unlikely]] {
      return abort();
    }

    parent_shadows[idx]->adopt_commit(std::move(*parent_commit));
  }

  // Commit. Nothing below can fail. The original object becomes read-only for both
  // sides, so every writable translation of it in the parent has to go.
  idx = 0;
  for (VMArea* curr = m_vma_list_head; curr; curr = curr->next_vma, ++idx) {
    VMObject* parent_shadow = parent_shadows[idx];
    if (!parent_shadow) {
      continue;
    }

    m_pagemap.write_protect_range(curr->start, curr->size_bytes());

    // The VMA's reference to the original is handed over to the shadow, which took its own. Its
    // translations of the original's frames stay, read-only, and are the shadow's to find now.
    VMObject* original = curr->vm_object;
    original->hand_mapping_to_shadow(curr, parent_shadow);
    curr->flags.set_access(curr->flags.get_access() | AccessFlags::CopyOnWrite);
    original->drop_ref();
  }

  heap::kfree(parent_shadows);
  return {};
}
}  // namespace kernel::memory::vmm
