export module erebus.svc.orbis:backend;

export import erebus.containers;
export import erebus.orbis;
export import erebus.rt;
export import erebus.sys;
export import erebus.vfs_server;
export import :transport;
import std;

export namespace user::orbis_srv {
class Backend final : public vfs_server::FsBackend {
 public:
  static constexpr std::size_t DEFAULT_CACHE_PAGES = 256;

  using VolumeType = orbis::Volume<BlkTransport, PageCache, Runtime>;

  Backend(BlkTransport& dev, PageCache& cache, Runtime& rt,
          std::size_t cache_pages = DEFAULT_CACHE_PAGES) noexcept
      : m_transport(dev), m_cache(cache), m_vol(dev, cache, rt, cache_pages) {}

  Backend(const Backend&) = delete;
  Backend& operator=(const Backend&) = delete;

  ~Backend() noexcept override {
    lock_volume_and_scrub_caches();
    clear_snap_refs();
  }

  [[nodiscard]] orbis::Result<void> mount() noexcept {
    auto r = m_vol.mount();
    if (r) {
      orbis::DirtyThrottlePolicy policy{};
      policy.enabled = true;
      policy.auto_checkpoint = true;
      m_vol.set_dirty_throttle_policy(policy);
    }

    return r;
  }

  [[nodiscard]] orbis::Result<void> format(const orbis::FormatOptions& opts = {}) noexcept {
    return m_vol.format(opts);
  }

  [[nodiscard]] orbis::Result<void> shutdown_sync() noexcept {
    orbis::Result<void> r{};
    if (m_vol.is_mounted() && !m_vol.is_read_only()) {
      r = m_vol.sync();
    }

    lock_volume_and_scrub_caches();
    return r;
  }

  [[nodiscard]] bool is_mounted() const noexcept { return m_vol.is_mounted(); }
  [[nodiscard]] bool is_read_only() const noexcept { return m_vol.is_read_only(); }
  [[nodiscard]] std::string_view label() const noexcept { return m_vol.label(); }
  [[nodiscard]] const VolumeType& volume() const noexcept { return m_vol; }
  [[nodiscard]] VolumeType& volume() noexcept { return m_vol; }
  [[nodiscard]] BlkTransport& transport() noexcept { return m_transport; }
  [[nodiscard]] const BlkTransport& transport() const noexcept { return m_transport; }

  void reclaim_backing_vmos() noexcept { clear_backing_vmos(/*secure_zero=*/false); }
  void reclaim_backing_vmos_secure() noexcept { clear_backing_vmos(/*secure_zero=*/true); }
  void invalidate_backing_vmo_for(std::uint64_t ino) noexcept { invalidate_backing_vmo(ino); }

  // Scrubs cached plaintext VMOs, drops block cache pages, zeroes SMK, and wipes pooled pages.
  void lock_volume_and_scrub_caches() noexcept;

  [[nodiscard]] sys::Result<void> open_snapshot_ref(std::uint32_t snap_id) noexcept;
  void close_snapshot_ref(std::uint32_t snap_id) noexcept;
  [[nodiscard]] std::uint32_t snap_open_refcount(std::uint32_t snap_id) const noexcept;

  // vfs_server::FsBackend
  [[nodiscard]] rt::vfs::FsInfoReply info() const noexcept override;
  void release_owner(std::uint64_t owner_badge) noexcept override {
    m_vol.tx_rollback_owner(owner_badge);
  }

