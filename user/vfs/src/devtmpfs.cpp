#include "vfs/devtmpfs.hpp"

#include <string.h>

#include <array>
#include <new>

#include "sys/syscalls.hpp"

namespace user::vfs {
using rt::vfs::DirEntry;
using rt::vfs::NodeKind;
using rt::vfs::OpenDisposition;
using rt::vfs::OpenStatus;
using rt::vfs::Stat;

DevTmpFs::DevTmpFs() noexcept {
  auto* root = new Node{};
  if (root == nullptr) [[unlikely]] {
    return;
  }

  const std::uint64_t now = sys::time::now();
  root->id = ROOT_NODE_ID;
  root->kind = NodeKind::Directory;
  root->mode = 0755;
  root->nlink = 1;
  root->ctime_ns = now;
  root->mtime_ns = now;

  m_nodes.insert(*root);
  m_root = root;
  m_node_count = 1;

  auto seed_builtin = [this](std::string_view name, Builtin kind) noexcept -> bool {
    const auto n = create_node_locked(NodeKind::CharDevice, 0666);
    if (!n) {
      return false;
    }

    (*n)->builtin = kind;
    if (!link_child_locked(*m_root, name, **n)) {
      maybe_reclaim_locked(*n);
      return false;
    }

    return true;
  };

  if (!seed_builtin("null", Builtin::Null) || !seed_builtin("zero", Builtin::Zero)) {
    while (ChildEntry* c = m_root->children.first()) {
      unlink_child_locked(*m_root, c);
    }

    m_nodes.erase(*m_root);
    delete m_root;
    m_root = nullptr;
    m_node_count = 0;
  }
}

DevTmpFs::~DevTmpFs() noexcept {
  rt::LockGuard guard{m_lock};
  while (Node* n = m_nodes.first()) {
    while (ChildEntry* c = n->children.first()) {
      n->children.erase(*c);
      delete c;
    }

    if (n->dev_link.in_tree()) {
      m_dev_nodes.erase(*n);
    }

    if (!n->endpoint.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, n->endpoint);
    }

    m_nodes.erase(*n);
    delete n;
  }

  m_root = nullptr;
  m_node_count = 0;
}

DevTmpFs::Node* DevTmpFs::find_node_locked(std::uint64_t node_id) noexcept {
  if (node_id == 0) {
    return m_root;
  }

  Node* n = m_nodes.lower_bound(
      node_id, [](const Node& item, std::uint64_t id) noexcept { return item.id < id; });
  return (n != nullptr && n->id == node_id) ? n : nullptr;
}

DevTmpFs::Node* DevTmpFs::find_dev_locked(std::uint32_t dev_id) noexcept {
  Node* n = m_dev_nodes.lower_bound(
      dev_id, [](const Node& item, std::uint32_t id) noexcept { return item.dev_id < id; });
  return (n != nullptr && n->dev_id == dev_id) ? n : nullptr;
}

std::uint32_t DevTmpFs::alloc_dev_id_locked() noexcept {
  while (true) {
    std::uint32_t id = m_next_dev_id++;
    if (id == 0) {
      id = m_next_dev_id++;
    }

    if (find_dev_locked(id) == nullptr) {
      return id;
    }
  }
}

sys::Result<DevTmpFs::Node*> DevTmpFs::resolve_path_locked(std::uint64_t dir_node_id,
                                                           std::string_view rel_path) noexcept {
  return mem_tree::resolve_path<Node>(
      [this](std::uint64_t id) noexcept { return find_node_locked(id); }, dir_node_id, rel_path);
}

sys::Result<std::pair<DevTmpFs::Node*, std::string_view>> DevTmpFs::resolve_parent_locked(
    std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  return mem_tree::resolve_parent<Node>(
      [this](std::uint64_t id) noexcept { return find_node_locked(id); }, dir_node_id, rel_path);
}

