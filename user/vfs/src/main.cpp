#include <utility>

#include "rt/cap.hpp"
#include "rt/log.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/startup.hpp"
#include "rt/thread.hpp"
#include "rt/vfs.hpp"
#include "sys/syscalls.hpp"
#include "vfs/devtmpfs.hpp"
#include "vfs/service.hpp"
#include "vfs/tmpfs.hpp"
#include "vfs_server/server.hpp"

namespace user {
namespace {

struct FsThreadCtx {
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId doorbell{sys::NULL_CAP};
  vfs_server::FsServer* server{nullptr};
};

void fs_worker(void* raw) noexcept {
  auto* ctx = static_cast<FsThreadCtx*>(raw);
  rt::rpc::Server rpc_server{ctx->ep, ctx->doorbell};
  (void)rpc_server.run(
      [&](const rt::rpc::Request& req) noexcept { return ctx->server->handle_rpc(req); },
      [&](std::uint64_t bits) noexcept { ctx->server->handle_doorbell(bits); });
}

struct VfsWorkerCtx {
  sys::CapId ep{sys::NULL_CAP};
  vfs::VfsService* service{nullptr};
};

void vfs_worker(void* raw) noexcept {
  auto* ctx = static_cast<VfsWorkerCtx*>(raw);
  rt::rpc::Server server{ctx->ep};
  (void)server.run(
      [&](const rt::rpc::Request& req) noexcept { return ctx->service->handle_rpc(req); });
}
}  // namespace

int main() noexcept {
  rt::log::set_tag("vfs");

  const auto* si = rt::startup_info();
  if (si == nullptr) {
    rt::log::error("missing StartupInfo");
    return 1;
  }

  sys::CapId vfs_ep = si->find_cap("service_ep");
  bool owns_vfs_ep = false;
  if (vfs_ep.is_null()) {
    const auto created = sys::cap::create_endpoint();
    if (!created) {
      rt::log::error("failed to create vfs endpoint");
      return 1;
    }

    vfs_ep = *created;
    owns_vfs_ep = true;
  }

  rt::UniqueCap vfs_ep_guard{vfs_ep, owns_vfs_ep};

  const auto tmpfs_ep = sys::cap::create_endpoint();
  const auto tmpfs_bell = sys::cap::create_notification();
  const auto devtmpfs_ep = sys::cap::create_endpoint();
  if (!tmpfs_ep || !tmpfs_bell || !devtmpfs_ep) {
    rt::log::error("failed to create built-in FS capabilities");
    if (tmpfs_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, *tmpfs_ep);
    }

    if (tmpfs_bell) {
      (void)sys::cap::remove(sys::NULL_CAP, *tmpfs_bell);
    }

    if (devtmpfs_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, *devtmpfs_ep);
    }

