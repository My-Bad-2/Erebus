#include "dma/dma.hpp"

#include <string.h>

#include <maths.hpp>
#include <utility>

#include "sys/syscalls.hpp"

namespace user::dma {
DmaBuffer::DmaBuffer(sys::CapId vmo, sys::CapId domain, std::byte* virt, std::size_t size,
                     std::uint64_t first_addr, ulib::Vector<sys::DmaSegment>&& segments) noexcept
    : m_vmo(vmo),
      m_domain(domain),
      m_virt(virt),
      m_size(size),
      m_first_addr(first_addr),
      m_segments(std::move(segments)) {}

DmaBuffer::DmaBuffer(DmaBuffer&& other) noexcept
    : m_vmo(std::exchange(other.m_vmo, sys::NULL_CAP)),
      m_domain(std::exchange(other.m_domain, sys::NULL_CAP)),
      m_virt(std::exchange(other.m_virt, nullptr)),
      m_size(std::exchange(other.m_size, 0)),
      m_first_addr(std::exchange(other.m_first_addr, 0)),
      m_segments(std::move(other.m_segments)) {}

DmaBuffer& DmaBuffer::operator=(DmaBuffer&& other) noexcept {
  if (this != &other) {
    release();
    m_vmo = std::exchange(other.m_vmo, sys::NULL_CAP);
    m_domain = std::exchange(other.m_domain, sys::NULL_CAP);
    m_virt = std::exchange(other.m_virt, nullptr);
    m_size = std::exchange(other.m_size, 0);
    m_first_addr = std::exchange(other.m_first_addr, 0);
    m_segments = std::move(other.m_segments);
  }

  return *this;
}

DmaBuffer::~DmaBuffer() noexcept { release(); }

void DmaBuffer::release() noexcept {
  if (!m_domain.is_null() && m_first_addr != 0) {
    (void)sys::dev::domain_unmap(m_domain, m_first_addr);
  }

  if (m_virt != nullptr) {
    (void)sys::mem::unmap(m_virt);
    m_virt = nullptr;
  }

  if (!m_vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_vmo);
    m_vmo = sys::NULL_CAP;
  }

  m_domain = sys::NULL_CAP;
  m_size = 0;
  m_first_addr = 0;
  m_segments.clear();
}

DmaContext::DmaContext(DmaContext&& other) noexcept
    : m_domain(std::exchange(other.m_domain, sys::NULL_CAP)),
      m_quota_bytes(std::exchange(other.m_quota_bytes, 0)),
      m_next_iova(other.m_next_iova.exchange(IOVA_BASE, std::memory_order_relaxed)),
      m_valid(std::exchange(other.m_valid, false)) {}

DmaContext& DmaContext::operator=(DmaContext&& other) noexcept {
  if (this != &other) {
    release();
    m_domain = std::exchange(other.m_domain, sys::NULL_CAP);
    m_quota_bytes = std::exchange(other.m_quota_bytes, 0);
    m_next_iova.store(other.m_next_iova.exchange(IOVA_BASE, std::memory_order_relaxed),
                      std::memory_order_relaxed);
    m_valid = std::exchange(other.m_valid, false);
  }

  return *this;
}

DmaContext::~DmaContext() noexcept { release(); }

void DmaContext::release() noexcept {
  if (!m_domain.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_domain);
    m_domain = sys::NULL_CAP;
  }

  m_quota_bytes = 0;
  m_next_iova.store(IOVA_BASE, std::memory_order_relaxed);
  m_valid = false;
}

