#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "orbis/volume.hpp"
#include "orbis_srv/transport.hpp"
#include "vfs_server/backend.hpp"

namespace user::orbis_srv {
class Backend final : public vfs_server::FsBackend {
 public:
  static constexpr std::size_t DEFAULT_CACHE_PAGES = 256;

  using VolumeType = orbis::Volume<BlkTransport, PageCache, Runtime>;

  Backend(BlkTransport& dev, PageCache& cache, Runtime& rt,
          std::size_t cache_pages = DEFAULT_CACHE_PAGES) noexcept
      : m_vol(dev, cache, rt, cache_pages) {}

  Backend(const Backend&) = delete;
  Backend& operator=(const Backend&) = delete;

  [[nodiscard]] orbis::Result<void> mount() noexcept { return m_vol.mount(); }
  [[nodiscard]] orbis::Result<void> format(const orbis::FormatOptions& opts = {}) noexcept {
    return m_vol.format(opts);
  }
  [[nodiscard]] orbis::Result<void> shutdown_sync() noexcept {
    return m_vol.is_mounted() && !m_vol.is_read_only() ? m_vol.sync() : orbis::Result<void>{};
  }

  [[nodiscard]] bool is_mounted() const noexcept { return m_vol.is_mounted(); }
  [[nodiscard]] bool is_read_only() const noexcept { return m_vol.is_read_only(); }
  [[nodiscard]] std::string_view label() const noexcept { return m_vol.label(); }
  [[nodiscard]] const VolumeType& volume() const noexcept { return m_vol; }
  [[nodiscard]] VolumeType& volume() noexcept { return m_vol; }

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

 private:
  [[nodiscard]] static constexpr std::uint64_t to_ino(std::uint64_t node_id) noexcept {
    return node_id == 0 ? orbis::ROOT_INODE_ID : node_id;
  }

  [[nodiscard]] static constexpr sys::Error to_sys_error(orbis::FsError err) noexcept;
  [[nodiscard]] static constexpr rt::vfs::NodeKind to_node_kind(orbis::FileType ft) noexcept;
  [[nodiscard]] static constexpr rt::vfs::Stat make_stat(const orbis::InodeVal& ino) noexcept;

  [[nodiscard]] sys::Result<std::uint64_t> resolve_path(std::uint64_t dir_node_id,
                                                        std::string_view rel_path) noexcept;
  [[nodiscard]] sys::Result<std::pair<std::uint64_t, std::string_view>> resolve_parent(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept;

  VolumeType m_vol;
};
}  // namespace user::orbis_srv
