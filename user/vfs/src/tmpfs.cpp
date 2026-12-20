#include "vfs/tmpfs.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <math/maths.hpp>
#include <new>

#include "sys/syscalls.hpp"

namespace user::vfs {
using rt::vfs::DirEntry;
using rt::vfs::FsCaps;
using rt::vfs::IoFlags;
using rt::vfs::NodeKind;
using rt::vfs::OpenDisposition;
using rt::vfs::OpenStatus;
using rt::vfs::Rights;
using rt::vfs::Stat;
using sys::PAGE_SIZE;

TmpFs::TmpFs(std::size_t max_total_pages) noexcept : m_max_total_pages(max_total_pages) {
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
  root->atime_ns = now;

  m_nodes.insert(*root);
  m_root = root;
  m_node_count = 1;
}

TmpFs::~TmpFs() noexcept {
  while (Node* n = m_nodes.first()) {
    while (ChildEntry* c = n->children.first()) {
      n->children.erase(*c);
      delete c;
    }

    release_vmo(*n);
    m_nodes.erase(*n);
    delete n;
  }

  m_root = nullptr;
  m_node_count = 0;
}

TmpFs::Node* TmpFs::find_node(std::uint64_t node_id) noexcept {
  if (node_id == 0) {
    return m_root;
  }

  Node* n = m_nodes.lower_bound(
      node_id, [](const Node& item, std::uint64_t id) noexcept { return item.id < id; });
  return (n != nullptr && n->id == node_id) ? n : nullptr;
}

sys::Result<TmpFs::Node*> TmpFs::resolve_path(std::uint64_t dir_node_id,
                                              std::string_view rel_path) noexcept {
  return mem_tree::resolve_path<Node>([this](std::uint64_t id) noexcept { return find_node(id); },
                                      dir_node_id, rel_path);
}

sys::Result<std::pair<TmpFs::Node*, std::string_view>> TmpFs::resolve_parent(
    std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  return mem_tree::resolve_parent<Node>([this](std::uint64_t id) noexcept { return find_node(id); },
                                        dir_node_id, rel_path);
}

sys::Result<TmpFs::Node*> TmpFs::create_node(NodeKind kind, std::uint32_t mode) noexcept {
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
  n->atime_ns = now;

  m_nodes.insert(*n);
  ++m_node_count;
  return n;
}

sys::Result<void> TmpFs::link_child(Node& dir, std::string_view name, Node& child) noexcept {
  auto* entry = new (std::nothrow_t{}) ChildEntry{};
  if (entry == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  entry->name_len = static_cast<std::uint8_t>(name.size());
  std::memcpy(entry->name.data(), name.data(), name.size());
  entry->target = &child;

  dir.children.insert(*entry);
  ++dir.child_count;
  ++child.nlink;
  child.parent = &dir;
  dir.mtime_ns = sys::time::now();
  return {};
}

void TmpFs::unlink_child(Node& dir, ChildEntry* entry) noexcept {
  Node* target = entry->target;
  dir.children.erase(*entry);
  --dir.child_count;
  delete entry;
  dir.mtime_ns = sys::time::now();

  if (target != nullptr) {
    if (target->parent == &dir) {
      target->parent = nullptr;
    }

    if (target->nlink > 0) {
      --target->nlink;
    }

    maybe_reclaim_node(target);
  }
}

void TmpFs::maybe_reclaim_node(Node* node) noexcept {
  if (node == nullptr || node == m_root || node->nlink > 0 || node->open_refs > 0) {
    return;
  }

  while (ChildEntry* c = node->children.first()) {
    node->children.erase(*c);
    delete c;
  }

  release_vmo(*node);
  m_nodes.erase(*node);
  --m_node_count;
  delete node;
}

void TmpFs::release_vmo(Node& node) noexcept {
  if (node.mapped != nullptr) {
    (void)sys::mem::unmap(node.mapped);
    node.mapped = nullptr;
  }

  if (!node.vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, node.vmo);
    node.vmo = sys::NULL_CAP;
  }

  m_total_pages -= node.vmo_pages;
  node.vmo_pages = 0;
  node.mapped_pages = 0;
}

sys::Result<void> TmpFs::ensure_vmo_capacity(Node& node, std::uint64_t min_bytes,
                                             bool allow_spare) noexcept {
  if (min_bytes == 0) {
    return {};
  }

  const auto aligned = ulib::maths::align_up_checked<std::uint64_t>(min_bytes, PAGE_SIZE);
  if (!aligned) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint64_t need_pages_u64 = *aligned / PAGE_SIZE;
  if (need_pages_u64 > std::numeric_limits<std::size_t>::max()) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const auto need_pages = static_cast<std::size_t>(need_pages_u64);
  if (need_pages <= node.mapped_pages && node.mapped != nullptr) {
    return {};
  }

  const std::size_t remaining_budget =
      m_max_total_pages > m_total_pages ? (m_max_total_pages - m_total_pages) : 0;

  if (node.vmo.is_null()) {
    if (need_pages > remaining_budget) [[unlikely]] {
      return std::unexpected(sys::Error::QuotaExceeded);
    }

    const auto vmo = sys::cap::create_vmo(need_pages * PAGE_SIZE);
    if (!vmo) [[unlikely]] {
      return std::unexpected(vmo.error());
    }

    const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, need_pages);
    if (!mapped) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(mapped.error());
    }

