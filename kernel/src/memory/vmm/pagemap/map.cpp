module;

#include <macros/static_call.hpp>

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
using VoidResult = std::expected<void, Error>;
}  // namespace

namespace detail {
DECLARE_STATIC_CALL(VoidResult, map_1gb_sc, PageMap&, VirtualAddress, PhysicalAddress, AccessFlags,
                    CacheMode, std::uint8_t);
DEFINE_STATIC_CALL(map_1gb_sc, PageMap1G::map_emulated);
REGISTER_STATIC_CALL_ALT(map_1gb_sc, PageMap1G::map_hw, hw::Feature::GIB);
}  // namespace detail

std::expected<void, Error> PageMap::map_1gb_native(VirtualAddress virt, PhysicalAddress phys,
                                                   AccessFlags flags, CacheMode cache,
                                                   std::uint8_t pkey) noexcept {
  auto pte_res = walk(virt, true, PageSize::Size1G);
  if (!pte_res) [[unlikely]] {
    return std::unexpected(pte_res.error());
  }

  PageTableEntry* pte = *pte_res;
  PTEntry desired =
      PageTableEntry::build_schema(phys, leaf_flags(virt, flags), cache, PageSize::Size1G, pkey);

  PTEntry expected = pte->load(std::memory_order_acquire);
  while (!expected.get_present()) {
    if (pte->cas(expected, desired, std::memory_order_release, std::memory_order_acquire))
        [[likely]] {
      return {};
    }
  }

  return std::unexpected(Error::AlreadyMapped);
}

