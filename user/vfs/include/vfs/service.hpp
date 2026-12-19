#pragma once

#include <array>
#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rt/rpc.hpp"
#include "rt/sync.hpp"
#include "rt/vfs.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::vfs {
class DevTmpFs;

class VfsService {
 public:
  static constexpr std::size_t MAX_MOUNTS = 64;

 private:
  struct MountEntry : ulib::AvlNode {
    std::uint32_t mount_id{0};
    std::uint64_t owner_badge{0};
    sys::CapId fs_ep{sys::NULL_CAP};
    rt::vfs::MountFlags flags{rt::vfs::MountFlags::None};
    std::uint16_t path_len{0};
    std::array<char, rt::vfs::MAX_PATH> path{};

    [[nodiscard]] std::string_view path_view() const noexcept { return {path.data(), path_len}; }
  };

  struct MountTraits {
    [[nodiscard]] static bool less(const MountEntry& a, const MountEntry& b) noexcept {
      return a.mount_id < b.mount_id;
    }
  };

  using MountTree = ulib::AvlTree<MountEntry, MountTraits>;

  mutable rt::Mutex m_lock{};
  DevTmpFs* m_devtmpfs{nullptr};
  MountTree m_mounts{};
  std::uint32_t m_next_mount_id{1};
  std::size_t m_mount_count{0};

  [[nodiscard]] MountEntry* find_mount_by_id_locked(std::uint32_t mount_id) noexcept;
  [[nodiscard]] MountEntry* find_exact_mount_locked(std::string_view canonical_path) noexcept;
  [[nodiscard]] MountEntry* match_longest_locked(std::string_view canonical_path) noexcept;
  [[nodiscard]] std::uint32_t alloc_mount_id_locked() noexcept;
  [[nodiscard]] sys::Result<std::uint32_t> mount_locked(std::string_view canonical_path,
                                                        sys::CapId fs_ep, std::uint64_t owner_badge,
                                                        rt::vfs::MountFlags flags) noexcept;

 public:
  explicit VfsService(DevTmpFs* devtmpfs = nullptr) noexcept : m_devtmpfs(devtmpfs) {}
  ~VfsService() noexcept;

  VfsService(const VfsService&) = delete;
  VfsService& operator=(const VfsService&) = delete;

  // Local helper for mounting built-in filesystems (tmpfs, devtmpfs) during boot.
  [[nodiscard]] sys::Result<std::uint32_t> mount_internal(
      std::string_view mount_point, sys::CapId fs_ep,
      rt::vfs::MountFlags flags = rt::vfs::MountFlags::None) noexcept;

  void unmount_all() noexcept;

  [[nodiscard]] rt::rpc::Reply handle_rpc(const rt::rpc::Request& req) noexcept;
};
}  // namespace user::vfs
