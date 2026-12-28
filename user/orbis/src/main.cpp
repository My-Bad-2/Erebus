import erebus.containers;
import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.svc.orbis;
import erebus.sys;
import erebus.vfs_server;
import std;

namespace user {
namespace {
using namespace ulib::literals;
inline constexpr std::string_view DEFAULT_MOUNT_POINT = "/data";
inline constexpr std::uint32_t DISCOVERY_MAX_ATTEMPTS = 60;
inline constexpr std::uint64_t DISCOVERY_POLL_NS = (50_ms).to_ns();
inline constexpr std::size_t MIN_CACHE_PAGES = 256;
inline constexpr std::size_t MAX_CACHE_PAGES = 4096;

enum class WorkerRole : std::uint8_t {
  General,
  Pager,
  Admin,
  Maintenance,
};

struct WorkerCtx {
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId doorbell{sys::NULL_CAP};
  orbis_srv::OrbisDispatcher* dispatcher{nullptr};
  WorkerRole role{WorkerRole::General};
};

void server_worker(void* raw) noexcept {
  auto* ctx = static_cast<WorkerCtx*>(raw);
  if (ctx->role == WorkerRole::Maintenance) {
    ctx->dispatcher->run_maintenance_loop();
    return;
  }

  rt::rpc::Server rpc_server{ctx->ep, ctx->doorbell};
  if (ctx->role == WorkerRole::Pager) {
    (void)rpc_server.run(
        [&](const rt::rpc::Request& req) noexcept {
          return ctx->dispatcher->handle_pager_rpc(req);
        },
        [](std::uint64_t) noexcept {});
  } else if (ctx->role == WorkerRole::Admin) {
    (void)rpc_server.run(
        [&](const rt::rpc::Request& req) noexcept {
          return ctx->dispatcher->handle_admin_rpc(req);
        },
        [](std::uint64_t) noexcept {});
  } else {
    (void)rpc_server.run(
        [&](const rt::rpc::Request& req) noexcept {
          return ctx->dispatcher->handle_general_rpc(req);
        },
        [&](std::uint64_t bits) noexcept { ctx->dispatcher->handle_doorbell(bits); });
  }
}

[[nodiscard]] sys::Result<rt::UniqueCap> connect_service_cap(
    std::string_view name, sys::CapId registry_ep = rt::registry::default_endpoint()) noexcept {
  if (auto* si = rt::startup_info(); si != nullptr) {
    if (sys::CapId cap = si->find_cap(name); !cap.is_null()) {
      return rt::UniqueCap{cap, /*owned=*/false};
    }
  }

  auto ep = rt::registry::wait_for(name, registry_ep);
  if (!ep) {
    return std::unexpected(ep.error());
  }

  return rt::UniqueCap{*ep, /*owned=*/true};
}

[[nodiscard]] std::size_t choose_cache_pages() noexcept {
  auto mi = sys::mem::info();
  if (!mi || mi->quota_available == 0) {
    return MIN_CACHE_PAGES;
  }

  std::uint64_t budget_bytes = mi->quota_available / 16;
  std::uint64_t pages = budget_bytes / sys::PAGE_SIZE;
  return static_cast<std::size_t>(
      std::clamp<std::uint64_t>(pages, MIN_CACHE_PAGES, MAX_CACHE_PAGES));
}

[[nodiscard]] ulib::Vector<rt::blk::DeviceInfo> discover_orbis_partitions(
    const rt::blk::ManagerClient& blk_mgr) noexcept {
  ulib::Vector<rt::blk::DeviceInfo> found{};
  for (std::uint32_t attempt = 0; attempt < DISCOVERY_MAX_ATTEMPTS; ++attempt) {
    found.clear();
    std::uint32_t cursor = 0;
    while (true) {
      auto page = blk_mgr.list_devices(cursor);
      if (!page || page->count == 0) {
        break;
      }

      for (std::uint32_t i = 0; i < page->count; ++i) {
        if (orbis_srv::is_orbis_partition(page->entries[i])) {
          if (!found.push_back(page->entries[i])) {
            return found;
          }
        }
      }

      cursor += page->count;
      if (cursor >= page->total) {
        break;
      }
    }

    if (!found.empty()) {
      return found;
    }

    (void)sys::time::sleep_for(DISCOVERY_POLL_NS);
  }

  return found;
}
bool mount_or_format_primary(orbis_srv::Backend& backend, orbis_srv::BlkTransport& transport,
                             const rt::blk::DeviceInfo& primary) noexcept {
  auto mounted = backend.mount();
  if (mounted) {
    return true;
  }

  if (mounted.error() != orbis::FsError::CorruptSuperblock || transport.is_read_only()) {
    rt::log::error("mount failed (fs_err={})", static_cast<unsigned>(mounted.error()));
    return false;
  }

  auto blank = orbis_srv::is_blank_partition(transport);
  if (!blank) {
    rt::log::error("failed to probe partition '{}' (fs_err={})", primary.name_view(),
                   static_cast<unsigned>(blank.error()));
    return false;
  }

  if (!*blank) {
    rt::log::error("refusing to auto-format non-blank corrupt Orbis partition '{}'",
                   primary.name_view());
    return false;
  }

  std::uint64_t spb = orbis::BLOCK_SIZE / transport.sector_size();
  std::uint64_t total_blocks = transport.total_sectors() / spb;
  auto meta_redundancy =
      total_blocks >= 512 ? orbis::RedundancyProfile::DupMeta : orbis::RedundancyProfile::Single;

  rt::log::warn("blank Orbis partition '{}'; formatting fresh volume", primary.name_view());
  if (auto fmt = backend.format(orbis::FormatOptions{
          .label = "orbis-data",
          .meta_redundancy = meta_redundancy,
      });
      !fmt) {
    rt::log::error("format failed (fs_err={})", static_cast<unsigned>(fmt.error()));
    return false;
  }

  if (auto remount = backend.mount(); !remount) {
    rt::log::error("mount after format failed (fs_err={})", static_cast<unsigned>(remount.error()));
    return false;
  }

  return true;
}

int mount_and_serve_vfs(sys::CapId fs_ep, rt::vfs::MountFlags mount_flags,
                        std::string_view label_copy,
                        const orbis::Result<orbis::VolumeStats>& initial_stats,
                        std::size_t cache_pages, std::size_t dev_count, bool initial_ro,
                        rt::Thread& w0) noexcept {
  auto vfs_cap = connect_service_cap(rt::vfs::MGR_SERVICE_NAME);
  if (!vfs_cap) {
    rt::log::error("failed to connect to vfs: {}", sys::to_string(vfs_cap.error()));
    return 1;
  }

  rt::vfs::VfsClient vfs{vfs_cap->get()};
  auto mid = vfs.mount(DEFAULT_MOUNT_POINT, fs_ep, mount_flags);
  if (!mid) {
    rt::log::error("failed to mount '{}' on vfs: {}", DEFAULT_MOUNT_POINT,
                   sys::to_string(mid.error()));
    return 1;
  }

  rt::log::info(
      "mounted '{}' (label='{}', gen={}, free={}/{} blocks, cache={}p, devs={}, ro={}, "
      "workers=2+1+1+maint)",
      DEFAULT_MOUNT_POINT, label_copy, initial_stats ? initial_stats->generation : 0,
      initial_stats ? initial_stats->user_free_blocks : 0,
      initial_stats ? initial_stats->total_blocks : 0, cache_pages, dev_count, initial_ro);
  (void)w0.join();
  (void)vfs.unmount(*mid);
  return 0;
}

int serve_mounted_volume(orbis_srv::Backend& backend, orbis_srv::BlkTransport& transport,
                         orbis_srv::PageCache& page_cache, orbis_srv::Runtime& runtime,
                         rt::blk::ManagerClient& blk_mgr, sys::CapId blk_mgr_cap,
                         const rt::blk::DeviceInfo& primary, std::size_t cache_pages) noexcept {
  auto fs_ep = sys::cap::create_endpoint();
  auto pager_ep = sys::cap::create_endpoint();
  auto admin_ep = sys::cap::create_endpoint();
  auto doorbell = sys::cap::create_notification();
  if (!fs_ep || !pager_ep || !admin_ep || !doorbell) {
    rt::log::error("failed to create FS/pager/admin endpoints or doorbell");
    for (auto cap : {fs_ep.value_or(sys::NULL_CAP), pager_ep.value_or(sys::NULL_CAP),
                     admin_ep.value_or(sys::NULL_CAP), doorbell.value_or(sys::NULL_CAP)}) {
      if (!cap.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, cap);
      }
    }

    return 1;
  }

