#include <algorithm>
#include <cstdint>
#include <expected>

#include "boot/boot.hpp"
#include "core/ipc/driver_caps.hpp"
#include "hal/smp/cpu_info.hpp"
#include "memory/memory.hpp"
#include "memory/vmm.hpp"
#include "utils/maths.hpp"

namespace kernel::core::ipc {
namespace {
[[nodiscard]] constexpr bool is_mmio_cache_mode(memory::vmm::CacheMode cache) noexcept {
  using memory::vmm::CacheMode;
  return cache == CacheMode::Uncacheable || cache == CacheMode::UncacheableMinus ||
         cache == CacheMode::WriteCombining || cache == CacheMode::WriteThrough;
}

[[nodiscard]] constexpr std::uint8_t mmio_cache_rank(memory::vmm::CacheMode cache) noexcept {
  using memory::vmm::CacheMode;
  switch (cache) {
    case CacheMode::Uncacheable:
      return 0;
    case CacheMode::UncacheableMinus:
      return 1;
    case CacheMode::WriteCombining:
      return 2;
    case CacheMode::WriteThrough:
      return 3;
    default:
      return 0xFF;
  }
}

// Whether [base, base + size) touches any memory tracked by the kernel (RAM, firmware/ACPI, or
// HHDM-mapped reserved regions).
[[nodiscard]] bool overlaps_ram(memory::PhysicalAddress base, std::size_t size) noexcept {
  const limine_memmap_response* memmap = boot::memmap_request.response;
  if (memmap == nullptr) [[unlikely]] {
    return true;
  }

  const std::uint64_t start = base.value();
  if (size > ~std::uint64_t{0} - start) [[unlikely]] {
    return true;
  }

  const std::uint64_t end = start + size;
  for (std::uint64_t i = 0; i < memmap->entry_count; ++i) {
    const limine_memmap_entry& entry = *memmap->entries[i];
    if (entry.length == 0) {
      continue;
    }

    switch (entry.type) {
      case LIMINE_MEMMAP_USABLE:
      case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
      case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
      case LIMINE_MEMMAP_ACPI_NVS:
      case LIMINE_MEMMAP_BAD_MEMORY:
      case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
      case LIMINE_MEMMAP_RESERVED_MAPPED: {
        const std::uint64_t entry_end = entry.length > ~std::uint64_t{0} - entry.base
                                            ? ~std::uint64_t{0}
                                            : entry.base + entry.length;
        if (start < entry_end && entry.base < end) {
          return true;
        }

        break;
      }
      default:
        break;
    }
  }

  return false;
}
}  // namespace

std::expected<CapRef<MmioRegion>, Error> MmioRegion::create(memory::PhysicalAddress base,
                                                            std::size_t size,
                                                            memory::vmm::CacheMode cache,
                                                            memory::Quota* quota) noexcept {
  if (!is_mmio_cache_mode(cache)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (base.is_null() || size == 0 || !utils::maths::is_aligned(base.value(), memory::PAGE_SIZE) ||
      !utils::maths::is_aligned(size, memory::PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (!utils::maths::checked_add(base.value(), size)) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  if (overlaps_ram(base, size)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  return create_charged(quota, base, size, cache);
}

std::expected<CapRef<MmioRegion>, Error> MmioRegion::derive(CapRights rights, std::size_t offset,
                                                            std::size_t size,
                                                            memory::vmm::CacheMode cache,
                                                            memory::Quota* quota) const noexcept {
  if (!has_rights(rights, CapRights::Mint)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (!is_mmio_cache_mode(cache) || mmio_cache_rank(cache) > mmio_cache_rank(m_cache))
      [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (size == 0 || offset >= m_size || size > m_size - offset) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  if (!utils::maths::is_aligned(offset, memory::PAGE_SIZE) ||
      !utils::maths::is_aligned(size, memory::PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  return create_charged(quota, m_base + offset, size, cache);
}

std::expected<memory::VirtualAddress, Error> MmioRegion::map_into(
    memory::vmm::AddressSpace& space, CapRights rights, std::size_t offset, std::size_t length,
    bool user_accessible, memory::VirtualAddress hint) const noexcept {
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (offset >= m_size) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const std::size_t bytes = length == 0 ? m_size - offset : length;
  if (bytes > m_size - offset) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  if (!utils::maths::is_aligned(offset, memory::PAGE_SIZE) ||
      !utils::maths::is_aligned(bytes, memory::PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  using memory::vmm::AccessFlags;
  AccessFlags access = AccessFlags::Read | AccessFlags::Mmio;
  if (has_rights(rights, CapRights::Write)) {
    access = access | AccessFlags::Write;
  }

  if (user_accessible) {
    access = access | AccessFlags::User;
  }

  return space.map_mmio(m_base + offset, bytes, access, m_cache, memory::vmm::PageSize::Size4K, 0,
                        hint);
}

std::expected<CapRef<MmioRegion>, Error> DeviceMemory::create_region(
    CapRights rights, memory::PhysicalAddress base, std::size_t size, memory::vmm::CacheMode cache,
    memory::Quota* quota) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (!is_mmio_cache_mode(cache)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (base.is_null() || size == 0 || !utils::maths::is_aligned(base.value(), memory::PAGE_SIZE) ||
      !utils::maths::is_aligned(size, memory::PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  // Reject physical ranges past what the CPU's MAXPHYADDR can address without reserved-bit faults.
  const hw::CpuInfo* cpu = hw::profile_manager.get_current();
  const std::uint32_t bits = cpu != nullptr && cpu->phys_addr_bits() != 0
                                 ? std::min(cpu->phys_addr_bits(), std::uint32_t{52})
                                 : 36;
  const std::uint64_t limit = std::uint64_t{1} << bits;
  if (base.value() >= limit || size > limit - base.value()) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const std::uint64_t end = base.value() + size;
  if ((base.value() < INTERRUPT_RANGE_END && INTERRUPT_RANGE_START < end) ||
      memory::vmm::is_kernel_device(base, size)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  return MmioRegion::create(base, size, cache, quota);
}
}  // namespace kernel::core::ipc
