export module erebus.rt:vfs_types;

import std;
import erebus.libc;
export import erebus.base;
export import erebus.sys;
export import :io_ring;
export import :registry;
export import :rpc;
export import :shared_buffer;

export namespace user::rt::vfs {
inline constexpr std::string_view MGR_SERVICE_NAME = "vfs";
inline constexpr auto MGR_PROTOCOL_ID = registry::protocol_id("erebus.vfs.mgr.v1");
inline constexpr auto FS_PROTOCOL_ID = registry::protocol_id("erebus.vfs.fs.v1");

inline constexpr std::size_t MAX_PATH = 240;
inline constexpr std::size_t MAX_NAME = 62;
inline constexpr std::size_t MAX_INLINE_IO = 448;
inline constexpr std::size_t MAX_READDIR_BATCH = 6;
inline constexpr std::size_t RING_CAPACITY = 64;
inline constexpr std::size_t MAX_REPARSE_HOPS = 8;

inline constexpr std::size_t MAX_INLINE_XATTR_PAYLOAD = 472;
inline constexpr std::size_t MAX_XATTR_LIST_BYTES = 480;
inline constexpr std::size_t MAX_INLINE_ACL_ENTRIES = 30;
inline constexpr std::size_t MAX_SNAPSHOT_NAME = 64;
inline constexpr std::size_t MAX_SNAPSHOT_LIST_BATCH = 5;
inline constexpr std::uint64_t UTIME_OMIT = std::numeric_limits<std::uint64_t>::max();
inline constexpr std::uint64_t UTIME_NOW = std::numeric_limits<std::uint64_t>::max() - 1;

// High bits of a minted FS endpoint badge encode kernel-enforced per-mount restrictions.
inline constexpr std::uint64_t BADGE_OWNER_MASK = (std::uint64_t{1} << 60) - 1;
inline constexpr std::uint64_t BADGE_FLAG_READ_ONLY = std::uint64_t{1} << 62;
inline constexpr std::uint64_t BADGE_FLAG_NO_EXEC = std::uint64_t{1} << 63;

enum class NodeKind : std::uint8_t {
  Unknown = 0,
  Regular = 1,
  Directory = 2,
  BlockDevice = 3,
  CharDevice = 4,
  Service = 5,
  Symlink = 6,
};

[[nodiscard]] constexpr bool is_publishable_device_kind(NodeKind kind) noexcept {
  return kind == NodeKind::BlockDevice || kind == NodeKind::CharDevice || kind == NodeKind::Service;
}

// Capability-attenuated access mask (Fuchsia + NT). Checked once at Open time.
enum class Rights : std::uint32_t {
  None = 0,
  Read = 1u << 0,       // Read file data / ReadDir
  Write = 1u << 1,      // Write / Truncate file data
  Execute = 1u << 2,    // Request executable GetBackingVmo
  Stat = 1u << 3,       // Metadata-only queries (StatHandle / StatPath)
  Traverse = 1u << 4,   // Walk into / Open children of a Directory
  ModifyDir = 1u << 5,  // Create / Mkdir / Unlink / Rename inside a Directory
  Admin = 1u << 6,      // Sync FS / mount administration

  ReadOnly = Read | Stat | Traverse,
  ReadWrite = Read | Write | Stat | Traverse | ModifyDir,
  All = Read | Write | Execute | Stat | Traverse | ModifyDir | Admin,
};

// NT-style creation disposition.
enum class OpenDisposition : std::uint8_t {
  OpenExisting = 0,      // Fail NotFound if missing
  CreateNew = 1,         // Fail InvalidState if exists; create otherwise
  OpenOrCreate = 2,      // Open if exists, create if missing
  TruncateExisting = 3,  // Fail NotFound if missing; requires Rights::Write
};

[[nodiscard]] constexpr bool is_valid_disposition(OpenDisposition d) noexcept {
  return std::to_underlying(d) <= std::to_underlying(OpenDisposition::TruncateExisting);
}

// NT-style sharing contract enforced per-inode across all clients.
enum class ShareMode : std::uint8_t {
  None = 0,
  Read = 1u << 0,    // Allow concurrent opens with Rights::Read
  Write = 1u << 1,   // Allow concurrent opens with Rights::Write
  Delete = 1u << 2,  // Allow Unlink / Rename while this handle is open
  All = Read | Write | Delete,
};

enum class MountFlags : std::uint32_t {
  None = 0,
  ReadOnly = 1u << 0,
  NoExec = 1u << 1,
};

enum class IoFlags : std::uint8_t {
  None = 0,
  Append = 1u << 0,  // Ignore offset and append atomically at current EOF
  Sync = 1u << 1,    // Flush data/metadata before returning
};

enum class FsCaps : std::uint32_t {
  None = 0,
  ReadOnly = 1u << 0,
  BackingVmo = 1u << 1,
  IoRing = 1u << 2,
  Sync = 1u << 3,
  Rename = 1u << 4,
  Symlink = 1u << 5,
  HardLink = 1u << 6,
  Xattr = 1u << 7,
  Acl = 1u << 8,
  Fallocate = 1u << 9,
  Reflink = 1u << 10,
  Snapshot = 1u << 11,
  Transaction = 1u << 12,
};

enum class XattrFlags : std::uint32_t {
  None = 0,
  Create = 1u << 0,
  Replace = 1u << 1,
};

[[nodiscard]] constexpr bool is_valid_xattr_flags(std::uint32_t flags) noexcept {
  constexpr std::uint32_t CREATE = std::to_underlying(XattrFlags::Create);
  constexpr std::uint32_t REPLACE = std::to_underlying(XattrFlags::Replace);
  constexpr std::uint32_t ALLOWED = CREATE | REPLACE;
  return (flags & ~ALLOWED) == 0 && (flags & ALLOWED) != ALLOWED;
}

enum class SetAttrMask : std::uint32_t {
  None = 0,
  Mode = 1u << 0,
  Uid = 1u << 1,
  Gid = 1u << 2,
  Atime = 1u << 3,
  Mtime = 1u << 4,
  Flags = 1u << 5,
  All = Mode | Uid | Gid | Atime | Mtime | Flags,
};
}  // namespace user::rt::vfs