    node.vmo = *vmo;
    node.mapped = static_cast<std::byte*>(*mapped);
    node.vmo_pages = need_pages;
    node.mapped_pages = need_pages;
    m_total_pages += need_pages;
    return {};
  }

  // Grow underlying VMO when needed; SharedVmObject::resize only expands and never shrinks.
  if (need_pages > node.vmo_pages) {
    const std::size_t needed_delta = need_pages - node.vmo_pages;
    if (needed_delta > remaining_budget) [[unlikely]] {
      return std::unexpected(sys::Error::QuotaExceeded);
    }

    std::size_t target_pages = need_pages;
    if (allow_spare) {
      const std::size_t growth = std::min<std::size_t>(node.vmo_pages, 64);
      const std::size_t spare_pages =
          remaining_budget > needed_delta ? std::min(growth, remaining_budget - needed_delta) : 0;
      const std::size_t target_with_spare =
          node.vmo_pages <= std::numeric_limits<std::size_t>::max() - growth
              ? node.vmo_pages + growth
              : std::numeric_limits<std::size_t>::max();
      if (target_with_spare > need_pages && spare_pages > 0) {
        const std::size_t max_affordable = need_pages + spare_pages;
        target_pages = std::min(target_with_spare, max_affordable);
      }
    }

    if (const auto resized = sys::mem::resize_object(node.vmo, target_pages); !resized)
        [[unlikely]] {
      return std::unexpected(resized.error());
    }

    m_total_pages += (target_pages - node.vmo_pages);
    node.vmo_pages = target_pages;
  }

  if (need_pages > node.mapped_pages || node.mapped == nullptr) {
    const auto new_mapped =
        sys::mem::map_object(node.vmo, sys::AccessFlags::ReadWrite, 0, node.vmo_pages);
    if (!new_mapped) [[unlikely]] {
      return std::unexpected(new_mapped.error());
    }

    if (node.mapped != nullptr) {
      (void)sys::mem::unmap(node.mapped);
    }

    node.mapped = static_cast<std::byte*>(*new_mapped);
    node.mapped_pages = node.vmo_pages;
  }

  return {};
}

Stat TmpFs::make_stat(const Node& node) noexcept {
  return Stat{
      .node_id = node.id,
      .size = node.size,
      .blocks = node.vmo_pages,
      .ctime_ns = node.ctime_ns,
      .mtime_ns = node.mtime_ns,
      .atime_ns = node.atime_ns,
      .block_size = PAGE_SIZE,
      .nlink = node.nlink,
      .mode = node.mode,
      .kind = node.kind,
  };
}

rt::vfs::FsInfoReply TmpFs::info() const noexcept {
  const std::size_t free =
      m_max_total_pages > m_total_pages ? (m_max_total_pages - m_total_pages) : 0;
  return rt::vfs::FsInfoReply{
      .caps = FsCaps::BackingVmo | FsCaps::Rename | FsCaps::Sync,
      .block_size = PAGE_SIZE,
      .total_blocks = m_total_pages,
      .free_blocks = free,
  };
}

