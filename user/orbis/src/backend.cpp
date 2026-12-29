module erebus.svc.orbis;

import erebus.crypto;
import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.vfs_server;
import std;

namespace user::orbis_srv {
using rt::vfs::DirEntry;
using rt::vfs::FsCaps;
using rt::vfs::IoFlags;
using rt::vfs::NodeKind;
using rt::vfs::OpenDisposition;
using rt::vfs::OpenStatus;
using rt::vfs::Rights;
using rt::vfs::Stat;

std::optional<std::size_t> Backend::pages_for_size(std::uint64_t file_size) noexcept {
  std::uint64_t min_bytes = std::max<std::uint64_t>(file_size, sys::PAGE_SIZE);
  auto aligned = ulib::maths::align_up_checked(min_bytes, std::uint64_t{sys::PAGE_SIZE});
  if (!aligned || *aligned == 0) [[unlikely]] {
    return std::nullopt;
  }

  return static_cast<std::size_t>(*aligned / sys::PAGE_SIZE);
}

void Backend::shootdown_vmo_range(sys::CapId vmo, std::size_t first_page, std::size_t pages,
                                  sys::VmoUnmapFlags flags) noexcept {
  if (vmo.is_null() || pages == 0) {
    return;
  }

  auto res = sys::mem::unmap_object_range(vmo, first_page, pages, flags);
  if (res) {
    m_backing_vmo_shootdowns.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  rt::log::warn("unmap_object_range({}, {}, {}) failed: {}", first_page, pages,
                std::to_underlying(flags), sys::to_string(res.error()));
}

sys::Result<void> Backend::populate_vmo_pages(std::uint64_t ino, sys::CapId vmo,
                                              std::uint64_t file_size, std::size_t first_page,
                                              std::size_t page_count) noexcept {
  if (page_count == 0) {
    return {};
  }

  auto mapped = sys::mem::map_object(vmo, sys::AccessFlags::ReadWrite, first_page, page_count);
  if (!mapped) {
    rt::log::warn("populate_vmo_pages map_object(ino={}, first={}, count={}) failed: {}", ino,
                  first_page, page_count, sys::to_string(mapped.error()));
    return std::unexpected(mapped.error());
  }

  auto* base = static_cast<std::byte*>(*mapped);
  std::size_t total_bytes = page_count * sys::PAGE_SIZE;
  std::uint64_t start_off = static_cast<std::uint64_t>(first_page) * sys::PAGE_SIZE;
  std::uint64_t off = start_off;
  std::uint64_t limit = (start_off <= std::numeric_limits<std::uint64_t>::max() - total_bytes)
                            ? std::min<std::uint64_t>(file_size, start_off + total_bytes)
                            : file_size;
  sys::Result<void> status{};

  while (off < limit) {
    auto* dst = base + static_cast<std::size_t>(off - start_off);
    std::size_t want = static_cast<std::size_t>(limit - off);
    auto n = m_vol.read(ino, off, std::span<std::byte>{dst, want});
    if (!n) {
      status = std::unexpected(to_sys_error(n.error()));
      break;
    }

    if (*n == 0) {
      break;
    }

    off += *n;
  }

  std::size_t filled = static_cast<std::size_t>(off - start_off);
  if (filled < total_bytes) {
    std::memset(base + filled, 0, total_bytes - filled);
  }

  (void)sys::mem::unmap(base);
  return status;
}

void Backend::sync_backing_vmo_range(std::uint64_t ino, std::uint64_t offset,
                                     std::uint64_t len) noexcept {
  BackingVmoEntry* e = find_backing_vmo(ino);
  if (e == nullptr) {
    return;
  }

  auto st = m_vol.stat(ino);
  if (!st || !st->is_reg()) {
    invalidate_backing_vmo(ino);
    return;
  }

  auto needed = pages_for_size(st->size);
  if (!needed) {
    invalidate_backing_vmo(ino);
    return;
  }

  if (*needed > e->vmo_pages) {
    if (!sys::mem::resize_object(e->vmo, *needed)) {
      invalidate_backing_vmo(ino);
      return;
    }

    e->vmo_pages = *needed;
  }

  e->file_size = st->size;
  if (len == 0) {
    return;
  }

  std::size_t first_page = static_cast<std::size_t>(offset / sys::PAGE_SIZE);
  if (first_page >= e->vmo_pages) {
    return;
  }

  std::uint64_t end_byte = (offset <= std::numeric_limits<std::uint64_t>::max() - len)
                               ? (offset + len)
                               : std::numeric_limits<std::uint64_t>::max();
  std::uint64_t end_page_u64 = (end_byte - 1) / sys::PAGE_SIZE + 1;
  std::size_t end_page =
      static_cast<std::size_t>(std::min<std::uint64_t>(end_page_u64, e->vmo_pages));
  if (end_page <= first_page) {
    return;
  }

  std::size_t count = end_page - first_page;
  if (!populate_vmo_pages(ino, e->vmo, st->size, first_page, count)) {
    invalidate_backing_vmo(ino);
    return;
  }

  shootdown_vmo_range(e->vmo, first_page, count, sys::VmoUnmapFlags::None);
}

void Backend::sync_backing_vmo_truncate(std::uint64_t ino, std::uint64_t new_size) noexcept {
  BackingVmoEntry* e = find_backing_vmo(ino);
  if (e == nullptr) {
    return;
  }

  auto new_slice_pages = pages_for_size(new_size);
  if (!new_slice_pages) {
    invalidate_backing_vmo(ino);
    return;
  }

  std::uint64_t old_size = e->file_size;
  std::size_t old_cap = e->vmo_pages;
  if (*new_slice_pages > old_cap) {
    if (!sys::mem::resize_object(e->vmo, *new_slice_pages)) {
      invalidate_backing_vmo(ino);
      return;
    }

    e->vmo_pages = *new_slice_pages;
  }

  e->file_size = new_size;
  if (new_size >= old_size) {
    std::size_t tail_page = static_cast<std::size_t>(old_size / sys::PAGE_SIZE);
    if (tail_page < e->vmo_pages && (old_size % sys::PAGE_SIZE) != 0) {
      if (!populate_vmo_pages(ino, e->vmo, new_size, tail_page, 1)) {
        invalidate_backing_vmo(ino);
        return;
      }

      shootdown_vmo_range(e->vmo, tail_page, 1, sys::VmoUnmapFlags::None);
    }

    return;
  }

  if (new_size == 0 || (new_size % sys::PAGE_SIZE) != 0) {
    std::size_t last_page = static_cast<std::size_t>(new_size / sys::PAGE_SIZE);
    if (!populate_vmo_pages(ino, e->vmo, new_size, last_page, 1)) {
      invalidate_backing_vmo(ino);
      return;
    }

    shootdown_vmo_range(e->vmo, last_page, 1, sys::VmoUnmapFlags::None);
  }

  if (old_cap > *new_slice_pages) {
    shootdown_vmo_range(e->vmo, *new_slice_pages, old_cap - *new_slice_pages,
                        sys::VmoUnmapFlags::DiscardPages);
  }
}

void Backend::refresh_backing_vmo_full(std::uint64_t ino) noexcept {
  BackingVmoEntry* e = find_backing_vmo(ino);
  if (e == nullptr) {
    return;
  }

  auto st = m_vol.stat(ino);
  if (!st || !st->is_reg()) {
    shootdown_vmo_range(e->vmo, 0, e->vmo_pages, sys::VmoUnmapFlags::DiscardPages);
    m_backing_vmos.erase(*e);
    if (!e->vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, e->vmo);
    }

    delete e;
    return;
  }

  auto new_slice_pages = pages_for_size(st->size);
  if (!new_slice_pages) {
    invalidate_backing_vmo(ino);
    return;
  }

  std::size_t old_cap = e->vmo_pages;
  if (*new_slice_pages > old_cap) {
    if (!sys::mem::resize_object(e->vmo, *new_slice_pages)) {
      invalidate_backing_vmo(ino);
      return;
    }

    e->vmo_pages = *new_slice_pages;
  }

  e->file_size = st->size;
  if (!populate_vmo_pages(ino, e->vmo, st->size, 0, *new_slice_pages)) {
    invalidate_backing_vmo(ino);
    return;
  }

  shootdown_vmo_range(e->vmo, 0, *new_slice_pages, sys::VmoUnmapFlags::None);
  if (old_cap > *new_slice_pages) {
    shootdown_vmo_range(e->vmo, *new_slice_pages, old_cap - *new_slice_pages,
                        sys::VmoUnmapFlags::DiscardPages);
  }
}

void Backend::sync_all_backing_vmos() noexcept {
  ulib::Vector<std::uint64_t> inos{};
  for (BackingVmoEntry* e = m_backing_vmos.first(); e != nullptr; e = m_backing_vmos.next(*e)) {
    if (!inos.push_back(e->ino)) {
      clear_backing_vmos(/*secure_zero=*/false);
      return;
    }
  }

  for (std::uint64_t ino : inos) {
    refresh_backing_vmo_full(ino);
  }
}

Backend::BackingVmoEntry* Backend::find_backing_vmo(std::uint64_t ino) noexcept {
  BackingVmoEntry* e = m_backing_vmos.lower_bound(
      ino, [](const BackingVmoEntry& entry, std::uint64_t k) noexcept { return entry.ino < k; });
  return (e != nullptr && e->ino == ino) ? e : nullptr;
}

void Backend::invalidate_backing_vmo(std::uint64_t ino) noexcept {
  if (BackingVmoEntry* e = find_backing_vmo(ino); e != nullptr) {
    m_backing_vmos.erase(*e);
    shootdown_vmo_range(e->vmo, 0, e->vmo_pages, sys::VmoUnmapFlags::None);
    if (!e->vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, e->vmo);
    }

    delete e;
  }
}

