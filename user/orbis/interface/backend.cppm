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
  [[nodiscard]] std::uint64_t backing_vmo_shootdowns() const noexcept {
    return m_backing_vmo_shootdowns.load(std::memory_order_relaxed);
  }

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

  [[nodiscard]] static std::optional<std::size_t> pages_for_size(std::uint64_t file_size) noexcept;
  void shootdown_vmo_range(sys::CapId vmo, std::size_t first_page, std::size_t pages,
                           sys::VmoUnmapFlags flags) noexcept;
  [[nodiscard]] sys::Result<void> populate_vmo_pages(std::uint64_t ino, sys::CapId vmo,
                                                     std::uint64_t file_size,
                                                     std::size_t first_page,
                                                     std::size_t page_count) noexcept;
  void sync_backing_vmo_range(std::uint64_t ino, std::uint64_t offset, std::uint64_t len) noexcept;
  void sync_backing_vmo_truncate(std::uint64_t ino, std::uint64_t new_size) noexcept;
  void refresh_backing_vmo_full(std::uint64_t ino) noexcept;
  void sync_all_backing_vmos() noexcept;

  [[nodiscard]] BackingVmoEntry* find_backing_vmo(std::uint64_t ino) noexcept;
  void invalidate_backing_vmo(std::uint64_t ino) noexcept;
  void clear_backing_vmos(bool secure_zero = false) noexcept;

  [[nodiscard]] SnapRefEntry* find_snap_ref(std::uint32_t snap_id) noexcept;
  [[nodiscard]] const SnapRefEntry* find_snap_ref(std::uint32_t snap_id) const noexcept;
  void clear_snap_refs() noexcept;

  [[nodiscard]] sys::Result<std::uint64_t> follow_symlink_step(std::optional<std::uint32_t> snap_id,
                                                               std::uint64_t dir_ino,
                                                               std::uint64_t link_ino,
                                                               std::uint32_t depth) noexcept;
  [[nodiscard]] sys::Result<std::uint64_t> resolve_path_common(std::optional<std::uint32_t> snap_id,
                                                               std::uint64_t dir_node_id,
                                                               std::string_view rel_path,
                                                               bool follow_last,
                                                               std::uint32_t depth) noexcept;
  [[nodiscard]] sys::Result<std::uint64_t> resolve_path_depth(std::uint64_t dir_node_id,
                                                              std::string_view rel_path,
                                                              bool follow_last,
                                                              std::uint32_t depth) noexcept;
  [[nodiscard]] sys::Result<std::uint64_t> resolve_path_in_snapshot_depth(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path, bool follow_last,
      std::uint32_t depth) noexcept;
  [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open_root_dir(
      std::uint64_t dir_node_id, rt::vfs::OpenDisposition disposition) noexcept;
  [[nodiscard]] sys::Result<std::pair<std::uint64_t, bool>> resolve_open_target(
      std::uint64_t parent_ino, std::string_view leaf, rt::vfs::OpenDisposition disposition,
      std::uint32_t mode, bool& created_new) noexcept;

  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> build_ephemeral_backing_vmo(
      std::uint64_t ino, const orbis::InodeVal& st, rt::vfs::Rights rights) noexcept;

  BlkTransport& m_transport;
  PageCache& m_cache;
  VolumeType m_vol;
  BackingVmoTree m_backing_vmos{};
  SnapRefTree m_snap_refs{};
  std::atomic<std::uint64_t> m_backing_vmo_shootdowns{0};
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

struct SecondaryBindSummary {
  std::size_t attached_existing{0};
  std::size_t registered_new{0};
  std::size_t marked_offline{0};
  std::size_t detached_missing{0};
  std::size_t reonline_existing{0};
  bool synced{false};
};

namespace detail {
[[nodiscard]] inline bool is_nonzero_uuid(const std::array<std::uint8_t, 16>& uuid) noexcept {
  for (std::uint8_t b : uuid) {
    if (b != 0) {
      return true;
    }
  }

  return false;
}

[[nodiscard]] inline orbis::DeviceCapFlags device_caps_from_blk_flags(
    rt::blk::DeviceFlags flags) noexcept {
  orbis::DeviceCapFlags caps = orbis::DeviceCapFlags::None;
  if (rt::blk::has_flag(flags, rt::blk::DeviceFlags::SupportsDiscard)) {
    caps = caps | orbis::DeviceCapFlags::Trim;
  }

  if (!rt::blk::has_flag(flags, rt::blk::DeviceFlags::SupportsFua)) {
    caps = caps | orbis::DeviceCapFlags::VolatileCache;
  }

  if (rt::blk::has_flag(flags, rt::blk::DeviceFlags::SupportsFdp)) {
    caps = caps | orbis::DeviceCapFlags::Fdp;
  }

  return caps;
}

[[nodiscard]] inline std::optional<std::size_t> find_matching_part_by_uuid(
    std::span<const rt::blk::DeviceInfo> parts, ulib::Vector<std::uint8_t>& consumed,
    const orbis::Uuid& uuid) noexcept {
  for (std::size_t i = 0; i < parts.size() && i < consumed.size(); ++i) {
    if (consumed[i] != 0) {
      continue;
    }

    if (is_nonzero_uuid(parts[i].unique_guid) &&
        std::bit_cast<orbis::Uuid>(parts[i].unique_guid) == uuid) {
      consumed[i] = 1;
      return i;
    }
  }

  return std::nullopt;
}

template <typename OpenFn>
[[nodiscard]] inline bool attach_verified_secondary_device(BlkTransport& transport,
                                                           const rt::blk::DeviceInfo& part,
                                                           const orbis::DeviceDescriptor& desc,
                                                           OpenFn&& open_device,
                                                           const char* log_prefix) noexcept {
  auto sec_opened = open_device(part.device_id);
  if (!sec_opened) {
    rt::log::warn("{}failed to open secondary device '{}' (id={}) for pool id {}: {}", log_prefix,
                  part.name_view(), part.device_id, desc.device_id,
                  sys::to_string(sec_opened.error()));
    return false;
  }

  if (auto att = transport.attach_device(desc.device_id, *sec_opened); !att) {
    rt::log::warn("{}failed to attach secondary device '{}' at pool id {}: {}", log_prefix,
                  part.name_view(), desc.device_id, sys::to_string(att.error()));
    return false;
  }

  std::uint32_t sec_sz = transport.device_sector_size(desc.device_id);
  std::uint64_t spb =
      (sec_sz > 0 && sec_sz <= orbis::BLOCK_SIZE) ? (orbis::BLOCK_SIZE / sec_sz) : 0;
  std::uint64_t dev_blocks = spb > 0 ? (transport.device_total_sectors(desc.device_id) / spb) : 0;
  if (sec_sz != desc.sector_size || dev_blocks < desc.total_blocks) {
    rt::log::warn(
        "{}geometry mismatch for secondary device '{}' at pool id {} (got {}x{} B, "
        "expected >={}x{} B); detaching",
        log_prefix, part.name_view(), desc.device_id, dev_blocks, sec_sz, desc.total_blocks,
        desc.sector_size);
    transport.detach_device(desc.device_id);
    return false;
  }

  return true;
}

[[nodiscard]] inline std::optional<std::uint16_t> allocate_pool_device_id(
    const Backend::VolumeType& vol, const BlkTransport& transport,
    std::uint32_t& next_id) noexcept {
  while (next_id <= std::numeric_limits<std::uint16_t>::max()) {
    auto cand = static_cast<std::uint16_t>(next_id);
    if (!vol.device_descriptor(cand) && !transport.is_device_open(cand)) {
      return cand;
    }

    ++next_id;
  }

  return std::nullopt;
}

template <typename OpenFn>
inline void register_new_secondary_devices(Backend& backend,
                                           const rt::blk::DeviceInfo& primary_info,
                                           std::span<const rt::blk::DeviceInfo> secondary_parts,
                                           const ulib::Vector<std::uint8_t>& consumed,
                                           bool require_nonzero_uuid, OpenFn&& open_device,
                                           SecondaryBindSummary& summary, bool& dirty) noexcept {
  if (backend.is_read_only()) {
    return;
  }

  auto& vol = backend.volume();
  auto& transport = backend.transport();
  std::uint32_t next_id = 1;

  for (std::size_t i = 0; i < secondary_parts.size() && i < consumed.size(); ++i) {
    if (consumed[i] != 0) {
      continue;
    }

    const auto& part = secondary_parts[i];
    if (require_nonzero_uuid && !is_nonzero_uuid(part.unique_guid)) {
      continue;
    }

    if (is_nonzero_uuid(primary_info.unique_guid) && part.unique_guid == primary_info.unique_guid) {
      continue;
    }

    auto dev_id = allocate_pool_device_id(vol, transport, next_id);
    if (!dev_id) {
      rt::log::warn("no free pool device IDs remaining for '{}'", part.name_view());
      return;
    }

    auto sec_opened = open_device(part.device_id);
    if (!sec_opened) {
      rt::log::warn("failed to open new secondary device '{}' (id={}): {}", part.name_view(),
                    part.device_id, sys::to_string(sec_opened.error()));
      continue;
    }

    if (auto att = transport.attach_device(*dev_id, *sec_opened); !att) {
      rt::log::warn("failed to attach new secondary device '{}' at pool id {}: {}",
                    part.name_view(), *dev_id, sys::to_string(att.error()));
      continue;
    }

    std::uint32_t sec_sz = transport.device_sector_size(*dev_id);
    if (sec_sz == 0) {
      transport.detach_device(*dev_id);
      continue;
    }

    std::uint64_t spb = orbis::BLOCK_SIZE / sec_sz;
    orbis::DeviceDescriptor desc{};
    desc.device_id = *dev_id;
    desc.tier = orbis::DeviceTier::CapacityHdd;
    desc.state = orbis::DeviceState::Online;
    desc.caps = device_caps_from_blk_flags(part.flags);
    desc.total_blocks = transport.device_total_sectors(*dev_id) / spb;
    desc.sector_size = sec_sz;
    desc.dev_uuid = std::bit_cast<orbis::Uuid>(part.unique_guid);

    if (auto reg = vol.register_device(desc); !reg) {
      rt::log::warn("failed to register new pool device {} (fs_err={})", *dev_id,
                    static_cast<unsigned>(reg.error()));
      transport.detach_device(*dev_id);
      continue;
    }

    rt::log::info("registered new secondary device '{}' as pool id {} ({} sectors x {} B)",
                  part.name_view(), *dev_id, part.block_count, part.block_size);
    ++summary.registered_new;
    dirty = true;
    ++next_id;
  }
}

[[nodiscard]] inline ulib::Vector<orbis::DeviceDescriptor> collect_persisted_secondary_devices(
    const Backend::VolumeType& vol) noexcept {
  ulib::Vector<orbis::DeviceDescriptor> persisted{};
  vol.for_each_device([&](const orbis::DeviceDescriptor& desc) noexcept {
    if (desc.device_id != 0) {
      (void)persisted.push_back(desc);
    }

    return true;
  });
  return persisted;
}

[[nodiscard]] inline ulib::Vector<std::uint8_t> init_consumed_flags(std::size_t count) noexcept {
  ulib::Vector<std::uint8_t> consumed{};
  for (std::size_t i = 0; i < count; ++i) {
    if (!consumed.push_back(0)) {
      break;
    }
  }

  return consumed;
}
}  // namespace detail

// Matches secondary partitions to persisted DeviceDescriptors by dev_uuid (never enumeration
// order). Marks missing previously-registered devices Offline, assigns fresh unused IDs to
// genuinely new partitions, and syncs once if pool metadata changed.
template <typename OpenFn>
SecondaryBindSummary bind_secondary_pool_devices(
    Backend& backend, const rt::blk::DeviceInfo& primary_info,
    std::span<const rt::blk::DeviceInfo> secondary_parts, OpenFn&& open_device) noexcept {
  SecondaryBindSummary summary{};
  auto& vol = backend.volume();
  auto& transport = backend.transport();
  auto persisted = detail::collect_persisted_secondary_devices(vol);
  auto consumed = detail::init_consumed_flags(secondary_parts.size());
  bool dirty = false;

  // Pass 1: re-attach persisted secondary devices strictly by dev_uuid.
  for (const orbis::DeviceDescriptor& desc : persisted) {
    bool attached = transport.is_device_open(desc.device_id);
    auto idx = attached
                   ? std::nullopt
                   : detail::find_matching_part_by_uuid(secondary_parts, consumed, desc.dev_uuid);
    if (idx) {
      const auto& part = secondary_parts[*idx];
      attached = detail::attach_verified_secondary_device(transport, part, desc, open_device, "");
      if (attached) {
        ++summary.attached_existing;
        rt::log::info("attached secondary device '{}' as persisted pool id {}{}", part.name_view(),
                      desc.device_id,
                      desc.state == orbis::DeviceState::Offline ? " (persisted offline)" : "");
      }
    }

    if (attached || desc.state == orbis::DeviceState::Offline) {
      continue;
    }

    rt::log::warn("persisted secondary pool device {} is missing; marking offline", desc.device_id);
    if (!backend.is_read_only()) {
      if (auto st = vol.set_device_state(desc.device_id, orbis::DeviceState::Offline); st) {
        dirty = true;
        ++summary.marked_offline;
      } else {
        rt::log::warn("failed to mark pool device {} offline (fs_err={})", desc.device_id,
                      static_cast<unsigned>(st.error()));
      }
    }
  }

  // Pass 2: assign fresh unused pool IDs to genuinely new secondary partitions.
  detail::register_new_secondary_devices(backend, primary_info, secondary_parts, consumed,
                                         /*require_nonzero_uuid=*/false, open_device, summary,
                                         dirty);

  // Pass 3: persist updated device table once.
  if (dirty && !backend.is_read_only()) {
    if (auto s = vol.sync(); !s) {
      rt::log::warn("failed to sync updated pool device table (fs_err={})",
                    static_cast<unsigned>(s.error()));
    } else {
      summary.synced = true;
    }
  }

  return summary;
}

// Reconciles live hotplug device arrivals and removals against persisted DeviceDescriptors
// strictly by dev_uuid.
template <typename OpenFn>
SecondaryBindSummary reconcile_secondary_pool_devices(
    Backend& backend, const rt::blk::DeviceInfo& primary_info,
    std::span<const rt::blk::DeviceInfo> secondary_parts, OpenFn&& open_device) noexcept {
  SecondaryBindSummary summary{};
  auto& vol = backend.volume();
  auto& transport = backend.transport();
  auto persisted = detail::collect_persisted_secondary_devices(vol);
  auto consumed = detail::init_consumed_flags(secondary_parts.size());
  bool dirty = false;

  // Pass 1: match persisted secondary devices against currently present partitions by dev_uuid.
  for (const orbis::DeviceDescriptor& desc : persisted) {
    auto match_idx = detail::find_matching_part_by_uuid(secondary_parts, consumed, desc.dev_uuid);
    bool is_open = transport.is_device_open(desc.device_id);
    if (!match_idx) {
      if (is_open) {
        transport.detach_device(desc.device_id);
        ++summary.detached_missing;
      }

      if (desc.state != orbis::DeviceState::Offline && !backend.is_read_only() &&
          vol.set_device_state(desc.device_id, orbis::DeviceState::Offline)) {
        dirty = true;
        ++summary.marked_offline;
      }

      continue;
    }

    if (!is_open) {
      is_open = detail::attach_verified_secondary_device(transport, secondary_parts[*match_idx],
                                                         desc, open_device, "hotplug: ");
      if (is_open) {
        ++summary.attached_existing;
      }
    }

    if (is_open && desc.state == orbis::DeviceState::Offline && !backend.is_read_only() &&
        vol.set_device_state(desc.device_id, orbis::DeviceState::Online)) {
      dirty = true;
      ++summary.reonline_existing;
    }
  }

  // Pass 2: register any newly arrived secondary partitions with fresh unused IDs.
  detail::register_new_secondary_devices(backend, primary_info, secondary_parts, consumed,
                                         /*require_nonzero_uuid=*/true, open_device, summary,
                                         dirty);

  if (dirty && !backend.is_read_only() && vol.sync()) {
    summary.synced = true;
  }

  return summary;
}
}  // namespace user::orbis_srv