  rt::UniqueCap fs_ep_guard{*fs_ep};
  rt::UniqueCap pager_ep_guard{*pager_ep};
  rt::UniqueCap admin_ep_guard{*admin_ep};
  rt::UniqueCap doorbell_guard{*doorbell};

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

  orbis_srv::MaintenanceConfig maint_cfg{};
  maint_cfg.auto_mem_pressure = true;
  vfs_server::FsServer fs_server{backend, *doorbell, mount_flags};
  orbis_srv::OrbisDispatcher dispatcher{fs_server, backend, page_cache, runtime, maint_cfg};

  rt::UniqueCap hotplug_notif{};
  std::optional<std::uint32_t> watch_id{};
  if (auto hn = sys::cap::create_notification()) {
    hotplug_notif = rt::UniqueCap{*hn};
    if (auto wid = blk_mgr.watch_devices(hotplug_notif.get())) {
      watch_id = *wid;
      dispatcher.set_hotplug_source(blk_mgr_cap, primary, hotplug_notif.get());
    } else {
      rt::log::warn("failed to subscribe to blk_mgr hotplug events: {}",
                    sys::to_string(wid.error()));
    }
  }

  std::array<WorkerCtx, 5> ctxs{{
      {.ep = *fs_ep, .doorbell = *doorbell, .dispatcher = &dispatcher, .role = WorkerRole::General},
      {.ep = *fs_ep,
       .doorbell = sys::NULL_CAP,
       .dispatcher = &dispatcher,
       .role = WorkerRole::General},
      {.ep = *pager_ep,
       .doorbell = sys::NULL_CAP,
       .dispatcher = &dispatcher,
       .role = WorkerRole::Pager},
      {.ep = *admin_ep,
       .doorbell = sys::NULL_CAP,
       .dispatcher = &dispatcher,
       .role = WorkerRole::Admin},
      {.ep = sys::NULL_CAP,
       .doorbell = sys::NULL_CAP,
       .dispatcher = &dispatcher,
       .role = WorkerRole::Maintenance},
  }};