void Backend::reclaim_backing_vmos() noexcept {
  // Keep entries with open handles so live client backing_vmo mappings stay coherent
  // across memory-pressure reclaim and DropCaches.
  BackingVmoEntry* e = m_backing_vmos.first();
  while (e != nullptr) {
    BackingVmoEntry* next = m_backing_vmos.next(*e);
    if (m_vol.open_refcount(e->ino) == 0) {
      m_backing_vmos.erase(*e);
      sys::CapId vmo = e->vmo;
      std::size_t pages = e->vmo_pages;
      delete e;
      if (!vmo.is_null()) {
        shootdown_vmo_range(vmo, 0, pages, sys::VmoUnmapFlags::None);
        (void)sys::cap::remove(sys::NULL_CAP, vmo);
      }
    }

    e = next;
  }
}

void Backend::clear_backing_vmos(bool secure_zero) noexcept {
  while (BackingVmoEntry* e = m_backing_vmos.first()) {
    m_backing_vmos.erase(*e);
    sys::CapId vmo = e->vmo;
    std::size_t pages = e->vmo_pages;
    delete e;
    if (vmo.is_null()) {
      continue;
    }

    if (secure_zero && pages > 0) {
      if (auto mapped = sys::mem::map_object(vmo, sys::AccessFlags::ReadWrite, 0, pages)) {
        ulib::crypto::secure_zero(
            std::span<std::byte>{static_cast<std::byte*>(*mapped), pages * sys::PAGE_SIZE});
        (void)sys::mem::unmap(*mapped);
      }

      shootdown_vmo_range(vmo, 0, pages, sys::VmoUnmapFlags::DiscardPages);
    } else {
      shootdown_vmo_range(vmo, 0, pages, sys::VmoUnmapFlags::None);
    }

    (void)sys::cap::remove(sys::NULL_CAP, vmo);
  }
}

