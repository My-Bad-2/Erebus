module erebus.kernel;

import erebus.libc;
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

// Kernel copies to and from an address space, page by page, each page a fault-path reader so no
// unmap or fork can pull it away mid-copy. See docs/memory.md.

namespace kernel::memory::vmm {
namespace {
[[nodiscard]] bool allows(const TranslationResult& found, AccessFlags access) noexcept {
  if (has_flag(access, AccessFlags::Read) && !has_flag(found.flags, AccessFlags::Read)) {
    return false;
  }

  return !has_flag(access, AccessFlags::Write) || has_flag(found.flags, AccessFlags::Write);
}
}  // namespace

auto AddressSpace::reach_locked(VMArea* vma, VirtualAddress addr, AccessFlags access) noexcept
    -> std::expected<std::byte*, Error> {
  if (vma->flags.get_type() == VMAType::HardwareMMIO ||
      has_flag(vma->flags.get_access(), AccessFlags::Mmio) ||
      vma->flags.get_cache() != CacheMode::WriteBack) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  auto found = m_pagemap.translate(addr);
  if (!found || !allows(*found, access)) {
    if (auto faulted = resolve_vma_fault_locked(vma, addr, access); !faulted) {
      return std::unexpected(faulted.error());
    }

    found = m_pagemap.translate(addr);
    if (!found || !allows(*found, access)) [[unlikely]] {
      return std::unexpected(Error::NotMapped);
    }
  }

  if (found->cache != CacheMode::WriteBack || !pmm::pfn_valid(found->phys_address.pfn()))
      [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return DirectMap::phys_to_virt(found->phys_address).as<std::byte>();
}

template <typename Use>
auto AddressSpace::with_page(VirtualAddress addr, AccessFlags access, Use&& use) noexcept
    -> std::expected<void, Error> {
  // The copy is in a read section on either path, as a page fault is: a frame that moves to
  // another one waits out every copy that may have found it before it is let go.
  auto reach_and_use = [&](VMArea* vma) -> std::expected<void, Error> {
    utils::rcu::ReadGuard rcu;
    return reach_locked(vma, addr, access).transform([&](std::byte* page) { use(page); });
  };

  auto once = [&]() -> std::expected<void, Error> {
    // Twice at most: an address in no VMA may be right below a stack, which the second time round
    // has grown over it.
    for (int attempt = 0; attempt < 2; ++attempt) {
      {
        utils::rcu::ReadGuard rcu;
        if (m_fast_faults.load(std::memory_order_acquire)) [[likely]] {
          if (VMArea* vma = find_vma(addr)) [[likely]] {
            return reach_and_use(vma);
          }
        }
      }

      {
        utils::SharedPreemptGuard shared_guard(m_as_lock);
        open_fast_faults();
        if (VMArea* vma = find_vma(addr)) {
          return reach_and_use(vma);
        }
      }

      // Growing a stack takes a writer, which cannot be had in here. handle_page_fault() says no
      // for anything that is not right below one.
      if (attempt == 0) {
        if (auto grown = handle_page_fault(addr, access); !grown) {
          return grown;
        }
      }
    }

    return std::unexpected(Error::NotMapped);
  };

  // A page on its way to another frame is there again shortly, outside any read section, which
  // is what the move waits for.
  while (true) {
    auto copied = once();
    if (copied || copied.error() != Error::WouldBlock) {
      return copied;
    }

    hw::pause();
  }
}

std::expected<void, Error> AddressSpace::write_bytes(VirtualAddress dest,
                                                     std::span<const std::byte> bytes) noexcept {
  if (!dest.checked_add(bytes.size())) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::size_t done = 0;
  while (done < bytes.size()) {
    VirtualAddress at = dest + static_cast<VirtualAddress::OffsetType>(done);
    std::size_t piece = std::min(PAGE_SIZE - (at.value() & (PAGE_SIZE - 1)), bytes.size() - done);

    auto copied = with_page(at, AccessFlags::Write,
                            [&](std::byte* to) { std::memcpy(to, bytes.data() + done, piece); });

    if (!copied) {
      return copied;
    }

    done += piece;
  }

  return {};
}

std::expected<void, Error> AddressSpace::read_bytes(VirtualAddress src,
                                                    std::span<std::byte> out) noexcept {
  if (!src.checked_add(out.size())) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::size_t done = 0;
  while (done < out.size()) {
    VirtualAddress at = src + static_cast<VirtualAddress::OffsetType>(done);
    std::size_t piece = std::min(PAGE_SIZE - (at.value() & (PAGE_SIZE - 1)), out.size() - done);

    auto copied = with_page(at, AccessFlags::Read, [&](const std::byte* from) {
      std::memcpy(out.data() + done, from, piece);
    });

    if (!copied) {
      return copied;
    }

    done += piece;
  }

  return {};
}
}  // namespace kernel::memory::vmm
