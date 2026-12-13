#include <array>

#include "blk_server/server.hpp"
#include "ramdisk/backend.hpp"
#include "rt/blk.hpp"
#include "rt/log.hpp"
#include "rt/rpc.hpp"
#include "sys/syscalls.hpp"

namespace user {
int main() noexcept {
  rt::log::set_tag("ramdisk");

  auto disk = ramdisk::RamDiskBackend::create("ram0", 512, 2048);
  if (!disk) {
    rt::log::error("failed to create backing VMO: {}", sys::to_string(disk.error()));
    return 1;
  }

  const auto ep = sys::cap::create_endpoint();
  const auto doorbell = sys::cap::create_notification();
  if (!ep || !doorbell) {
    if (ep) {
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
    }

    if (doorbell) {
      (void)sys::cap::remove(sys::NULL_CAP, *doorbell);
    }

    rt::log::error("failed to allocate IPC capabilities");
    return 1;
  }

  blk_server::BlockDriverServer drv{*doorbell};
  const auto local_id = drv.add_backend(*disk);
  if (!local_id) {
    rt::log::error("add_backend failed");
    return 1;
  }

  const auto mgr = rt::blk::ManagerClient::connect();
  if (!mgr) {
    rt::log::error("failed to connect to blk_mgr: {}", sys::to_string(mgr.error()));
    return 1;
  }

  const std::array ids{*local_id};
  if (const auto reg = mgr->register_driver(*ep, ids); !reg) {
    rt::log::error("register_driver failed: {}", sys::to_string(reg.error()));
    return 1;
  }

  rt::log::info("online (ram0, 1 MiB)");
  rt::rpc::Server server{*ep, *doorbell};
  (void)server.run([&](const rt::rpc::Request& req) noexcept { return drv.handle_rpc(req); },
                   [&](std::uint64_t bits) noexcept { drv.handle_doorbell(bits); });

  (void)sys::cap::remove(sys::NULL_CAP, *doorbell);
  (void)sys::cap::remove(sys::NULL_CAP, *ep);
  return 0;
}
}  // namespace user