void Backend::lock_volume_and_scrub_caches() noexcept {
  clear_backing_vmos(/*secure_zero=*/m_vol.is_encrypted());
  m_vol.drop_caches();
  m_vol.lock_volume();
  m_cache.purge_pool_secure();
}

sys::Result<std::uint64_t> Backend::follow_symlink_step(std::optional<std::uint32_t> snap_id,
                                                        std::uint64_t dir_ino,
                                                        std::uint64_t link_ino,
                                                        std::uint32_t depth) noexcept {
  if (depth >= MAX_SYMLINK_DEPTH) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  std::array<char, rt::vfs::MAX_PATH> target_buf{};
  auto n = snap_id ? m_vol.readlink_in_snapshot(*snap_id, link_ino, target_buf)
                   : m_vol.readlink(link_ino, target_buf);
  if (!n) {
    return std::unexpected(to_sys_error(n.error()));
  }

  std::string_view target{target_buf.data(), *n};
  bool is_abs = target.starts_with('/');
  std::uint64_t base_dir = is_abs ? orbis::ROOT_INODE_ID : dir_ino;

  std::array<char, rt::vfs::MAX_PATH + 1> abs_buf{};
  std::string_view raw_target = target;
  if (!is_abs) {
    if (target.size() > rt::vfs::MAX_PATH) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    abs_buf[0] = '/';
    std::memcpy(abs_buf.data() + 1, target.data(), target.size());
    raw_target = std::string_view{abs_buf.data(), target.size() + 1};
  }

  std::array<char, rt::vfs::MAX_PATH> canon_buf{};
  auto canon_len = rt::vfs::canonicalize_path(raw_target, canon_buf);
  if (!canon_len) {
    return std::unexpected(canon_len.error());
  }

  return resolve_path_common(snap_id, base_dir, std::string_view{canon_buf.data(), *canon_len},
                             /*follow_last=*/true, depth + 1);
}

