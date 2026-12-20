#include "dma/dma.hpp"

#include <atomic>
#include <cstring>
#include <math/maths.hpp>
#include <new>
#include <utility>

#include "rt/sync.hpp"
#include "sys/syscalls.hpp"

namespace user::dma {
using sys::PAGE_SIZE;

namespace detail {
struct IovaRange {
  std::uint64_t base{0};
  std::size_t size{0};
};

struct DmaState {
  static constexpr std::uint64_t IOVA_BASE = 1ull << 20;

  std::atomic<std::uint32_t> refs{1};
  rt::Mutex lock{};
  sys::CapId domain{sys::NULL_CAP};
  std::size_t quota_bytes{0};
  std::size_t allocated_bytes{0};
  std::uint64_t next_iova{IOVA_BASE};
  ulib::Vector<IovaRange> free_iovas{};

  DmaState(sys::CapId dom, std::size_t quota) noexcept : domain(dom), quota_bytes(quota) {}

  void retain() noexcept { refs.fetch_add(1, std::memory_order_relaxed); }

  void release() noexcept {
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      if (!domain.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, domain);
        domain = sys::NULL_CAP;
      }

      delete this;
    }
  }

  [[nodiscard]] sys::Result<std::uint64_t> alloc_iova_locked(std::size_t size) noexcept {
    for (std::size_t i = 0; i < free_iovas.size(); ++i) {
      IovaRange& r = free_iovas[i];
      if (r.size >= size) {
        const std::uint64_t addr = r.base;
        if (r.size == size) {
          free_iovas[i] = free_iovas.back();
          free_iovas.pop_back();
        } else {
          r.base += size;
          r.size -= size;
        }

        return addr;
      }
    }

    const auto end = ulib::maths::checked_add(next_iova, static_cast<std::uint64_t>(size));
    if (!end) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    const std::uint64_t addr = next_iova;
    next_iova = *end;
    return addr;
  }

  void free_iova_locked(std::uint64_t base, std::size_t size) noexcept {
    if (base == 0 || size == 0) {
      return;
    }

    if (base + size == next_iova) {
      next_iova = base;

      // Coalesce any trailing free ranges that now touch next_iova.
      bool merged = true;
      while (merged) {
        merged = false;
        for (std::size_t i = 0; i < free_iovas.size(); ++i) {
          if (free_iovas[i].base + free_iovas[i].size == next_iova) {
            next_iova = free_iovas[i].base;
            free_iovas[i] = free_iovas.back();
            free_iovas.pop_back();
            merged = true;
            break;
          }
        }
      }

      return;
    }

    (void)free_iovas.push_back(IovaRange{.base = base, .size = size});
  }
};
}  // namespace detail

DmaBuffer::DmaBuffer(detail::DmaState* state, sys::CapId vmo, std::byte* virt, std::size_t size,
                     std::uint64_t first_addr, ulib::Vector<sys::DmaSegment>&& segments) noexcept
    : m_state(state),
      m_vmo(vmo),
      m_virt(virt),
      m_size(size),
      m_first_addr(first_addr),
      m_segments(std::move(segments)) {
  if (m_state != nullptr) {
    m_state->retain();
  }
}

DmaBuffer::DmaBuffer(DmaBuffer&& other) noexcept
    : m_state(std::exchange(other.m_state, nullptr)),
      m_vmo(std::exchange(other.m_vmo, sys::NULL_CAP)),
      m_virt(std::exchange(other.m_virt, nullptr)),
      m_size(std::exchange(other.m_size, 0)),
      m_first_addr(std::exchange(other.m_first_addr, 0)),
      m_segments(std::move(other.m_segments)) {}

DmaBuffer& DmaBuffer::operator=(DmaBuffer&& other) noexcept {
  if (this != &other) {
    release();
    m_state = std::exchange(other.m_state, nullptr);
    m_vmo = std::exchange(other.m_vmo, sys::NULL_CAP);
    m_virt = std::exchange(other.m_virt, nullptr);
    m_size = std::exchange(other.m_size, 0);
    m_first_addr = std::exchange(other.m_first_addr, 0);
    m_segments = std::move(other.m_segments);
  }

  return *this;
}

DmaBuffer::~DmaBuffer() noexcept { release(); }

void DmaBuffer::release() noexcept {
  if (m_state != nullptr && !m_state->domain.is_null() && m_first_addr != 0) {
    (void)sys::dev::domain_unmap(m_state->domain, m_first_addr);
  }

  if (m_virt != nullptr) {
    (void)sys::mem::unmap(m_virt);
    m_virt = nullptr;
  }

  if (!m_vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_vmo);
    m_vmo = sys::NULL_CAP;
  }

  if (m_state != nullptr) {
    if (m_size > 0) {
      rt::LockGuard guard{m_state->lock};
      m_state->allocated_bytes -= m_size;
      if (!m_state->domain.is_null() && m_first_addr != 0) {
        m_state->free_iova_locked(m_first_addr, m_size);
      }
    }

    m_state->release();
    m_state = nullptr;
  }

  m_size = 0;
  m_first_addr = 0;
  m_segments.clear();
}

