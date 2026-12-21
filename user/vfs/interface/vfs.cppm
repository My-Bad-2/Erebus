export module erebus.svc.vfs;

export import erebus.containers;
import erebus.libc;
export import erebus.rt;
export import erebus.sys;
export import erebus.vfs_server;
import std;

export namespace user::vfs::mem_tree {
template <typename NodeT>
struct DirChild : ulib::AvlNode {
  std::uint8_t name_len{0};
  std::uint32_t subtree_size{1};
  std::array<char, rt::vfs::MAX_NAME> name{};
  NodeT* target{nullptr};

  [[nodiscard]] std::string_view name_view() const noexcept { return {name.data(), name_len}; }
};

template <typename NodeT>
struct DirChildTraits {
  [[nodiscard]] static bool less(const DirChild<NodeT>& a, const DirChild<NodeT>& b) noexcept {
    return a.name_view() < b.name_view();
  }

  static bool update(DirChild<NodeT>& node) noexcept {
    const auto* l = ulib::AvlTree<DirChild<NodeT>, DirChildTraits>::left(node);
    const auto* r = ulib::AvlTree<DirChild<NodeT>, DirChildTraits>::right(node);
    std::uint32_t next_size =
        1 + (l != nullptr ? l->subtree_size : 0) + (r != nullptr ? r->subtree_size : 0);
    if (node.subtree_size == next_size) {
      return false;
    }

    node.subtree_size = next_size;
    return true;
  }
};

template <typename NodeT>
using ChildTree = ulib::AvlTree<DirChild<NodeT>, DirChildTraits<NodeT>>;

template <typename NodeT>
[[nodiscard]] DirChild<NodeT>* find_child(NodeT& dir, std::string_view name) noexcept {
  DirChild<NodeT>* c =
      dir.children.lower_bound(name, [](const DirChild<NodeT>& item, std::string_view k) noexcept {
        return item.name_view() < k;
      });
  return (c != nullptr && c->name_view() == name) ? c : nullptr;
}

template <typename NodeT>
[[nodiscard]] const DirChild<NodeT>* find_nth_child(const NodeT& dir,
                                                    std::uint64_t index) noexcept {
  const DirChild<NodeT>* cur = dir.children.root();
  while (cur != nullptr) {
    const auto* l = ChildTree<NodeT>::left(*cur);
    std::uint32_t left_count = (l != nullptr) ? l->subtree_size : 0u;
    if (index < left_count) {
      cur = l;
    } else if (index == left_count) {
      return cur;
    } else {
      index -= (left_count + 1u);
      cur = ChildTree<NodeT>::right(*cur);
    }
  }

  return nullptr;
}

template <typename NodeT, typename FindNodeFn>
[[nodiscard]] sys::Result<NodeT*> resolve_path(FindNodeFn&& find_node, std::uint64_t dir_node_id,
                                               std::string_view rel_path) noexcept {
  NodeT* cur = find_node(dir_node_id);
  if (cur == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  if (rel_path == "/") {
    return cur;
  }

  std::size_t i = 1;  // Skip leading '/'.
  while (i < rel_path.size()) {
    if (cur->kind != rt::vfs::NodeKind::Directory) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    std::size_t next = rel_path.find('/', i);
    std::string_view comp =
        (next == std::string_view::npos) ? rel_path.substr(i) : rel_path.substr(i, next - i);
    DirChild<NodeT>* entry = find_child(*cur, comp);
    if (entry == nullptr || entry->target == nullptr) {
      return std::unexpected(sys::Error::NotFound);
    }

    cur = entry->target;
    if (next == std::string_view::npos) {
      break;
    }

    i = next + 1;
  }

  return cur;
}

template <typename NodeT, typename FindNodeFn>
[[nodiscard]] sys::Result<std::pair<NodeT*, std::string_view>> resolve_parent(
    FindNodeFn&& find_node, std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  if (rel_path == "/") [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto [parent_path, leaf] = rt::vfs::split_parent_leaf(rel_path);
  if (leaf.empty() || leaf.size() > rt::vfs::MAX_NAME) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto parent = resolve_path<NodeT>(find_node, dir_node_id, parent_path);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  if ((*parent)->kind != rt::vfs::NodeKind::Directory) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return std::pair{*parent, leaf};
}

template <typename NodeT>
[[nodiscard]] sys::Result<vfs_server::ReadDirBatch> fill_readdir_batch(
    const NodeT& dir, std::uint64_t cursor, std::span<rt::vfs::DirEntry> out) noexcept {
  if (dir.kind != rt::vfs::NodeKind::Directory) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  vfs_server::ReadDirBatch batch{.next_cursor = cursor, .count = 0, .eof = true};
  if (cursor >= dir.child_count) {
    return batch;
  }

  std::uint64_t idx = cursor;
  const DirChild<NodeT>* child = find_nth_child(dir, cursor);
  while (child != nullptr) {
    if (batch.count >= out.size()) {
      batch.eof = false;
      break;
    }

    rt::vfs::DirEntry& dst = out[batch.count++];
    dst.node_id = child->target != nullptr ? child->target->id : 0;
    dst.kind = child->target != nullptr ? child->target->kind : rt::vfs::NodeKind::Unknown;
    dst.name_len = child->name_len;
    std::memcpy(dst.name.data(), child->name.data(), child->name_len);
    ++idx;
    batch.next_cursor = idx;
    child = ChildTree<NodeT>::next(*child);
  }

  return batch;
}

template <typename NodeT>
[[nodiscard]] bool is_ancestor(const NodeT* potential_ancestor, const NodeT* candidate) noexcept {
  while (candidate != nullptr) {
    if (candidate == potential_ancestor) {
      return true;
    }

    candidate = candidate->parent;
  }

  return false;
}
}  // namespace user::vfs::mem_tree

export namespace user::vfs {
// Dynamic, driver-populated in-memory device filesystem mounted at /dev.
// Built-in /null and /zero act as CharDevice byte streams; published driver nodes return
// OpenStatus::Service with a minted client capability on Open, and auto-reclaim on owner exit.
class DevTmpFs final : public vfs_server::FsBackend {
 public:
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
  void release_owner(std::uint64_t owner_badge) noexcept override;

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

export namespace user::vfs {
class DevTmpFs;

class VfsService {
 private:
  struct MountEntry : ulib::AvlNode {
    std::uint32_t mount_id{0};
    std::uint64_t owner_badge{0};
    sys::CapId fs_ep{sys::NULL_CAP};
    rt::vfs::MountFlags flags{rt::vfs::MountFlags::None};
    std::uint16_t path_len{0};
    std::array<char, rt::vfs::MAX_PATH> path{};

    [[nodiscard]] std::string_view path_view() const noexcept { return {path.data(), path_len}; }
  };

  struct MountTraits {
    [[nodiscard]] static bool less(const MountEntry& a, const MountEntry& b) noexcept {
      return a.mount_id < b.mount_id;
    }
  };

  using MountTree = ulib::AvlTree<MountEntry, MountTraits>;

  mutable rt::Mutex m_lock{};
  DevTmpFs* m_devtmpfs{nullptr};
  MountTree m_mounts{};
  std::uint32_t m_next_mount_id{1};
  std::size_t m_mount_count{0};

  [[nodiscard]] MountEntry* find_mount_by_id_locked(std::uint32_t mount_id) noexcept;
  [[nodiscard]] MountEntry* find_exact_mount_locked(std::string_view canonical_path) noexcept;
  [[nodiscard]] MountEntry* match_longest_locked(std::string_view canonical_path) noexcept;
  [[nodiscard]] std::uint32_t alloc_mount_id_locked() noexcept;
  [[nodiscard]] sys::Result<std::uint32_t> mount_locked(std::string_view canonical_path,
                                                        sys::CapId fs_ep, std::uint64_t owner_badge,
                                                        rt::vfs::MountFlags flags) noexcept;

 public:
  explicit VfsService(DevTmpFs* devtmpfs = nullptr) noexcept : m_devtmpfs(devtmpfs) {}
  ~VfsService() noexcept;

  VfsService(const VfsService&) = delete;
  VfsService& operator=(const VfsService&) = delete;

  // Local helper for mounting built-in filesystems (tmpfs, devtmpfs) during boot.
  [[nodiscard]] sys::Result<std::uint32_t> mount_internal(
      std::string_view mount_point, sys::CapId fs_ep,
      rt::vfs::MountFlags flags = rt::vfs::MountFlags::None) noexcept;

  void unmount_all() noexcept;

  [[nodiscard]] rt::rpc::Reply handle_rpc(const rt::rpc::Request& req) noexcept;
};
}  // namespace user::vfs

export namespace user::vfs {
class TmpFs final : public vfs_server::FsBackend {
 public:
  static constexpr std::size_t DEFAULT_MAX_TOTAL_PAGES = std::numeric_limits<std::size_t>::max();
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
