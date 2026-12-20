#pragma once

#include <array>
#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rt/io_ring.hpp"
#include "rt/rpc.hpp"
#include "rt/shared_buffer.hpp"
#include "rt/vfs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "vfs_server/backend.hpp"

namespace user::vfs_server {
class FsServer {
 public:
  static constexpr std::size_t MAX_DRAIN_BATCH = rt::vfs::RING_CAPACITY;

 private:
  // Bits 0..62 multiplex rings; bit 63 is reserved for SELF_BELL_BADGE.
  static constexpr std::size_t DOORBELL_BUCKETS = 63;

  struct HandleSlot : ulib::AvlNode {
    std::uint64_t owner_badge{0};
    std::uint32_t handle_id{0};
    std::uint64_t node_id{0};
    rt::vfs::Rights rights{rt::vfs::Rights::None};
    rt::vfs::ShareMode share{rt::vfs::ShareMode::All};
    rt::vfs::NodeKind kind{rt::vfs::NodeKind::Unknown};
  };

  struct HandleTraits {
    [[nodiscard]] static bool less(const HandleSlot& a, const HandleSlot& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge
                                            : a.handle_id < b.handle_id;
    }
  };

  // Per-inode active open & NT ShareMode accounting.
  struct NodeState : ulib::AvlNode {
    std::uint64_t node_id{0};
    std::uint32_t open_count{0};
    std::uint32_t readers{0};
    std::uint32_t writers{0};
    std::uint32_t deny_read{0};
    std::uint32_t deny_write{0};
    std::uint32_t deny_delete{0};
  };

  struct NodeStateTraits {
    [[nodiscard]] static bool less(const NodeState& a, const NodeState& b) noexcept {
      return a.node_id < b.node_id;
    }
  };

  struct RingSlot : ulib::AvlNode {
    std::uint32_t ring_id{0};
    std::uint64_t owner_badge{0};
    rt::vfs::MountFlags badge_flags{rt::vfs::MountFlags::None};
    std::uint32_t last_handle_id{0};
    HandleSlot* last_handle{nullptr};
    std::uint32_t last_buf_id{0};
    rt::SharedBufferSlot* last_buf{nullptr};
    sys::CapId ring_vmo{sys::NULL_CAP};
    sys::CapId client_bell{sys::NULL_CAP};
    rt::vfs::RingLayout* layout{nullptr};
    rt::IoRingDriver<rt::vfs::FsSqe, rt::vfs::FsCqe, rt::vfs::RING_CAPACITY> ring{
        nullptr, sys::NULL_CAP, sys::NULL_CAP};
    RingSlot* bucket_prev{nullptr};
    RingSlot* bucket_next{nullptr};
    std::uint8_t bucket{0};
  };

  struct RingTraits {
    [[nodiscard]] static bool less(const RingSlot& a, const RingSlot& b) noexcept {
      return a.ring_id < b.ring_id;
    }
  };

  using HandleTree = ulib::AvlTree<HandleSlot, HandleTraits>;
  using NodeTree = ulib::AvlTree<NodeState, NodeStateTraits>;
  using RingTree = ulib::AvlTree<RingSlot, RingTraits>;

  FsBackend& m_backend;
  sys::CapId m_doorbell_notif{sys::NULL_CAP};
  sys::CapId m_self_bell{sys::NULL_CAP};
  std::uint64_t m_requeue_buckets{0};
  rt::vfs::MountFlags m_mount_flags{rt::vfs::MountFlags::None};
  std::uint32_t m_next_handle_id{1};
  std::uint32_t m_next_ring_id{1};

  HandleTree m_handles{};
  NodeTree m_nodes{};
  rt::SharedBufferTable m_buffers{};
  RingTree m_rings{};
  std::array<RingSlot*, DOORBELL_BUCKETS> m_doorbell_buckets{};
  std::array<std::size_t, DOORBELL_BUCKETS> m_bucket_counts{};

  [[nodiscard]] rt::vfs::Rights root_rights(
      rt::vfs::MountFlags badge_flags = rt::vfs::MountFlags::None) const noexcept;

  [[nodiscard]] HandleSlot* find_handle(std::uint64_t owner, std::uint32_t handle_id) noexcept;
  [[nodiscard]] NodeState* find_node(std::uint64_t node_id) noexcept;
  [[nodiscard]] RingSlot* find_ring(std::uint32_t ring_id) noexcept;
  [[nodiscard]] std::uint8_t pick_doorbell_bucket() const noexcept;
  void link_bucket(RingSlot& slot, std::uint8_t bucket) noexcept;
  void unlink_bucket(RingSlot& slot) noexcept;