ExternalDmaMapping::ExternalDmaMapping(detail::DmaState* state, std::uint64_t iova_base,
                                       std::size_t page_count) noexcept
    : m_state(state), m_iova_base(iova_base), m_page_count(page_count) {
  if (m_state != nullptr) {
    m_state->retain();
  }
}

ExternalDmaMapping::ExternalDmaMapping(ExternalDmaMapping&& other) noexcept
    : m_state(std::exchange(other.m_state, nullptr)),
      m_iova_base(std::exchange(other.m_iova_base, 0)),
      m_page_count(std::exchange(other.m_page_count, 0)) {}

ExternalDmaMapping& ExternalDmaMapping::operator=(ExternalDmaMapping&& other) noexcept {
  if (this != &other) {
    release();
    m_state = std::exchange(other.m_state, nullptr);
    m_iova_base = std::exchange(other.m_iova_base, 0);
    m_page_count = std::exchange(other.m_page_count, 0);
  }

  return *this;
}

ExternalDmaMapping::~ExternalDmaMapping() noexcept { release(); }

void ExternalDmaMapping::release() noexcept {
  if (m_state != nullptr) {
    if (!m_state->domain.is_null() && m_iova_base != 0) {
      (void)sys::dev::domain_unmap(m_state->domain, m_iova_base);
      const std::size_t bytes = m_page_count * PAGE_SIZE;
      rt::LockGuard guard{m_state->lock};
      m_state->free_iova_locked(m_iova_base, bytes);
    }

    m_state->release();
    m_state = nullptr;
  }

  m_iova_base = 0;
  m_page_count = 0;
}

DmaContext::DmaContext(DmaContext&& other) noexcept
    : m_state(std::exchange(other.m_state, nullptr)) {}

DmaContext& DmaContext::operator=(DmaContext&& other) noexcept {
  if (this != &other) {
    release();
    m_state = std::exchange(other.m_state, nullptr);
  }

  return *this;
}

DmaContext::~DmaContext() noexcept { release(); }

void DmaContext::release() noexcept {
  if (m_state != nullptr) {
    m_state->release();
    m_state = nullptr;
  }
}

bool DmaContext::has_iommu() const noexcept {
  return m_state != nullptr && !m_state->domain.is_null();
}

sys::CapId DmaContext::domain() const noexcept {
  return m_state != nullptr ? m_state->domain : sys::NULL_CAP;
}

sys::Result<DmaContext> DmaContext::create(const rt::pci::DeviceHandle& dev,
                                           std::size_t pool_quota_bytes) noexcept {
  if (pool_quota_bytes == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::size_t quota = UNLIMITED_QUOTA;
  if (pool_quota_bytes != UNLIMITED_QUOTA) {
    const auto aligned_quota = ulib::maths::align_up_checked(pool_quota_bytes, PAGE_SIZE);
    if (!aligned_quota) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    quota = *aligned_quota;
  }

  sys::CapId domain = sys::NULL_CAP;
  const auto dom_res = dev.setup_dma();
  if (dom_res) {
    domain = *dom_res;
  } else if (dom_res.error() != sys::Error::NotImplemented) [[unlikely]] {
    return std::unexpected(dom_res.error());
  }

  auto* state = new (std::nothrow_t{}) detail::DmaState{domain, quota};
  if (state == nullptr) [[unlikely]] {
    if (!domain.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, domain);
    }

    return std::unexpected(sys::Error::OutOfMemory);
  }

  return DmaContext{state};
}

