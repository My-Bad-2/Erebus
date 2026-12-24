module erebus.vfs_server;

import std;
import erebus.base;
import erebus.rt;
import erebus.sys;

namespace user::vfs_server {
using rt::rpc::Reply;
using rt::vfs::FsOp;
using rt::vfs::MountFlags;
using rt::vfs::NodeKind;
using rt::vfs::Rights;
using rt::vfs::ShareMode;

namespace {
constexpr std::uint64_t SELF_BELL_BADGE = std::uint64_t{1} << 63;
}  // namespace

FsServer::FsServer(FsBackend& backend, sys::CapId doorbell_notif, MountFlags mount_flags) noexcept
    : m_backend(backend), m_doorbell_notif(doorbell_notif), m_mount_flags(mount_flags) {
  if (!m_doorbell_notif.is_null()) {
    if (auto self = sys::cap::mint(sys::NULL_CAP, m_doorbell_notif, sys::NULL_CAP,
                                   sys::CapRights::Write, SELF_BELL_BADGE)) {
      m_self_bell = *self;
    }
  }
}

FsServer::~FsServer() noexcept {
  while (RingSlot* r = m_rings.first()) {
    close_ring(r);
  }

  if (!m_self_bell.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_self_bell);
    m_self_bell = sys::NULL_CAP;
  }

  while (HandleSlot* h = m_handles.first()) {
    release_handle(h);
  }

  m_buffers.clear();

  while (NodeState* n = m_nodes.first()) {
    m_nodes.erase(*n);
    delete n;
  }
}

Rights FsServer::root_rights(MountFlags badge_flags) const noexcept {
  MountFlags eff = m_mount_flags | badge_flags;
  if (rt::vfs::has_flag(m_backend.info().caps, rt::vfs::FsCaps::ReadOnly)) {
    eff = eff | MountFlags::ReadOnly;
  }

  return rt::vfs::attenuate_by_mount(Rights::All, eff);
}

FsServer::HandleSlot* FsServer::find_handle(std::uint64_t owner, std::uint32_t handle_id) noexcept {
  auto key = std::pair{owner, handle_id};
  HandleSlot* slot = m_handles.lower_bound(
      key, [](const HandleSlot& s, const std::pair<std::uint64_t, std::uint32_t>& k) noexcept {
        return s.owner_badge != k.first ? s.owner_badge < k.first : s.handle_id < k.second;
      });

  return (slot != nullptr && slot->owner_badge == owner && slot->handle_id == handle_id) ? slot
                                                                                         : nullptr;
}

FsServer::NodeState* FsServer::find_node(std::uint64_t node_id) noexcept {
  NodeState* st = m_nodes.lower_bound(
      node_id, [](const NodeState& n, std::uint64_t id) noexcept { return n.node_id < id; });
  return (st != nullptr && st->node_id == node_id) ? st : nullptr;
}

FsServer::RingSlot* FsServer::find_ring(std::uint32_t ring_id) noexcept {
  RingSlot* r = m_rings.lower_bound(
      ring_id, [](const RingSlot& item, std::uint32_t id) noexcept { return item.ring_id < id; });
  return (r != nullptr && r->ring_id == ring_id) ? r : nullptr;
}

std::uint8_t FsServer::pick_doorbell_bucket() const noexcept {
  std::size_t best = 0;
  std::size_t best_count = m_bucket_counts[0];
  for (std::size_t i = 0; i < DOORBELL_BUCKETS; ++i) {
    if (m_bucket_counts[i] == 0) {
      return static_cast<std::uint8_t>(i);
    }

    if (m_bucket_counts[i] < best_count) {
      best = i;
      best_count = m_bucket_counts[i];
    }
  }

  return static_cast<std::uint8_t>(best);
}

void FsServer::link_bucket(RingSlot& slot, std::uint8_t bucket) noexcept {
  slot.bucket = bucket;
  slot.bucket_prev = nullptr;
  slot.bucket_next = m_doorbell_buckets[bucket];
  if (slot.bucket_next != nullptr) {
    slot.bucket_next->bucket_prev = &slot;
  }

  m_doorbell_buckets[bucket] = &slot;
  ++m_bucket_counts[bucket];
}