    return 1;
  }

  rt::UniqueCap tmpfs_ep_guard{*tmpfs_ep};
  rt::UniqueCap tmpfs_bell_guard{*tmpfs_bell};
  rt::UniqueCap devtmpfs_ep_guard{*devtmpfs_ep};

  vfs::TmpFs tmpfs{};
  vfs::DevTmpFs devtmpfs{};
  if (!tmpfs.valid() || !devtmpfs.valid()) {
    rt::log::error("failed to initialize built-in filesystems");
    return 1;
  }

  vfs_server::FsServer tmpfs_server{tmpfs, *tmpfs_bell};
  vfs_server::FsServer devtmpfs_server{devtmpfs};

  FsThreadCtx tmpfs_ctx{.ep = *tmpfs_ep, .doorbell = *tmpfs_bell, .server = &tmpfs_server};
  FsThreadCtx dev_ctx{.ep = *devtmpfs_ep, .server = &devtmpfs_server};

  auto tmpfs_thread = rt::Thread::spawn("vfs-tmpfs", fs_worker, &tmpfs_ctx);
  auto dev_thread = rt::Thread::spawn("vfs-devtmpfs", fs_worker, &dev_ctx);
  if (!tmpfs_thread || !dev_thread) {
    rt::log::error("failed to spawn built-in FS threads");
    tmpfs_ep_guard.revoke_and_reset();
    devtmpfs_ep_guard.revoke_and_reset();
    if (tmpfs_thread) {
      (void)tmpfs_thread->join();
    }

    if (dev_thread) {
      (void)dev_thread->join();
    }

    return 1;
  }

  constexpr auto MOUNT_RIGHTS =
      sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint;
  auto tmpfs_mount_cap = sys::cap::copy(sys::NULL_CAP, *tmpfs_ep, sys::NULL_CAP, MOUNT_RIGHTS);
  auto dev_mount_cap = sys::cap::copy(sys::NULL_CAP, *devtmpfs_ep, sys::NULL_CAP, MOUNT_RIGHTS);

  vfs::VfsService service{&devtmpfs};
  bool mounted = false;
  if (tmpfs_mount_cap && dev_mount_cap) {
    if (service.mount_internal("/", *tmpfs_mount_cap)) {
      if (service.mount_internal("/dev", *dev_mount_cap)) {
        mounted = true;
      } else {
        (void)sys::cap::remove(sys::NULL_CAP, *dev_mount_cap);
      }
    } else {
      (void)sys::cap::remove(sys::NULL_CAP, *tmpfs_mount_cap);
      (void)sys::cap::remove(sys::NULL_CAP, *dev_mount_cap);
    }
  } else {
    if (tmpfs_mount_cap) {
      (void)sys::cap::remove(sys::NULL_CAP, *tmpfs_mount_cap);
    }
    if (dev_mount_cap) {
      (void)sys::cap::remove(sys::NULL_CAP, *dev_mount_cap);
    }
  }

  if (!mounted) {
    rt::log::error("failed to mount built-in filesystems");
    service.unmount_all();
    (void)sys::cap::revoke(sys::NULL_CAP, *tmpfs_ep);
    (void)sys::cap::revoke(sys::NULL_CAP, *devtmpfs_ep);
    (void)sys::cap::remove(sys::NULL_CAP, *tmpfs_ep);
    (void)sys::cap::remove(sys::NULL_CAP, *devtmpfs_ep);
    (void)tmpfs_ep_guard.release();
    (void)devtmpfs_ep_guard.release();
    (void)tmpfs_thread->join();
    (void)dev_thread->join();
    return 1;
  }

  const auto pub = rt::registry::publish_service(
      rt::vfs::MGR_SERVICE_NAME, rt::vfs::MGR_PROTOCOL_ID, vfs_ep,
      rt::registry::PUBLIC_SERVICE_RIGHTS,
      rt::registry::ServiceFlags::PerClientBadge | rt::registry::ServiceFlags::TrackOwner,
      std::to_underlying(rt::vfs::VfsOp::ReleaseOwner));
  if (!pub) {
    rt::log::error("failed to publish vfs service: {}", sys::to_string(pub.error()));
    service.unmount_all();
    tmpfs_ep_guard.revoke_and_reset();
    devtmpfs_ep_guard.revoke_and_reset();
    (void)tmpfs_thread->join();
    (void)dev_thread->join();
    return 1;
  }

  VfsWorkerCtx mgr_ctx{.ep = vfs_ep, .service = &service};
  rt::Thread mgr_worker{};
  if (auto wk = rt::Thread::spawn("vfs-worker", vfs_worker, &mgr_ctx)) {
    mgr_worker = std::move(*wk);
  }

  rt::log::info("online (mounts: /, /dev)");
  vfs_worker(&mgr_ctx);

  (void)rt::registry::unpublish(rt::vfs::MGR_SERVICE_NAME);
  (void)sys::cap::revoke(sys::NULL_CAP, vfs_ep);
  if (mgr_worker.joinable()) {
    (void)mgr_worker.join();
  }

  service.unmount_all();
  tmpfs_bell_guard.reset();
  tmpfs_ep_guard.revoke_and_reset();
  devtmpfs_ep_guard.revoke_and_reset();
  (void)tmpfs_thread->join();
  (void)dev_thread->join();
  return 0;
}
}  // namespace user