sys::Result<DmaBuffer> DmaContext::alloc(std::size_t size_bytes,
                                         sys::CacheMode cache) const noexcept {
  (void)cache;

  if (m_state == nullptr || size_bytes == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto aligned = ulib::maths::align_up_checked(size_bytes, PAGE_SIZE);
  if (!aligned) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  std::uint64_t reserved_iova = 0;
  {
    rt::LockGuard guard{m_state->lock};
    const auto new_total = ulib::maths::checked_add(m_state->allocated_bytes, *aligned);
    if (!new_total || (m_state->quota_bytes != UNLIMITED_QUOTA &&
                       *new_total > m_state->quota_bytes)) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    if (!m_state->domain.is_null()) {
      const auto iova = m_state->alloc_iova_locked(*aligned);
      if (!iova) [[unlikely]] {
        return std::unexpected(iova.error());
      }

      reserved_iova = *iova;
    }

    m_state->allocated_bytes = *new_total;
  }

  const auto rollback = [&]() noexcept {
    rt::LockGuard guard{m_state->lock};
    m_state->allocated_bytes -= *aligned;
    if (reserved_iova != 0) {
      m_state->free_iova_locked(reserved_iova, *aligned);
    }
  };

  const auto vmo = sys::cap::create_vmo(*aligned);
  if (!vmo) [[unlikely]] {
    rollback();
    return std::unexpected(vmo.error());
  }

  const std::size_t pages = *aligned / PAGE_SIZE;
  const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, pages);
  if (!mapped) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *vmo);
    rollback();
    return std::unexpected(mapped.error());
  }

  auto* virt = static_cast<std::byte*>(*mapped);
  std::memset(virt, 0, *aligned);

  ulib::Vector<sys::DmaSegment> segs{};
  std::uint64_t first_addr = 0;

  if (!m_state->domain.is_null()) {
    const auto dmap = sys::dev::domain_map(m_state->domain, *vmo, 0, pages, reserved_iova, true);
    if (!dmap) [[unlikely]] {
      (void)sys::mem::unmap(virt);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      rollback();
      return std::unexpected(dmap.error());
    }

    const sys::DmaSegment seg{.phys_addr = reserved_iova, .size_bytes = *aligned};
    if (!segs.push_back(seg)) [[unlikely]] {
      (void)sys::dev::domain_unmap(m_state->domain, reserved_iova);
      (void)sys::mem::unmap(virt);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      rollback();
      return std::unexpected(sys::Error::OutOfMemory);
    }

    first_addr = reserved_iova;
  } else {
    for (std::size_t p = 0; p < pages; ++p) {
      const auto phys = sys::mem::translate_object(*vmo, p);
      if (!phys) [[unlikely]] {
        (void)sys::mem::unmap(virt);
        (void)sys::cap::remove(sys::NULL_CAP, *vmo);
        rollback();
        return std::unexpected(phys.error());
      }

      if (!segs.empty()) {
        sys::DmaSegment& last = segs.back();
        if (last.phys_addr + last.size_bytes == *phys) {
          last.size_bytes += PAGE_SIZE;
          continue;
        }
      }

      const sys::DmaSegment dma_seg{.phys_addr = *phys, .size_bytes = PAGE_SIZE};
      if (!segs.push_back(dma_seg)) [[unlikely]] {
        (void)sys::mem::unmap(virt);
        (void)sys::cap::remove(sys::NULL_CAP, *vmo);
        rollback();
        return std::unexpected(sys::Error::OutOfMemory);
      }
    }

    first_addr = segs[0].phys_addr;
  }

  return DmaBuffer{m_state, *vmo, virt, *aligned, first_addr, std::move(segs)};
}

sys::Result<ExternalDmaMapping> DmaContext::map_external(
    sys::CapId vmo, std::size_t first_page, std::size_t page_count, bool device_writable,
    std::span<std::uint64_t> out_page_addrs, std::span<std::byte> fault_span,
    std::size_t fault_page_offset) const noexcept {
  if (m_state == nullptr || vmo.is_null() || page_count == 0 || out_page_addrs.size() < page_count)
      [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto bytes = ulib::maths::checked_mul<std::size_t>(page_count, PAGE_SIZE);
  if (!bytes) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  if (!m_state->domain.is_null()) {
    std::uint64_t iova = 0;
    {
      rt::LockGuard guard{m_state->lock};
      const auto alloc_res = m_state->alloc_iova_locked(*bytes);
      if (!alloc_res) [[unlikely]] {
        return std::unexpected(alloc_res.error());
      }

      iova = *alloc_res;
    }

    const auto dmap =
        sys::dev::domain_map(m_state->domain, vmo, first_page, page_count, iova, device_writable);
    if (!dmap) [[unlikely]] {
      rt::LockGuard guard{m_state->lock};
      m_state->free_iova_locked(iova, *bytes);
      return std::unexpected(dmap.error());
    }

    for (std::size_t p = 0; p < page_count; ++p) {
      out_page_addrs[p] = iova + p * PAGE_SIZE;
    }

    return ExternalDmaMapping{m_state, iova, page_count};
  }

  // Physical-bypass DMA (no IOMMU): translate and pin each VMO page.
  for (std::size_t p = 0; p < page_count; ++p) {
    auto phys = sys::mem::translate_object(vmo, first_page + p);
    if (!phys && phys.error() == sys::Error::NotFound && !fault_span.empty()) {
      // Fault in a lazily allocated page via the driver's mapping, then retry once.
      const std::size_t span_off = (p == 0) ? 0 : (p * PAGE_SIZE - fault_page_offset);
      if (span_off < fault_span.size()) {
        auto* touch = reinterpret_cast<volatile std::byte*>(fault_span.data() + span_off);
        if (device_writable) {
          *touch = std::byte{0};
        } else {
          (void)*touch;
        }

        phys = sys::mem::translate_object(vmo, first_page + p);
      }
    }

    if (!phys) [[unlikely]] {
      return std::unexpected(phys.error());
    }

    out_page_addrs[p] = *phys;
  }

  return ExternalDmaMapping{nullptr, 0, page_count};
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