  [[nodiscard]] sys::Result<std::pair<std::uint64_t, rt::vfs::Rights>> resolve_dir_cap(
      std::uint64_t owner, rt::vfs::MountFlags badge_flags, std::uint32_t dir_handle) noexcept;

  [[nodiscard]] bool check_share_compat(std::uint64_t node_id, rt::vfs::Rights rights,
                                        rt::vfs::ShareMode share) noexcept;
  [[nodiscard]] bool can_delete_node(std::uint64_t node_id) noexcept;
  void track_node_open(std::uint64_t node_id, rt::vfs::Rights rights, rt::vfs::ShareMode share,
                       NodeState*& spare) noexcept;
  void track_node_close(std::uint64_t node_id, rt::vfs::Rights rights,
                        rt::vfs::ShareMode share) noexcept;

  [[nodiscard]] std::uint32_t alloc_handle_id(std::uint64_t owner) noexcept;
  [[nodiscard]] std::uint32_t alloc_ring_id() noexcept;

  void release_handle(HandleSlot* slot) noexcept;
  void clear_last_buf(const rt::SharedBufferSlot* slot) noexcept;
  void release_buffer(rt::SharedBufferSlot* slot) noexcept;
  void close_ring(RingSlot* slot) noexcept;
  void release_owner(std::uint64_t owner) noexcept;

  // Returns false if `slot` was closed and deleted while draining.
  [[nodiscard]] bool drain_ring(RingSlot* slot) noexcept;
  [[nodiscard]] rt::vfs::FsCqe process_sqe(RingSlot& r, const rt::vfs::FsSqe& sqe) noexcept;

  [[nodiscard]] rt::rpc::Reply handle_open(const rt::rpc::Request& req, std::uint64_t owner,
                                           rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_close(const rt::rpc::Request& req,
                                            std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_stat_handle(const rt::rpc::Request& req,
                                                  std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_stat_path(const rt::rpc::Request& req, std::uint64_t owner,
                                                rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_read_inline(const rt::rpc::Request& req,
                                                  std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_write_inline(const rt::rpc::Request& req,
                                                   std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_register_buffer(const rt::rpc::Request& req,
                                                      std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unregister_buffer(const rt::rpc::Request& req,
                                                        std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_vmo_io(const rt::rpc::Request& req, std::uint64_t owner,
                                             bool is_write) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_open_ring(const rt::rpc::Request& req, std::uint64_t owner,
                                                rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_close_ring(const rt::rpc::Request& req,
                                                 std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_truncate(const rt::rpc::Request& req,
                                               std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_readdir(const rt::rpc::Request& req,
                                              std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_mkdir(const rt::rpc::Request& req, std::uint64_t owner,
                                            rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unlink(const rt::rpc::Request& req, std::uint64_t owner,
                                             rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_rename(const rt::rpc::Request& req, std::uint64_t owner,
                                             rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_sync(const rt::rpc::Request& req, std::uint64_t owner,
                                           rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_get_backing_vmo(const rt::rpc::Request& req,
                                                      std::uint64_t owner) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_fs_info(const rt::rpc::Request& req,
                                              rt::vfs::MountFlags badge_flags) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_release_owner(const rt::rpc::Request& req) noexcept;

 public:
  // Pass a Notification cap as doorbell_notif to enable Mode 3 async IoRing support.
  explicit FsServer(FsBackend& backend, sys::CapId doorbell_notif = sys::NULL_CAP,
                    rt::vfs::MountFlags mount_flags = rt::vfs::MountFlags::None) noexcept;
  ~FsServer() noexcept;

  FsServer(const FsServer&) = delete;
  FsServer& operator=(const FsServer&) = delete;

  void set_mount_flags(rt::vfs::MountFlags flags) noexcept { m_mount_flags = flags; }
  [[nodiscard]] rt::vfs::MountFlags mount_flags() const noexcept { return m_mount_flags; }

  [[nodiscard]] rt::rpc::Reply handle_rpc(const rt::rpc::Request& req) noexcept;
  void handle_doorbell(std::uint64_t bits) noexcept;
};
}  // namespace user::vfs_server
