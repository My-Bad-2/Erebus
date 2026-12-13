#pragma once

#include <array>
#include <avl_tree.hpp>
#include <cstddef>
#include <cstdint>

#include "blk_server/backend.hpp"
#include "rt/blk.hpp"
#include "rt/io_ring.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::blk_server {
class BlockDriverServer {
 public:
  static constexpr std::size_t MAX_QUEUES = 64;
  static constexpr std::size_t MAX_BUFFERS = 256;
  static constexpr std::size_t MAX_DEVICES = 128;
  static constexpr std::uint64_t MAX_BUFFER_BYTES = 256ul * 1024 * 1024;

 private:
  struct DeviceSlot : ulib::AvlNode {
    std::uint32_t id{0};
    std::uint32_t parent_id{0};
    BlockBackend* backend{nullptr};
    std::uint64_t start_lba{0};
    std::uint64_t block_count{0};
    rt::blk::DeviceInfo info{};
  };

  struct DeviceTraits {
    [[nodiscard]] static bool less(const DeviceSlot& a, const DeviceSlot& b) noexcept {
      return a.id < b.id;
    }
  };

  struct BufferSlot : ulib::AvlNode {
    std::uint32_t id{0};
    std::uint64_t owner_badge{0};
    sys::CapId vmo{sys::NULL_CAP};
    std::byte* ptr{nullptr};
    std::size_t size{0};
    bool writable{false};
  };

  struct BufferTraits {
    [[nodiscard]] static bool less(const BufferSlot& a, const BufferSlot& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge : a.id < b.id;
    }
  };

  struct QueueSlot {
    std::uint32_t id{0};
    std::uint32_t device_id{0};
    std::uint64_t owner_badge{0};
    DeviceSlot* device{nullptr};
    std::uint32_t last_buf_id{0};
    BufferSlot* last_buf{nullptr};
    sys::CapId ring_vmo{sys::NULL_CAP};
    sys::CapId client_bell{sys::NULL_CAP};
    rt::blk::RingLayout* layout{nullptr};
    rt::IoRingDriver<rt::blk::SqEntry, rt::blk::CqEntry, rt::blk::RING_CAPACITY> ring{
        nullptr, sys::NULL_CAP, sys::NULL_CAP};
    bool active{false};
  };

  using DeviceTree = ulib::AvlTree<DeviceSlot, DeviceTraits>;
  using BufferTree = ulib::AvlTree<BufferSlot, BufferTraits>;

  sys::CapId m_doorbell_notif{sys::NULL_CAP};
  std::uint32_t m_next_device_id{1};
  std::uint32_t m_next_buf_id{1};
  std::uint32_t m_next_queue_id{1};

  DeviceTree m_devices{};
  BufferTree m_buffers{};
  std::size_t m_device_count{0};
  std::size_t m_buffer_count{0};
  std::array<QueueSlot, MAX_QUEUES> m_queues{};

  [[nodiscard]] DeviceSlot* find_device(std::uint32_t id) noexcept;
  [[nodiscard]] BufferSlot* find_buffer(std::uint32_t id, std::uint64_t owner_badge) noexcept;
  [[nodiscard]] std::uint32_t alloc_device_id() noexcept;
  [[nodiscard]] std::uint32_t alloc_buffer_id(std::uint64_t owner_badge) noexcept;
  [[nodiscard]] std::uint32_t alloc_queue_id() noexcept;

  void release_buffer(BufferSlot* buf) noexcept;
  static void close_queue(QueueSlot& slot) noexcept;
  void drain_queue(std::size_t idx) noexcept;
  [[nodiscard]] rt::blk::CqEntry process_sqe(QueueSlot& q, const rt::blk::SqEntry& sqe) noexcept;

 public:
  explicit BlockDriverServer(sys::CapId doorbell_notif) noexcept;
  ~BlockDriverServer() noexcept;

  BlockDriverServer(const BlockDriverServer&) = delete;
  BlockDriverServer& operator=(const BlockDriverServer&) = delete;

  // Registers a whole-disk backend and returns its driver-local device_id (>= 1).
  [[nodiscard]] sys::Result<std::uint32_t> add_backend(BlockBackend& backend) noexcept;

  [[nodiscard]] rt::rpc::Reply handle_rpc(const rt::rpc::Request& req) noexcept;
  void handle_doorbell(std::uint64_t bits) noexcept;
};
}  // namespace user::blk_server
