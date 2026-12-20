#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <new>
#include <span>

#include "crypto/chacha20.hpp"
#include "orbis/concepts.hpp"
#include "rt/blk.hpp"
#include "rt/cap.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::orbis_srv {
class BlkTransport {
 private:
  rt::UniqueCap m_driver_ep{};
  rt::blk::DeviceInfo m_info{};
  rt::blk::QueueSession m_queue{};
  rt::UniqueCap m_io_vmo{};
  std::byte* m_io_buf{nullptr};
  std::size_t m_io_buf_bytes{0};
  std::uint32_t m_buf_id{0};
  std::uint64_t m_next_tag{1};

  BlkTransport(rt::UniqueCap driver_ep, rt::blk::DeviceInfo info, rt::blk::QueueSession queue,
               rt::UniqueCap io_vmo, std::byte* io_buf, std::size_t io_buf_bytes,
               std::uint32_t buf_id) noexcept
      : m_driver_ep(std::move(driver_ep)),
        m_info(info),
        m_queue(std::move(queue)),
        m_io_vmo(std::move(io_vmo)),
        m_io_buf(io_buf),
        m_io_buf_bytes(io_buf_bytes),
        m_buf_id(buf_id) {}

  [[nodiscard]] orbis::Result<void> submit_and_verify(const rt::blk::SqEntry& sqe,
                                                      std::uint32_t expected_blocks) noexcept;

 public:
  static constexpr std::size_t DEFAULT_IO_WINDOW_BYTES = 256 * 1024;  // 64 x 4 KiB DMA window

  BlkTransport() noexcept = default;
  BlkTransport(const BlkTransport&) = delete;
  BlkTransport& operator=(const BlkTransport&) = delete;

  BlkTransport(BlkTransport&& other) noexcept;
  BlkTransport& operator=(BlkTransport&& other) noexcept;
  ~BlkTransport() noexcept { close(); }

  [[nodiscard]] static sys::Result<BlkTransport> open(
      rt::blk::OpenedDevice opened, std::size_t io_window_bytes = DEFAULT_IO_WINDOW_BYTES) noexcept;

  void close() noexcept;

  [[nodiscard]] bool is_open() const noexcept { return m_queue.is_open() && m_io_buf != nullptr; }
  [[nodiscard]] bool is_read_only() const noexcept {
    return rt::blk::has_flag(m_info.flags, rt::blk::DeviceFlags::ReadOnly);
  }

  [[nodiscard]] const rt::blk::DeviceInfo& device_info() const noexcept { return m_info; }

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return m_info.block_size; }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return m_info.block_count; }

  [[nodiscard]] orbis::Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                                 std::span<std::byte> out) noexcept;
  [[nodiscard]] orbis::Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<const std::byte> in, bool fua) noexcept;
  [[nodiscard]] orbis::Result<void> flush() noexcept;
  [[nodiscard]] orbis::Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept;
};
static_assert(orbis::BlockTransport<BlkTransport>);

class PageCache {
 public:
  static constexpr std::size_t DEFAULT_MAX_BYTES = std::numeric_limits<std::size_t>::max();
  static constexpr std::size_t SMALL_ALIGN =
      std::max<std::size_t>(std::hardware_destructive_interference_size, alignof(std::max_align_t));
  static constexpr std::size_t PAGE_POOL_CAPACITY = 16;

 private:
  std::size_t m_max_bytes{DEFAULT_MAX_BYTES};
  std::size_t m_allocated_bytes{0};
  std::size_t m_pooled_bytes{0};
  std::size_t m_allocation_count{0};
  std::array<std::byte*, PAGE_POOL_CAPACITY> m_page_pool{};
  std::size_t m_pool_count{0};

  void evict_pool_for(std::size_t needed) noexcept;

 public:
  explicit constexpr PageCache(std::size_t max_bytes = DEFAULT_MAX_BYTES) noexcept
      : m_max_bytes(max_bytes) {}

  PageCache(const PageCache&) = delete;
  PageCache& operator=(const PageCache&) = delete;
  ~PageCache() noexcept { purge_pool(); }

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept;
  void free_aligned(std::byte* ptr, std::size_t bytes) noexcept;
  void purge_pool() noexcept;

  [[nodiscard]] constexpr std::size_t allocated_bytes() const noexcept { return m_allocated_bytes; }
  [[nodiscard]] constexpr std::size_t pooled_bytes() const noexcept { return m_pooled_bytes; }
  [[nodiscard]] constexpr std::size_t pooled_pages() const noexcept { return m_pool_count; }
  [[nodiscard]] constexpr std::size_t allocation_count() const noexcept {
    return m_allocation_count;
  }
};
static_assert(orbis::PageCacheBackend<PageCache>);

class Runtime {
 private:
  ulib::crypto::ChaChaRng m_rng{};

 public:
  Runtime() noexcept;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  [[nodiscard]] std::uint64_t now_ns() noexcept;
  void fill_random(std::span<std::byte> out) noexcept;
};
static_assert(orbis::PlatformRuntime<Runtime>);

[[nodiscard]] bool is_orbis_partition(const rt::blk::DeviceInfo& info) noexcept;
[[nodiscard]] orbis::Result<bool> is_blank_partition(BlkTransport& transport) noexcept;
}  // namespace user::orbis_srv
