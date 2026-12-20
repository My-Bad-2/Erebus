#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

#include "orbis/format.hpp"
#include "orbis_srv/backend.hpp"
#include "orbis_srv/transport.hpp"
#include "rt/blk.hpp"
#include "rt/cap.hpp"
#include "rt/log.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/startup.hpp"
#include "rt/thread.hpp"
#include "rt/vfs.hpp"
#include "sys/syscalls.hpp"
#include "vfs_server/server.hpp"

namespace user {
namespace {
inline constexpr std::string_view DEFAULT_MOUNT_POINT = "/data";
inline constexpr std::uint32_t DISCOVERY_MAX_ATTEMPTS = 60;
inline constexpr std::uint64_t DISCOVERY_POLL_NS = 50 * 1000 * 1000;  // 50 ms

struct ServerCtx {
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId doorbell{sys::NULL_CAP};
  vfs_server::FsServer* server{nullptr};
};

void server_worker(void* raw) noexcept {
  auto* ctx = static_cast<ServerCtx*>(raw);
  rt::rpc::Server rpc_server{ctx->ep, ctx->doorbell};
  (void)rpc_server.run(
      [&](const rt::rpc::Request& req) noexcept { return ctx->server->handle_rpc(req); },
      [&](std::uint64_t bits) noexcept { ctx->server->handle_doorbell(bits); });
}

[[nodiscard]] sys::Result<rt::UniqueCap> connect_service_cap(
    std::string_view name, sys::CapId registry_ep = rt::registry::default_endpoint()) noexcept {
  if (auto* si = rt::startup_info(); si != nullptr) {
    if (const sys::CapId cap = si->find_cap(name); !cap.is_null()) {
      return rt::UniqueCap{cap, /*owned=*/false};
    }
  }

  auto ep = rt::registry::wait_for(name, registry_ep);
  if (!ep) {
    return std::unexpected(ep.error());
  }

  return rt::UniqueCap{*ep, /*owned=*/true};
}

[[nodiscard]] std::optional<rt::blk::DeviceInfo> discover_orbis_partition(
    const rt::blk::ManagerClient& blk_mgr) noexcept {
  for (std::uint32_t attempt = 0; attempt < DISCOVERY_MAX_ATTEMPTS; ++attempt) {
    std::uint32_t cursor = 0;
    while (true) {
      auto page = blk_mgr.list_devices(cursor);
      if (!page || page->count == 0) {
        break;
      }

      for (std::uint32_t i = 0; i < page->count; ++i) {
        if (orbis_srv::is_orbis_partition(page->entries[i])) {
          return page->entries[i];
        }
      }

      cursor += page->count;
      if (cursor >= page->total) {
        break;
      }
    }

    (void)sys::time::sleep_for(DISCOVERY_POLL_NS);
  }

  return std::nullopt;
}
}  // namespace

int main() noexcept {
  rt::log::set_tag("orbis");

  auto blk_mgr_cap = connect_service_cap(rt::blk::MGR_SERVICE_NAME);
  if (!blk_mgr_cap) {
    rt::log::error("failed to connect to blk_mgr: {}", sys::to_string(blk_mgr_cap.error()));
    return 1;
  }

  const rt::blk::ManagerClient blk_mgr{blk_mgr_cap->get()};
  auto part = discover_orbis_partition(blk_mgr);
  if (!part) {
    rt::log::info("no Orbis GPT partition found; exiting");
    return 0;
  }

  rt::log::info("found Orbis partition '{}' (id={}, {} sectors x {} B)", part->name_view(),
                part->device_id, part->block_count, part->block_size);

  auto opened = blk_mgr.open_device(part->device_id);
  if (!opened) {
    rt::log::error("failed to open block device {}: {}", part->device_id,
                   sys::to_string(opened.error()));
    return 1;
  }

  auto transport = orbis_srv::BlkTransport::open(*opened);
  if (!transport) {
    rt::log::error("failed to initialize block transport: {}", sys::to_string(transport.error()));
    return 1;
  }

  orbis_srv::PageCache page_cache{};
  orbis_srv::Runtime runtime{};
  orbis_srv::Backend backend{*transport, page_cache, runtime};

  if (auto mounted = backend.mount(); !mounted) {
    if (mounted.error() == orbis::FsError::CorruptSuperblock && !transport->is_read_only()) {
      auto blank = orbis_srv::is_blank_partition(*transport);
      if (!blank) {
        rt::log::error("failed to probe partition '{}' (fs_err={})", part->name_view(),
                       static_cast<unsigned>(blank.error()));
        return 1;
      }

      if (!*blank) {
        rt::log::error("refusing to auto-format non-blank corrupt Orbis partition '{}'",
                       part->name_view());
        return 1;
      }

      rt::log::warn("blank Orbis partition '{}'; formatting fresh volume", part->name_view());
      if (auto fmt = backend.format(orbis::FormatOptions{.label = "orbis-data"}); !fmt) {
        rt::log::error("format failed (fs_err={})", static_cast<unsigned>(fmt.error()));
        return 1;
      }

      if (auto remount = backend.mount(); !remount) {
        rt::log::error("mount after format failed (fs_err={})",
                       static_cast<unsigned>(remount.error()));
        return 1;
      }
    } else {
      rt::log::error("mount failed (fs_err={})", static_cast<unsigned>(mounted.error()));
      return 1;
    }
  }

  auto fs_ep = sys::cap::create_endpoint();
  auto doorbell = sys::cap::create_notification();
  if (!fs_ep || !doorbell) {
    rt::log::error("failed to create FS endpoint/doorbell");
    if (fs_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, *fs_ep);
    }

    if (doorbell) {
      (void)sys::cap::remove(sys::NULL_CAP, *doorbell);
    }

    if (auto synced = backend.shutdown_sync(); !synced) {
      rt::log::error("shutdown sync failed (fs_err={})", static_cast<unsigned>(synced.error()));
    }

    return 1;
  }