sys::Result<vfs_server::BackendOpenResult> TmpFs::open(std::uint64_t dir_node_id,
                                                       std::string_view rel_path, Rights rights,
                                                       OpenDisposition disposition,
                                                       std::uint32_t mode) noexcept {
  (void)rights;
  if (!rt::vfs::is_valid_disposition(disposition)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  if (rel_path == "/") {
    if (disposition == OpenDisposition::CreateNew ||
        disposition == OpenDisposition::TruncateExisting) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    Node* dir = find_node(dir_node_id);
    if (dir == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    ++dir->open_refs;
    return vfs_server::BackendOpenResult{
        .status = OpenStatus::Opened,
        .node_id = dir->id,
        .stat = make_stat(*dir),
    };
  }

  const auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent, leaf] = *parent_res;

  ChildEntry* existing = mem_tree::find_child(*parent, leaf);
  Node* target = (existing != nullptr) ? existing->target : nullptr;

  if (target != nullptr) {
    if (disposition == OpenDisposition::CreateNew) {
      return std::unexpected(sys::Error::InvalidState);
    }

    if (disposition == OpenDisposition::TruncateExisting) {
      if (target->kind != NodeKind::Regular) {
        return std::unexpected(sys::Error::InvalidArgument);
      }

      if (const auto res = truncate(target->id, 0); !res) {
        return std::unexpected(res.error());
      }
    }
  } else {
    if (disposition == OpenDisposition::OpenExisting ||
        disposition == OpenDisposition::TruncateExisting) {
      return std::unexpected(sys::Error::NotFound);
    }

    const auto created = create_node(NodeKind::Regular, mode);
    if (!created) {
      return std::unexpected(created.error());
    }

    if (const auto linked = link_child(*parent, leaf, **created); !linked) {
      maybe_reclaim_node(*created);
      return std::unexpected(linked.error());
    }

    target = *created;
  }

  ++target->open_refs;
  return vfs_server::BackendOpenResult{
      .status = OpenStatus::Opened,
      .node_id = target->id,
      .stat = make_stat(*target),
  };
}

void TmpFs::close(std::uint64_t node_id) noexcept {
  Node* n = find_node(node_id);
  if (n == nullptr) {
    return;
  }

  if (n->open_refs > 0) {
    --n->open_refs;
  }

  maybe_reclaim_node(n);
}

sys::Result<std::uint64_t> TmpFs::lookup_node(std::uint64_t dir_node_id,
                                              std::string_view rel_path) noexcept {
  const auto n = resolve_path(dir_node_id, rel_path);
  if (!n) {
    return std::unexpected(n.error());
  }

  return (*n)->id;
}

sys::Result<Stat> TmpFs::stat_node(std::uint64_t node_id) noexcept {
  const Node* n = find_node(node_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  return make_stat(*n);
}

sys::Result<Stat> TmpFs::stat_path(std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  const auto n = resolve_path(dir_node_id, rel_path);
  if (!n) {
    return std::unexpected(n.error());
  }

  return make_stat(**n);
}

sys::Result<std::size_t> TmpFs::read(std::uint64_t node_id, std::uint64_t offset,
                                     std::span<std::byte> out) noexcept {
  Node* n = find_node(node_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (n->kind != NodeKind::Regular) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (offset >= n->size || out.empty()) {
    return std::size_t{0};
  }

  const auto avail = std::min(out.size(), n->size - offset);
  if (n->mapped != nullptr) {
    if (const auto mapped_ok = ensure_vmo_capacity(*n, offset + avail, false); !mapped_ok) {
      return std::unexpected(mapped_ok.error());
    }

    std::memcpy(out.data(), n->mapped + offset, avail);
  } else {
    std::memset(out.data(), 0, avail);
  }

  n->atime_ns = sys::time::now();
  return avail;
}

sys::Result<std::size_t> TmpFs::write(std::uint64_t node_id, std::uint64_t offset,
                                      std::span<const std::byte> in, IoFlags flags) noexcept {
  Node* n = find_node(node_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (n->kind != NodeKind::Regular) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (rt::vfs::has_flag(flags, IoFlags::Append)) {
    offset = n->size;
  }

  if (in.empty()) {
    return std::size_t{0};
  }

  const auto end = ulib::maths::checked_add(offset, static_cast<std::uint64_t>(in.size()));
  if (!end) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const auto cap = ensure_vmo_capacity(*n, *end, true);
  if (!cap) {
    return std::unexpected(cap.error());
  }

  // Zero any sparse gap between old EOF and write offset.
  if (offset > n->size) {
    std::memset(n->mapped + n->size, 0, static_cast<std::size_t>(offset - n->size));
  }

  std::memcpy(n->mapped + offset, in.data(), in.size());
  if (*end > n->size) {
    n->size = *end;
  }

  n->mtime_ns = sys::time::now();
  return in.size();
}

sys::Result<void> TmpFs::truncate(std::uint64_t node_id, std::uint64_t new_size) noexcept {
  Node* n = find_node(node_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (n->kind != NodeKind::Regular) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (new_size == 0) {
    release_vmo(*n);
    n->size = 0;
    n->mtime_ns = sys::time::now();
    return {};
  }

  if (new_size > n->size) {
    if (const auto cap = ensure_vmo_capacity(*n, new_size, false); !cap) {
      return cap;
    }

    std::memset(n->mapped + n->size, 0, static_cast<std::size_t>(new_size - n->size));
  } else if (new_size < n->size && n->mapped != nullptr) {
    // Zero the entire truncated region so re-growing or mapping cannot expose stale data.
    std::memset(n->mapped + new_size, 0, static_cast<std::size_t>(n->size - new_size));

    const std::size_t new_pages =
        static_cast<std::size_t>(ulib::maths::align_up(new_size, PAGE_SIZE) / PAGE_SIZE);
    if (new_pages * 2 < n->vmo_pages && n->vmo_pages >= 8 && n->open_refs <= 1) {
      // Compact oversized VMO since SharedVmObject::resize only grows.
      if (auto small_vmo = sys::cap::create_vmo(new_pages * PAGE_SIZE)) {
        if (auto small_map =
                sys::mem::map_object(*small_vmo, sys::AccessFlags::ReadWrite, 0, new_pages)) {
          std::memcpy(*small_map, n->mapped, static_cast<std::size_t>(new_size));
          release_vmo(*n);
          n->vmo = *small_vmo;
          n->mapped = static_cast<std::byte*>(*small_map);
          n->vmo_pages = new_pages;
          n->mapped_pages = new_pages;
          m_total_pages += new_pages;
        } else {
          (void)sys::cap::remove(sys::NULL_CAP, *small_vmo);
        }
      }
    }
  }

  n->size = new_size;
  n->mtime_ns = sys::time::now();
  return {};
}

sys::Result<vfs_server::ReadDirBatch> TmpFs::readdir(std::uint64_t dir_node_id,
                                                     std::uint64_t cursor,
                                                     std::span<DirEntry> out) noexcept {
  const Node* dir = find_node(dir_node_id);
  if (dir == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  return mem_tree::fill_readdir_batch(*dir, cursor, out);
}

sys::Result<void> TmpFs::mkdir(std::uint64_t dir_node_id, std::string_view rel_path,
                               std::uint32_t mode) noexcept {
  const auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent, leaf] = *parent_res;
  if (mem_tree::find_child(*parent, leaf) != nullptr) {
    return std::unexpected(sys::Error::InvalidState);
  }

  const auto dir = create_node(NodeKind::Directory, mode);
  if (!dir) {
    return std::unexpected(dir.error());
  }

  if (const auto linked = link_child(*parent, leaf, **dir); !linked) {
    maybe_reclaim_node(*dir);
    return linked;
  }

  return {};
}

sys::Result<void> TmpFs::unlink(std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  const auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent, leaf] = *parent_res;
  ChildEntry* entry = mem_tree::find_child(*parent, leaf);
  if (entry == nullptr || entry->target == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (entry->target->kind == NodeKind::Directory && entry->target->child_count > 0) {
    return std::unexpected(sys::Error::InvalidState);
  }

  unlink_child(*parent, entry);
  return {};
}

sys::Result<void> TmpFs::rename(std::uint64_t old_dir_node_id, std::string_view old_path,
                                std::uint64_t new_dir_node_id, std::string_view new_path) noexcept {
  const auto old_p = resolve_parent(old_dir_node_id, old_path);
  if (!old_p) {
    return std::unexpected(old_p.error());
  }

  const auto new_p = resolve_parent(new_dir_node_id, new_path);
  if (!new_p) {
    return std::unexpected(new_p.error());
  }

  auto [old_parent, old_leaf] = *old_p;
  auto [new_parent, new_leaf] = *new_p;

  ChildEntry* src_entry = mem_tree::find_child(*old_parent, old_leaf);
  if (src_entry == nullptr || src_entry->target == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (old_parent == new_parent && old_leaf == new_leaf) {
    return {};
  }

  Node* src_node = src_entry->target;
  if (src_node->kind == NodeKind::Directory && mem_tree::is_ancestor(src_node, new_parent)) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const std::uint64_t now = sys::time::now();
  ChildEntry* dst_entry = mem_tree::find_child(*new_parent, new_leaf);
  if (dst_entry != nullptr && dst_entry->target != nullptr) {
    Node* dst_node = dst_entry->target;
    if ((src_node->kind == NodeKind::Directory) != (dst_node->kind == NodeKind::Directory)) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (dst_node->kind == NodeKind::Directory && dst_node->child_count > 0) {
      return std::unexpected(sys::Error::InvalidState);
    }

    if (dst_node == src_node) {
      unlink_child(*old_parent, src_entry);
      return {};
    }

    // Zero-allocation atomic replace: repoint dst_entry to src_node, then drop old src_entry.
    dst_entry->target = src_node;
    ++src_node->nlink;
    src_node->parent = new_parent;
    new_parent->mtime_ns = now;

    if (dst_node->parent == new_parent) {
      dst_node->parent = nullptr;
    }

    if (dst_node->nlink > 0) {
      --dst_node->nlink;
    }

    maybe_reclaim_node(dst_node);
    unlink_child(*old_parent, src_entry);
    return {};
  }

  // Zero-allocation move: detach src_entry, update name, and reinsert into new_parent.
  old_parent->children.erase(*src_entry);
  --old_parent->child_count;
  old_parent->mtime_ns = now;

  src_entry->name_len = static_cast<std::uint8_t>(new_leaf.size());
  std::memcpy(src_entry->name.data(), new_leaf.data(), new_leaf.size());
  new_parent->children.insert(*src_entry);
  ++new_parent->child_count;
  src_node->parent = new_parent;
  new_parent->mtime_ns = now;
  return {};
}

sys::Result<rt::vfs::BackingVmo> TmpFs::get_backing_vmo(std::uint64_t node_id,
                                                        Rights rights) noexcept {
  Node* n = find_node(node_id);
  if (n == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (n->kind != NodeKind::Regular) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  // Ensure at least 1 backing page exists so derive_object succeeds even on 0-byte files.
  const std::uint64_t min_bytes = std::max<std::uint64_t>(n->size, PAGE_SIZE);
  if (const auto cap = ensure_vmo_capacity(*n, min_bytes, false); !cap) {
    return std::unexpected(cap.error());
  }

  const std::size_t file_pages =
      static_cast<std::size_t>(ulib::maths::align_up(min_bytes, PAGE_SIZE) / PAGE_SIZE);

  sys::CapRights cap_rights = sys::CapRights::None;
  if (rt::vfs::has_right(rights, Rights::Read)) {
    cap_rights = cap_rights | sys::CapRights::Read;
  }

  if (rt::vfs::has_right(rights, Rights::Write)) {
    cap_rights = cap_rights | sys::CapRights::Write;
  }

  if (rt::vfs::has_right(rights, Rights::Execute)) {
    cap_rights = cap_rights | sys::CapRights::Execute;
  }

  const auto derived = sys::mem::derive_object(n->vmo, 0, file_pages, cap_rights);
  if (!derived) {
    return std::unexpected(derived.error());
  }

  return rt::vfs::BackingVmo{
      .vmo = *derived,
      .file_size = n->size,
      .vmo_pages = file_pages,
  };
}
}  // namespace user::vfs