void FsServer::unlink_bucket(RingSlot& slot) noexcept {
  if (slot.bucket_prev != nullptr) {
    slot.bucket_prev->bucket_next = slot.bucket_next;
  } else {
    m_doorbell_buckets[slot.bucket] = slot.bucket_next;
  }

  if (slot.bucket_next != nullptr) {
    slot.bucket_next->bucket_prev = slot.bucket_prev;
  }

  slot.bucket_prev = nullptr;
  slot.bucket_next = nullptr;
  --m_bucket_counts[slot.bucket];
  if (m_doorbell_buckets[slot.bucket] == nullptr) {
    m_requeue_buckets &= ~(std::uint64_t{1} << slot.bucket);
  }
}

sys::Result<FsServer::DirCap> FsServer::resolve_dir_cap(std::uint64_t owner, MountFlags badge_flags,
                                                        std::uint32_t dir_handle) noexcept {
  if (dir_handle == 0) {
    return DirCap{.node_id = 0, .rights = root_rights(badge_flags), .snap_id = 0};
  }

  HandleSlot* dir = find_handle(owner, dir_handle);
  if (dir == nullptr) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (dir->kind != NodeKind::Directory) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return DirCap{
      .node_id = dir->node_id,
      .rights = rt::vfs::attenuate_by_mount(dir->rights, badge_flags),
      .snap_id = dir->snap_id,
  };
}

bool FsServer::check_share_compat(std::uint64_t node_id, Rights rights, ShareMode share) noexcept {
  const NodeState* st = find_node(node_id);
  if (st == nullptr) {
    return true;
  }

  bool want_r = rt::vfs::has_right(rights, Rights::Read);
  bool want_w = rt::vfs::has_right(rights, Rights::Write);
  bool allow_r = rt::vfs::has_share(share, ShareMode::Read);
  bool allow_w = rt::vfs::has_share(share, ShareMode::Write);

  if ((want_r && st->deny_read > 0) || (want_w && st->deny_write > 0)) {
    return false;
  }

  if ((!allow_r && st->readers > 0) || (!allow_w && st->writers > 0)) {
    return false;
  }

  return true;
}

bool FsServer::can_delete_node(std::uint64_t node_id) noexcept {
  const NodeState* st = find_node(node_id);
  return st == nullptr || st->deny_delete == 0;
}

void FsServer::track_node_open(std::uint64_t node_id, Rights rights, ShareMode share,
                               NodeState*& spare) noexcept {
  NodeState* st = find_node(node_id);
  if (st == nullptr) {
    st = spare;
    spare = nullptr;
    if (st == nullptr) [[unlikely]] {
      return;
    }

    st->node_id = node_id;
    m_nodes.insert(*st);
  }

  ++st->open_count;
  if (rt::vfs::has_right(rights, Rights::Read)) ++st->readers;
  if (rt::vfs::has_right(rights, Rights::Write)) ++st->writers;
  if (!rt::vfs::has_share(share, ShareMode::Read)) ++st->deny_read;
  if (!rt::vfs::has_share(share, ShareMode::Write)) ++st->deny_write;
  if (!rt::vfs::has_share(share, ShareMode::Delete)) ++st->deny_delete;
}

void FsServer::track_node_close(std::uint64_t node_id, Rights rights, ShareMode share) noexcept {
  NodeState* st = find_node(node_id);
  if (st == nullptr) {
    return;
  }

  if (rt::vfs::has_right(rights, Rights::Read) && st->readers > 0) --st->readers;
  if (rt::vfs::has_right(rights, Rights::Write) && st->writers > 0) --st->writers;
  if (!rt::vfs::has_share(share, ShareMode::Read) && st->deny_read > 0) --st->deny_read;
  if (!rt::vfs::has_share(share, ShareMode::Write) && st->deny_write > 0) --st->deny_write;
  if (!rt::vfs::has_share(share, ShareMode::Delete) && st->deny_delete > 0) --st->deny_delete;
  if (--st->open_count == 0) {
    m_nodes.erase(*st);
    delete st;
  }
}

std::uint32_t FsServer::alloc_handle_id(std::uint64_t owner) noexcept {
  while (true) {
    std::uint32_t id = m_next_handle_id++;
    if (id == 0) {
      id = m_next_handle_id++;
    }

    if (find_handle(owner, id) == nullptr) {
      return id;
    }
  }
}

