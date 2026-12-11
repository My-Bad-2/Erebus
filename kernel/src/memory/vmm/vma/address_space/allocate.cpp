#include "hal/smp/percpu.hpp"
#include "memory/vmm/rmap.hpp"
#include "memory/vmm/vma/vm_object.hpp"
#include "memory/vmm/vma/vma.hpp"

namespace kernel::memory::vmm {
namespace {
void init_vma(AddressSpace* space, VMArea* vma, VirtualAddress addr, std::size_t size_bytes,
              AccessFlags access, CacheMode cache, PageSize page_size, VMAType type,
              NUMAPolicy numa, std::uint8_t pkey) noexcept {
  vma->space = space;
  vma->next_mapping = vma->prev_mapping = nullptr;
  vma->start = addr;
  vma->end = addr + static_cast<VirtualAddress::OffsetType>(size_bytes);

  vma->flags.clear();
  vma->flags.set_access(access);
  vma->flags.set_cache(cache);
  vma->flags.set_page_size(page_size);
  vma->flags.set_type(type);
  vma->flags.set_numa(numa);
  vma->flags.set_pkey(pkey);

  vma->vm_object = nullptr;
  vma->object_offset = 0;
  vma->fault_count = 0;
  vma->preferred_numa_node = hw::percpu::numa_node_id();
}
}  // namespace

auto AddressSpace::alloc(std::size_t size_bytes, AccessFlags access, CacheMode cache,
                         PageSize page_size, VMAType type, std::uint8_t pkey,
                         VirtualAddress hint) noexcept -> std::expected<VirtualAddress, Error> {
  if (size_bytes == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t bytes_per_page = get_page_bytes(page_size);
  const auto aligned_opt = klib::maths::align_up_checked(size_bytes, bytes_per_page);
  if (!aligned_opt) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t aligned_size = *aligned_opt;

  if (hint && !hint.is_aligned(bytes_per_page)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  const auto hint_end = hint ? hint.checked_add(aligned_size) : std::optional<VirtualAddress>{};
  if (hint && !hint_end) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // All the range may come to hold counts from the start, before anything is allocated for it.
  // Device memory holds no pages of its own.
  const bool is_wired = type == VMAType::HardwareMMIO || has_flag(access, AccessFlags::Mmio);
  auto commit = QuotaCharge::take(is_wired ? nullptr : m_quota.get(), aligned_size);
  if (!commit) [[unlikely]] {
    return std::unexpected(commit.error());
  }

  // Object pages are indexed from the start of the VMA, and a stack grows down. Leave enough
  // indices below the initial range for it to reach its maximum size.
  const bool is_stack = has_flag(access, AccessFlags::Stack);
  const std::size_t headroom_pages = is_stack ? MAX_STACK_BYTES / bytes_per_page : 0;

  // A user stack also gets the addresses it may grow into, as nothing else placed there could
  // ever move out of its way. Kernel stacks are not meant to grow at all.
  const std::size_t growth_gap =
      is_stack && has_flag(access, AccessFlags::User) && aligned_size < MAX_STACK_BYTES
          ? MAX_STACK_BYTES - aligned_size
          : 0;
  const auto total_gap_size = klib::maths::checked_add(aligned_size, growth_gap);
  if (!total_gap_size) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  VMArea* vma = allocate_vma();
  VMObject* obj = VMObject::create(type, page_size, headroom_pages + aligned_size / bytes_per_page,
                                   object_mobility());
  if (!vma || !obj) [[unlikely]] {
    if (vma) {
      release_vma(vma);
    }

    if (obj) {
      obj->drop_ref();
    }

    return std::unexpected(Error::OutOfMemory);
  }

  WriteGuard guard{*this};

  VirtualAddress addr = hint;
  Error failure = Error::Success;
  if (hint && !range_is_free(hint, *hint_end)) {
    failure = Error::AlreadyMapped;
  } else if (!hint && !((addr = find_free_gap(*total_gap_size, bytes_per_page)))) {
    failure = Error::OutOfMemory;
  }

  if (failure != Error::Success) [[unlikely]] {
    release_vma(vma);
    obj->drop_ref();
    return std::unexpected(failure);
  }

  if (!hint) {
    addr += static_cast<VirtualAddress::OffsetType>(growth_gap);
  }

  init_vma(this, vma, addr, aligned_size, access, cache, page_size, type, NUMAPolicy::FirstTouch,
           pkey);
  vma->flags.set_is_wired(is_wired);
  obj->adopt_commit(std::move(*commit));
  vma->vm_object = obj;  // the creation reference now belongs to the VMA
  vma->object_offset = headroom_pages;

  if (!m_vma_tree.insert(addr.value(), vma)) [[unlikely]] {
    release_vma(vma);
    obj->drop_ref();
    return std::unexpected(Error::OutOfMemory);
  }

  obj->attach(vma);
  link_vma(vma);

  if (has_flag(access, AccessFlags::Populate)) {
    const AccessFlags fault_type =
        has_flag(access, AccessFlags::Write) ? AccessFlags::Write : AccessFlags::Read;

    for (std::size_t i = 0; i < aligned_size; i += bytes_per_page) {
      const auto fault_res = resolve_vma_fault_waiting(
          vma, addr + static_cast<VirtualAddress::OffsetType>(i), fault_type);
      if (!fault_res) [[unlikely]] {
        [[maybe_unused]] auto _ = m_pagemap.unmap_range(addr, i);
        obj->detach(vma);
        unlink_vma(vma);
        [[maybe_unused]] const bool erased = m_vma_tree.erase(addr.value());
        obj->drop_ref();
        release_vma(vma);
        return std::unexpected(fault_res.error());
      }
    }
  }

  return addr;
}

std::expected<void, Error> AddressSpace::free(VirtualAddress addr) noexcept {
  WriteGuard guard{*this};

  VMArea* vma = nullptr;
  if (!m_vma_tree.get(addr.value(), vma)) {
    return std::unexpected(Error::NotMapped);
  }

  release_vma_locked(vma);
  return {};
}

std::expected<void, Error> AddressSpace::free_if_object(VirtualAddress addr,
                                                        const VMObject* expected_obj) noexcept {
  WriteGuard guard{*this};

  VMArea* vma = nullptr;
  if (!m_vma_tree.get(addr.value(), vma)) {
    return std::unexpected(Error::NotMapped);
  }

  if (vma->vm_object != expected_obj) {
    return std::unexpected(Error::InvalidArgument);
  }

  release_vma_locked(vma);
  return {};
}

std::expected<void, Error> AddressSpace::free_containing(VirtualAddress addr) noexcept {
  WriteGuard guard{*this};

  VMArea* vma = find_vma(addr);
  if (vma == nullptr) {
    return std::unexpected(Error::NotMapped);
  }

  release_vma_locked(vma);
  return {};
}

void AddressSpace::release_vma_locked(VMArea* vma) noexcept {
  const VirtualAddress addr = vma->start;
  unlink_vma(vma);
  [[maybe_unused]] const bool erased = m_vma_tree.erase(addr.value());

  // unmap_range() flushes the TLBs first. Only then does the VMA leave the object's list, so a
  // walker that can't find it can't leave a translation behind.
  [[maybe_unused]] auto _ = m_pagemap.unmap_range(vma->start, vma->size_bytes());
  if (vma->vm_object) {
    vma->vm_object->detach(vma);
    vma->vm_object->drop_ref();
  }

  release_vma(vma);
}

std::expected<VirtualAddress, Error> AddressSpace::realloc(VirtualAddress old_addr,
                                                           std::size_t new_size) noexcept {
  WriteGuard guard{*this};

  VMArea* vma = nullptr;
  if (!m_vma_tree.get(old_addr.value(), vma)) {
    return std::unexpected(Error::NotMapped);
  }

  if (!vma->vm_object || vma->flags.get_is_wired()) {
    return std::unexpected(Error::InvalidState);
  }

  const std::size_t bytes_per_page = vma->page_bytes();
  const auto new_aligned_opt = klib::maths::align_up_checked(new_size, bytes_per_page);
  if (!new_aligned_opt) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t new_aligned = *new_aligned_opt;
  const std::size_t old_size = vma->size_bytes();

  if (new_aligned <= old_size) {
    return old_addr;
  }

  const std::size_t needed_pages = vma->object_offset + new_aligned / bytes_per_page;
  const auto grow_end = vma->start.checked_add(new_aligned);
  if (!grow_end) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // What the object may come to hold grows with it, and counts against what it did before.
  const std::size_t added = new_aligned - old_size;
  if (const auto charged = vma->vm_object->commit_more(added); !charged) [[unlikely]] {
    return std::unexpected(charged.error());
  }

  if (range_is_free(vma->end, *grow_end)) {
    vma->vm_object->move_mapping(vma, vma->start, *grow_end, vma->object_offset);
    vma->vm_object->expand_max_pages(needed_pages);
    return old_addr;
  }

  const VirtualAddress new_addr = find_free_gap(new_aligned, bytes_per_page);
  if (!new_addr || !new_addr.checked_add(new_aligned)) [[unlikely]] {
    vma->vm_object->commit_less(added);
    return std::unexpected(Error::OutOfMemory);
  }

  // Claim the new key first: it is the only step that can fail.
  if (!m_vma_tree.insert(new_addr.value(), vma)) [[unlikely]] {
    vma->vm_object->commit_less(added);
    return std::unexpected(Error::OutOfMemory);
  }

  // The object keeps the pages, so dropping the old translations is all a move needs. They
  // fault back in at the new address.
  [[maybe_unused]] auto _ = m_pagemap.unmap_range(old_addr, old_size);

  unlink_vma(vma);
  [[maybe_unused]] const bool erased = m_vma_tree.erase(old_addr.value());

  vma->vm_object->move_mapping(vma, new_addr,
                               new_addr + static_cast<VirtualAddress::OffsetType>(new_aligned),
                               vma->object_offset);
  vma->vm_object->expand_max_pages(needed_pages);
  link_vma(vma);

  return new_addr;
}

auto AddressSpace::map_object(VMObject* existing_obj, std::size_t size_bytes,
                              std::size_t obj_offset_pages, AccessFlags access, CacheMode cache,
                              PageSize page_size, VMAType type, std::uint8_t pkey,
                              VirtualAddress hint) noexcept
    -> std::expected<VirtualAddress, Error> {
  if (!existing_obj || size_bytes == 0) {
    return std::unexpected(Error::InvalidArgument);
  }

  // Offsets into the object are in its own page size.
  if (existing_obj->page_size() != page_size) {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t bytes_per_page = get_page_bytes(page_size);
  const auto aligned_opt = klib::maths::align_up_checked(size_bytes, bytes_per_page);
  if (!aligned_opt) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t aligned_size = *aligned_opt;
  if (hint && !hint.is_aligned(bytes_per_page)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  const auto hint_end = hint ? hint.checked_add(aligned_size) : std::optional<VirtualAddress>{};
  if (hint && !hint_end) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  VMArea* vma = allocate_vma();
  if (!vma) {
    return std::unexpected(Error::OutOfMemory);
  }

  WriteGuard guard{*this};

  VirtualAddress addr = hint;
  if (hint ? !range_is_free(hint, *hint_end)
           : !((addr = find_free_gap(aligned_size, bytes_per_page)))) [[unlikely]] {
    release_vma(vma);
    return std::unexpected(hint ? Error::AlreadyMapped : Error::OutOfMemory);
  }

  const AccessFlags final_access = access | AccessFlags::Shared;
  init_vma(this, vma, addr, aligned_size, final_access, cache, page_size, type,
           NUMAPolicy::FirstTouch, pkey);
  vma->flags.set_is_wired(type == VMAType::HardwareMMIO ||
                          has_flag(final_access, AccessFlags::Mmio));

  if (!m_vma_tree.insert(addr.value(), vma)) [[unlikely]] {
    release_vma(vma);
    return std::unexpected(Error::OutOfMemory);
  }

  existing_obj->add_ref();
  vma->vm_object = existing_obj;
  vma->object_offset = obj_offset_pages;
  existing_obj->attach(vma);
  link_vma(vma);

  return addr;
}

auto AddressSpace::map_mmio(PhysicalAddress phys_base, std::size_t size_bytes, AccessFlags access,
                            CacheMode cache, PageSize page_size, std::uint8_t pkey,
                            VirtualAddress hint) noexcept -> std::expected<VirtualAddress, Error> {
  if (size_bytes == 0) {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t bytes_per_page = get_page_bytes(page_size);
  const auto aligned_opt = klib::maths::align_up_checked(size_bytes, bytes_per_page);
  if (!aligned_opt) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t aligned_size = *aligned_opt;
  if (!phys_base.is_aligned(bytes_per_page) || (hint && !hint.is_aligned(bytes_per_page))) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (!phys_base.checked_add(aligned_size)) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const auto hint_end = hint ? hint.checked_add(aligned_size) : std::optional<VirtualAddress>{};
  if (hint && !hint_end) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  VMArea* vma = allocate_vma();
  if (!vma) {
    return std::unexpected(Error::OutOfMemory);
  }

  WriteGuard guard{*this};

  // Promote 2 MiB VA alignment when a 4KiB MMIO mapping can cover atleast one aligned 2 MiB frame;
  // fallback to 4 KiB alignment if the virtual address space is fragmented.
  const std::size_t phys_2m_head = phys_base.align_up(PAGE_SIZE_2MB) - phys_base;
  const bool can_use_2m = page_size == PageSize::Size4K && aligned_size >= phys_2m_head &&
                          (aligned_size - phys_2m_head) >= PAGE_SIZE_2MB;

  VirtualAddress addr = hint;
  if (hint) {
    if (!range_is_free(hint, *hint_end)) [[unlikely]] {
      release_vma(vma);
      return std::unexpected(Error::AlreadyMapped);
    }
  } else {
    if (can_use_2m && phys_base.is_aligned(PAGE_SIZE_2MB)) {
      addr = find_free_gap(aligned_size, PAGE_SIZE_2MB);
    }

    if (!addr) {
      addr = find_free_gap(aligned_size, bytes_per_page);
    }

    if (!addr) [[unlikely]] {
      release_vma(vma);
      return std::unexpected(Error::OutOfMemory);
    }
  }

  const AccessFlags final_access = access | AccessFlags::Mmio;
  init_vma(this, vma, addr, aligned_size, final_access, cache, page_size, VMAType::HardwareMMIO,
           NUMAPolicy::StrictLocal, pkey);
  vma->flags.set_is_wired(true);

  std::size_t mapped = 0;
  while (mapped < aligned_size) {
    const std::size_t remaining = aligned_size - mapped;
    const VirtualAddress::OffsetType offset = mapped;
    const VirtualAddress curr_virt = addr + offset;
    const PhysicalAddress curr_phys = phys_base + offset;

    PageSize step = page_size;
    if (page_size == PageSize::Size4K && remaining >= PAGE_SIZE_2MB &&
        curr_virt.is_aligned(PAGE_SIZE_2MB) && curr_phys.is_aligned(PAGE_SIZE_2MB)) {
      step = PageSize::Size2M;
    }

    auto map_res = m_pagemap.map(curr_virt, curr_phys, final_access, cache, pkey, step);
    if (!map_res) [[unlikely]] {
      [[maybe_unused]] auto _ = m_pagemap.unmap_range(addr, mapped);
      release_vma(vma);
      return std::unexpected(map_res.error());
    }

    mapped += get_page_bytes(step);
  }

  if (!m_vma_tree.insert(addr.value(), vma)) [[unlikely]] {
    [[maybe_unused]] auto _ = m_pagemap.unmap_range(addr, aligned_size);
    release_vma(vma);
    return std::unexpected(Error::OutOfMemory);
  }

  link_vma(vma);

  return addr;
}

auto AddressSpace::create_alias(VirtualAddress src_addr, std::size_t size_bytes,
                                AccessFlags alias_flags) noexcept
    -> std::expected<VirtualAddress, Error> {
  if (!src_addr.is_aligned(PAGE_SIZE) || !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size_bytes == 0 || !src_addr.checked_add(size_bytes)) {
    return std::unexpected(Error::InvalidArgument);
  }

  VMArea* vma = allocate_vma();
  if (!vma) {
    return std::unexpected(Error::OutOfMemory);
  }

  WriteGuard guard{*this};

  const VirtualAddress alias_addr = find_free_gap(size_bytes, PAGE_SIZE);
  if (!alias_addr) [[unlikely]] {
    release_vma(vma);
    return std::unexpected(Error::OutOfMemory);
  }

  init_vma(this, vma, alias_addr, size_bytes, alias_flags, CacheMode::WriteBack, PageSize::Size4K,
           VMAType::Anonymous, NUMAPolicy::FirstTouch, 0);
  vma->flags.set_is_wired(true);

  const bool wants_write = has_flag(alias_flags, AccessFlags::Write);
  std::size_t mapped_bytes = 0;

  const auto fail = [&](const Error err) -> std::expected<VirtualAddress, Error> {
    [[maybe_unused]] auto _ = m_pagemap.unmap_range(alias_addr, mapped_bytes);
    release_vma(vma);
    return std::unexpected(err);
  };

  // The translation of at, faulted in if need be, its frame kept in place from then on: the alias
  // reaches it behind the object's back. One that went stale meanwhile is looked up again.
  const auto reach = [&](const VirtualAddress at) -> std::expected<TranslationResult, Error> {
    while (true) {
      auto trans = m_pagemap.translate(at);
      VMArea* src_vma = find_vma(at);

      // A writable alias of copy-on-write memory must see the private copy, or writes through it
      // would land in a shared page.
      const bool needs_cow_break =
          trans && wants_write &&
          (has_flag(trans->flags, AccessFlags::CopyOnWrite) ||
           (src_vma && has_flag(src_vma->flags.get_access(), AccessFlags::CopyOnWrite)));
      if (!trans || needs_cow_break) {
        if (!src_vma || !src_vma->vm_object) {
          return std::unexpected(Error::NotMapped);
        }

        const bool src_writable = has_flag(src_vma->flags.get_access(), AccessFlags::Write);
        if (needs_cow_break && !src_writable) {
          return std::unexpected(Error::AccessDenied);
        }

        const AccessFlags fault_type =
            (wants_write && src_writable) ? AccessFlags::Write : AccessFlags::Read;
        if (const auto fault_res = resolve_vma_fault_waiting(src_vma, at, fault_type); !fault_res) {
          return std::unexpected(fault_res.error());
        }

        continue;
      }

      // NotFound: no reference to take, or no longer its object's page (it moved, or the allocator
      // never handed it out).
      const std::size_t pin_bytes = (src_vma && src_vma->vm_object)
                                        ? src_vma->page_bytes()
                                        : get_page_bytes(trans->mapped_size);
      const PhysicalAddress head = trans->phys_address.align_down(pin_bytes);
      const auto pinned = rmap::pin(head);
      if (!pinned && pinned.error() != Error::WouldBlock && pinned.error() != Error::NotFound)
          [[unlikely]] {
        return std::unexpected(pinned.error());
      }

      if (const auto again = m_pagemap.translate(at);
          again && again->phys_address == trans->phys_address &&
          (pinned || pinned.error() == Error::NotFound)) {
        return *again;
      }

      hw::pause();  // On its way to another frame, which cannot be preempted.
    }
  };

  for (std::size_t i = 0; i < size_bytes; i += PAGE_SIZE) {
    const auto trans = reach(src_addr + static_cast<VirtualAddress::OffsetType>(i));
    if (!trans) {
      return fail(trans.error());
    }

    // translate() already points at the exact 4 KiB frame, even inside a huge page.
    if (auto map_res = m_pagemap.map(alias_addr + static_cast<VirtualAddress::OffsetType>(i),
                                     trans->phys_address, alias_flags, trans->cache, trans->pkey,
                                     PageSize::Size4K);
        !map_res) {
      return fail(map_res.error());
    }

    mapped_bytes += PAGE_SIZE;
  }

  if (!m_vma_tree.insert(alias_addr.value(), vma)) [[unlikely]] {
    return fail(Error::OutOfMemory);
  }

  link_vma(vma);

  return alias_addr;
}
}  // namespace kernel::memory::vmm
