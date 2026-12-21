export module erebus.kernel:pagemap_detail;

export import :vm;
import std;

export namespace kernel::memory::vmm::detail {
[[nodiscard]] inline bool user_in_kernel_half(VirtualAddress virt, AccessFlags flags) noexcept {
  return virt.is_upper_half() && has_flag(flags, AccessFlags::User);
}

struct PageMap1G {
  using VoidResult = std::expected<void, Error>;
  using UnmapResult = std::expected<PhysicalAddress, Error>;

  static VoidResult map_emulated(PageMap& map, VirtualAddress virt, PhysicalAddress phys,
                                 AccessFlags flags, CacheMode cache, std::uint8_t pkey) noexcept {
    return map.map_1gb_as_2mb(virt, phys, flags, cache, pkey);
  }

  static VoidResult map_hw(PageMap& map, VirtualAddress virt, PhysicalAddress phys,
                           AccessFlags flags, CacheMode cache, std::uint8_t pkey) noexcept {
    return map.map_1gb_native(virt, phys, flags, cache, pkey);
  }

  static VoidResult remap_emulated(PageMap& map, VirtualAddress virt, PhysicalAddress new_phys,
                                   AccessFlags flags, CacheMode cache, std::uint8_t pkey) noexcept {
    return map.remap_1gb_as_2mb(virt, new_phys, flags, cache, pkey);
  }

  static VoidResult remap_hw(PageMap& map, VirtualAddress virt, PhysicalAddress new_phys,
                             AccessFlags flags, CacheMode cache, std::uint8_t pkey) noexcept {
    return map.remap_1gb_native(virt, new_phys, flags, cache, pkey);
  }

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
}  // namespace kernel::memory::vmm::detail
