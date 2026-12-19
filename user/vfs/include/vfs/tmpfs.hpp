#pragma once

#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rt/vfs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "vfs/mem_tree.hpp"
#include "vfs_server/backend.hpp"

namespace user::vfs {
class TmpFs final : public vfs_server::FsBackend {
 public:
  static constexpr std::size_t MAX_NODES = 2048;
  static constexpr std::uint64_t MAX_FILE_BYTES = 64ul * 1024 * 1024;
  static constexpr std::size_t DEFAULT_MAX_TOTAL_PAGES = MAX_FILE_BYTES / sys::PAGE_SIZE;
  static constexpr std::uint64_t ROOT_NODE_ID = 1;

 private:
  struct Node;
  using ChildEntry = mem_tree::DirChild<Node>;
  using ChildTree = mem_tree::ChildTree<Node>;

  struct Node : ulib::AvlNode {
    std::uint64_t id{0};
    rt::vfs::NodeKind kind{rt::vfs::NodeKind::Regular};
    std::uint32_t mode{0644};
    std::uint32_t nlink{0};
    std::uint32_t open_refs{0};
    std::uint64_t size{0};
    std::uint64_t ctime_ns{0};
    std::uint64_t mtime_ns{0};
    std::uint64_t atime_ns{0};

    Node* parent{nullptr};

    // Regular file backing VMO (lazily allocated on first non-zero write/truncate).
    sys::CapId vmo{sys::NULL_CAP};
    std::byte* mapped{nullptr};
    std::size_t vmo_pages{0};
    std::size_t mapped_pages{0};

    // Directory entries (only used when kind == Directory).
    ChildTree children{};
    std::size_t child_count{0};
  };

  struct NodeTraits {
    [[nodiscard]] static bool less(const Node& a, const Node& b) noexcept { return a.id < b.id; }
  };

  using NodeTree = ulib::AvlTree<Node, NodeTraits>;

  NodeTree m_nodes{};
  Node* m_root{nullptr};
  std::uint64_t m_next_id{ROOT_NODE_ID + 1};
  std::size_t m_node_count{0};
  std::size_t m_total_pages{0};
  std::size_t m_max_total_pages{DEFAULT_MAX_TOTAL_PAGES};

  [[nodiscard]] Node* find_node(std::uint64_t node_id) noexcept;
  [[nodiscard]] sys::Result<Node*> resolve_path(std::uint64_t dir_node_id,
                                                std::string_view rel_path) noexcept;
  [[nodiscard]] sys::Result<std::pair<Node*, std::string_view>> resolve_parent(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept;

  [[nodiscard]] sys::Result<Node*> create_node(rt::vfs::NodeKind kind, std::uint32_t mode) noexcept;
  [[nodiscard]] sys::Result<void> link_child(Node& dir, std::string_view name,
                                             Node& child) noexcept;
  void unlink_child(Node& dir, ChildEntry* entry) noexcept;
  void maybe_reclaim_node(Node* node) noexcept;

  [[nodiscard]] sys::Result<void> ensure_vmo_capacity(Node& node, std::uint64_t min_bytes,
                                                      bool allow_spare = true) noexcept;
  void release_vmo(Node& node) noexcept;
  [[nodiscard]] static rt::vfs::Stat make_stat(const Node& node) noexcept;

 public:
  explicit TmpFs(std::size_t max_total_pages = DEFAULT_MAX_TOTAL_PAGES) noexcept;
  ~TmpFs() noexcept override;

  TmpFs(const TmpFs&) = delete;
  TmpFs& operator=(const TmpFs&) = delete;

  [[nodiscard]] bool valid() const noexcept { return m_root != nullptr; }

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

  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> get_backing_vmo(
      std::uint64_t node_id, rt::vfs::Rights rights) noexcept override;
};
}  // namespace user::vfs