std::expected<void, Error> PageMap::map_1gb_as_2mb(VirtualAddress virt, PhysicalAddress phys,
                                                   AccessFlags flags, CacheMode cache,
                                                   std::uint8_t pkey) noexcept {
  if (!virt.is_aligned(PAGE_SIZE_1GB) || !phys.is_aligned(PAGE_SIZE_1GB)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  auto pdpte_res = walk(virt, true, PageSize::Size1G);
  if (!pdpte_res) [[unlikely]] {
    return std::unexpected(pdpte_res.error());
  }

  AccessFlags lflags = leaf_flags(virt, flags);
  auto entry_for = [&](std::uint32_t i) {
    PhysicalAddress offset_phys =
        phys + static_cast<PhysicalAddress::OffsetType>(i * PAGE_SIZE_2MB);
    return PageTableEntry::build_schema(offset_phys, lflags, cache, PageSize::Size2M, pkey);
  };

  PageTableEntry* pdpte = *pdpte_res;
  while (true) {
    PTEntry pdpte_entry = pdpte->load(std::memory_order_acquire);

    // Nothing there yet: build a complete page directory and install it in one go.
    if (!pdpte_entry.get_present()) [[likely]] {
      auto new_page_res = pmm::alloc_pages_zeroed(pmm::PageMobility::Unmovable, 0);
      if (!new_page_res) [[unlikely]] {
        return std::unexpected(Error::OutOfMemory);
      }

      auto* pd_table = DirectMap::phys_to_virt(*new_page_res).as<PageTableEntry>();
      for (std::uint32_t i = 0; i < MAX_PAGE_ENTRIES; ++i) {
        pd_table[i].store(entry_for(i), std::memory_order_relaxed);
      }

      PTEntry dir_schema = PageTableEntry::build_directory(*new_page_res, !virt.is_upper_half());
      if (pdpte->cas(pdpte_entry, dir_schema, std::memory_order_release, std::memory_order_acquire))
          [[likely]] {
        return {};
      }

      // Another CPU installed something first; look again.
      pmm::free_pages(*new_page_res, 0);
      continue;
    }

    if (pdpte_entry.get_huge()) [[unlikely]] {
      return std::unexpected(Error::AlreadyMapped);
    }

    // A directory already exists: fill all 512 slots, or none.
    PageTableEntry* pd_table =
        DirectMap::phys_to_virt(PhysicalAddress::from_pfn(pdpte_entry.get_pfn_4k()))
            .as<PageTableEntry>();

    for (std::uint32_t i = 0; i < MAX_PAGE_ENTRIES; ++i) {
      PTEntry expected = pd_table[i].load(std::memory_order_acquire);
      bool installed = false;

      while (!expected.get_present()) {
        if (pd_table[i].cas(expected, entry_for(i), std::memory_order_release,
                            std::memory_order_acquire)) [[likely]] {
          installed = true;
          break;
        }
      }

      if (!installed) [[unlikely]] {
        if (i > 0) {
          [[maybe_unused]] auto _ = unmap_range(virt, static_cast<std::size_t>(i) * PAGE_SIZE_2MB);
        }

        return std::unexpected(Error::AlreadyMapped);
      }
    }

    return {};
  }
}

std::expected<void, Error> PageMap::map(VirtualAddress virt, PhysicalAddress phys,
                                        AccessFlags flags, CacheMode cache, std::uint8_t pkey,
                                        PageSize size) noexcept {
  std::size_t page_size_bytes = get_page_bytes(size);
  if (!is_valid_range(virt, page_size_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (detail::user_in_kernel_half(virt, flags)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  if (!virt.is_aligned(page_size_bytes) || !phys.is_aligned(page_size_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size == PageSize::Size1G) [[unlikely]] {
    return detail::map_1gb_sc(*this, virt, phys, flags, cache, pkey);
  }

  auto pte_res = walk(virt, true, size);
  if (!pte_res) [[unlikely]] {
    return std::unexpected(pte_res.error());
  }

  PageTableEntry* pte = *pte_res;
  PTEntry desired = PageTableEntry::build_schema(phys, leaf_flags(virt, flags), cache, size, pkey);

  PTEntry expected = pte->load(std::memory_order_acquire);
  while (!expected.get_present()) {
    if (pte->cas(expected, desired, std::memory_order_release, std::memory_order_acquire))
        [[likely]] {
      return {};
    }
  }

  return std::unexpected(Error::AlreadyMapped);
}

std::expected<void, Error> PageMap::map_range(VirtualAddress start_virt, PhysicalAddress start_phys,
                                              std::size_t size_bytes, AccessFlags flags,
                                              CacheMode cache, std::uint8_t pkey) noexcept {
  if (!is_valid_range(start_virt, size_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (detail::user_in_kernel_half(start_virt, flags)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  if (!start_virt.is_aligned(PAGE_SIZE) || !start_phys.is_aligned(PAGE_SIZE) ||
      !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  AccessFlags lflags = leaf_flags(start_virt, flags);

  VirtualAddress curr_virt = start_virt;
  PhysicalAddress curr_phys = start_phys;
  std::size_t remaining = size_bytes;

  auto fail = [&](Error err) -> std::expected<void, Error> {
    [[maybe_unused]] auto _ = unmap_range(start_virt, size_bytes - remaining);
    return std::unexpected(err);
  };

  auto advance = [&](std::size_t bytes) {
    curr_virt += static_cast<VirtualAddress::OffsetType>(bytes);
    curr_phys += static_cast<PhysicalAddress::OffsetType>(bytes);
    remaining -= bytes;
  };

  // The biggest page that both addresses are aligned for and that still fits.
  auto best_size = [&]() {
    for (PageSize size : {PageSize::Size1G, PageSize::Size2M}) {
      std::size_t bytes = get_page_bytes(size);
      if (remaining >= bytes && curr_virt.is_aligned(bytes) && curr_phys.is_aligned(bytes)) {
        return size;
      }
    }

    return PageSize::Size4K;
  };

  while (remaining > 0) {
    if (PageSize huge = best_size(); huge != PageSize::Size4K) {
      if (auto res = map(curr_virt, curr_phys, flags, cache, pkey, huge); !res) [[unlikely]] {
        return fail(res.error());
      }

      advance(get_page_bytes(huge));
      continue;
    }

    // 4 KiB pages up to the end of the current page table: one walk for the whole batch.
    std::size_t bytes_to_table_end = PAGE_SIZE_2MB - curr_virt.page_offset(PAGE_SIZE_2MB);
    std::size_t batch_bytes = std::min(remaining, bytes_to_table_end);

    auto pt_res = walk(curr_virt, true, PageSize::Size4K);
    if (!pt_res) [[unlikely]] {
      return fail(pt_res.error());
    }

    PageTableEntry* pte = *pt_res;
    for (std::size_t i = 0; i < batch_bytes / PAGE_SIZE; ++i) {
      PhysicalAddress offset_phys =
          curr_phys + static_cast<PhysicalAddress::OffsetType>(i * PAGE_SIZE);
      PTEntry desired =
          PageTableEntry::build_schema(offset_phys, lflags, cache, PageSize::Size4K, pkey);

      PTEntry expected = pte[i].load(std::memory_order_acquire);
      bool installed = false;
      while (!expected.get_present()) {
        if (pte[i].cas(expected, desired, std::memory_order_release, std::memory_order_acquire))
            [[likely]] {
          installed = true;
          break;
        }
      }

      if (!installed) [[unlikely]] {
        remaining -= i * PAGE_SIZE;  // so fail() also undoes this batch's pages
        return fail(Error::AlreadyMapped);
      }
    }

    advance(batch_bytes);
  }

  return {};
}
}  // namespace kernel::memory::vmm
