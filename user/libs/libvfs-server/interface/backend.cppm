export module erebus.vfs_server:backend;

import std;
export import erebus.rt;
export import erebus.sys;

export namespace user::vfs_server {
struct BackendOpenResult {
  rt::vfs::OpenStatus status{rt::vfs::OpenStatus::Opened};
  std::uint64_t node_id{0};
  rt::vfs::Stat stat{};
  // Populated when status == Reparse (FS ep + remaining path) or Service (RPC ep).
  sys::CapId cap{sys::NULL_CAP};
  rt::vfs::MountFlags reparse_flags{rt::vfs::MountFlags::None};
  std::uint16_t reparse_len{0};
  std::array<char, rt::vfs::MAX_PATH> reparse_path{};
};

struct ReadDirBatch {
  std::uint64_t next_cursor{0};
  std::uint32_t count{0};
  bool eof{true};
};

struct XattrListBatch {
  std::uint32_t next_cursor{0};
  std::uint16_t bytes_len{0};
  std::uint8_t count{0};
  bool eof{true};
};

struct SnapshotListBatch {
  std::uint32_t next_snap_id{0};
  std::uint16_t count{0};
  bool eof{true};
};

// Pure inode/namespace interface implemented by tmpfs, devfs, fs_fat, and future FS servers.
// `dir_node_id == 0` denotes the filesystem's root directory.
// `rel_path` is always canonical and mount-relative ("/" or "/a/b", no ".", "..", "//", or NUL).
class FsBackend {
 public:
  virtual ~FsBackend() noexcept = default;

  [[nodiscard]] virtual rt::vfs::FsInfoReply info() const noexcept = 0;
  virtual void release_owner(std::uint64_t owner_badge) noexcept { (void)owner_badge; }

  // Resolves `rel_path` relative to `dir_node_id` (0 = root).
  // For OpenStatus::Opened, increments any backend open refcount on node_id.
  // For Reparse/Service, returns an owned capability in `cap` to move into the reply.
  [[nodiscard]] virtual sys::Result<BackendOpenResult> open(std::uint64_t dir_node_id,
                                                            std::string_view rel_path,
                                                            rt::vfs::Rights rights,
                                                            rt::vfs::OpenDisposition disposition,
                                                            std::uint32_t mode) noexcept = 0;

  virtual void close(std::uint64_t node_id) noexcept = 0;

