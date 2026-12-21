module erebus.kernel;

import std;
import :base;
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
std::expected<void, Error> AddressSpace::protect(VirtualAddress addr, std::size_t size_bytes,
                                                 AccessFlags new_flags) noexcept {
  if (!addr.is_aligned(PAGE_SIZE) || !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size_bytes == 0) {
    return {};
  }

  auto end_opt = addr.checked_add(size_bytes);
  if (!end_opt) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  WriteGuard guard{*this};

  VirtualAddress end_addr = *end_opt;
  auto first = isolate_range(addr, end_addr);
  if (!first) {
    return std::unexpected(first.error());
  }

  // Shared or device memory may lose permissions but never gain them, and wired non-object VMAs
  // cannot re-fault translations dropped by PROT_NONE.
  VMArea* end_vma = nullptr;
  bool cannot_grant = false;
  for (VMArea* vma = *first; vma && vma->start < end_addr; vma = vma->next_vma) {
    AccessFlags gained = new_flags & PROTECTION_FLAGS & ~vma->flags.get_access();
    bool wired_unrecoverable = vma->flags.get_is_wired() && !vma->vm_object &&
                               (vma->flags.get_access() & PROTECTION_FLAGS) == AccessFlags::None &&
                               (new_flags & PROTECTION_FLAGS) != AccessFlags::None;
    cannot_grant |= (gained != AccessFlags::None && vma->flags.get_type() != VMAType::Anonymous) ||
                    wired_unrecoverable;
    end_vma = vma;
  }

  if (cannot_grant) [[unlikely]] {
    coalesce_range(end_vma, addr);
    return std::unexpected(Error::AccessDenied);
  }

  bool multi_vma = (*first)->next_vma != nullptr && (*first)->next_vma->start < end_addr;
  VirtualAddress flushed_end = addr;
  std::expected<void, Error> result{};

  for (VMArea* vma = *first; vma && vma->start < end_addr; vma = vma->next_vma) {
    // Only the permissions change. Copy-on-write, sharing, user access and the like describe
    // what the mapping is, and a protection change must not quietly turn them off.
    AccessFlags old_access = vma->flags.get_access();
    AccessFlags updated = (old_access & ~PROTECTION_FLAGS) | (new_flags & PROTECTION_FLAGS);

    // Page tables first, so that a failure leaves this VMA consistent with its mappings.
    result = m_pagemap.protect_virtual_range(vma->start, vma->size_bytes(), updated, !multi_vma);
    if (!result) [[unlikely]] {
      break;
    }

    vma->flags.set_access(updated);
    flushed_end = vma->end;
  }

  if (multi_vma && flushed_end > addr) {
    tlb::ShootdownCoordinator::broadcast(&m_pagemap, addr,
                                         static_cast<std::size_t>(flushed_end - addr));
  }

  coalesce_range(end_vma, addr);
  return result;
}

std::expected<void, Error> AddressSpace::lock_memory(VirtualAddress addr,
                                                     std::size_t size_bytes) noexcept {
  if (!addr.is_aligned(PAGE_SIZE) || !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size_bytes == 0) {
    return {};
  }

  auto end_opt = addr.checked_add(size_bytes);
  if (!end_opt) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  WriteGuard guard{*this};

  VirtualAddress end_addr = *end_opt;
  auto first = isolate_range(addr, end_addr);
  if (!first) {
    return std::unexpected(first.error());
  }

  VMArea* last = nullptr;
  std::expected<void, Error> result{};

  for (VMArea* vma = *first; vma && vma->start < end_addr && result; vma = vma->next_vma) {
    vma->flags.set_is_locked(true);
    last = vma;

    // Wired VMAs are fully mapped already.
    if (!vma->vm_object) {
      continue;
    }

    AccessFlags fault_type = has_flag(vma->flags.get_access(), AccessFlags::Write)
                                 ? AccessFlags::Write
                                 : AccessFlags::Read;
    std::size_t bpp = vma->page_bytes();

    for (VirtualAddress page = vma->start; page < vma->end;
         page += static_cast<VirtualAddress::OffsetType>(bpp)) {
      if (!m_pagemap.translate(page)) {
        result = resolve_vma_fault_waiting(vma, page, fault_type);
        if (!result) [[unlikely]] {
          break;
        }
      }
    }
  }

  coalesce_range(last, addr);
  return result;
}

auto AddressSpace::unlock_memory(VirtualAddress addr, std::size_t size_bytes) noexcept
    -> std::expected<void, Error> {
  if (!addr.is_aligned(PAGE_SIZE) || !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size_bytes == 0) {
    return {};
  }

  auto end_opt = addr.checked_add(size_bytes);
  if (!end_opt) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  WriteGuard guard{*this};

  VirtualAddress end_addr = *end_opt;
  auto first = isolate_range(addr, end_addr);
  if (!first) {
    return std::unexpected(first.error());
  }

  VMArea* last = nullptr;
  for (VMArea* vma = *first; vma && vma->start < end_addr; vma = vma->next_vma) {
    vma->flags.set_is_locked(false);
    last = vma;
  }

  coalesce_range(last, addr);
  return {};
}

auto AddressSpace::evict_page(VirtualAddress addr) noexcept -> std::expected<void, Error> {
  WriteGuard guard{*this};

  const VMArea* vma = find_vma(addr);
  if (!vma) {
    return std::unexpected(Error::NotMapped);
  }

  if (vma->flags.get_is_wired() || vma->flags.get_is_locked()) {
    return std::unexpected(Error::SecurityViolation);
  }

  std::size_t bytes_per_page = vma->page_bytes();
  return m_pagemap.unmap_range(addr.align_down(bytes_per_page), bytes_per_page);
}
}  // namespace kernel::memory::vmm