export template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::Rights> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::ShareMode> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::MountFlags> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::IoFlags> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::FsCaps> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::SetAttrMask> : std::true_type {};

export namespace user::rt::vfs {
using ulib::has_flag;

[[nodiscard]] constexpr bool has_right(Rights set, Rights req) noexcept {
  return ulib::has_all_flags(set, req);
}

[[nodiscard]] constexpr bool is_subset(Rights sub, Rights super) noexcept {
  return (std::to_underlying(sub) & ~std::to_underlying(super)) == 0;
}

[[nodiscard]] constexpr bool has_share(ShareMode set, ShareMode flag) noexcept {
  return ulib::has_all_flags(set, flag);
}

[[nodiscard]] constexpr bool is_valid_share_mode(ShareMode share) noexcept {
  return (std::to_underlying(share) & ~std::to_underlying(ShareMode::All)) == 0;
}

[[nodiscard]] constexpr bool is_valid_mount_flags(MountFlags flags) noexcept {
  constexpr auto ALLOWED = std::to_underlying(MountFlags::ReadOnly | MountFlags::NoExec);
  return (std::to_underlying(flags) & ~ALLOWED) == 0;
}

[[nodiscard]] constexpr Rights attenuate_by_mount(Rights r, MountFlags mf) noexcept {
  if (has_flag(mf, MountFlags::ReadOnly)) {
    r = r & ~(Rights::Write | Rights::ModifyDir | Rights::Admin);
  }

  if (has_flag(mf, MountFlags::NoExec)) {
    r = r & ~Rights::Execute;
  }

  return r;
}

[[nodiscard]] constexpr std::uint64_t pack_mount_badge(std::uint64_t owner,
                                                       MountFlags flags) noexcept {
  std::uint64_t badge = owner & BADGE_OWNER_MASK;
  if (has_flag(flags, MountFlags::ReadOnly)) {
    badge |= BADGE_FLAG_READ_ONLY;
  }
  if (has_flag(flags, MountFlags::NoExec)) {
    badge |= BADGE_FLAG_NO_EXEC;
  }
  return badge;
}

[[nodiscard]] constexpr std::uint64_t unpack_badge_owner(std::uint64_t badge) noexcept {
  return badge & BADGE_OWNER_MASK;
}

[[nodiscard]] constexpr MountFlags unpack_badge_mount_flags(std::uint64_t badge) noexcept {
  MountFlags flags = MountFlags::None;
  if ((badge & BADGE_FLAG_READ_ONLY) != 0) {
    flags = flags | MountFlags::ReadOnly;
  }

  if ((badge & BADGE_FLAG_NO_EXEC) != 0) {
    flags = flags | MountFlags::NoExec;
  }

  return flags;
}

[[nodiscard]] constexpr bool is_valid_io_flags(IoFlags flags) noexcept {
  constexpr auto ALLOWED = std::to_underlying(IoFlags::Append | IoFlags::Sync);
  return (std::to_underlying(flags) & ~ALLOWED) == 0;
}

enum class OpenStatus : std::uint8_t {
  Opened = 0,   // handle_id + stat valid on this FS endpoint
  Reparse = 1,  // Follow cap(0) (FS endpoint) with reparse_path + attenuated mount_flags
  Service = 2,  // cap(0) is the typed RPC service endpoint; no FS handle created
};

// VFS Manager Control Plane Opcodes ("vfs", erebus.vfs.mgr.v1)
enum class VfsOp : std::uint32_t {
  Mount = 1,            // MountReq + 1 FS Endpoint cap -> MountReply
  Unmount = 2,          // UnmountReq -> empty
  ResolveMount = 3,     // PathAtReq -> ResolveMountReply + 1 badged FS Endpoint cap
  ReleaseOwner = 4,     // rpc::OwnerReq (badge == 0, TrackOwner) -> empty
  PublishDevice = 5,    // PublishDeviceReq + 1 Device Endpoint cap -> PublishDeviceReply
  UnpublishDevice = 6,  // UnpublishDeviceReq -> empty
};

// Filesystem Data Plane Opcodes (erebus.vfs.fs.v1)
enum class FsOp : std::uint32_t {
  Open = 1,               // OpenReq -> OpenReply (+ optional cap(0) on Reparse/Service)
  Close = 2,              // HandleReq -> empty
  StatHandle = 3,         // HandleReq -> Stat
  StatPath = 4,           // PathAtReq -> Stat
  ReadInline = 5,         // ReadInlineReq -> ReadInlineReply
  WriteInline = 6,        // WriteInlineReq -> IoReply
  RegisterBuffer = 7,     // RegisterBufferReq + 1 VMO cap -> BufferReply
  UnregisterBuffer = 8,   // BufferIdReq -> empty
  ReadVmo = 9,            // VmoIoReq -> IoReply
  WriteVmo = 10,          // VmoIoReq -> IoReply
  OpenRing = 11,          // OpenRingReq + ring_vmo + client_bell -> OpenRingReply + server_bell
  CloseRing = 12,         // RingIdReq -> empty
  Truncate = 13,          // TruncateReq -> empty
  ReadDir = 14,           // ReadDirReq -> ReadDirReply
  Mkdir = 15,             // MkdirReq -> empty
  Unlink = 16,            // PathAtReq -> empty
  Rename = 17,            // RenameReq -> empty
  Sync = 18,              // HandleReq (handle_id == 0 syncs entire FS) -> empty
  GetBackingVmo = 19,     // GetBackingVmoReq -> GetBackingVmoReply + 1 VMO cap
  FsInfo = 20,            // empty -> FsInfoReply
  ReleaseOwner = 21,      // rpc::OwnerReq (badge == 0) -> empty
  SetAttr = 22,           // SetAttrReq -> empty
  Link = 23,              // RenameReq (old_dir/old_path -> new_dir/new_path) -> empty
  Symlink = 24,           // SymlinkReq -> empty
  Readlink = 25,          // PathAtReq -> ReadlinkReply
  Fallocate = 26,         // FallocateReq -> empty
  Reflink = 27,           // ReflinkReq -> empty
  SetXattr = 28,          // SetXattrReq -> empty
  GetXattr = 29,          // GetXattrReq -> GetXattrReply
  RemoveXattr = 30,       // RemoveXattrReq -> empty
  ListXattr = 31,         // ListXattrReq -> ListXattrReply
  SetAcl = 32,            // SetAclReq -> empty
  GetAcl = 33,            // GetAclReq -> GetAclReply
  RemoveAcl = 34,         // HandleReq -> empty
  SnapshotCreate = 35,    // SnapshotCreateReq -> SnapshotIdReply
  SnapshotDelete = 36,    // SnapshotIdReq -> empty
  SnapshotStat = 37,      // SnapshotIdReq -> SnapshotInfo
  SnapshotList = 38,      // SnapshotListReq -> SnapshotListReply
  SnapshotStatPath = 39,  // SnapshotStatPathReq -> Stat
  SnapshotRead = 40,      // SnapshotReadReq -> IoReply (writes into registered VMO)
  TxBegin = 41,           // empty -> TxIdReply
  TxStageWrite = 42,      // TxStageWriteReq -> empty
  TxStageRename = 43,     // TxStageRenameReq -> empty
  TxStageUnlink = 44,     // TxStageUnlinkReq -> empty
  TxCommit = 45,          // TxIdReq -> empty
  TxAbort = 46,           // TxIdReq -> empty
  SnapshotOpen = 47,      // SnapshotOpenReq -> OpenReply (read-only snapshot handle)
};

// Async IoRing Submission / Completion Entries (Mode 3)
enum class RingOp : std::uint8_t {
  Read = 1,
  Write = 2,
  Sync = 3,
};

struct FsSqe {
  std::uint64_t user_data{0};
  std::uint64_t file_offset{0};
  std::uint64_t buf_offset{0};
  std::uint64_t len{0};
  std::uint32_t handle_id{0};
  std::uint32_t buf_id{0};
  RingOp op{RingOp::Read};
  IoFlags flags{IoFlags::None};
  std::array<std::uint8_t, 6> reserved{};
};
static_assert(sizeof(FsSqe) == 48);
static_assert(SharedRingMessage<FsSqe>);

struct FsCqe {
  std::uint64_t user_data{0};
  std::uint64_t bytes_transferred{0};
  sys::Error status{sys::Error::Success};
  std::uint32_t reserved{0};
};
static_assert(sizeof(FsCqe) == 24);
static_assert(SharedRingMessage<FsCqe>);

using RingLayout = IoRingLayout<FsSqe, FsCqe, RING_CAPACITY>;

struct Stat {
  std::uint64_t node_id{0};
  std::uint64_t size{0};
  std::uint64_t blocks{0};
  std::uint64_t ctime_ns{0};
  std::uint64_t mtime_ns{0};
  std::uint64_t atime_ns{0};
  std::uint32_t block_size{sys::PAGE_SIZE};
  std::uint32_t nlink{1};
  std::uint32_t mode{0};
  NodeKind kind{NodeKind::Unknown};
  std::uint8_t flags{0};
  std::uint16_t reserved{0};
};
static_assert(sizeof(Stat) == 64);
static_assert(rpc::Payload<Stat>);

struct DirEntry {
  std::uint64_t node_id{0};
  NodeKind kind{NodeKind::Unknown};
  std::uint8_t name_len{0};
  std::array<char, MAX_NAME> name{};

