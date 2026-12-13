#include "pci/bar_region.hpp"

#include <cstdint>
#include <maths.hpp>

#include "sys/syscalls.hpp"

namespace user::pci {
namespace {
constexpr std::size_t PAGE_SIZE = 4096;

struct PageRange {
  std::uint64_t start{0};  // Inclusive byte offset from BAR page base.
  std::uint64_t end{0};    // Exclusive byte offset from BAR page base.

  [[nodiscard]] constexpr bool empty() const noexcept { return start >= end; }
  [[nodiscard]] constexpr bool overlaps(PageRange other) const noexcept {
    return !empty() && !other.empty() && start < other.end && other.start < end;
  }
};

[[nodiscard]] constexpr PageRange msix_forbidden_range(std::uint64_t page_offset,
                                                       std::uint32_t offset,
                                                       std::uint32_t bytes) noexcept {
  if (bytes == 0) {
    return {};
  }

  const std::uint64_t start = ulib::maths::align_down(page_offset + offset, PAGE_SIZE);
  const std::uint64_t end = ulib::maths::align_up(page_offset + offset + bytes, PAGE_SIZE);
  return {.start = start, .end = end};
}
}  // namespace

DeviceBarRegions::DeviceBarRegions(DeviceBarRegions&& other) noexcept
    : m_roots(other.m_roots), m_cache_modes(other.m_cache_modes) {
  other.m_roots.fill(sys::NULL_CAP);
  other.m_cache_modes.fill(std::nullopt);
}

DeviceBarRegions& DeviceBarRegions::operator=(DeviceBarRegions&& other) noexcept {
  if (this != &other) {
    revoke_all();
    m_roots = other.m_roots;
    m_cache_modes = other.m_cache_modes;
    other.m_roots.fill(sys::NULL_CAP);
    other.m_cache_modes.fill(std::nullopt);
  }

  return *this;
}

DeviceBarRegions::~DeviceBarRegions() noexcept { revoke_all(); }

void DeviceBarRegions::revoke_all() noexcept {
  for (sys::CapId& cap : m_roots) {
    if (!cap.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, cap);
      (void)sys::cap::remove(sys::NULL_CAP, cap);
      cap = sys::NULL_CAP;
    }
  }

  m_cache_modes.fill(std::nullopt);
}

sys::Result<DeviceBarRegions::PhysRange> DeviceBarRegions::requested_phys_pages(
    const BarSet& bars, std::uint8_t bar_index, std::uint64_t sub_offset,
    std::uint64_t sub_length) noexcept {
  if (bar_index >= MAX_BARS) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const BarInfo& bar = bars.bars[bar_index];
  if (!bar.present || bar.is_io || bar.base == 0 || bar.size == 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  if (sub_offset > bar.size || sub_length > bar.size - sub_offset) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint64_t req_len = (sub_length == 0) ? (bar.size - sub_offset) : sub_length;
  if (req_len == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const std::uint64_t page_base = ulib::maths::align_down(bar.base, PAGE_SIZE);
  const std::uint64_t bar_page_off = bar.base - page_base;
  const auto req_start_abs = ulib::maths::checked_add(bar_page_off, sub_offset);
  const auto req_end_abs = req_start_abs ? ulib::maths::checked_add(*req_start_abs, req_len)
                                         : std::optional<std::uint64_t>{};
  const auto req_page_end = req_end_abs ? ulib::maths::align_up_checked(*req_end_abs, PAGE_SIZE)
                                        : std::optional<std::uint64_t>{};
  if (!req_page_end) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint64_t req_page_start = ulib::maths::align_down(*req_start_abs, PAGE_SIZE);
  const auto phys_start = ulib::maths::checked_add(page_base, req_page_start);
  const auto phys_end = ulib::maths::checked_add(page_base, *req_page_end);
  if (!phys_start || !phys_end) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  return PhysRange{.start = *phys_start, .end = *phys_end};
}

sys::Result<GrantedBar> DeviceBarRegions::acquire(sys::CapId device_memory, const BarSet& bars,
                                                  const MsixCap& msix, std::uint8_t bar_index,
                                                  std::uint64_t sub_offset,
                                                  std::uint64_t sub_length, bool want_wc) noexcept {
  if (device_memory.is_null() || bar_index >= MAX_BARS) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const BarInfo& bar = bars.bars[bar_index];
  if (!bar.present || bar.is_io || bar.base == 0 || bar.size == 0) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  if (sub_offset > bar.size || sub_length > bar.size - sub_offset) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint64_t req_len = (sub_length == 0) ? (bar.size - sub_offset) : sub_length;
  if (req_len == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const std::uint64_t page_base = ulib::maths::align_down(bar.base, PAGE_SIZE);
  const std::uint64_t bar_page_off = bar.base - page_base;
  const auto bar_end_abs = ulib::maths::checked_add(bar_page_off, bar.size);
  const auto total_mapped = bar_end_abs ? ulib::maths::align_up_checked(*bar_end_abs, PAGE_SIZE)
                                        : std::optional<std::uint64_t>{};
  if (!total_mapped) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  // Compute the page-aligned requested window inside the BAR's root MmioRegion.
  const std::uint64_t req_start_abs = bar_page_off + sub_offset;
  const std::uint64_t req_page_start = ulib::maths::align_down(req_start_abs, PAGE_SIZE);
  const auto req_end_abs = ulib::maths::checked_add(req_start_abs, req_len);
  const auto req_page_end = req_end_abs ? ulib::maths::align_up_checked(*req_end_abs, PAGE_SIZE)
                                        : std::optional<std::uint64_t>{};
  if (!req_page_end) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const PageRange req_pages{.start = req_page_start, .end = *req_page_end};

  // Protect MSI-X Table and PBA pages from untrusted driver writes.
  if (bar.contains_msix(bar_index, msix)) {
    if (msix.table_bir == bar_index) {
      const PageRange tbl =
          msix_forbidden_range(bar_page_off, msix.table_offset, msix.table_bytes());
      if (req_pages.overlaps(tbl)) [[unlikely]] {
        return std::unexpected(sys::Error::SecurityViolation);
      }
    }

    if (msix.pba_bir == bar_index) {
      const PageRange pba = msix_forbidden_range(bar_page_off, msix.pba_offset, msix.pba_bytes());
      if (req_pages.overlaps(pba)) [[unlikely]] {
        return std::unexpected(sys::Error::SecurityViolation);
      }
    }
  }

  // Only allow WriteCombining on prefetchable BARs, and keep PAT attributes consistent per BAR.
  const bool use_wc = want_wc && bar.prefetchable;
  const auto cache = use_wc ? sys::CacheMode::WriteCombining : sys::CacheMode::Uncacheable;
  if (m_cache_modes[bar_index] && *m_cache_modes[bar_index] != cache) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  // Lazily create the root BAR MmioRegion owned by pci.elf so revoke_all() cleans up all derives.
  if (m_roots[bar_index].is_null()) {
    auto created = sys::dev::memory_create(device_memory, page_base, *total_mapped, cache);
    if (!created) [[unlikely]] {
      return std::unexpected(created.error());
    }

    m_roots[bar_index] = *created;
    m_cache_modes[bar_index] = cache;
  }

  const auto derived =
      sys::dev::mmio_derive(m_roots[bar_index], req_page_start, *req_page_end - req_page_start,
                            cache, sys::CapRights::ReadWrite);
  if (!derived) [[unlikely]] {
    return std::unexpected(derived.error());
  }

  return GrantedBar{
      .mmio = *derived,
      .offset = req_start_abs - req_page_start,
      .size = req_len,
      .write_combining = use_wc,
  };
}
}  // namespace user::pci