  [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open(
      std::uint64_t dir_node_id, std::string_view rel_path, rt::vfs::Rights rights,
      rt::vfs::OpenDisposition disposition, std::uint32_t mode) noexcept override;

  void close(std::uint64_t node_id) noexcept override;

  [[nodiscard]] sys::Result<std::uint64_t> lookup_node(std::uint64_t dir_node_id,
                                                       std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<std::uint64_t> lookup_link_node(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept override;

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

  [[nodiscard]] sys::Result<void> sync(std::uint64_t node_id) noexcept override;

  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> get_backing_vmo(
      std::uint64_t node_id, rt::vfs::Rights rights) noexcept override;

  [[nodiscard]] sys::Result<void> set_attr(std::uint64_t node_id,
                                           const rt::vfs::SetAttrReq& attr) noexcept override;
  [[nodiscard]] sys::Result<void> link(std::uint64_t old_dir_node_id, std::string_view old_path,
                                       std::uint64_t new_dir_node_id,
                                       std::string_view new_path) noexcept override;
  [[nodiscard]] sys::Result<void> symlink(std::uint64_t dir_node_id, std::string_view rel_path,
                                          std::string_view target) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> readlink(std::uint64_t dir_node_id,
                                                  std::string_view rel_path,
                                                  std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<void> fallocate(std::uint64_t node_id, std::uint64_t offset,
                                            std::uint64_t len,
                                            std::uint32_t mode) noexcept override;
  [[nodiscard]] sys::Result<void> reflink(std::uint64_t src_node_id,
                                          std::uint64_t dst_node_id) noexcept override;

  [[nodiscard]] sys::Result<void> set_xattr(std::uint64_t node_id, std::string_view name,
                                            std::span<const std::byte> value,
                                            std::uint32_t flags) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_xattr(std::uint64_t node_id, std::string_view name,
                                                   std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<void> remove_xattr(std::uint64_t node_id,
                                               std::string_view name) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::XattrListBatch> list_xattr(
      std::uint64_t node_id, std::uint32_t cursor, std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<void> set_acl(
      std::uint64_t node_id, std::span<const rt::vfs::AclEntry> entries) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_acl(
      std::uint64_t node_id, std::span<rt::vfs::AclEntry> out) noexcept override;
  [[nodiscard]] sys::Result<void> remove_acl(std::uint64_t node_id) noexcept override;

  [[nodiscard]] sys::Result<std::uint32_t> create_snapshot(
      std::string_view name, std::uint32_t parent_snap_id) noexcept override;
  [[nodiscard]] sys::Result<void> delete_snapshot(std::uint32_t snap_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::SnapshotInfo> stat_snapshot(
      std::uint32_t snap_id) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::SnapshotListBatch> list_snapshots(
      std::uint32_t start_snap_id, std::span<rt::vfs::SnapshotInfo> out) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_in_snapshot(
      std::uint32_t snap_id, std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> read_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::uint64_t offset,
      std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id,
      std::string_view rel_path) noexcept override;
  void close_in_snapshot(std::uint32_t snap_id, std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_node_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_path_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id,
      std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::ReadDirBatch> readdir_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::uint64_t cursor,
      std::span<rt::vfs::DirEntry> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> readlink_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path,
      std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_xattr_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::string_view name,
      std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::XattrListBatch> list_xattr_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::uint32_t cursor,
      std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_acl_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id,
      std::span<rt::vfs::AclEntry> out) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> get_backing_vmo_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, rt::vfs::Rights rights) noexcept override;
  [[nodiscard]] sys::Result<std::uint64_t> tx_begin(std::uint64_t owner_badge) noexcept override;
  [[nodiscard]] sys::Result<void> tx_stage_write(std::uint64_t owner_badge, std::uint64_t tx_id,
                                                 std::uint64_t node_id, std::uint64_t offset,
                                                 std::span<const std::byte> data) noexcept override;
  [[nodiscard]] sys::Result<void> tx_stage_rename(std::uint64_t owner_badge, std::uint64_t tx_id,
                                                  std::uint64_t old_dir_node_id,
                                                  std::string_view old_path,
                                                  std::uint64_t new_dir_node_id,
                                                  std::string_view new_path) noexcept override;
  [[nodiscard]] sys::Result<void> tx_stage_unlink(std::uint64_t owner_badge, std::uint64_t tx_id,
                                                  std::uint64_t dir_node_id,
                                                  std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<void> tx_commit(std::uint64_t owner_badge,
                                            std::uint64_t tx_id) noexcept override;
  [[nodiscard]] sys::Result<void> tx_abort(std::uint64_t owner_badge,
                                           std::uint64_t tx_id) noexcept override;

  [[nodiscard]] static constexpr sys::Error to_sys_error(orbis::FsError err) noexcept {
    switch (err) {
      case orbis::FsError::Ok:
        return sys::Error::Success;
      case orbis::FsError::IoError:
      case orbis::FsError::CorruptSuperblock:
      case orbis::FsError::CorruptNode:
      case orbis::FsError::CorruptWal:
      case orbis::FsError::ChecksumMismatch:
        return sys::Error::HardwareError;
      case orbis::FsError::IncompatibleFeature:
      case orbis::FsError::Unsupported:
        return sys::Error::NotImplemented;
      case orbis::FsError::ReadOnlyVolume:
      case orbis::FsError::Immutable:
        return sys::Error::AccessDenied;
      case orbis::FsError::NotFound:
        return sys::Error::NotFound;
      case orbis::FsError::AlreadyExists:
      case orbis::FsError::DirectoryNotEmpty:
        return sys::Error::InvalidState;
      case orbis::FsError::NotDirectory:
      case orbis::FsError::IsDirectory:
      case orbis::FsError::InvalidArgument:
      case orbis::FsError::NameTooLong:
        return sys::Error::InvalidArgument;
      case orbis::FsError::OutOfMemory:
        return sys::Error::OutOfMemory;
      case orbis::FsError::OutOfBounds:
        return sys::Error::OutOfBounds;
      case orbis::FsError::AuthFailed:
        return sys::Error::IoError;
      case orbis::FsError::Locked:
        return sys::Error::PermissionDenied;
      case orbis::FsError::NoSpace:
      case orbis::FsError::QuotaExceeded:
        return sys::Error::QuotaExceeded;
    }

    return sys::Error::HardwareError;
  }

  [[nodiscard]] sys::Result<std::uint64_t> resolve_in_snapshot(std::uint32_t snap_id,
                                                               std::uint64_t dir_node_id,
                                                               std::string_view rel_path,
                                                               bool follow_last) noexcept;

 private:
  static constexpr std::uint32_t MAX_SYMLINK_DEPTH = 40;

  struct BackingVmoEntry : ulib::AvlNode {
    std::uint64_t ino{0};
    sys::CapId vmo{sys::NULL_CAP};
    std::uint64_t file_size{0};
    std::size_t vmo_pages{0};
  };

  struct BackingVmoTraits {
    [[nodiscard]] static bool less(const BackingVmoEntry& a, const BackingVmoEntry& b) noexcept {
      return a.ino < b.ino;
    }
  };

  struct SnapRefEntry : ulib::AvlNode {
    std::uint32_t snap_id{0};
    std::uint32_t refcount{0};
  };

  struct SnapRefTraits {
    [[nodiscard]] static bool less(const SnapRefEntry& a, const SnapRefEntry& b) noexcept {
      return a.snap_id < b.snap_id;
    }
  };

  using BackingVmoTree = ulib::AvlTree<BackingVmoEntry, BackingVmoTraits>;
  using SnapRefTree = ulib::AvlTree<SnapRefEntry, SnapRefTraits>;

  [[nodiscard]] static constexpr std::uint64_t to_ino(std::uint64_t node_id) noexcept {
    return node_id == 0 ? orbis::ROOT_INODE_ID : node_id;
  }

  [[nodiscard]] static constexpr rt::vfs::NodeKind to_node_kind(orbis::FileType ft) noexcept {
    switch (ft) {
      case orbis::FileType::Regular:
        return rt::vfs::NodeKind::Regular;
      case orbis::FileType::Directory:
        return rt::vfs::NodeKind::Directory;
      case orbis::FileType::Symlink:
        return rt::vfs::NodeKind::Symlink;
      case orbis::FileType::Unknown:
        break;
    }

    return rt::vfs::NodeKind::Unknown;
  }

  [[nodiscard]] static constexpr rt::vfs::Stat make_stat(const orbis::InodeVal& ino) noexcept {
    rt::vfs::NodeKind kind = rt::vfs::NodeKind::Unknown;
    if (ino.is_dir()) {
      kind = rt::vfs::NodeKind::Directory;
    } else if (ino.is_reg()) {
      kind = rt::vfs::NodeKind::Regular;
    } else if (ino.is_symlink()) {
      kind = rt::vfs::NodeKind::Symlink;
    }

    return rt::vfs::Stat{
        .node_id = ino.object_id,
        .size = ino.size,
        .blocks = ino.blocks,
        .ctime_ns = ino.ctime_ns,
        .mtime_ns = ino.mtime_ns,
        .atime_ns = ino.atime_ns,
        .block_size = orbis::BLOCK_SIZE,
        .nlink = ino.nlink,
        .mode = ino.mode & orbis::MODE_PERM_MASK,
        .kind = kind,
        .flags = static_cast<std::uint8_t>(std::to_underlying(ino.flags) & 0xFFu),
    };
  }

  [[nodiscard]] sys::Result<std::uint64_t> resolve_path(std::uint64_t dir_node_id,
                                                        std::string_view rel_path) noexcept;
  [[nodiscard]] sys::Result<std::pair<std::uint64_t, std::string_view>> resolve_parent(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept;

  [[nodiscard]] BackingVmoEntry* find_backing_vmo(std::uint64_t ino) noexcept;
  void invalidate_backing_vmo(std::uint64_t ino) noexcept;
  void clear_backing_vmos(bool secure_zero = false) noexcept;

  [[nodiscard]] SnapRefEntry* find_snap_ref(std::uint32_t snap_id) noexcept;
  [[nodiscard]] const SnapRefEntry* find_snap_ref(std::uint32_t snap_id) const noexcept;
  void clear_snap_refs() noexcept;

  [[nodiscard]] sys::Result<std::uint64_t> resolve_path_depth(std::uint64_t dir_node_id,
                                                              std::string_view rel_path,
                                                              bool follow_last,
                                                              std::uint32_t depth) noexcept;
  [[nodiscard]] sys::Result<std::uint64_t> resolve_path_in_snapshot_depth(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path, bool follow_last,
      std::uint32_t depth) noexcept;

  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> build_ephemeral_backing_vmo(
      std::uint64_t ino, const orbis::InodeVal& st, rt::vfs::Rights rights) noexcept;

  BlkTransport& m_transport;
  PageCache& m_cache;
  VolumeType m_vol;
  BackingVmoTree m_backing_vmos{};
  SnapRefTree m_snap_refs{};
};

// Strictly read-only VFS view pinned to a single Orbis snapshot ID.
class SnapshotBackend final : public vfs_server::FsBackend {
  Backend& m_parent;
  std::uint32_t m_snap_id;

 public:
  SnapshotBackend(Backend& parent, std::uint32_t snap_id) noexcept
      : m_parent(parent), m_snap_id(snap_id) {}

  [[nodiscard]] std::uint32_t snap_id() const noexcept { return m_snap_id; }

  [[nodiscard]] rt::vfs::FsInfoReply info() const noexcept override;
  [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open(
      std::uint64_t dir_node_id, std::string_view rel_path, rt::vfs::Rights rights,
      rt::vfs::OpenDisposition disposition, std::uint32_t mode) noexcept override;
  void close(std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<std::uint64_t> lookup_node(std::uint64_t dir_node_id,
                                                       std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<std::uint64_t> lookup_link_node(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_node(std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_path(std::uint64_t dir_node_id,
                                                     std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> read(std::uint64_t node_id, std::uint64_t offset,
                                              std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> write(std::uint64_t, std::uint64_t,
                                               std::span<const std::byte>,
                                               rt::vfs::IoFlags) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> truncate(std::uint64_t, std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<vfs_server::ReadDirBatch> readdir(
      std::uint64_t dir_node_id, std::uint64_t cursor,
      std::span<rt::vfs::DirEntry> out) noexcept override;
  [[nodiscard]] sys::Result<void> mkdir(std::uint64_t, std::string_view,
                                        std::uint32_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> unlink(std::uint64_t, std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> rename(std::uint64_t, std::string_view, std::uint64_t,
                                         std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> sync(std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> get_backing_vmo(
      std::uint64_t node_id, rt::vfs::Rights rights) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> readlink(std::uint64_t dir_node_id,
                                                  std::string_view rel_path,
                                                  std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_xattr(std::uint64_t node_id, std::string_view name,
                                                   std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::XattrListBatch> list_xattr(
      std::uint64_t node_id, std::uint32_t cursor, std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_acl(
      std::uint64_t node_id, std::span<rt::vfs::AclEntry> out) noexcept override;
  [[nodiscard]] sys::Result<void> set_attr(std::uint64_t,
                                           const rt::vfs::SetAttrReq&) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> link(std::uint64_t, std::string_view, std::uint64_t,
                                       std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> symlink(std::uint64_t, std::string_view,
                                          std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> fallocate(std::uint64_t, std::uint64_t, std::uint64_t,
                                            std::uint32_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> reflink(std::uint64_t, std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> set_xattr(std::uint64_t, std::string_view,
                                            std::span<const std::byte>,
                                            std::uint32_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> remove_xattr(std::uint64_t, std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> set_acl(std::uint64_t,
                                          std::span<const rt::vfs::AclEntry>) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> remove_acl(std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<std::uint32_t> create_snapshot(std::string_view,
                                                           std::uint32_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> delete_snapshot(std::uint32_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<std::uint64_t> tx_begin(std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> tx_stage_write(std::uint64_t, std::uint64_t, std::uint64_t,
                                                 std::uint64_t,
                                                 std::span<const std::byte>) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> tx_stage_rename(std::uint64_t, std::uint64_t, std::uint64_t,
                                                  std::string_view, std::uint64_t,
                                                  std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> tx_stage_unlink(std::uint64_t, std::uint64_t, std::uint64_t,
                                                  std::string_view) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> tx_commit(std::uint64_t, std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }

  [[nodiscard]] sys::Result<void> tx_abort(std::uint64_t, std::uint64_t) noexcept override {
    return std::unexpected(sys::Error::AccessDenied);
  }
};
}  // namespace user::orbis_srv
