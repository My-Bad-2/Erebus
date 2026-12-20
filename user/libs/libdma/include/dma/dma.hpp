#pragma once

#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>

#include "rt/pci.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::dma {
class DmaContext;

namespace detail {
struct DmaState;
}  // namespace detail

class DmaBuffer {
  detail::DmaState* m_state{nullptr};
  sys::CapId m_vmo{sys::NULL_CAP};
  std::byte* m_virt{nullptr};
  std::size_t m_size{0};
  std::uint64_t m_first_addr{0};
  ulib::Vector<sys::DmaSegment> m_segments{};

  DmaBuffer(detail::DmaState* state, sys::CapId vmo, std::byte* virt, std::size_t size,
            std::uint64_t first_addr, ulib::Vector<sys::DmaSegment>&& segments) noexcept;

  friend class DmaContext;

 public:
  DmaBuffer() noexcept = default;
  DmaBuffer(const DmaBuffer&) = delete;
  DmaBuffer& operator=(const DmaBuffer&) = delete;
  DmaBuffer(DmaBuffer&& other) noexcept;
  DmaBuffer& operator=(DmaBuffer&& other) noexcept;
  ~DmaBuffer() noexcept;

  void release() noexcept;

  [[nodiscard]] std::byte* virt() const noexcept { return m_virt; }
  [[nodiscard]] std::size_t size() const noexcept { return m_size; }
  [[nodiscard]] std::uint64_t device_addr() const noexcept { return m_first_addr; }
  [[nodiscard]] std::span<const sys::DmaSegment> segments() const noexcept {
    return {m_segments.data(), m_segments.size()};
  }
};

class ExternalDmaMapping {
  detail::DmaState* m_state{nullptr};
  std::uint64_t m_iova_base{0};
  std::size_t m_page_count{0};

  ExternalDmaMapping(detail::DmaState* state, std::uint64_t iova_base,
                     std::size_t page_count) noexcept;

  friend class DmaContext;

 public:
  ExternalDmaMapping() noexcept = default;
  ExternalDmaMapping(const ExternalDmaMapping&) = delete;
  ExternalDmaMapping& operator=(const ExternalDmaMapping&) = delete;
  ExternalDmaMapping(ExternalDmaMapping&& other) noexcept;
  ExternalDmaMapping& operator=(ExternalDmaMapping&& other) noexcept;
  ~ExternalDmaMapping() noexcept;

  void release() noexcept;

  [[nodiscard]] bool uses_iommu() const noexcept { return m_iova_base != 0; }
  [[nodiscard]] std::uint64_t iova_base() const noexcept { return m_iova_base; }
  [[nodiscard]] std::size_t page_count() const noexcept { return m_page_count; }
};

class DmaContext {
  detail::DmaState* m_state{nullptr};

  explicit DmaContext(detail::DmaState* state) noexcept : m_state(state) {}

 public:
  DmaContext() noexcept = default;
  DmaContext(const DmaContext&) = delete;
  DmaContext& operator=(const DmaContext&) = delete;
  DmaContext(DmaContext&& other) noexcept;
  DmaContext& operator=(DmaContext&& other) noexcept;
  ~DmaContext() noexcept;

  void release() noexcept;

  static constexpr std::size_t UNLIMITED_QUOTA = std::numeric_limits<std::size_t>::max();

  [[nodiscard]] static sys::Result<DmaContext> create(
      const rt::pci::DeviceHandle& dev, std::size_t pool_quota_bytes = UNLIMITED_QUOTA) noexcept;

  [[nodiscard]] bool has_iommu() const noexcept;
  [[nodiscard]] sys::CapId domain() const noexcept;

  [[nodiscard]] sys::Result<DmaBuffer> alloc(
      std::size_t size_bytes, sys::CacheMode cache = sys::CacheMode::WriteBack) const noexcept;

  [[nodiscard]] sys::Result<ExternalDmaMapping> map_external(
      sys::CapId vmo, std::size_t first_page, std::size_t page_count, bool device_writable,
      std::span<std::uint64_t> out_page_addrs, std::span<std::byte> fault_span = {},
      std::size_t fault_page_offset = 0) const noexcept;
};

class MmioWindow {
  sys::CapId m_mmio{sys::NULL_CAP};
  void* m_map_base{nullptr};
  std::byte* m_base{nullptr};
  std::size_t m_size{0};

  MmioWindow(sys::CapId mmio, void* map_base, std::byte* base, std::size_t size) noexcept
      : m_mmio(mmio), m_map_base(map_base), m_base(base), m_size(size) {}

 public:
  MmioWindow() noexcept = default;
  MmioWindow(const MmioWindow&) = delete;
  MmioWindow& operator=(const MmioWindow&) = delete;
  MmioWindow(MmioWindow&& other) noexcept;
  MmioWindow& operator=(MmioWindow&& other) noexcept;
  ~MmioWindow() noexcept;

  void release() noexcept;

  [[nodiscard]] static sys::Result<MmioWindow> map_bar(const rt::pci::DeviceHandle& dev,
                                                       std::uint8_t bar_index,
                                                       std::uint64_t sub_offset,
                                                       std::uint64_t sub_length,
                                                       bool want_wc = false) noexcept;

  [[nodiscard]] std::size_t size() const noexcept { return m_size; }
  [[nodiscard]] bool valid() const noexcept { return m_base != nullptr; }

  [[nodiscard]] bool in_bounds(std::size_t offset, std::size_t width) const noexcept {
    return m_base != nullptr && width <= m_size && offset <= m_size - width;
  }

  template <typename T>
    requires(std::is_trivially_copyable_v<T> &&
             (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8))
  [[nodiscard]] T read(std::size_t offset) const noexcept {
    [[assume(m_base != nullptr)]];
    return *reinterpret_cast<const volatile T*>(m_base + offset);
  }

  template <typename T>
    requires(std::is_trivially_copyable_v<T> &&
             (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8))
  void write(std::size_t offset, T value) const noexcept {
    [[assume(m_base != nullptr)]];
    *reinterpret_cast<volatile T*>(m_base + offset) = value;
  }

  template <typename T>
    requires(std::is_trivially_copyable_v<T> &&
             (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8))
  [[nodiscard]] sys::Result<T> try_read(std::size_t offset) const noexcept {
    if (!in_bounds(offset, sizeof(T))) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    return *reinterpret_cast<const volatile T*>(m_base + offset);
  }

  template <typename T>
    requires(std::is_trivially_copyable_v<T> &&
             (sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8))
  [[nodiscard]] sys::Result<void> try_write(std::size_t offset, T value) const noexcept {
    if (!in_bounds(offset, sizeof(T))) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    *reinterpret_cast<volatile T*>(m_base + offset) = value;
    return {};
  }
};
}  // namespace user::dma