sys::Result<DevTmpFs::Node*> DevTmpFs::ensure_dirs_locked(std::string_view dir_path,
                                                          Node*& first_created) noexcept {
  first_created = nullptr;
  Node* cur = m_root;
  if (cur == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  if (dir_path == "/") {
    return cur;
  }

  std::size_t i = 1;
  while (i < dir_path.size()) {
    const std::size_t next = dir_path.find('/', i);
    const std::string_view comp =
        (next == std::string_view::npos) ? dir_path.substr(i) : dir_path.substr(i, next - i);
    ChildEntry* existing = mem_tree::find_child(*cur, comp);
    if (existing != nullptr && existing->target != nullptr) {
      if (existing->target->kind != NodeKind::Directory) {
        prune_empty_dirs_locked(cur, first_created);
        return std::unexpected(sys::Error::InvalidState);
      }

      cur = existing->target;
    } else {
      const auto sub = create_node_locked(NodeKind::Directory, 0755);
      if (!sub) {
        prune_empty_dirs_locked(cur, first_created);
        return std::unexpected(sub.error());
      }

      const auto linked = link_child_locked(*cur, comp, **sub);
      if (!linked) {
        maybe_reclaim_locked(*sub);
        prune_empty_dirs_locked(cur, first_created);
        return std::unexpected(linked.error());
      }

      if (first_created == nullptr) {
        first_created = *sub;
      }

      cur = *sub;
    }

    if (next == std::string_view::npos) {
      break;
    }

    i = next + 1;
  }

  return cur;
}

void DevTmpFs::prune_empty_dirs_locked(Node* leaf, Node* stop_at) noexcept {
  if (stop_at == nullptr) {
    return;
  }

  while (leaf != nullptr && leaf != m_root && leaf->child_count == 0 && leaf->open_refs == 0 &&
         leaf->parent != nullptr && leaf->self_entry != nullptr) {
    Node* parent = leaf->parent;
    const bool done = (leaf == stop_at);
    unlink_child_locked(*parent, leaf->self_entry);
    if (done) {
      break;
    }

    leaf = parent;
  }
}

sys::Result<DevTmpFs::Node*> DevTmpFs::create_node_locked(NodeKind kind,
                                                          std::uint32_t mode) noexcept {
  if (m_node_count >= MAX_NODES) [[unlikely]] {
    return std::unexpected(sys::Error::QuotaExceeded);
  }

  auto* n = new (std::nothrow_t{}) Node{};
  if (n == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  const std::uint64_t now = sys::time::now();
  n->id = m_next_id++;
  n->kind = kind;
  n->mode = mode;
  n->ctime_ns = now;
  n->mtime_ns = now;
  m_nodes.insert(*n);
  ++m_node_count;
  return n;
}

sys::Result<DevTmpFs::ChildEntry*> DevTmpFs::link_child_locked(Node& dir, std::string_view name,
                                                               Node& child) noexcept {
  auto* entry = new (std::nothrow_t{}) ChildEntry{};
  if (entry == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  entry->name_len = static_cast<std::uint8_t>(name.size());
  ulib::memcpy(entry->name.data(), name.data(), name.size());
  entry->target = &child;

  dir.children.insert(*entry);
  ++dir.child_count;
  ++child.nlink;
  child.parent = &dir;
  child.self_entry = entry;
  dir.mtime_ns = sys::time::now();
  return entry;
}

void DevTmpFs::unlink_child_locked(Node& dir, ChildEntry* entry) noexcept {
  Node* target = entry->target;
  dir.children.erase(*entry);
  --dir.child_count;
  delete entry;
  dir.mtime_ns = sys::time::now();

  if (target != nullptr) {
    if (target->self_entry == entry) {
      target->self_entry = nullptr;
      target->parent = nullptr;
    }

    if (target->nlink > 0) {
      --target->nlink;
    }

    maybe_reclaim_locked(target);
  }
}

void DevTmpFs::maybe_reclaim_locked(Node* node) noexcept {
  if (node == nullptr || node == m_root || node->nlink > 0 || node->open_refs > 0) {
    return;
  }

  while (ChildEntry* c = node->children.first()) {
    node->children.erase(*c);
    delete c;
  }

  if (node->dev_link.in_tree()) {
    m_dev_nodes.erase(*node);
  }

  if (!node->endpoint.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, node->endpoint);
    node->endpoint = sys::NULL_CAP;
  }

  m_nodes.erase(*node);
  --m_node_count;
  delete node;
}

Stat DevTmpFs::make_stat(const Node& node) noexcept {
  return Stat{
      .node_id = node.id,
      .size = node.size,
      .blocks = (node.block_size > 0) ? (node.size / node.block_size) : 0,
      .ctime_ns = node.ctime_ns,
      .mtime_ns = node.mtime_ns,
      .atime_ns = node.mtime_ns,
      .block_size = node.block_size,
      .nlink = node.nlink,
      .mode = node.mode,
      .kind = node.kind,
  };
}

sys::Result<std::uint32_t> DevTmpFs::publish_device(std::uint64_t owner_badge,
                                                    std::string_view dev_rel_path,
                                                    sys::CapId endpoint, NodeKind kind,
                                                    std::uint64_t size, std::uint32_t block_size,
                                                    std::uint32_t mode) noexcept {
  if (endpoint.is_null() || !rt::vfs::is_publishable_device_kind(kind)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  // Verify `endpoint` is a live capability carrying ClientCall before mutating the /dev tree.
  const auto probe =
      sys::cap::mint(sys::NULL_CAP, endpoint, sys::NULL_CAP, sys::CapRights::ClientCall, 0);
  if (!probe) [[unlikely]] {
    return std::unexpected(probe.error());
  }

  (void)sys::cap::remove(sys::NULL_CAP, *probe);

  std::array<char, rt::vfs::MAX_PATH> canon_buf{};
  const auto canon_len = rt::vfs::canonicalize_path(dev_rel_path, canon_buf);
  if (!canon_len) [[unlikely]] {
    return std::unexpected(canon_len.error());
  }

  const std::string_view canon{canon_buf.data(), *canon_len};
  if (canon == "/") [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto [parent_path, leaf] = rt::vfs::split_parent_leaf(canon);

  rt::LockGuard guard{m_lock};
  Node* first_created = nullptr;
  const auto parent = ensure_dirs_locked(parent_path, first_created);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  if (mem_tree::find_child(**parent, leaf) != nullptr) {
    prune_empty_dirs_locked(*parent, first_created);
    return std::unexpected(sys::Error::InvalidState);
  }

  const auto node = create_node_locked(kind, mode);
  if (!node) {
    prune_empty_dirs_locked(*parent, first_created);
    return std::unexpected(node.error());
  }

  (*node)->dev_id = alloc_dev_id_locked();
  (*node)->owner_badge = owner_badge;
  (*node)->endpoint = endpoint;
  (*node)->size = size;
  (*node)->block_size = block_size > 0 ? block_size : sys::PAGE_SIZE;
  m_dev_nodes.insert(**node);

  if (const auto linked = link_child_locked(**parent, leaf, **node); !linked) {
    (*node)->endpoint = sys::NULL_CAP;  // Caller owns endpoint on error.
    maybe_reclaim_locked(*node);
    prune_empty_dirs_locked(*parent, first_created);
    return std::unexpected(linked.error());
  }

  return (*node)->dev_id;
}

sys::Result<void> DevTmpFs::unpublish_device(std::uint64_t owner_badge,
                                             std::uint32_t dev_id) noexcept {
  if (dev_id == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  rt::LockGuard guard{m_lock};
  Node* n = find_dev_locked(dev_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (owner_badge != 0 && owner_badge != n->owner_badge) [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  if (n->parent != nullptr && n->self_entry != nullptr) {
    unlink_child_locked(*n->parent, n->self_entry);
  }

  return {};
}

void DevTmpFs::release_owner(std::uint64_t owner_badge) noexcept {
  if (owner_badge == 0) {
    return;
  }

  rt::LockGuard guard{m_lock};
  for (Node* n = m_dev_nodes.first(); n != nullptr;) {
    Node* next = DevIdTree::next(*n);
    if (n->owner_badge == owner_badge && n->parent != nullptr && n->self_entry != nullptr) {
      unlink_child_locked(*n->parent, n->self_entry);
    }

    n = next;
  }
}

rt::vfs::FsInfoReply DevTmpFs::info() const noexcept {
  return rt::vfs::FsInfoReply{.caps = rt::vfs::FsCaps::Rename};
}

sys::Result<vfs_server::BackendOpenResult> DevTmpFs::open(std::uint64_t dir_node_id,
                                                          std::string_view rel_path,
                                                          rt::vfs::Rights rights,
                                                          OpenDisposition disposition,
                                                          std::uint32_t mode) noexcept {
  (void)rights;
  (void)mode;
  if (!rt::vfs::is_valid_disposition(disposition)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  if (disposition == OpenDisposition::CreateNew) {
    return std::unexpected(sys::Error::AccessDenied);
  }

  rt::LockGuard guard{m_lock};
  const auto resolved = resolve_path_locked(dir_node_id, rel_path);
  if (!resolved) {
    return std::unexpected(resolved.error());
  }

  Node* n = *resolved;
  // Driver-published device endpoints open directly as typed Service capabilities.
  if (!n->endpoint.is_null()) {
    if (disposition == OpenDisposition::TruncateExisting) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    constexpr auto CLIENT_RIGHTS = sys::CapRights::ClientCall | sys::CapRights::Grant;
    const auto dup = sys::cap::copy(sys::NULL_CAP, n->endpoint, sys::NULL_CAP, CLIENT_RIGHTS);
    if (!dup) [[unlikely]] {
      return std::unexpected(dup.error());
    }

    return vfs_server::BackendOpenResult{
        .status = OpenStatus::Service,
        .node_id = n->id,
        .stat = make_stat(*n),
        .cap = *dup,
    };
  }

  if (disposition == OpenDisposition::TruncateExisting && n->kind == NodeKind::Directory)
      [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  ++n->open_refs;
  return vfs_server::BackendOpenResult{
      .status = OpenStatus::Opened,
      .node_id = n->id,
      .stat = make_stat(*n),
  };
}

void DevTmpFs::close(std::uint64_t node_id) noexcept {
  rt::LockGuard guard{m_lock};
  Node* n = find_node_locked(node_id);
  if (n == nullptr) {
    return;
  }

  if (n->open_refs > 0) {
    --n->open_refs;
  }

  maybe_reclaim_locked(n);
}

sys::Result<std::uint64_t> DevTmpFs::lookup_node(std::uint64_t dir_node_id,
                                                 std::string_view rel_path) noexcept {
  rt::LockGuard guard{m_lock};
  const auto n = resolve_path_locked(dir_node_id, rel_path);
  return n ? sys::Result<std::uint64_t>{(*n)->id} : std::unexpected(n.error());
}

sys::Result<Stat> DevTmpFs::stat_node(std::uint64_t node_id) noexcept {
  rt::LockGuard guard{m_lock};
  const Node* n = find_node_locked(node_id);
  return n != nullptr ? sys::Result<Stat>{make_stat(*n)} : std::unexpected(sys::Error::NotFound);
}

sys::Result<Stat> DevTmpFs::stat_path(std::uint64_t dir_node_id,
                                      std::string_view rel_path) noexcept {
  rt::LockGuard guard{m_lock};
  const auto n = resolve_path_locked(dir_node_id, rel_path);
  return n ? sys::Result<Stat>{make_stat(**n)} : std::unexpected(n.error());
}

sys::Result<std::size_t> DevTmpFs::read(std::uint64_t node_id, std::uint64_t offset,
                                        std::span<std::byte> out) noexcept {
  (void)offset;
  Builtin builtin = Builtin::None;
  {
    rt::LockGuard guard{m_lock};
    const Node* n = find_node_locked(node_id);
    if (n == nullptr) {
      return std::unexpected(sys::Error::NotFound);
    }

    builtin = n->builtin;
  }

  if (builtin == Builtin::Null) {
    return 0ul;
  }

  if (builtin == Builtin::Zero) {
    if (!out.empty()) {
      ulib::memset(out.data(), 0, out.size());
    }

    return out.size();
  }

  return std::unexpected(sys::Error::InvalidArgument);
}

sys::Result<std::size_t> DevTmpFs::write(std::uint64_t node_id, std::uint64_t offset,
                                         std::span<const std::byte> in,
                                         rt::vfs::IoFlags flags) noexcept {
  (void)offset;
  (void)flags;
  rt::LockGuard guard{m_lock};
  const Node* n = find_node_locked(node_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (n->builtin == Builtin::Null || n->builtin == Builtin::Zero) {
    return in.size();
  }

  return std::unexpected(sys::Error::InvalidArgument);
}

sys::Result<void> DevTmpFs::truncate(std::uint64_t node_id, std::uint64_t new_size) noexcept {
  (void)new_size;
  rt::LockGuard guard{m_lock};
  const Node* n = find_node_locked(node_id);
  if (n != nullptr && (n->builtin == Builtin::Null || n->builtin == Builtin::Zero)) {
    return {};
  }

  return std::unexpected(sys::Error::InvalidArgument);
}

sys::Result<vfs_server::ReadDirBatch> DevTmpFs::readdir(std::uint64_t dir_node_id,
                                                        std::uint64_t cursor,
                                                        std::span<DirEntry> out) noexcept {
  rt::LockGuard guard{m_lock};
  const Node* dir = find_node_locked(dir_node_id);
  if (dir == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  return mem_tree::fill_readdir_batch(*dir, cursor, out);
}

sys::Result<void> DevTmpFs::mkdir(std::uint64_t dir_node_id, std::string_view rel_path,
                                  std::uint32_t mode) noexcept {
  rt::LockGuard guard{m_lock};
  const auto parent_res = resolve_parent_locked(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent, leaf] = *parent_res;
  if (mem_tree::find_child(*parent, leaf) != nullptr) {
    return std::unexpected(sys::Error::InvalidState);
  }

  const auto dir = create_node_locked(NodeKind::Directory, mode);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (const auto linked = link_child_locked(*parent, leaf, **dir); !linked) {
    maybe_reclaim_locked(*dir);
    return std::unexpected(linked.error());
  }

  return {};
}

sys::Result<void> DevTmpFs::unlink(std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  rt::LockGuard guard{m_lock};
  const auto parent_res = resolve_parent_locked(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent, leaf] = *parent_res;
  ChildEntry* entry = mem_tree::find_child(*parent, leaf);
  if (entry == nullptr || entry->target == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (entry->target->builtin != Builtin::None || entry->target->dev_id != 0) {
    return std::unexpected(sys::Error::AccessDenied);  // Use UnpublishDevice for driver nodes.
  }

  if (entry->target->kind == NodeKind::Directory && entry->target->child_count > 0) {
    return std::unexpected(sys::Error::InvalidState);
  }

  unlink_child_locked(*parent, entry);
  return {};
}

sys::Result<void> DevTmpFs::rename(std::uint64_t old_dir_node_id, std::string_view old_path,
                                   std::uint64_t new_dir_node_id,
                                   std::string_view new_path) noexcept {
  rt::LockGuard guard{m_lock};
  const auto old_p = resolve_parent_locked(old_dir_node_id, old_path);
  if (!old_p) {
    return std::unexpected(old_p.error());
  }

  const auto new_p = resolve_parent_locked(new_dir_node_id, new_path);
  if (!new_p) {
    return std::unexpected(new_p.error());
  }

  auto [old_parent, old_leaf] = *old_p;
  auto [new_parent, new_leaf] = *new_p;
  ChildEntry* src = mem_tree::find_child(*old_parent, old_leaf);
  if (src == nullptr || src->target == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (old_parent == new_parent && old_leaf == new_leaf) {
    return {};
  }

  Node* node = src->target;
  if (node->builtin != Builtin::None || node->dev_id != 0) {
    return std::unexpected(sys::Error::AccessDenied);
  }

  if (node->kind == NodeKind::Directory && mem_tree::is_ancestor(node, new_parent)) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (mem_tree::find_child(*new_parent, new_leaf) != nullptr) {
    return std::unexpected(sys::Error::InvalidState);
  }

  const std::uint64_t now = sys::time::now();
  old_parent->children.erase(*src);
  --old_parent->child_count;
  old_parent->mtime_ns = now;

  src->name_len = static_cast<std::uint8_t>(new_leaf.size());
  ulib::memcpy(src->name.data(), new_leaf.data(), new_leaf.size());
  new_parent->children.insert(*src);
  ++new_parent->child_count;
  node->parent = new_parent;
  new_parent->mtime_ns = now;
  return {};
}
}  // namespace user::vfs
