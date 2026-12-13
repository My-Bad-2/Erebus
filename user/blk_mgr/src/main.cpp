#include <atomic>

#include "blk_mgr/service.hpp"
#include "rt/blk.hpp"
#include "rt/log.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/startup.hpp"
#include "rt/thread.hpp"
#include "sys/syscalls.hpp"

namespace user {
namespace {
struct ProbeCtx {
  sys::CapId notif;
  blk_mgr::BlockManagerService* service;
  std::atomic<bool> running{true};
};

void probe_worker(void* raw) noexcept {
  auto* const ctx = static_cast<ProbeCtx*>(raw);
  while (ctx->running.load(std::memory_order_acquire)) {
    const auto waited = sys::ipc::wait(ctx->notif);
    if (!waited || !ctx->running.load(std::memory_order_acquire)) {
      break;
    }

    ctx->service->probe_pending_disks();
  }
}
}  // namespace

int main() noexcept {
  rt::log::set_tag("blk_mgr");

  const auto* const si = rt::startup_info();
  if (si == nullptr) {
    rt::log::error("missing StartupInfo");
    return 1;
  }

  sys::CapId ep = si->find_cap("service_ep");
  if (ep.is_null()) {
    const auto created = sys::cap::create_endpoint();
    if (!created) {
      rt::log::error("failed to create endpoint");
      return 1;
    }

    ep = *created;
  }

  const auto probe_notif = sys::cap::create_notification();
  if (!probe_notif) {
    rt::log::error("failed to create probe notification");
    (void)sys::cap::remove(sys::NULL_CAP, ep);
    return 1;
  }

  blk_mgr::BlockManagerService service{*probe_notif};
  ProbeCtx probe_ctx{.notif = *probe_notif, .service = &service};

  auto worker = rt::Thread::spawn("blk-probe", probe_worker, &probe_ctx);
  if (!worker) {
    rt::log::error("failed to spawn probe thread: {}", sys::to_string(worker.error()));
    (void)sys::cap::remove(sys::NULL_CAP, *probe_notif);
    (void)sys::cap::remove(sys::NULL_CAP, ep);
    return 1;
  }

  constexpr auto PUBLIC_RIGHTS = sys::CapRights::ClientCall | sys::CapRights::Grant;
  const auto pub = rt::registry::publish_service(
      rt::blk::MGR_SERVICE_NAME, rt::blk::MGR_PROTOCOL_ID, ep, PUBLIC_RIGHTS,
      rt::registry::ServiceFlags::PerClientBadge | rt::registry::ServiceFlags::TrackOwner,
      std::to_underlying(rt::blk::MgrOp::ReleaseOwner));
  if (!pub) {
    rt::log::error("failed to publish service: {}", sys::to_string(pub.error()));
    probe_ctx.running.store(false, std::memory_order_release);
    (void)sys::ipc::signal(*probe_notif);
    (void)worker->join();
    (void)sys::cap::remove(sys::NULL_CAP, *probe_notif);
    (void)sys::cap::remove(sys::NULL_CAP, ep);
    return 1;
  }

  rt::log::info("online");
  rt::rpc::Server server{ep};
  (void)server.run([&](const rt::rpc::Request& req) noexcept { return service.handle(req); });

  (void)rt::registry::unpublish(rt::blk::MGR_SERVICE_NAME);
  probe_ctx.running.store(false, std::memory_order_release);
  (void)sys::ipc::signal(*probe_notif);
  (void)worker->join();

  (void)sys::cap::remove(sys::NULL_CAP, *probe_notif);
  (void)sys::cap::remove(sys::NULL_CAP, ep);
  return 0;
}
}  // namespace user