  auto w0 = rt::Thread::spawn("orbis-fs-0", server_worker, &ctxs[0]);
  auto w1 = rt::Thread::spawn("orbis-fs-1", server_worker, &ctxs[1]);
  auto wp = rt::Thread::spawn("orbis-pager", server_worker, &ctxs[2]);
  auto wa = rt::Thread::spawn("orbis-admin", server_worker, &ctxs[3]);
  auto wm = rt::Thread::spawn("orbis-maint", server_worker, &ctxs[4]);
  int exit_code = 0;

  if (!w0 || !w1 || !wp || !wa || !wm) {
    rt::log::error("failed to spawn Orbis worker pool");
    exit_code = 1;
  } else {
    bool published_admin = rt::registry::publish_service(orbis_srv::ADMIN_SERVICE_NAME,
                                                         orbis_srv::ADMIN_PROTOCOL_ID, *admin_ep)
                               .has_value();
    if (!published_admin) {
      rt::log::warn("failed to publish '{}' admin service", orbis_srv::ADMIN_SERVICE_NAME);
    }

    bool published_pager =
        rt::registry::publish_service(
            orbis_srv::PAGER_SERVICE_NAME, orbis_srv::PAGER_PROTOCOL_ID, *pager_ep,
            rt::registry::PUBLIC_SERVICE_RIGHTS,
            rt::registry::ServiceFlags::PerClientBadge | rt::registry::ServiceFlags::TrackOwner,
            std::to_underlying(rt::vfs::FsOp::ReleaseOwner))
            .has_value();
    if (!published_pager) {
      rt::log::warn("failed to publish '{}' pager service", orbis_srv::PAGER_SERVICE_NAME);
    }

    exit_code = mount_and_serve_vfs(*fs_ep, mount_flags, label_copy, initial_stats, cache_pages,
                                    transport.attached_device_count(), initial_ro, *w0);

    if (published_pager) {
      (void)rt::registry::unpublish(orbis_srv::PAGER_SERVICE_NAME);
    }

    if (published_admin) {
      (void)rt::registry::unpublish(orbis_srv::ADMIN_SERVICE_NAME);
    }
  }