sys::Result<std::uint64_t> Backend::resolve_path_common(std::optional<std::uint32_t> snap_id,
                                                        std::uint64_t dir_node_id,
                                                        std::string_view rel_path, bool follow_last,
                                                        std::uint32_t depth) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t cur = to_ino(dir_node_id);
  if (rel_path == "/") {
    auto st = snap_id ? m_vol.stat_in_snapshot(*snap_id, cur) : m_vol.stat(cur);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    return st->is_dir() ? sys::Result<std::uint64_t>{cur}
                        : std::unexpected(sys::Error::InvalidArgument);
  }

  std::size_t pos = 1;
  while (pos < rel_path.size()) {
    std::size_t slash = rel_path.find('/', pos);
    bool is_last = (slash == std::string_view::npos);
    std::string_view comp = is_last ? rel_path.substr(pos) : rel_path.substr(pos, slash - pos);

    auto next = snap_id ? m_vol.lookup_in_snapshot(*snap_id, cur, comp) : m_vol.lookup(cur, comp);
    if (!next) {
      return std::unexpected(to_sys_error(next.error()));
    }

    if (is_last && !follow_last) {
      return *next;
    }

    auto st = snap_id ? m_vol.stat_in_snapshot(*snap_id, *next) : m_vol.stat(*next);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    if (st->is_symlink()) {
      auto resolved = follow_symlink_step(snap_id, cur, *next, depth);
      if (!resolved) {
        return std::unexpected(resolved.error());
      }

      cur = *resolved;
    } else {
      cur = *next;
    }

    if (is_last) {
      break;
    }

    pos = slash + 1;
  }

  return cur;
}

sys::Result<std::uint64_t> Backend::resolve_path_depth(std::uint64_t dir_node_id,
                                                       std::string_view rel_path, bool follow_last,
                                                       std::uint32_t depth) noexcept {
  return resolve_path_common(std::nullopt, dir_node_id, rel_path, follow_last, depth);
}

sys::Result<std::uint64_t> Backend::resolve_path(std::uint64_t dir_node_id,
                                                 std::string_view rel_path) noexcept {
  return resolve_path_depth(dir_node_id, rel_path, true, 0);
}

