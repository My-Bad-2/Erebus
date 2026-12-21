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
std::expected<void, Error> PageMap::alias_virtual_range(VirtualAddress src_virt,
                                                        VirtualAddress dest_virt,
                                                        std::size_t size_bytes) noexcept {
  if (!is_valid_range(src_virt, size_bytes) || !is_valid_range(dest_virt, size_bytes))
      [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!src_virt.is_aligned(PAGE_SIZE) || !dest_virt.is_aligned(PAGE_SIZE) ||
      !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (size_bytes == 0) {
    return {};
  }

  std::uintptr_t src_end = src_virt.value() + size_bytes;
  std::uintptr_t dst_end = dest_virt.value() + size_bytes;
  if (std::max(src_virt.value(), dest_virt.value()) < std::min(src_end, dst_end)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  VirtualAddress curr_src = src_virt;
  VirtualAddress curr_dest = dest_virt;
  std::size_t remaining = size_bytes;

  while (remaining > 0) {
    auto trans = translate(curr_src);
    if (!trans) [[unlikely]] {
      [[maybe_unused]] auto _ = unmap_range(dest_virt, size_bytes - remaining);
      return std::unexpected(Error::NotMapped);
    }

    // translate() already resolved the exact byte, so phys_address includes the offset into a
    // huge source page. Alias up to the end of that page in one map_range() call.
    std::size_t page_bytes = get_page_bytes(trans->mapped_size);
    std::size_t chunk_bytes = std::min(remaining, page_bytes - curr_src.page_offset(page_bytes));

    auto map_res = map_range(curr_dest, trans->phys_address, chunk_bytes, trans->flags,
                             trans->cache, trans->pkey);
    if (!map_res) [[unlikely]] {
      [[maybe_unused]] auto _ = unmap_range(dest_virt, size_bytes - remaining);
      return std::unexpected(map_res.error());
    }

    curr_src += static_cast<VirtualAddress::OffsetType>(chunk_bytes);
    curr_dest += static_cast<VirtualAddress::OffsetType>(chunk_bytes);
    remaining -= chunk_bytes;
  }

  return {};
}

std::expected<void, Error> PageMap::move_virtual_range(VirtualAddress src_virt,
                                                       VirtualAddress dest_virt,
                                                       std::size_t size_bytes) noexcept {
  if (!is_valid_range(src_virt, size_bytes) || !is_valid_range(dest_virt, size_bytes))
      [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!src_virt.is_aligned(PAGE_SIZE) || !dest_virt.is_aligned(PAGE_SIZE) ||
      !klib::maths::is_aligned(size_bytes, PAGE_SIZE)) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (src_virt == dest_virt || size_bytes == 0) {
    return {};
  }

  auto alias_res = alias_virtual_range(src_virt, dest_virt, size_bytes);
  if (!alias_res) [[unlikely]] {
    return std::unexpected(alias_res.error());
  }

  auto unmap_res = unmap_range(src_virt, size_bytes);
  if (!unmap_res) [[unlikely]] {
    [[maybe_unused]] auto _ = unmap_range(dest_virt, size_bytes);
    return std::unexpected(unmap_res.error());
  }

  return {};
}
}  // namespace kernel::memory::vmm