  [[nodiscard]] constexpr std::string_view name_view() const noexcept {
    return {name.data(), std::min<std::size_t>(name_len, MAX_NAME)};
  }
};
static_assert(sizeof(DirEntry) == 72);
static_assert(rpc::Payload<DirEntry>);

namespace detail {
template <std::size_t N = MAX_PATH>
[[nodiscard]] constexpr std::optional<std::string_view> checked_wire_path(
    const std::array<char, N>& buf, std::uint16_t len) noexcept {
  if (len == 0 || len > N) [[unlikely]] {
    return std::nullopt;
  }

  return std::string_view{buf.data(), len};
}
}  // namespace detail

struct PathAtReq {
  std::uint32_t dir_handle{0};  // 0 = FS mount root
  std::uint16_t path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::string_view path_view() const noexcept {
    return {path.data(), std::min<std::size_t>(path_len, MAX_PATH)};
  }

  [[nodiscard]] static sys::Result<PathAtReq> from(std::uint32_t dir_handle,
                                                   std::string_view p) noexcept {
    if (p.empty() || p.size() > MAX_PATH) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    PathAtReq req{.dir_handle = dir_handle, .path_len = static_cast<std::uint16_t>(p.size())};
    std::memcpy(req.path.data(), p.data(), p.size());
    return req;
  }
};
static_assert(rpc::Payload<PathAtReq>);

struct OpenReq {
  std::uint32_t dir_handle{0};  // 0 = FS mount root
  Rights rights{Rights::Read | Rights::Stat};
  OpenDisposition disposition{OpenDisposition::OpenExisting};
  ShareMode share{ShareMode::All};
  std::uint16_t path_len{0};
  std::uint32_t mode{0644};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::string_view path_view() const noexcept {
    return {path.data(), std::min<std::size_t>(path_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<OpenReq>);

struct OpenReply {
  OpenStatus status{OpenStatus::Opened};
  std::array<std::uint8_t, 3> pad0{};
  std::uint32_t handle_id{0};
  MountFlags reparse_flags{MountFlags::None};
  std::uint16_t reparse_len{0};
  std::uint16_t pad1{0};
  Stat stat{};
  std::array<char, MAX_PATH> reparse_path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_reparse() const noexcept {
    return detail::checked_wire_path(reparse_path, reparse_len);
  }

  [[nodiscard]] constexpr std::string_view reparse_view() const noexcept {
    return {reparse_path.data(), std::min<std::size_t>(reparse_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<OpenReply>);

struct OpenOutcome {
  OpenStatus status{OpenStatus::Opened};
  std::uint32_t handle_id{0};
  sys::CapId cap{sys::NULL_CAP};  // Populated on Reparse (FS ep) or Service (RPC ep)
  MountFlags reparse_flags{MountFlags::None};
  std::uint16_t reparse_len{0};
  Stat stat{};
  std::array<char, MAX_PATH> reparse_path{};

  [[nodiscard]] constexpr std::string_view reparse_view() const noexcept {
    return {reparse_path.data(), std::min<std::size_t>(reparse_len, MAX_PATH)};
  }
};

struct HandleReq {
  std::uint32_t handle_id{0};
};
static_assert(rpc::Payload<HandleReq>);

struct ReadInlineReq {
  std::uint32_t handle_id{0};
  std::uint32_t len{0};
  std::uint64_t offset{0};
};
static_assert(rpc::Payload<ReadInlineReq>);

struct ReadInlineReply {
  std::uint32_t bytes_read{0};
  std::uint32_t reserved{0};
  std::array<std::byte, MAX_INLINE_IO> data{};
};
static_assert(rpc::Payload<ReadInlineReply>);

struct WriteInlineReq {
  std::uint32_t handle_id{0};
  std::uint32_t len{0};
  std::uint64_t offset{0};
  IoFlags flags{IoFlags::None};
  std::array<std::uint8_t, 7> reserved{};
  std::array<std::byte, MAX_INLINE_IO> data{};
};
static_assert(rpc::Payload<WriteInlineReq>);

struct IoReply {
  std::uint64_t bytes_transferred{0};
};
static_assert(rpc::Payload<IoReply>);

struct VmoIoReq {
  std::uint32_t handle_id{0};
  std::uint32_t buf_id{0};
  std::uint64_t file_offset{0};
  std::uint64_t buf_offset{0};
  std::uint64_t len{0};
  IoFlags flags{IoFlags::None};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rpc::Payload<VmoIoReq>);

struct OpenRingReq {
  std::uint64_t ring_bytes{0};
};
static_assert(rpc::Payload<OpenRingReq>);

struct OpenRingReply {
  std::uint32_t ring_id{0};
};
static_assert(rpc::Payload<OpenRingReply>);

struct RingIdReq {
  std::uint32_t ring_id{0};
};
static_assert(rpc::Payload<RingIdReq>);

struct OpenedRing {
  std::uint32_t ring_id{0};
  sys::CapId server_bell{sys::NULL_CAP};
};

struct TruncateReq {
  std::uint32_t handle_id{0};
  std::uint32_t reserved{0};
  std::uint64_t new_size{0};
};
static_assert(rpc::Payload<TruncateReq>);

struct ReadDirReq {
  std::uint32_t handle_id{0};
  std::uint32_t max_entries{MAX_READDIR_BATCH};
  std::uint64_t cursor{0};
};
static_assert(rpc::Payload<ReadDirReq>);

struct ReadDirReply {
  std::uint64_t next_cursor{0};
  std::uint32_t count{0};
  std::uint8_t eof{0};
  std::array<std::uint8_t, 3> reserved{};
  std::array<DirEntry, MAX_READDIR_BATCH> entries{};
};
static_assert(rpc::Payload<ReadDirReply>);

struct MkdirReq {
  std::uint32_t dir_handle{0};
  std::uint32_t mode{0755};
  std::uint16_t path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::string_view path_view() const noexcept {
    return {path.data(), std::min<std::size_t>(path_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<MkdirReq>);

struct RenameReq {
  std::uint32_t old_dir_handle{0};
  std::uint32_t new_dir_handle{0};
  std::uint16_t old_len{0};
  std::uint16_t new_len{0};
  std::array<char, MAX_PATH> old_path{};
  std::array<char, MAX_PATH> new_path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_old() const noexcept {
    return detail::checked_wire_path(old_path, old_len);
  }

  [[nodiscard]] constexpr std::optional<std::string_view> checked_new() const noexcept {
    return detail::checked_wire_path(new_path, new_len);
  }

  [[nodiscard]] constexpr std::string_view old_view() const noexcept {
    return {old_path.data(), std::min<std::size_t>(old_len, MAX_PATH)};
  }

  [[nodiscard]] constexpr std::string_view new_view() const noexcept {
    return {new_path.data(), std::min<std::size_t>(new_len, MAX_PATH)};
  }
};
static_assert(sizeof(RenameReq) <= rpc::MAX_PAYLOAD_BYTES);
static_assert(rpc::Payload<RenameReq>);

struct GetBackingVmoReq {
  std::uint32_t handle_id{0};
  Rights requested_rights{Rights::Read};  // Subset of {Read, Write, Execute}
};
static_assert(rpc::Payload<GetBackingVmoReq>);

struct GetBackingVmoReply {
  std::uint64_t file_size{0};
  std::uint64_t vmo_pages{0};
};
static_assert(rpc::Payload<GetBackingVmoReply>);

struct BackingVmo {
  sys::CapId vmo{sys::NULL_CAP};
  std::uint64_t file_size{0};
  std::uint64_t vmo_pages{0};
};

struct FsInfoReply {
  FsCaps caps{FsCaps::None};
  std::uint32_t block_size{sys::PAGE_SIZE};
  std::uint64_t total_blocks{0};
  std::uint64_t free_blocks{0};
};
static_assert(rpc::Payload<FsInfoReply>);

struct MountReq {
  MountFlags flags{MountFlags::None};
  std::uint16_t path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::string_view path_view() const noexcept {
    return {path.data(), std::min<std::size_t>(path_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<MountReq>);

struct MountReply {
  std::uint32_t mount_id{0};
};
static_assert(rpc::Payload<MountReply>);

struct UnmountReq {
  std::uint32_t mount_id{0};
};
static_assert(rpc::Payload<UnmountReq>);

struct ResolveMountReply {
  std::uint32_t mount_id{0};
  MountFlags flags{MountFlags::None};
  std::uint16_t rel_path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> rel_path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_rel_path() const noexcept {
    return detail::checked_wire_path(rel_path, rel_path_len);
  }

  [[nodiscard]] constexpr std::string_view rel_path_view() const noexcept {
    return {rel_path.data(), std::min<std::size_t>(rel_path_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<ResolveMountReply>);

struct ResolvedMount {
  sys::CapId fs_endpoint{sys::NULL_CAP};
  std::uint32_t mount_id{0};
  MountFlags flags{MountFlags::None};
  std::uint16_t rel_path_len{0};
  std::array<char, MAX_PATH> rel_path{};

  [[nodiscard]] constexpr std::string_view rel_path_view() const noexcept {
    return {rel_path.data(), std::min<std::size_t>(rel_path_len, MAX_PATH)};
  }
};

struct PublishDeviceReq {
  NodeKind kind{NodeKind::Service};
  std::array<std::uint8_t, 3> reserved0{};
  std::uint32_t mode{0660};
  std::uint64_t size{0};
  std::uint32_t block_size{sys::PAGE_SIZE};
  std::uint16_t path_len{0};
  std::uint16_t reserved1{0};
  std::array<char, MAX_PATH> path{};  // Path relative to /dev (e.g. "/block/blk1" or "/fb0")

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::string_view path_view() const noexcept {
    return {path.data(), std::min<std::size_t>(path_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<PublishDeviceReq>);

struct PublishDeviceReply {
  std::uint32_t dev_id{0};
};
static_assert(rpc::Payload<PublishDeviceReply>);

struct UnpublishDeviceReq {
  std::uint32_t dev_id{0};
};
static_assert(rpc::Payload<UnpublishDeviceReq>);

struct SetAttrReq {
  std::uint32_t handle_id{0};
  SetAttrMask mask{SetAttrMask::None};
  std::uint32_t mode{0};
  std::uint32_t uid{0};
  std::uint32_t gid{0};
  std::uint32_t inode_flags{0};
  std::uint64_t atime_ns{UTIME_OMIT};
  std::uint64_t mtime_ns{UTIME_OMIT};
};
static_assert(sizeof(SetAttrReq) == 40);
static_assert(rpc::Payload<SetAttrReq>);

struct SymlinkReq {
  std::uint32_t dir_handle{0};
  std::uint16_t path_len{0};
  std::uint16_t target_len{0};
  std::array<char, MAX_PATH> path{};
  std::array<char, MAX_PATH> target{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::optional<std::string_view> checked_target() const noexcept {
    return detail::checked_wire_path(target, target_len);
  }
};
static_assert(sizeof(SymlinkReq) == 488);
static_assert(rpc::Payload<SymlinkReq>);

struct ReadlinkReply {
  std::uint16_t target_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> target{};

  [[nodiscard]] constexpr std::string_view target_view() const noexcept {
    return {target.data(), std::min<std::size_t>(target_len, MAX_PATH)};
  }
};
static_assert(sizeof(ReadlinkReply) == 244);
static_assert(rpc::Payload<ReadlinkReply>);

struct FallocateReq {
  std::uint32_t handle_id{0};
  std::uint32_t mode{0};
  std::uint64_t offset{0};
  std::uint64_t len{0};
};
static_assert(sizeof(FallocateReq) == 24);
static_assert(rpc::Payload<FallocateReq>);

struct ReflinkReq {
  std::uint32_t src_handle{0};
  std::uint32_t dst_handle{0};
};
static_assert(sizeof(ReflinkReq) == 8);
static_assert(rpc::Payload<ReflinkReq>);

// payload[0..name_len) holds the UTF-8 xattr name.
// If buf_id == 0, payload[name_len..name_len+val_len) holds the inline value.
// If buf_id != 0, SharedBuffer[buf_offset..buf_offset+val_len) holds an arbitrary-sized value.
struct SetXattrReq {
  std::uint32_t handle_id{0};
  std::uint32_t flags{0};
  std::uint32_t buf_id{0};
  std::uint16_t name_len{0};
  std::uint16_t reserved{0};
  std::uint64_t buf_offset{0};
  std::uint64_t val_len{0};
  std::array<std::byte, MAX_INLINE_XATTR_PAYLOAD> payload{};

  [[nodiscard]] std::optional<std::string_view> checked_name() const noexcept {
    if (name_len == 0 || name_len > MAX_INLINE_XATTR_PAYLOAD) [[unlikely]] {
      return std::nullopt;
    }

    return std::string_view{reinterpret_cast<const char*>(payload.data()), name_len};
  }

  [[nodiscard]] std::optional<std::span<const std::byte>> checked_inline_val() const noexcept {
    if (name_len == 0 || name_len > MAX_INLINE_XATTR_PAYLOAD) [[unlikely]] {
      return std::nullopt;
    }

    if (val_len > MAX_INLINE_XATTR_PAYLOAD - name_len) [[unlikely]] {
      return std::nullopt;
    }

    return std::span<const std::byte>{payload.data() + name_len, static_cast<std::size_t>(val_len)};
  }
};
static_assert(sizeof(SetXattrReq) == 504);
static_assert(rpc::Payload<SetXattrReq>);

struct GetXattrReq {
  std::uint32_t handle_id{0};
  std::uint32_t buf_id{0};
  std::uint64_t buf_offset{0};
  std::uint64_t max_len{0};
  std::uint16_t name_len{0};
  std::uint16_t reserved0{0};
  std::uint32_t reserved1{0};
  std::array<char, MAX_INLINE_XATTR_PAYLOAD> name{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_name() const noexcept {
    return detail::checked_wire_path(name, name_len);
  }
};
static_assert(sizeof(GetXattrReq) == 504);
static_assert(rpc::Payload<GetXattrReq>);

struct GetXattrReply {
  std::uint64_t val_len{0};
  std::uint32_t inline_len{0};
  std::uint32_t reserved{0};
  std::array<std::byte, MAX_INLINE_IO> inline_val{};
};
static_assert(sizeof(GetXattrReply) == 464);
static_assert(rpc::Payload<GetXattrReply>);

struct RemoveXattrReq {
  std::uint32_t handle_id{0};
  std::uint16_t name_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_INLINE_XATTR_PAYLOAD> name{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_name() const noexcept {
    return detail::checked_wire_path(name, name_len);
  }
};
static_assert(sizeof(RemoveXattrReq) == 480);
static_assert(rpc::Payload<RemoveXattrReq>);

struct ListXattrReq {
  std::uint32_t handle_id{0};
  std::uint32_t cursor{0};
};
static_assert(sizeof(ListXattrReq) == 8);
static_assert(rpc::Payload<ListXattrReq>);

struct ListXattrReply {
  std::uint32_t next_cursor{0};
  std::uint16_t bytes_len{0};
  std::uint8_t count{0};
  std::uint8_t eof{1};
  std::array<char, MAX_XATTR_LIST_BYTES> names{};  // NUL-separated names
};
static_assert(sizeof(ListXattrReply) == 488);
static_assert(rpc::Payload<ListXattrReply>);

struct AclEntry {
  std::uint8_t tag{0};
  std::uint8_t type{0};
  std::uint16_t flags{0};
  std::uint32_t perms{0};
  std::uint32_t principal_id{0};
  std::uint32_t reserved{0};
};
static_assert(sizeof(AclEntry) == 16);
static_assert(rpc::Payload<AclEntry>);

// If buf_id == 0, entries[0..entry_count) are inline (entry_count <= MAX_INLINE_ACL_ENTRIES).
// If buf_id != 0, entry_count AclEntry records are read from SharedBuffer[buf_offset..).
struct SetAclReq {
  std::uint32_t handle_id{0};
  std::uint32_t buf_id{0};
  std::uint64_t buf_offset{0};
  std::uint32_t entry_count{0};
  std::uint32_t reserved{0};
  std::array<AclEntry, MAX_INLINE_ACL_ENTRIES> entries{};
};
static_assert(sizeof(SetAclReq) == 504);
static_assert(rpc::Payload<SetAclReq>);

struct GetAclReq {
  std::uint32_t handle_id{0};
  std::uint32_t buf_id{0};
  std::uint64_t buf_offset{0};
  std::uint32_t max_entries{0};
  std::uint32_t reserved{0};
};
static_assert(sizeof(GetAclReq) == 24);
static_assert(rpc::Payload<GetAclReq>);

struct GetAclReply {
  std::uint32_t entry_count{0};
  std::uint32_t inline_count{0};
  std::array<AclEntry, MAX_INLINE_ACL_ENTRIES> entries{};
};
static_assert(sizeof(GetAclReply) == 488);
static_assert(rpc::Payload<GetAclReply>);

struct SnapshotInfo {
  std::uint32_t snap_id{0};
  std::uint32_t parent_snap_id{0};
  std::uint64_t created_gen{0};
  std::uint64_t created_ns{0};
  std::uint32_t flags{0};
  std::uint32_t name_len{0};
  std::array<char, MAX_SNAPSHOT_NAME> name{};

  [[nodiscard]] constexpr std::string_view name_view() const noexcept {
    return {name.data(), std::min<std::size_t>(name_len, MAX_SNAPSHOT_NAME)};
  }
};
static_assert(sizeof(SnapshotInfo) == 96);
static_assert(rpc::Payload<SnapshotInfo>);

struct SnapshotCreateReq {
  std::uint32_t parent_snap_id{0};
  std::uint16_t name_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_SNAPSHOT_NAME> name{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_name() const noexcept {
    return detail::checked_wire_path(name, name_len);
  }
};
static_assert(sizeof(SnapshotCreateReq) == 72);
static_assert(rpc::Payload<SnapshotCreateReq>);

struct SnapshotIdReq {
  std::uint32_t snap_id{0};
};
static_assert(sizeof(SnapshotIdReq) == 4);
static_assert(rpc::Payload<SnapshotIdReq>);

using SnapshotIdReply = SnapshotIdReq;

struct SnapshotListReq {
  std::uint32_t start_snap_id{0};
  std::uint32_t max_entries{MAX_SNAPSHOT_LIST_BATCH};
};
static_assert(sizeof(SnapshotListReq) == 8);
static_assert(rpc::Payload<SnapshotListReq>);

struct SnapshotListReply {
  std::uint32_t next_snap_id{0};
  std::uint16_t count{0};
  std::uint8_t eof{1};
  std::uint8_t reserved{0};
  std::array<SnapshotInfo, MAX_SNAPSHOT_LIST_BATCH> entries{};
};
static_assert(sizeof(SnapshotListReply) == 488);
static_assert(rpc::Payload<SnapshotListReply>);

struct SnapshotStatPathReq {
  std::uint32_t snap_id{0};
  std::uint16_t path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }
};
static_assert(sizeof(SnapshotStatPathReq) == 248);
static_assert(rpc::Payload<SnapshotStatPathReq>);

struct SnapshotReadReq {
  std::uint32_t snap_id{0};
  std::uint32_t buf_id{0};
  std::uint64_t node_id{0};
  std::uint64_t file_offset{0};
  std::uint64_t buf_offset{0};
  std::uint64_t len{0};
};
static_assert(sizeof(SnapshotReadReq) == 40);
static_assert(rpc::Payload<SnapshotReadReq>);

struct SnapshotOpenReq {
  std::uint32_t snap_id{0};
  std::uint32_t dir_handle{0};
  Rights rights{Rights::Read | Rights::Stat};
  std::uint16_t path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }

  [[nodiscard]] constexpr std::string_view path_view() const noexcept {
    return {path.data(), std::min<std::size_t>(path_len, MAX_PATH)};
  }
};
static_assert(rpc::Payload<SnapshotOpenReq>);

struct TxIdReq {
  std::uint64_t tx_id{0};
};
static_assert(sizeof(TxIdReq) == 8);
static_assert(rpc::Payload<TxIdReq>);

using TxIdReply = TxIdReq;

struct TxStageWriteReq {
  std::uint64_t tx_id{0};
  std::uint32_t handle_id{0};
  std::uint32_t buf_id{0};
  std::uint64_t file_offset{0};
  std::uint64_t buf_offset{0};
  std::uint64_t len{0};
  std::uint16_t inline_len{0};
  std::array<std::uint8_t, 6> reserved{};
  std::array<std::byte, MAX_INLINE_IO> inline_data{};
};
static_assert(sizeof(TxStageWriteReq) == 496);
static_assert(rpc::Payload<TxStageWriteReq>);

struct TxStageRenameReq {
  std::uint64_t tx_id{0};
  std::uint32_t old_dir_handle{0};
  std::uint32_t new_dir_handle{0};
  std::uint16_t old_len{0};
  std::uint16_t new_len{0};
  std::array<char, MAX_PATH> old_path{};
  std::array<char, MAX_PATH> new_path{};
  std::uint32_t reserved{0};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_old() const noexcept {
    return detail::checked_wire_path(old_path, old_len);
  }

  [[nodiscard]] constexpr std::optional<std::string_view> checked_new() const noexcept {
    return detail::checked_wire_path(new_path, new_len);
  }
};
static_assert(sizeof(TxStageRenameReq) == 504);
static_assert(rpc::Payload<TxStageRenameReq>);

struct TxStageUnlinkReq {
  std::uint64_t tx_id{0};
  std::uint32_t dir_handle{0};
  std::uint16_t path_len{0};
  std::uint16_t reserved{0};
  std::array<char, MAX_PATH> path{};

  [[nodiscard]] constexpr std::optional<std::string_view> checked_path() const noexcept {
    return detail::checked_wire_path(path, path_len);
  }
};
static_assert(sizeof(TxStageUnlinkReq) == 256);
static_assert(rpc::Payload<TxStageUnlinkReq>);
}  // namespace user::rt::vfs