std::uint32_t FsServer::alloc_ring_id() noexcept {
  while (true) {
    std::uint32_t id = m_next_ring_id++;
    if (id == 0) {
      id = m_next_ring_id++;
    }

    if (find_ring(id) == nullptr) {
      return id;
    }
  }
}

void FsServer::release_handle(HandleSlot* slot) noexcept {
  RingSlot* r = m_rings_by_owner.lower_bound(
      slot->owner_badge,
      [](const RingSlot& s, std::uint64_t badge) noexcept { return s.owner_badge < badge; });
  while (r != nullptr && r->owner_badge == slot->owner_badge) {
    if (r->last_handle == slot) {
      r->last_handle = nullptr;
      r->last_handle_id = 0;
    }

    r = RingOwnerTree::next(*r);
  }

  std::uint64_t node_id = slot->node_id;
  std::uint32_t snap_id = slot->snap_id;
  Rights rights = slot->rights;
  ShareMode share = slot->share;

  m_handles.erase(*slot);
  delete slot;

  if (snap_id != 0) {
    m_backend.close_in_snapshot(snap_id, node_id);
    return;
  }

  track_node_close(node_id, rights, share);
  m_backend.close(node_id);
}

void FsServer::clear_last_buf(const rt::SharedBufferSlot* slot) noexcept {
  RingSlot* r = m_rings_by_owner.lower_bound(
      slot->owner_badge,
      [](const RingSlot& s, std::uint64_t badge) noexcept { return s.owner_badge < badge; });
  while (r != nullptr && r->owner_badge == slot->owner_badge) {
    if (r->last_buf == slot) {
      r->last_buf = nullptr;
      r->last_buf_id = 0;
    }

    r = RingOwnerTree::next(*r);
  }
}

void FsServer::release_buffer(rt::SharedBufferSlot* slot) noexcept {
  clear_last_buf(slot);
  m_buffers.erase(slot);
}

void FsServer::close_ring(RingSlot* slot) noexcept {
  unlink_bucket(*slot);
  m_rings_by_owner.erase(*slot);
  m_rings.erase(*slot);

  slot->ring = rt::IoRingDriver<rt::vfs::FsSqe, rt::vfs::FsCqe, rt::vfs::RING_CAPACITY>{
      nullptr, sys::NULL_CAP, sys::NULL_CAP};
  slot->last_handle = nullptr;
  slot->last_handle_id = 0;
  slot->last_buf = nullptr;
  slot->last_buf_id = 0;

  if (slot->layout != nullptr) {
    (void)sys::mem::unmap(slot->layout);
    slot->layout = nullptr;
  }

  if (!slot->client_bell.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, slot->client_bell);
    slot->client_bell = sys::NULL_CAP;
  }

  if (!slot->ring_vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, slot->ring_vmo);
    slot->ring_vmo = sys::NULL_CAP;
  }

  delete slot;
}

void FsServer::release_owner(std::uint64_t owner) noexcept {
  while (true) {
    RingSlot* r = m_rings_by_owner.lower_bound(
        owner,
        [](const RingSlot& s, std::uint64_t badge) noexcept { return s.owner_badge < badge; });
    if (r == nullptr || r->owner_badge != owner) {
      break;
    }

    close_ring(r);
  }

  // Roll back uncommitted backend session transactions before closing handles.
  m_backend.release_owner(owner);

  while (true) {
    HandleSlot* slot = m_handles.lower_bound(
        owner,
        [](const HandleSlot& s, std::uint64_t badge) noexcept { return s.owner_badge < badge; });
    if (slot == nullptr || slot->owner_badge != owner) {
      break;
    }

    release_handle(slot);
  }

  m_buffers.release_owner(
      owner, [this](const rt::SharedBufferSlot* slot) noexcept { clear_last_buf(slot); });
}

