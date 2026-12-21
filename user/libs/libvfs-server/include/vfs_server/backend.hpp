#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rt/vfs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::vfs_server {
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
};
}  // namespace user::vfs_server
