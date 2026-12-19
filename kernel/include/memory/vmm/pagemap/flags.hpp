#pragma once

#include <bit/bitfield.hpp>
#include <bit/bitmask.hpp>
#include <cstdint>
#include <erebus/abi.hpp>
#include <utility>

#include "memory/memory.hpp"

namespace kernel::memory::vmm {
enum class PageSize : std::uint8_t {
  Size4K = 1,
  Size2M = 2,
  Size1G = 3,
};

[[nodiscard]] constexpr std::uint8_t get_page_order(PageSize size) noexcept {
  return static_cast<std::uint8_t>((std::to_underlying(size) - 1) * 9);
}

[[nodiscard]] constexpr std::size_t get_page_bytes(PageSize size) noexcept {
  return PAGE_SIZE << get_page_order(size);
}

enum class AccessFlags : std::uint32_t {
  None = 0,
  Read = 1 << 0,
  Write = 1 << 1,
  Execute = 1 << 2,
  User = 1 << 3,
  Global = 1 << 4,
  Shared = 1 << 5,
  CopyOnWrite = 1 << 6,
  Swapped = 1 << 7,  // Page is evicted
  Accessed = 1 << 8,
  Dirty = 1 << 9,
  Mmio = 1 << 10,  // Device memory; callers pick an uncached CacheMode
  Stack = 1 << 11,
  Populate = 1 << 12,  // Fault the whole range in at allocation time
};
}  // namespace kernel::memory::vmm

template <>
struct erebus::enable_bitmask_ops<kernel::memory::vmm::AccessFlags> : std::true_type {};

namespace kernel::memory::vmm {
constexpr bool has_flag(AccessFlags flags, AccessFlags flag) noexcept {
  return erebus::has_all_flags(flags, flag);
}

inline constexpr AccessFlags PROTECTION_FLAGS =
    AccessFlags::Read | AccessFlags::Write | AccessFlags::Execute;

using ::erebus::abi::CacheMode;

class PTEntry {
  std::uint64_t m_data;

 public:
  constexpr explicit PTEntry(std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  operator std::uint64_t() const noexcept { return m_data; }

  BF_BIT_RW(present, 0)
  BF_BIT_RW(rw, 1)
  BF_BIT_RW(user, 2)
  BF_BIT_RW(pwt, 3)
  BF_BIT_RW(pcd, 4)
  BF_BIT_RW(accessed, 5)
  BF_BIT_RW(dirty, 6)

  BF_BIT_RW(pat_4k, 7)  // 4 KiB leaf only
  BF_BIT_RW(huge, 7)    // PDE/PDPTE only
  BF_BIT_RW(global, 8)
  BF_BIT_RW(cow, 9)       // Software: write must copy the frame first
  BF_BIT_RW(shared, 10)   // Software: mapped in multiple address spaces
  BF_BIT_RW(swapped, 11)  // Software: evicted, the frame field holds a swap slot

  BF_BIT_RW(pat_large, 12)  // 2 MiB / 1 GiB leaf only

  // Frame numbers; the field used depends on the size of the leaf (or 4 KiB for a directory).
  BF_RW(std::uint64_t, pfn_4k, 12, 40)
  BF_RW(std::uint64_t, pfn_2m, 21, 31)
  BF_RW(std::uint64_t, pfn_1g, 30, 22)

  BF_RW(std::uint8_t, avl_high, 52, 6)
  BF_BIT_RW(stack, 58)              // Software: stack memory
  BF_RW(std::uint8_t, pkey, 59, 4)  // Protection key (PKRU)
  BF_BIT_RW(nx, 63)                 // No-execute
};
}  // namespace kernel::memory::vmm