sys::Result<std::pair<std::uint64_t, std::string_view>> Backend::resolve_parent(
    std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  if (!rt::vfs::is_canonical_path(rel_path) || rel_path == "/") [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto [parent_path, leaf] = rt::vfs::split_parent_leaf(rel_path);
  if (leaf.empty()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto parent_ino = resolve_path(dir_node_id, parent_path);
  if (!parent_ino) {
    return std::unexpected(parent_ino.error());
  }

  return std::pair{*parent_ino, leaf};
}

rt::vfs::FsInfoReply Backend::info() const noexcept {
  FsCaps caps = FsCaps::BackingVmo | FsCaps::Sync | FsCaps::Rename | FsCaps::Symlink |
                FsCaps::HardLink | FsCaps::Xattr | FsCaps::Acl | FsCaps::Fallocate |
                FsCaps::Reflink | FsCaps::Snapshot | FsCaps::Transaction;

  auto stats = m_vol.statfs();
  if (!stats) {
    return rt::vfs::FsInfoReply{
        .caps = caps | (m_vol.is_read_only() ? FsCaps::ReadOnly : FsCaps::None),
        .block_size = orbis::BLOCK_SIZE,
        .total_blocks = 0,
        .free_blocks = 0,
    };
  }

  if (stats->read_only) {
    caps = caps | FsCaps::ReadOnly;
  }

  return rt::vfs::FsInfoReply{
      .caps = caps,
      .block_size = orbis::BLOCK_SIZE,
      .total_blocks = stats->total_blocks,
      .free_blocks = stats->user_free_blocks,
  };
}

sys::Result<vfs_server::BackendOpenResult> Backend::open_root_dir(
    std::uint64_t dir_node_id, OpenDisposition disposition) noexcept {
  if (disposition == OpenDisposition::CreateNew || disposition == OpenDisposition::TruncateExisting)
      [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  std::uint64_t ino = to_ino(dir_node_id);
  auto st = m_vol.stat(ino);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  if (!st->is_dir()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (auto opened = m_vol.open_inode(ino); !opened) {
    return std::unexpected(to_sys_error(opened.error()));
  }

  return vfs_server::BackendOpenResult{
      .status = OpenStatus::Opened,
      .node_id = ino,
      .stat = make_stat(*st),
  };
}

sys::Result<std::pair<std::uint64_t, bool>> Backend::resolve_open_target(
    std::uint64_t parent_ino, std::string_view leaf, OpenDisposition disposition,
    std::uint32_t mode, bool& created_new) noexcept {
  created_new = false;
  auto existing = m_vol.lookup(parent_ino, leaf);
  if (!existing) {
    if (existing.error() != orbis::FsError::NotFound) {
      return std::unexpected(to_sys_error(existing.error()));
    }

    if (disposition == OpenDisposition::OpenExisting ||
        disposition == OpenDisposition::TruncateExisting) {
      return std::unexpected(sys::Error::NotFound);
    }

    auto created = m_vol.create_file(parent_ino, leaf, mode & orbis::MODE_PERM_MASK);
    if (!created) {
      return std::unexpected(to_sys_error(created.error()));
    }

    created_new = true;
    return std::pair{*created, false};
  }

  if (disposition == OpenDisposition::CreateNew) {
    return std::unexpected(sys::Error::InvalidState);
  }

  std::uint64_t target_ino = *existing;
  auto st = m_vol.stat(target_ino);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  if (st->is_symlink()) {
    std::array<char, rt::vfs::MAX_PATH + 1> leaf_buf{};
    leaf_buf[0] = '/';
    std::memcpy(leaf_buf.data() + 1, leaf.data(), leaf.size());
    auto followed = resolve_path_depth(
        parent_ino, std::string_view{leaf_buf.data(), leaf.size() + 1}, /*follow_last=*/true, 0);
    if (!followed) {
      return std::unexpected(followed.error());
    }

    target_ino = *followed;
    st = m_vol.stat(target_ino);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }
  }

  if (disposition == OpenDisposition::TruncateExisting && !st->is_reg()) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return std::pair{target_ino, disposition == OpenDisposition::TruncateExisting};
}

sys::Result<vfs_server::BackendOpenResult> Backend::open(std::uint64_t dir_node_id,
                                                         std::string_view rel_path, Rights rights,
                                                         OpenDisposition disposition,
                                                         std::uint32_t mode) noexcept {
  (void)rights;
  if (!rt::vfs::is_valid_disposition(disposition)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  if (rel_path == "/") {
    return open_root_dir(dir_node_id, disposition);
  }

  auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent_ino, leaf] = *parent_res;
  bool created_new = false;
  auto resolved = resolve_open_target(parent_ino, leaf, disposition, mode, created_new);
  if (!resolved) {
    return std::unexpected(resolved.error());
  }

  auto [target_ino, do_truncate] = *resolved;
  // Acquire the open reference before truncating so an OOM in open_inode never wipes existing data.
  if (auto opened = m_vol.open_inode(target_ino); !opened) {
    if (created_new) {
      (void)m_vol.unlink(parent_ino, leaf);
    }

    return std::unexpected(to_sys_error(opened.error()));
  }

  if (do_truncate) {
    if (auto tr = m_vol.truncate(target_ino, 0); !tr) {
      (void)m_vol.close_inode(target_ino);
      return std::unexpected(to_sys_error(tr.error()));
    }

    sync_backing_vmo_truncate(target_ino, 0);
  }

  auto st = m_vol.stat(target_ino);
  if (!st) {
    (void)m_vol.close_inode(target_ino);
    if (created_new) {
      (void)m_vol.unlink(parent_ino, leaf);
    }

    return std::unexpected(to_sys_error(st.error()));
  }

  return vfs_server::BackendOpenResult{
      .status = OpenStatus::Opened,
      .node_id = target_ino,
      .stat = make_stat(*st),
  };
}

void Backend::close(std::uint64_t node_id) noexcept {
  std::uint64_t ino = to_ino(node_id);
  if (auto res = m_vol.close_inode(ino); !res) [[unlikely]] {
    rt::log::warn("close_inode({}) failed (fs_err={})", ino, static_cast<unsigned>(res.error()));
  }

  if (m_vol.open_refcount(ino) == 0) {
    invalidate_backing_vmo(ino);
  }
}

sys::Result<std::uint64_t> Backend::lookup_node(std::uint64_t dir_node_id,
                                                std::string_view rel_path) noexcept {
  return resolve_path(dir_node_id, rel_path);
}

sys::Result<std::uint64_t> Backend::lookup_link_node(std::uint64_t dir_node_id,
                                                     std::string_view rel_path) noexcept {
  return resolve_path_depth(dir_node_id, rel_path, /*follow_last=*/false, 0);
}

sys::Result<Stat> Backend::stat_node(std::uint64_t node_id) noexcept {
  auto st = m_vol.stat(to_ino(node_id));
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  return make_stat(*st);
}

sys::Result<Stat> Backend::stat_path(std::uint64_t dir_node_id,
                                     std::string_view rel_path) noexcept {
  auto ino = resolve_path(dir_node_id, rel_path);
  if (!ino) {
    return std::unexpected(ino.error());
  }

  return stat_node(*ino);
}

sys::Result<std::size_t> Backend::read(std::uint64_t node_id, std::uint64_t offset,
                                       std::span<std::byte> out) noexcept {
  auto n = m_vol.read(to_ino(node_id), offset, out);
  if (!n) {
    return std::unexpected(to_sys_error(n.error()));
  }

  return *n;
}

sys::Result<std::size_t> Backend::write(std::uint64_t node_id, std::uint64_t offset,
                                        std::span<const std::byte> in, IoFlags flags) noexcept {
  if (!rt::vfs::is_valid_io_flags(flags)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidFlags);
  }

  if (m_vol.is_read_only()) [[unlikely]] {
    return std::unexpected(sys::Error::AccessDenied);
  }

  std::uint64_t ino = to_ino(node_id);
  if (rt::vfs::has_flag(flags, IoFlags::Append)) {
    auto st = m_vol.stat(ino);
    if (!st) {
      return std::unexpected(to_sys_error(st.error()));
    }

    if (!st->is_reg()) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    offset = st->size;
  }

  auto written = m_vol.write(ino, offset, in);
  if (!written) {
    return std::unexpected(to_sys_error(written.error()));
  }

  sync_backing_vmo_range(ino, offset, *written);

  if (rt::vfs::has_flag(flags, IoFlags::Sync)) {
    if (auto synced = m_vol.fsync_inode(ino); !synced) {
      return std::unexpected(to_sys_error(synced.error()));
    }
  }

  return *written;
}

sys::Result<void> Backend::truncate(std::uint64_t node_id, std::uint64_t new_size) noexcept {
  auto r = m_vol.truncate(to_ino(node_id), new_size);
  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  sync_backing_vmo_truncate(to_ino(node_id), new_size);
  return {};
}

sys::Result<vfs_server::ReadDirBatch> Backend::readdir(std::uint64_t dir_node_id,
                                                       std::uint64_t cursor,
                                                       std::span<DirEntry> out) noexcept {
  std::uint64_t ino = to_ino(dir_node_id);
  vfs_server::ReadDirBatch batch{
      .next_cursor = cursor,
      .count = 0,
      .eof = true,
  };

  auto r = m_vol.readdir(ino, cursor, [&](const orbis::DirEntryView& ent) noexcept {
    if (batch.count >= out.size()) {
      batch.eof = false;
      return false;
    }

    DirEntry& dst = out[batch.count++];
    dst = DirEntry{};
    dst.node_id = ent.ino;
    dst.kind = to_node_kind(ent.file_type);

    std::size_t n = std::min(ent.name.size(), rt::vfs::MAX_NAME);
    dst.name_len = static_cast<std::uint8_t>(n);
    if (n != 0) {
      std::memcpy(dst.name.data(), ent.name.data(), n);
    }

    batch.next_cursor = (ent.dir_seq == std::numeric_limits<std::uint64_t>::max())
                            ? ent.dir_seq
                            : (ent.dir_seq + 1);
    return true;
  });

  if (!r) {
    return std::unexpected(to_sys_error(r.error()));
  }

  return batch;
}

sys::Result<void> Backend::mkdir(std::uint64_t dir_node_id, std::string_view rel_path,
                                 std::uint32_t mode) noexcept {
  auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent_ino, leaf] = *parent_res;
  auto created = m_vol.mkdir(parent_ino, leaf, mode & orbis::MODE_PERM_MASK);
  if (!created) {
    return std::unexpected(to_sys_error(created.error()));
  }

  return {};
}

sys::Result<void> Backend::unlink(std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  auto parent_res = resolve_parent(dir_node_id, rel_path);
  if (!parent_res) {
    return std::unexpected(parent_res.error());
  }

  auto [parent_ino, leaf] = *parent_res;
  auto target = m_vol.lookup(parent_ino, leaf);
  if (!target) {
    return std::unexpected(to_sys_error(target.error()));
  }

  auto st = m_vol.stat(*target);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  auto res = st->is_dir() ? m_vol.rmdir(parent_ino, leaf) : m_vol.unlink(parent_ino, leaf);
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}

sys::Result<void> Backend::rename(std::uint64_t old_dir_node_id, std::string_view old_path,
                                  std::uint64_t new_dir_node_id,
                                  std::string_view new_path) noexcept {
  auto old_p = resolve_parent(old_dir_node_id, old_path);
  if (!old_p) {
    return std::unexpected(old_p.error());
  }

  auto new_p = resolve_parent(new_dir_node_id, new_path);
  if (!new_p) {
    return std::unexpected(new_p.error());
  }

  auto [old_parent, old_leaf] = *old_p;
  auto [new_parent, new_leaf] = *new_p;

  auto res = m_vol.rename(old_parent, old_leaf, new_parent, new_leaf);
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}

sys::Result<void> Backend::sync(std::uint64_t node_id) noexcept {
  if (m_vol.is_read_only()) {
    if (node_id != 0) {
      return {};
    }

    return std::unexpected(sys::Error::AccessDenied);
  }

  auto res = (node_id == 0) ? m_vol.sync() : m_vol.fsync_inode(to_ino(node_id));
  if (!res) {
    return std::unexpected(to_sys_error(res.error()));
  }

  return {};
}

sys::Result<rt::vfs::BackingVmo> Backend::get_backing_vmo(std::uint64_t node_id,
                                                          Rights rights) noexcept {
  // Writable mmap requires external-pager dirty writeback; serve Read/Execute directly.
  if (rt::vfs::has_right(rights, Rights::Write)) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  std::uint64_t ino = to_ino(node_id);
  auto st = m_vol.stat(ino);
  if (!st) {
    return std::unexpected(to_sys_error(st.error()));
  }

  if (!st->is_reg()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto slice_pages = pages_for_size(st->size);
  if (!slice_pages) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  BackingVmoEntry* entry = find_backing_vmo(ino);
  if (entry != nullptr && (entry->file_size != st->size || entry->vmo_pages < *slice_pages)) {
    invalidate_backing_vmo(ino);
    entry = nullptr;
  }

  if (entry == nullptr) {
    if (erebus::has_flag(st->flags, orbis::InodeFlags::FsVerity)) {
      if (auto v = m_vol.verify_verity(ino); !v) [[unlikely]] {
        return std::unexpected(to_sys_error(v.error()));
      }
    }

    std::size_t pages = *slice_pages;
    auto vmo = sys::cap::create_vmo(pages * sys::PAGE_SIZE);
    if (!vmo) {
      return std::unexpected(vmo.error());
    }

    rt::UniqueCap vmo_guard{*vmo};
    if (auto pop = populate_vmo_pages(ino, *vmo, st->size, 0, pages); !pop) {
      return std::unexpected(pop.error());
    }

    auto* slot = new BackingVmoEntry{};
    if (slot == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    slot->ino = ino;
    slot->vmo = vmo_guard.release();
    slot->file_size = st->size;
    slot->vmo_pages = pages;
    m_backing_vmos.insert(*slot);
    entry = slot;
  }

  sys::CapRights cap_rights = sys::CapRights::None;
  if (rt::vfs::has_right(rights, Rights::Read)) {
    cap_rights = cap_rights | sys::CapRights::Read;
  }

  if (rt::vfs::has_right(rights, Rights::Execute)) {
    cap_rights = cap_rights | sys::CapRights::Execute;
  }

  auto derived = sys::mem::derive_object(entry->vmo, 0, *slice_pages, cap_rights);
  if (!derived) {
    return std::unexpected(derived.error());
  }

  return rt::vfs::BackingVmo{
      .vmo = *derived,
      .file_size = entry->file_size,
      .vmo_pages = *slice_pages,
  };
}
}  // namespace user::orbis_srv