Reply FsServer::handle_rpc(const rt::rpc::Request& req) noexcept {
  auto op = static_cast<FsOp>(req.label());
  std::uint64_t raw_badge = req.badge();
  std::uint64_t owner = rt::vfs::unpack_badge_owner(raw_badge);
  MountFlags badge_flags = rt::vfs::unpack_badge_mount_flags(raw_badge);

  switch (op) {
    case FsOp::Open:
      return handle_open(req, owner, badge_flags);
    case FsOp::Close:
      return handle_close(req, owner);
    case FsOp::StatHandle:
      return handle_stat_handle(req, owner);
    case FsOp::StatPath:
      return handle_stat_path(req, owner, badge_flags);
    case FsOp::ReadInline:
      return handle_read_inline(req, owner);
    case FsOp::WriteInline:
      return handle_write_inline(req, owner);
    case FsOp::RegisterBuffer:
      return handle_register_buffer(req, owner);
    case FsOp::UnregisterBuffer:
      return handle_unregister_buffer(req, owner);
    case FsOp::ReadVmo:
      return handle_vmo_io(req, owner, false);
    case FsOp::WriteVmo:
      return handle_vmo_io(req, owner, true);
    case FsOp::OpenRing:
      return handle_open_ring(req, owner, badge_flags);
    case FsOp::CloseRing:
      return handle_close_ring(req, owner);
    case FsOp::Truncate:
      return handle_truncate(req, owner);
    case FsOp::ReadDir:
      return handle_readdir(req, owner);
    case FsOp::Mkdir:
      return handle_mkdir(req, owner, badge_flags);
    case FsOp::Unlink:
      return handle_unlink(req, owner, badge_flags);
    case FsOp::Rename:
      return handle_rename(req, owner, badge_flags);
    case FsOp::Sync:
      return handle_sync(req, owner, badge_flags);
    case FsOp::GetBackingVmo:
      return handle_get_backing_vmo(req, owner);
    case FsOp::FsInfo:
      return handle_fs_info(req, badge_flags);
    case FsOp::ReleaseOwner:
      return handle_release_owner(req);
    case FsOp::SetAttr:
      return handle_set_attr(req, owner);
    case FsOp::Link:
      return handle_link(req, owner, badge_flags);
    case FsOp::Symlink:
      return handle_symlink(req, owner, badge_flags);
    case FsOp::Readlink:
      return handle_readlink(req, owner, badge_flags);
    case FsOp::Fallocate:
      return handle_fallocate(req, owner);
    case FsOp::Reflink:
      return handle_reflink(req, owner);
    case FsOp::SetXattr:
      return handle_set_xattr(req, owner);
    case FsOp::GetXattr:
      return handle_get_xattr(req, owner);
    case FsOp::RemoveXattr:
      return handle_remove_xattr(req, owner);
    case FsOp::ListXattr:
      return handle_list_xattr(req, owner);
    case FsOp::SetAcl:
      return handle_set_acl(req, owner);
    case FsOp::GetAcl:
      return handle_get_acl(req, owner);
    case FsOp::RemoveAcl:
      return handle_remove_acl(req, owner);
    case FsOp::SnapshotCreate:
      return handle_snapshot_create(req, badge_flags);
    case FsOp::SnapshotDelete:
      return handle_snapshot_delete(req, badge_flags);
    case FsOp::SnapshotStat:
      return handle_snapshot_stat(req, badge_flags);
    case FsOp::SnapshotList:
      return handle_snapshot_list(req, badge_flags);
    case FsOp::SnapshotStatPath:
      return handle_snapshot_stat_path(req, badge_flags);
    case FsOp::SnapshotRead:
      return handle_snapshot_read(req, owner, badge_flags);
    case FsOp::SnapshotOpen:
      return handle_snapshot_open(req, owner, badge_flags);
    case FsOp::TxBegin:
      return handle_tx_begin(req, owner, badge_flags);
    case FsOp::TxStageWrite:
      return handle_tx_stage_write(req, owner);
    case FsOp::TxStageRename:
      return handle_tx_stage_rename(req, owner, badge_flags);
    case FsOp::TxStageUnlink:
      return handle_tx_stage_unlink(req, owner, badge_flags);
    case FsOp::TxCommit:
      return handle_tx_commit(req, owner);
    case FsOp::TxAbort:
      return handle_tx_abort(req, owner);
  }

  req.release_caps(0);
  return Reply::error(sys::Error::InvalidOpcode);
}
}  // namespace user::vfs_server
