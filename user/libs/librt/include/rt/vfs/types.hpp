#pragma once

#include <algorithm>
#include <array>
#include <bit/bitmask.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

#include "rt/io_ring.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/shared_buffer.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::rt::vfs {
inline constexpr std::string_view MGR_SERVICE_NAME = "vfs";
inline constexpr auto MGR_PROTOCOL_ID = registry::protocol_id("erebus.vfs.mgr.v1");
inline constexpr auto FS_PROTOCOL_ID = registry::protocol_id("erebus.vfs.fs.v1");

inline constexpr std::size_t MAX_PATH = 240;
inline constexpr std::size_t MAX_NAME = 62;
inline constexpr std::size_t MAX_INLINE_IO = 448;
inline constexpr std::size_t MAX_READDIR_BATCH = 6;
inline constexpr std::size_t RING_CAPACITY = 64;
inline constexpr std::size_t MAX_REPARSE_HOPS = 8;
inline constexpr std::size_t MAX_NAMESPACE_ENTRIES = 16;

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
};
}  // namespace user::rt::vfs

template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::Rights> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::ShareMode> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::MountFlags> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::IoFlags> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<user::rt::vfs::FsCaps> : std::true_type {};

namespace user::rt::vfs {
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
  Open = 1,              // OpenReq -> OpenReply (+ optional cap(0) on Reparse/Service)
  Close = 2,             // HandleReq -> empty
  StatHandle = 3,        // HandleReq -> Stat
  StatPath = 4,          // PathAtReq -> Stat
  ReadInline = 5,        // ReadInlineReq -> ReadInlineReply
  WriteInline = 6,       // WriteInlineReq -> IoReply
  RegisterBuffer = 7,    // RegisterBufferReq + 1 VMO cap -> BufferReply
  UnregisterBuffer = 8,  // BufferIdReq -> empty
  ReadVmo = 9,           // VmoIoReq -> IoReply
  WriteVmo = 10,         // VmoIoReq -> IoReply
  OpenRing = 11,         // OpenRingReq + ring_vmo + client_bell -> OpenRingReply + server_bell
  CloseRing = 12,        // RingIdReq -> empty
  Truncate = 13,         // TruncateReq -> empty
  ReadDir = 14,          // ReadDirReq -> ReadDirReply
  Mkdir = 15,            // MkdirReq -> empty
  Unlink = 16,           // PathAtReq -> empty
  Rename = 17,           // RenameReq -> empty
  Sync = 18,             // HandleReq (handle_id == 0 syncs entire FS) -> empty
  GetBackingVmo = 19,    // GetBackingVmoReq -> GetBackingVmoReply + 1 VMO cap
  FsInfo = 20,           // empty -> FsInfoReply
  ReleaseOwner = 21,     // rpc::OwnerReq (badge == 0) -> empty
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
[[nodiscard]] constexpr std::optional<std::string_view> checked_wire_path(
    const std::array<char, MAX_PATH>& buf, std::uint16_t len) noexcept {
  if (len == 0 || len > MAX_PATH) [[unlikely]] {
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
}  // namespace user::rt::vfs