sys::Result<DmaContext> DmaContext::create(const rt::pci::DeviceHandle& dev,
                                           std::size_t pool_quota_bytes) noexcept {
  if (pool_quota_bytes == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto aligned_quota = ulib::maths::align_up_checked(pool_quota_bytes, PAGE_SIZE);
  if (!aligned_quota) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  sys::CapId domain = sys::NULL_CAP;
  const auto dom_res = dev.setup_dma();
  if (dom_res) {
    domain = *dom_res;
  } else if (dom_res.error() != sys::Error::NotImplemented) [[unlikely]] {
    return std::unexpected(dom_res.error());
  }

  return DmaContext{domain, *aligned_quota};
}

sys::Result<DmaBuffer> DmaContext::alloc(std::size_t size_bytes,
                                         sys::CacheMode cache) const noexcept {
  (void)cache;

  if (!m_valid || size_bytes == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto aligned = ulib::maths::align_up_checked(size_bytes, PAGE_SIZE);
  if (!aligned) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  if (*aligned > m_quota_bytes) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  const auto vmo = sys::cap::create_vmo(*aligned);
  if (!vmo) [[unlikely]] {
    return std::unexpected(vmo.error());
  }

  const std::size_t pages = *aligned / PAGE_SIZE;
  const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, pages);
  if (!mapped) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *vmo);
    return std::unexpected(mapped.error());
  }

  auto* const virt = static_cast<std::byte*>(*mapped);
  ulib::memset(virt, 0, *aligned);

  ulib::Vector<sys::DmaSegment> segs{};
  std::uint64_t first_addr = 0;

  if (!m_domain.is_null()) {
    std::uint64_t iova = m_next_iova.load(std::memory_order_relaxed);
    std::uint64_t next_iova = 0;
    do {
      const auto end = ulib::maths::checked_add(iova, *aligned);
      if (!end) [[unlikely]] {
        (void)sys::mem::unmap(virt);
        (void)sys::cap::remove(sys::NULL_CAP, *vmo);
        return std::unexpected(sys::Error::OutOfMemory);
      }

      next_iova = *end;
    } while (!m_next_iova.compare_exchange_weak(iova, next_iova, std::memory_order_acq_rel,
                                                std::memory_order_relaxed));

    const auto dmap = sys::dev::domain_map(m_domain, *vmo, 0, pages, iova, true);
    if (!dmap) [[unlikely]] {
      (void)sys::mem::unmap(virt);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(dmap.error());
    }

    if (!segs.push_back(sys::DmaSegment{.phys_addr = iova, .size_bytes = *aligned})) [[unlikely]] {
      (void)sys::dev::domain_unmap(m_domain, iova);
      (void)sys::mem::unmap(virt);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    first_addr = iova;
  } else {
    for (std::size_t p = 0; p < pages; ++p) {
      const auto phys = sys::mem::translate_object(*vmo, p);
      if (!phys) [[unlikely]] {
        (void)sys::mem::unmap(virt);
        (void)sys::cap::remove(sys::NULL_CAP, *vmo);
        return std::unexpected(phys.error());
      }

      if (!segs.empty()) {
        sys::DmaSegment& last = segs.back();
        if (last.phys_addr + last.size_bytes == *phys) {
          last.size_bytes += PAGE_SIZE;
          continue;
        }
      }

      if (!segs.push_back(sys::DmaSegment{.phys_addr = *phys, .size_bytes = PAGE_SIZE}))
          [[unlikely]] {
        (void)sys::mem::unmap(virt);
        (void)sys::cap::remove(sys::NULL_CAP, *vmo);
        return std::unexpected(sys::Error::OutOfMemory);
      }
    }

    first_addr = segs[0].phys_addr;
  }

  return DmaBuffer{*vmo, m_domain, virt, *aligned, first_addr, std::move(segs)};
}

MmioWindow::MmioWindow(MmioWindow&& other) noexcept
    : m_mmio(std::exchange(other.m_mmio, sys::NULL_CAP)),
      m_map_base(std::exchange(other.m_map_base, nullptr)),
      m_base(std::exchange(other.m_base, nullptr)),
      m_size(std::exchange(other.m_size, 0)) {}

MmioWindow& MmioWindow::operator=(MmioWindow&& other) noexcept {
  if (this != &other) {
    release();
    m_mmio = std::exchange(other.m_mmio, sys::NULL_CAP);
    m_map_base = std::exchange(other.m_map_base, nullptr);
    m_base = std::exchange(other.m_base, nullptr);
    m_size = std::exchange(other.m_size, 0);
  }

  return *this;
}

MmioWindow::~MmioWindow() noexcept { release(); }

void MmioWindow::release() noexcept {
  if (m_map_base != nullptr) {
    (void)sys::mem::unmap(m_map_base);
    m_map_base = nullptr;
    m_base = nullptr;
  }

  if (!m_mmio.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_mmio);
    m_mmio = sys::NULL_CAP;
  }

  m_size = 0;
}

sys::Result<MmioWindow> MmioWindow::map_bar(const rt::pci::DeviceHandle& dev,
                                            std::uint8_t bar_index, std::uint64_t sub_offset,
                                            std::uint64_t sub_length, bool want_wc) noexcept {
  const auto bar = dev.get_bar(bar_index, sub_offset, sub_length, want_wc);
  if (!bar) [[unlikely]] {
    return std::unexpected(bar.error());
  }

  const auto mapped = sys::dev::mmio_map(bar->mmio);
  if (!mapped) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, bar->mmio);
    return std::unexpected(mapped.error());
  }

  auto* base = static_cast<std::byte*>(*mapped) + bar->offset;
  return MmioWindow{bar->mmio, *mapped, base, static_cast<std::size_t>(bar->size)};
}
}  // namespace user::dma
