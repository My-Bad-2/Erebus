#pragma once

#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rt/sync.hpp"
#include "rt/vfs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "vfs/mem_tree.hpp"
#include "vfs_server/backend.hpp"

namespace user::vfs {
// Dynamic, driver-populated in-memory device filesystem mounted at /dev.
// Built-in /null and /zero act as CharDevice byte streams; published driver nodes return
// OpenStatus::Service with a minted client capability on Open, and auto-reclaim on owner exit.
class DevTmpFs final : public vfs_server::FsBackend {
 public:
  static constexpr std::size_t MAX_NODES = 1024;
  static constexpr std::uint64_t ROOT_NODE_ID = 1;

 private:
  enum class Builtin : std::uint8_t {
    None = 0,
    Null = 1,
    Zero = 2,
  };

  struct Node;
  using ChildEntry = mem_tree::DirChild<Node>;
  using ChildTree = mem_tree::ChildTree<Node>;

  struct Node {
    ulib::AvlNode id_link{};
    ulib::AvlNode dev_link{};
    std::uint64_t id{0};
    rt::vfs::NodeKind kind{rt::vfs::NodeKind::Directory};
    Builtin builtin{Builtin::None};
    std::uint32_t mode{0755};
    std::uint32_t nlink{0};
    std::uint32_t open_refs{0};
    std::uint64_t size{0};
    std::uint32_t block_size{sys::PAGE_SIZE};
    std::uint64_t ctime_ns{0};
    std::uint64_t mtime_ns{0};

    // Published device metadata (only populated for driver-registered nodes).
    std::uint32_t dev_id{0};
    std::uint64_t owner_badge{0};
    sys::CapId endpoint{sys::NULL_CAP};
    Node* parent{nullptr};
    ChildEntry* self_entry{nullptr};

    ChildTree children{};
    std::size_t child_count{0};
  };
  static_assert(std::is_standard_layout_v<Node>);

  struct NodeTraits : ulib::AvlMember<Node, &Node::id_link> {
    [[nodiscard]] static bool less(const Node& a, const Node& b) noexcept { return a.id < b.id; }
  };

  struct DevIdTraits : ulib::AvlMember<Node, &Node::dev_link> {
    [[nodiscard]] static bool less(const Node& a, const Node& b) noexcept {
      return a.dev_id < b.dev_id;
    }
  };

  using NodeTree = ulib::AvlTree<Node, NodeTraits>;
  using DevIdTree = ulib::AvlTree<Node, DevIdTraits>;

  mutable rt::Mutex m_lock{};
  NodeTree m_nodes{};
  DevIdTree m_dev_nodes{};
  Node* m_root{nullptr};
  std::uint64_t m_next_id{ROOT_NODE_ID + 1};
  std::uint32_t m_next_dev_id{1};
  std::size_t m_node_count{0};

  [[nodiscard]] Node* find_node_locked(std::uint64_t node_id) noexcept;
  [[nodiscard]] Node* find_dev_locked(std::uint32_t dev_id) noexcept;
  [[nodiscard]] std::uint32_t alloc_dev_id_locked() noexcept;
  [[nodiscard]] sys::Result<Node*> resolve_path_locked(std::uint64_t dir_node_id,
                                                       std::string_view rel_path) noexcept;
  [[nodiscard]] sys::Result<std::pair<Node*, std::string_view>> resolve_parent_locked(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept;
  [[nodiscard]] sys::Result<Node*> ensure_dirs_locked(std::string_view dir_path,
                                                      Node*& first_created) noexcept;
  void prune_empty_dirs_locked(Node* leaf, Node* stop_at) noexcept;

  [[nodiscard]] sys::Result<Node*> create_node_locked(rt::vfs::NodeKind kind,
                                                      std::uint32_t mode) noexcept;
  [[nodiscard]] sys::Result<ChildEntry*> link_child_locked(Node& dir, std::string_view name,
                                                           Node& child) noexcept;
  void unlink_child_locked(Node& dir, ChildEntry* entry) noexcept;
  void maybe_reclaim_locked(Node* node) noexcept;
  [[nodiscard]] static rt::vfs::Stat make_stat(const Node& node) noexcept;

 public:
  DevTmpFs() noexcept;
  ~DevTmpFs() noexcept override;

  DevTmpFs(const DevTmpFs&) = delete;
  DevTmpFs& operator=(const DevTmpFs&) = delete;

  [[nodiscard]] bool valid() const noexcept { return m_root != nullptr; }

  // Control-plane API called by VfsService (thread-safe).
  // Takes ownership of `endpoint` on success; caller retains/releases it on failure.
  [[nodiscard]] sys::Result<std::uint32_t> publish_device(
      std::uint64_t owner_badge, std::string_view dev_rel_path, sys::CapId endpoint,
      rt::vfs::NodeKind kind, std::uint64_t size, std::uint32_t block_size,
      std::uint32_t mode) noexcept;

  [[nodiscard]] sys::Result<void> unpublish_device(std::uint64_t owner_badge,
                                                   std::uint32_t dev_id) noexcept;

  // Automatically hot-unplugs all device nodes published by a dead/exited driver.
  void release_owner(std::uint64_t owner_badge) noexcept;

  // FsBackend implementation (thread-safe).
  [[nodiscard]] rt::vfs::FsInfoReply info() const noexcept override;
  [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open(
      std::uint64_t dir_node_id, std::string_view rel_path, rt::vfs::Rights rights,
      rt::vfs::OpenDisposition disposition, std::uint32_t mode) noexcept override;
  void close(std::uint64_t node_id) noexcept override;

  [[nodiscard]] sys::Result<std::uint64_t> lookup_node(std::uint64_t dir_node_id,
                                                       std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_node(std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_path(std::uint64_t dir_node_id,
                                                     std::string_view rel_path) noexcept override;

  [[nodiscard]] sys::Result<std::size_t> read(std::uint64_t node_id, std::uint64_t offset,
                                              std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> write(std::uint64_t node_id, std::uint64_t offset,
                                               std::span<const std::byte> in,
                                               rt::vfs::IoFlags flags) noexcept override;
  [[nodiscard]] sys::Result<void> truncate(std::uint64_t node_id,
                                           std::uint64_t new_size) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::ReadDirBatch> readdir(
      std::uint64_t dir_node_id, std::uint64_t cursor,
      std::span<rt::vfs::DirEntry> out) noexcept override;

  [[nodiscard]] sys::Result<void> mkdir(std::uint64_t dir_node_id, std::string_view rel_path,
                                        std::uint32_t mode) noexcept override;
  [[nodiscard]] sys::Result<void> unlink(std::uint64_t dir_node_id,
                                         std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<void> rename(std::uint64_t old_dir_node_id, std::string_view old_path,
                                         std::uint64_t new_dir_node_id,
                                         std::string_view new_path) noexcept override;
};
}  // namespace user::vfs
