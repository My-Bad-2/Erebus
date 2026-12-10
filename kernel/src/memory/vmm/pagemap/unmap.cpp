#include "memory/pmm.hpp"
#include "memory/vmm/pagemap/pagemap.hpp"
#include "memory/vmm/pagemap/tlb.hpp"
#include "patch/static_call.hpp"
#include "utils/rcu/rcu.hpp"

namespace kernel::memory::vmm {
namespace {
using UnmapResult = std::expected<PhysicalAddress, Error>;
}  // namespace

namespace detail {
struct PageMap1G {
  static UnmapResult unmap_emulated(PageMap& map, VirtualAddress virt) noexcept {
    return map.unmap_1gb_as_2mb(virt);
  }

  static UnmapResult unmap_hw(PageMap& map, VirtualAddress virt) noexcept {
    return map.unmap_1gb_native(virt);
  }

  static bool clear_if_emulated(PageMap& map, VirtualAddress virt, PhysicalAddress phys) noexcept {
    return map.clear_if_1gb_emulated(virt, phys);
  }

  static bool clear_if_hw(PageMap& map, VirtualAddress virt, PhysicalAddress phys) noexcept {
    return map.clear_if_leaf(virt, phys, PageSize::Size1G);
  }
};

DECLARE_STATIC_CALL(UnmapResult, unmap_1gb_sc, PageMap&, VirtualAddress);
DEFINE_STATIC_CALL(unmap_1gb_sc, PageMap1G::unmap_emulated);
REGISTER_STATIC_CALL_ALT(unmap_1gb_sc, PageMap1G::unmap_hw, hw::Feature::GIB);

DECLARE_STATIC_CALL(bool, clear_if_1gb_sc, PageMap&, VirtualAddress, PhysicalAddress);
DEFINE_STATIC_CALL(clear_if_1gb_sc, PageMap1G::clear_if_emulated);
REGISTER_STATIC_CALL_ALT(clear_if_1gb_sc, PageMap1G::clear_if_hw, hw::Feature::GIB);
}  // namespace detail

std::expected<PhysicalAddress, Error> PageMap::unmap_1gb_native(VirtualAddress virt) noexcept {
  auto pte_res = walk(virt, false, PageSize::Size1G);
  if (!pte_res) [[unlikely]] {
    return std::unexpected(pte_res.error());
  }

  PageTableEntry* pte = *pte_res;
  PTEntry expected = pte->load(std::memory_order_acquire);

  while (true) {
    if (!expected.get_present()) [[unlikely]] {
      return std::unexpected(Error::NotMapped);
    }

    if (!expected.get_huge()) [[unlikely]] {
      return std::unexpected(Error::InvalidFlags);
    }

    if (pte->cas(expected, PTEntry{}, std::memory_order_release, std::memory_order_acquire))
        [[likely]] {
      break;
    }
  }

  tlb::ShootdownCoordinator::broadcast(this, virt, PAGE_SIZE_1GB, PageSize::Size1G);

  const auto addr_res = PageTableEntry{expected.raw()}.extract_address(PageSize::Size1G);
  if (!addr_res) [[unlikely]] {
    return std::unexpected(Error::NotMapped);
  }

  return *addr_res;
}

std::expected<PhysicalAddress, Error> PageMap::unmap_1gb_as_2mb(VirtualAddress virt) noexcept {
  if (!virt.is_aligned(PAGE_SIZE_1GB)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  auto pdpte_res = walk(virt, false, PageSize::Size1G);
  if (!pdpte_res) [[unlikely]] {
    return std::unexpected(pdpte_res.error());
  }

  PageTableEntry* pdpte = *pdpte_res;
  PTEntry expected = pdpte->load(std::memory_order_acquire);

  while (true) {
    if (!expected.get_present()) [[unlikely]] {
      return std::unexpected(Error::NotMapped);
    }

    if (expected.get_huge()) [[unlikely]] {
      return std::unexpected(Error::InvalidFlags);
    }

    if (pdpte->cas(expected, PTEntry{}, std::memory_order_release, std::memory_order_acquire))
        [[likely]] {
      break;
    }
  }

  // Flush before the directory is freed, or a CPU could keep walking it from its
  // paging-structure caches.
  tlb::ShootdownCoordinator::broadcast(this, virt, PAGE_SIZE_1GB, PageSize::Size2M);

  const PhysicalAddress pd_phys = PhysicalAddress::from_pfn(expected.get_pfn_4k());
  const auto* pd_table = DirectMap::phys_to_virt(pd_phys).as<PageTableEntry>();

  PhysicalAddress base_phys{};
  const PTEntry slot0 = pd_table[0].load(std::memory_order_relaxed);
  if (slot0.get_present()) {
    if (slot0.get_huge()) {
      if (const auto first = pd_table[0].extract_address(PageSize::Size2M)) {
        base_phys = *first;
      }
    } else {
      const auto* pt0 = DirectMap::phys_to_virt(PhysicalAddress::from_pfn(slot0.get_pfn_4k()))
                            .as<PageTableEntry>();
      if (const auto first = pt0[0].extract_address(PageSize::Size4K);
          first && pt0[0].is_present()) {
        base_phys = *first;
      }
    }
  }

  // Any 2 MiB slot shattered into a 4 KiB table must also be released after the grace period.
  for (std::uint32_t i = 0; i < MAX_PAGE_ENTRIES; ++i) {
    const PTEntry entry = pd_table[i].load(std::memory_order_relaxed);
    if (entry.get_present() && !entry.get_huge()) {
      free_table_later(PhysicalAddress::from_pfn(entry.get_pfn_4k()));
    }
  }

  free_table_later(pd_phys);
  return base_phys;
}

bool PageMap::unmap_if(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept {
  if (!clear_if(virt, phys, size)) {
    return false;
  }

  tlb::ShootdownCoordinator::broadcast(this, virt, get_page_bytes(size), size);
  return true;
}

bool PageMap::clear_if_1gb_emulated(VirtualAddress virt, PhysicalAddress phys) noexcept {
  // A 1 GiB page without hardware support is a directory of 2 MiB ones, the first of which says
  // where it is.
  const auto pdpte = walk(virt, false, PageSize::Size1G);
  if (!pdpte) {
    return false;
  }

  PTEntry expected = (*pdpte)->load(std::memory_order_acquire);
  while (true) {
    if (!expected.get_present() || expected.get_huge()) {
      return false;
    }

    const PhysicalAddress pd_phys = PhysicalAddress::from_pfn(expected.get_pfn_4k());
    const auto* pd_table = DirectMap::phys_to_virt(pd_phys).as<PageTableEntry>();
    const PTEntry slot0 = pd_table[0].load(std::memory_order_relaxed);
    const auto first = pd_table[0].extract_address(PageSize::Size2M);
    if (!slot0.get_present() || !slot0.get_huge() || !first || *first != phys) {
      return false;
    }

    if ((*pdpte)->cas(expected, PTEntry{}, std::memory_order_release, std::memory_order_acquire)) {
      free_table_later(pd_phys);
      return true;
    }
  }
}

bool PageMap::clear_if_leaf(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept {
  const auto pte_res = walk(virt, false, size);
  if (!pte_res) {
    return false;
  }

  PageTableEntry* pte = *pte_res;
  PTEntry expected = pte->load(std::memory_order_acquire);
  while (true) {
    if (!expected.get_present()) {
      return false;
    }

    if (size != PageSize::Size4K && !expected.get_huge()) {
      return false;
    }

    if (const auto mapped = PageTableEntry{expected.raw()}.extract_address(size);
        !mapped || *mapped != phys) {
      return false;
    }

    if (pte->cas(expected, PTEntry{}, std::memory_order_release, std::memory_order_acquire)) {
      return true;
    }
  }
}

bool PageMap::clear_if(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept {
  if (!is_valid_range(virt, get_page_bytes(size))) [[unlikely]] {
    return false;
  }

  if (size == PageSize::Size1G) [[unlikely]] {
    return detail::clear_if_1gb_sc(*this, virt, phys);
  }

  return clear_if_leaf(virt, phys, size);
}

void PageMap::free_table_later(PhysicalAddress table) noexcept {
  utils::rcu::call_after_grace_period(
      [](void* const arg) noexcept {
        pmm::free_pages(PhysicalAddress{reinterpret_cast<std::uintptr_t>(arg)}, 0);
      },
      reinterpret_cast<void*>(table.value()));
}

std::expected<PhysicalAddress, Error> PageMap::unmap(VirtualAddress virt, PageSize size) noexcept {
  const std::size_t page_size_bytes = get_page_bytes(size);
  if (!is_valid_range(virt, page_size_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!virt.is_aligned(page_size_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size == PageSize::Size1G) [[unlikely]] {
    return detail::unmap_1gb_sc(*this, virt);
  }

  auto pte_res = walk(virt, false, size);
  if (!pte_res) [[unlikely]] {
    return std::unexpected(pte_res.error());
  }

  PageTableEntry* pte = *pte_res;
  PTEntry expected = pte->load(std::memory_order_acquire);

  while (true) {
    if (!expected.get_present()) [[unlikely]] {
      return std::unexpected(Error::NotMapped);
    }

    if (size != PageSize::Size4K && !expected.get_huge()) [[unlikely]] {
      return std::unexpected(Error::InvalidFlags);
    }

    if (pte->cas(expected, PTEntry{}, std::memory_order_release, std::memory_order_acquire))
        [[likely]] {
      break;
    }
  }

  tlb::ShootdownCoordinator::broadcast(this, virt, page_size_bytes, size);

  const auto addr_res = PageTableEntry{expected.raw()}.extract_address(size);
  if (!addr_res) [[unlikely]] {
    return std::unexpected(Error::NotMapped);
  }

  return *addr_res;
}

std::expected<void, Error> PageMap::unmap_range(VirtualAddress start_virt,
                                                std::size_t size_bytes) noexcept {
  if (!is_valid_range(start_virt, size_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!start_virt.is_aligned(PAGE_SIZE) || !klib::maths::is_aligned(size_bytes, PAGE_SIZE))
      [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  const VirtualAddress end_virt = start_virt + static_cast<VirtualAddress::OffsetType>(size_bytes);
  VirtualAddress curr = start_virt;
  bool cleared_any = false;

  while (curr < end_virt) {
    const auto remaining = static_cast<std::size_t>(end_virt - curr);
    const auto [entry, lvl, value] = probe(curr);
    const std::size_t coverage = level_coverage(lvl);

    // Nothing is mapped anywhere under a missing entry: skip all of it.
    if (!value.get_present()) {
      curr += static_cast<VirtualAddress::OffsetType>(
          std::min(remaining, coverage - curr.page_offset(coverage)));
      continue;
    }

    if (lvl > 1) {
      // A huge page. Drop it whole if the range covers it, otherwise split it and look again.
      if (curr.is_aligned(coverage) && remaining >= coverage) {
        PTEntry expected = value;
        if (entry->cas(expected, PTEntry{}, std::memory_order_release, std::memory_order_acquire)) {
          cleared_any = true;
          curr += static_cast<VirtualAddress::OffsetType>(coverage);
        }

        continue;
      }

      if (const auto res = walk(curr, false, static_cast<PageSize>(lvl - 1)); !res) [[unlikely]] {
        if (cleared_any) {
          tlb::ShootdownCoordinator::broadcast(this, start_virt,
                                               static_cast<std::size_t>(curr - start_virt));
        }

        return std::unexpected(res.error());
      }

      continue;
    }

    // A page table: clear every slot of it that lies inside the range.
    const std::size_t batch_bytes =
        std::min(remaining, PAGE_SIZE_2MB - curr.page_offset(PAGE_SIZE_2MB));

    for (std::size_t i = 0; i < batch_bytes / PAGE_SIZE; ++i) {
      PTEntry expected = entry[i].load(std::memory_order_acquire);
      while (expected.get_present()) {
        if (entry[i].cas(expected, PTEntry{}, std::memory_order_release,
                         std::memory_order_acquire)) {
          cleared_any = true;
          break;
        }
      }
    }

    curr += static_cast<VirtualAddress::OffsetType>(batch_bytes);
  }

  // Huge pages are covered too: a 4 KiB stride over them is just more (or one full) flush.
  if (cleared_any) {
    tlb::ShootdownCoordinator::broadcast(this, start_virt, size_bytes);
  }

  return {};
}
}  // namespace kernel::memory::vmm