  rt::UniqueCap fs_ep_guard{*fs_ep};
  rt::UniqueCap doorbell_guard{*doorbell};

  // Snapshot volume metadata before spawning the worker thread to avoid racing with RPC traffic.
  auto initial_stats = backend.volume().statfs();
  bool initial_ro = backend.is_read_only();
  std::string_view initial_lbl = backend.label();
  std::array<char, 64> label_buf{};
  std::size_t lbl_len = std::min(initial_lbl.size(), label_buf.size() - 1);
  if (lbl_len > 0) {
    std::memcpy(label_buf.data(), initial_lbl.data(), lbl_len);
  }

  std::string_view label_copy{label_buf.data(), lbl_len};
  rt::vfs::MountFlags mount_flags =
      initial_ro ? rt::vfs::MountFlags::ReadOnly : rt::vfs::MountFlags::None;

  int exit_code = 0;
  {
    vfs_server::FsServer fs_server{backend, *doorbell, mount_flags};
    ServerCtx srv_ctx{
        .ep = *fs_ep,
        .doorbell = *doorbell,
        .server = &fs_server,
    };

    auto worker = rt::Thread::spawn("orbis-fs", server_worker, &srv_ctx);
    if (!worker) {
      rt::log::error("failed to spawn FS worker thread: {}", sys::to_string(worker.error()));
      exit_code = 1;
    } else {
      auto vfs_cap = connect_service_cap(rt::vfs::MGR_SERVICE_NAME);
      std::optional<std::uint32_t> mount_id{};

      if (!vfs_cap) {
        rt::log::error("failed to connect to vfs: {}", sys::to_string(vfs_cap.error()));
        exit_code = 1;
      } else {
        const rt::vfs::VfsClient vfs{vfs_cap->get()};
        auto mid = vfs.mount(DEFAULT_MOUNT_POINT, *fs_ep, mount_flags);
        if (!mid) {
          rt::log::error("failed to mount '{}' on vfs: {}", DEFAULT_MOUNT_POINT,
                         sys::to_string(mid.error()));
          exit_code = 1;
        } else {
          mount_id = *mid;
          rt::log::info("mounted '{}' (label='{}', gen={}, free={}/{} blocks, ro={})",
                        DEFAULT_MOUNT_POINT, label_copy,
                        initial_stats ? initial_stats->generation : 0,
                        initial_stats ? initial_stats->user_free_blocks : 0,
                        initial_stats ? initial_stats->total_blocks : 0, initial_ro);
          (void)worker->join();
        }

        if (mount_id) {
          (void)vfs.unmount(*mount_id);
        }
      }

      if (worker->joinable()) {
        fs_ep_guard.revoke_and_reset();
        (void)worker->join();
      }
    }
  }

  // FsServer has closed any remaining open handles; flush orphaned deletions before exiting.
  if (auto synced = backend.shutdown_sync(); !synced) {
    rt::log::error("shutdown sync failed (fs_err={})", static_cast<unsigned>(synced.error()));
    exit_code = 1;
  }

  return exit_code;
}
}  // namespace user