  if (watch_id) {
    (void)blk_mgr.unwatch_devices(*watch_id);
  }

  dispatcher.stop_maintenance();
  dispatcher.close_all_snapshot_mounts();
  fs_ep_guard.revoke_and_reset();
  pager_ep_guard.revoke_and_reset();
  admin_ep_guard.revoke_and_reset();
  doorbell_guard.revoke_and_reset();

  for (auto* th : {&w0, &w1, &wp, &wa, &wm}) {
    if (*th && (*th)->joinable()) {
      (void)(*th)->join();
    }
  }

  return exit_code;
}
}  // namespace

int main() noexcept {
  rt::log::set_tag("orbis");

  auto blk_mgr_cap = connect_service_cap(rt::blk::MGR_SERVICE_NAME);
  if (!blk_mgr_cap) {
    rt::log::error("failed to connect to blk_mgr: {}", sys::to_string(blk_mgr_cap.error()));
    return 1;
  }

  rt::blk::ManagerClient blk_mgr{blk_mgr_cap->get()};
  auto parts = discover_orbis_partitions(blk_mgr);
  if (parts.empty()) {
    rt::log::info("no Orbis GPT partition found; exiting");
    return 0;
  }

  const auto& primary = parts[0];
  rt::log::info("found {} Orbis partition(s); primary '{}' (id={}, {} sectors x {} B)",
                parts.size(), primary.name_view(), primary.device_id, primary.block_count,
                primary.block_size);

  auto opened = blk_mgr.open_device(primary.device_id);
  if (!opened) {
    rt::log::error("failed to open primary block device {}: {}", primary.device_id,
                   sys::to_string(opened.error()));
    return 1;
  }

  auto transport = orbis_srv::BlkTransport::open(*opened);
  if (!transport) {
    rt::log::error("failed to initialize block transport: {}", sys::to_string(transport.error()));
    return 1;
  }

  std::size_t cache_pages = choose_cache_pages();
  orbis_srv::PageCache page_cache{};
  orbis_srv::Runtime runtime{};
  orbis_srv::Backend backend{*transport, page_cache, runtime, cache_pages};

  if (!mount_or_format_primary(backend, *transport, primary)) {
    return 1;
  }

  // Match and bind secondary partitions strictly by persisted dev_uuid after mounting dev0.
  if (parts.size() > 1 || backend.volume().device_count() > 1) {
    std::span<const rt::blk::DeviceInfo> secondary_parts =
        parts.size() > 1 ? std::span<const rt::blk::DeviceInfo>{parts}.subspan(1)
                         : std::span<const rt::blk::DeviceInfo>{};
    (void)orbis_srv::bind_secondary_pool_devices(
        backend, primary, secondary_parts,
        [&](std::uint32_t blk_id) noexcept { return blk_mgr.open_device(blk_id); });
  }

  int exit_code = serve_mounted_volume(backend, *transport, page_cache, runtime, blk_mgr,
                                       blk_mgr_cap->get(), primary, cache_pages);
  if (auto synced = backend.shutdown_sync(); !synced) {
    rt::log::error("shutdown sync failed (fs_err={})", static_cast<unsigned>(synced.error()));
    exit_code = 1;
  }

  return exit_code;
}
}  // namespace user
