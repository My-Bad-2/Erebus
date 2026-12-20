#pragma once

#include <array>
#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <span>

#include "blk_server/backend.hpp"
#include "rt/blk.hpp"
#include "rt/io_ring.hpp"
#include "rt/rpc.hpp"
#include "rt/shared_buffer.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::blk_server {
class BlockDriverServer {
  static constexpr std::size_t DOORBELL_BUCKETS = 64;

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

  struct QueueSlot : ulib::AvlNode {
    std::uint32_t id{0};
    std::uint32_t device_id{0};
    std::uint64_t owner_badge{0};
    DeviceSlot* device{nullptr};
    std::uint32_t last_buf_id{0};
    rt::SharedBufferSlot* last_buf{nullptr};
    sys::CapId ring_vmo{sys::NULL_CAP};
    sys::CapId client_bell{sys::NULL_CAP};
    rt::blk::RingLayout* layout{nullptr};
    rt::IoRingDriver<rt::blk::SqEntry, rt::blk::CqEntry, rt::blk::RING_CAPACITY> ring{
        nullptr, sys::NULL_CAP, sys::NULL_CAP};
    QueueSlot* bucket_prev{nullptr};
    QueueSlot* bucket_next{nullptr};
    std::uint8_t bucket{0};
  };

  struct QueueTraits {
    [[nodiscard]] static bool less(const QueueSlot& a, const QueueSlot& b) noexcept {
      return a.id < b.id;
    }
  };

  using DeviceTree = ulib::AvlTree<DeviceSlot, DeviceTraits>;
  using QueueTree = ulib::AvlTree<QueueSlot, QueueTraits>;

  sys::CapId m_doorbell_notif{sys::NULL_CAP};
  std::uint32_t m_next_device_id{1};
  std::uint32_t m_next_queue_id{1};

  DeviceTree m_devices{};
  rt::SharedBufferTable m_buffers{};
  QueueTree m_queues{};
  std::array<QueueSlot*, DOORBELL_BUCKETS> m_doorbell_buckets{};
  std::array<std::size_t, DOORBELL_BUCKETS> m_bucket_counts{};

  [[nodiscard]] DeviceSlot* find_device(std::uint32_t id) noexcept;
  [[nodiscard]] QueueSlot* find_queue(std::uint32_t id) noexcept;
  [[nodiscard]] std::uint32_t alloc_device_id() noexcept;
  [[nodiscard]] std::uint32_t alloc_queue_id() noexcept;
  [[nodiscard]] std::uint8_t pick_doorbell_bucket() const noexcept;

  void link_bucket(QueueSlot& slot, std::uint8_t bucket) noexcept;
  void unlink_bucket(QueueSlot& slot) noexcept;
  void clear_last_buf(const rt::SharedBufferSlot* buf) noexcept;
  void release_buffer(rt::SharedBufferSlot* buf) noexcept;
  void close_queue(QueueSlot* slot) noexcept;
  // Returns false if `slot` was closed and deleted while draining.
  [[nodiscard]] bool drain_queue(QueueSlot* slot) noexcept;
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

// Creates IPC capabilities, registers all backends with `blk_mgr`, and runs the RPC/doorbell
// server loop until exit.
[[nodiscard]] int serve_driver(std::span<BlockBackend*> backends) noexcept;
}  // namespace user::blk_server