  // Resolves a path to its node_id without opening (used by FsServer to check ShareMode::Delete
  // before calling unlink/rename). Returns NotFound if absent.
  [[nodiscard]] virtual sys::Result<std::uint64_t> lookup_node(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept = 0;

  // Resolves the final component without following symlinks (used for unlink/rename ShareMode).
  [[nodiscard]] virtual sys::Result<std::uint64_t> lookup_link_node(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
    return lookup_node(dir_node_id, rel_path);
  }

  [[nodiscard]] virtual sys::Result<rt::vfs::Stat> stat_node(std::uint64_t node_id) noexcept = 0;
  [[nodiscard]] virtual sys::Result<rt::vfs::Stat> stat_path(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept = 0;

  [[nodiscard]] virtual sys::Result<std::size_t> read(std::uint64_t node_id, std::uint64_t offset,
                                                      std::span<std::byte> out) noexcept = 0;

  [[nodiscard]] virtual sys::Result<std::size_t> write(std::uint64_t node_id, std::uint64_t offset,
                                                       std::span<const std::byte> in,
                                                       rt::vfs::IoFlags flags) noexcept = 0;

  [[nodiscard]] virtual sys::Result<void> truncate(std::uint64_t node_id,
                                                   std::uint64_t new_size) noexcept = 0;

  [[nodiscard]] virtual sys::Result<ReadDirBatch> readdir(
      std::uint64_t dir_node_id, std::uint64_t cursor,
      std::span<rt::vfs::DirEntry> out) noexcept = 0;

  [[nodiscard]] virtual sys::Result<void> mkdir(std::uint64_t dir_node_id,
                                                std::string_view rel_path,
                                                std::uint32_t mode) noexcept = 0;

  [[nodiscard]] virtual sys::Result<void> unlink(std::uint64_t dir_node_id,
                                                 std::string_view rel_path) noexcept = 0;

  [[nodiscard]] virtual sys::Result<void> rename(std::uint64_t old_dir_node_id,
                                                 std::string_view old_path,
                                                 std::uint64_t new_dir_node_id,
                                                 std::string_view new_path) noexcept = 0;

  [[nodiscard]] virtual sys::Result<void> sync(std::uint64_t node_id) noexcept {
    (void)node_id;
    return {};
  }

  // Optional zero-copy VMO backing. Returns an owned VMO cap to move into the RPC reply.
  [[nodiscard]] virtual sys::Result<rt::vfs::BackingVmo> get_backing_vmo(
      std::uint64_t node_id, rt::vfs::Rights rights) noexcept {
    (void)node_id;
    (void)rights;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> set_attr(std::uint64_t node_id,
                                                   const rt::vfs::SetAttrReq& attr) noexcept {
    (void)node_id;
    (void)attr;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> link(std::uint64_t old_dir_node_id,
                                               std::string_view old_path,
                                               std::uint64_t new_dir_node_id,
                                               std::string_view new_path) noexcept {
    (void)old_dir_node_id;
    (void)old_path;
    (void)new_dir_node_id;
    (void)new_path;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> symlink(std::uint64_t dir_node_id,
                                                  std::string_view rel_path,
                                                  std::string_view target) noexcept {
    (void)dir_node_id;
    (void)rel_path;
    (void)target;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> readlink(std::uint64_t dir_node_id,
                                                          std::string_view rel_path,
                                                          std::span<char> out) noexcept {
    (void)dir_node_id;
    (void)rel_path;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> fallocate(std::uint64_t node_id, std::uint64_t offset,
                                                    std::uint64_t len,
                                                    std::uint32_t mode) noexcept {
    (void)node_id;
    (void)offset;
    (void)len;
    (void)mode;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> reflink(std::uint64_t src_node_id,
                                                  std::uint64_t dst_node_id) noexcept {
    (void)src_node_id;
    (void)dst_node_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> set_xattr(std::uint64_t node_id, std::string_view name,
                                                    std::span<const std::byte> value,
                                                    std::uint32_t flags) noexcept {
    (void)node_id;
    (void)name;
    (void)value;
    (void)flags;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> get_xattr(std::uint64_t node_id,
                                                           std::string_view name,
                                                           std::span<std::byte> out) noexcept {
    (void)node_id;
    (void)name;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> remove_xattr(std::uint64_t node_id,
                                                       std::string_view name) noexcept {
    (void)node_id;
    (void)name;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<XattrListBatch> list_xattr(std::uint64_t node_id,
                                                               std::uint32_t cursor,
                                                               std::span<char> out) noexcept {
    (void)node_id;
    (void)cursor;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> set_acl(
      std::uint64_t node_id, std::span<const rt::vfs::AclEntry> entries) noexcept {
    (void)node_id;
    (void)entries;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> get_acl(
      std::uint64_t node_id, std::span<rt::vfs::AclEntry> out) noexcept {
    (void)node_id;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> remove_acl(std::uint64_t node_id) noexcept {
    (void)node_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::uint32_t> create_snapshot(
      std::string_view name, std::uint32_t parent_snap_id) noexcept {
    (void)name;
    (void)parent_snap_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> delete_snapshot(std::uint32_t snap_id) noexcept {
    (void)snap_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<rt::vfs::SnapshotInfo> stat_snapshot(
      std::uint32_t snap_id) noexcept {
    (void)snap_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<SnapshotListBatch> list_snapshots(
      std::uint32_t start_snap_id, std::span<rt::vfs::SnapshotInfo> out) noexcept {
    (void)start_snap_id;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<rt::vfs::Stat> stat_in_snapshot(
      std::uint32_t snap_id, std::string_view rel_path) noexcept {
    (void)snap_id;
    (void)rel_path;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> read_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::uint64_t offset,
      std::span<std::byte> out) noexcept {
    (void)snap_id;
    (void)node_id;
    (void)offset;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<BackendOpenResult> open_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
    (void)snap_id;
    (void)dir_node_id;
    (void)rel_path;
    return std::unexpected(sys::Error::NotImplemented);
  }

  virtual void close_in_snapshot(std::uint32_t snap_id, std::uint64_t node_id) noexcept {
    (void)snap_id;
    (void)node_id;
  }

  [[nodiscard]] virtual sys::Result<rt::vfs::Stat> stat_node_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id) noexcept {
    (void)snap_id;
    (void)node_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<rt::vfs::Stat> stat_path_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
    if (dir_node_id != 0) {
      return std::unexpected(sys::Error::NotImplemented);
    }

    return stat_in_snapshot(snap_id, rel_path);
  }

  [[nodiscard]] virtual sys::Result<ReadDirBatch> readdir_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::uint64_t cursor,
      std::span<rt::vfs::DirEntry> out) noexcept {
    (void)snap_id;
    (void)dir_node_id;
    (void)cursor;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> readlink_in_snapshot(
      std::uint32_t snap_id, std::uint64_t dir_node_id, std::string_view rel_path,
      std::span<char> out) noexcept {
    (void)snap_id;
    (void)dir_node_id;
    (void)rel_path;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> get_xattr_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::string_view name,
      std::span<std::byte> out) noexcept {
    (void)snap_id;
    (void)node_id;
    (void)name;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<XattrListBatch> list_xattr_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::uint32_t cursor,
      std::span<char> out) noexcept {
    (void)snap_id;
    (void)node_id;
    (void)cursor;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::size_t> get_acl_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::span<rt::vfs::AclEntry> out) noexcept {
    (void)snap_id;
    (void)node_id;
    (void)out;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<rt::vfs::BackingVmo> get_backing_vmo_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, rt::vfs::Rights rights) noexcept {
    (void)snap_id;
    (void)node_id;
    (void)rights;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<std::uint64_t> tx_begin(std::uint64_t owner_badge) noexcept {
    (void)owner_badge;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> tx_stage_write(std::uint64_t owner_badge,
                                                         std::uint64_t tx_id, std::uint64_t node_id,
                                                         std::uint64_t offset,
                                                         std::span<const std::byte> data) noexcept {
    (void)owner_badge;
    (void)tx_id;
    (void)node_id;
    (void)offset;
    (void)data;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> tx_stage_rename(std::uint64_t owner_badge,
                                                          std::uint64_t tx_id,
                                                          std::uint64_t old_dir_node_id,
                                                          std::string_view old_path,
                                                          std::uint64_t new_dir_node_id,
                                                          std::string_view new_path) noexcept {
    (void)owner_badge;
    (void)tx_id;
    (void)old_dir_node_id;
    (void)old_path;
    (void)new_dir_node_id;
    (void)new_path;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> tx_stage_unlink(std::uint64_t owner_badge,
                                                          std::uint64_t tx_id,
                                                          std::uint64_t dir_node_id,
                                                          std::string_view rel_path) noexcept {
    (void)owner_badge;
    (void)tx_id;
    (void)dir_node_id;
    (void)rel_path;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> tx_commit(std::uint64_t owner_badge,
                                                    std::uint64_t tx_id) noexcept {
    (void)owner_badge;
    (void)tx_id;
    return std::unexpected(sys::Error::NotImplemented);
  }

  [[nodiscard]] virtual sys::Result<void> tx_abort(std::uint64_t owner_badge,
                                                   std::uint64_t tx_id) noexcept {
    (void)owner_badge;
    (void)tx_id;
    return std::unexpected(sys::Error::NotImplemented);
  }
};
}  // namespace user::vfs_server
