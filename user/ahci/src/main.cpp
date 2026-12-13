#include <array>
#include <new>
#include <vector.hpp>

#include "ahci/controller.hpp"
#include "ahci/regs.hpp"
#include "blk_server/server.hpp"
#include "rt/blk.hpp"
#include "rt/log.hpp"
#include "rt/pci.hpp"
#include "rt/rpc.hpp"
#include "sys/syscalls.hpp"

namespace user {
int main() noexcept {
  rt::log::set_tag("ahci");

  const auto pci = rt::pci::Client::connect();
  if (!pci) {
    rt::log::error("failed to connect to pci: {}", sys::to_string(pci.error()));
    return 1;
  }

  ulib::Vector<ahci::AhciController*> controllers{};
  ulib::Vector<ahci::AhciPortBackend*> backends{};

  struct CleanupGuard {
    ulib::Vector<ahci::AhciPortBackend*>& backends;
    ulib::Vector<ahci::AhciController*>& controllers;
    sys::CapId pci_ep{sys::NULL_CAP};
    sys::CapId ep{sys::NULL_CAP};
    sys::CapId doorbell{sys::NULL_CAP};

    ~CleanupGuard() noexcept {
      for (ahci::AhciPortBackend* b : backends) {
        delete b;
      }

      for (ahci::AhciController* c : controllers) {
        delete c;
      }

      if (!doorbell.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, doorbell);
      }

      if (!ep.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, ep);
      }

      if (!pci_ep.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, pci_ep);
      }
    }
  } guard{backends, controllers, pci->endpoint()};

  const auto count = pci->count();
  if (!count) {
    return 1;
  }

  std::uint32_t disk_counter = 0;

  for (std::uint32_t i = 0; i < *count && backends.size() < rt::blk::MAX_DRIVER_DEVICES; ++i) {
    const auto info = pci->get(i);
    if (!info || info->claimed != 0 || info->class_code != ahci::PCI_CLASS_STORAGE ||
        info->subclass != ahci::PCI_SUBCLASS_SATA || info->prog_if != ahci::PCI_PROGIF_AHCI) {
      continue;
    }

    auto claimed = pci->claim(info->bdf);
    if (!claimed) {
      continue;
    }

    auto ctrl = ahci::AhciController::create(std::move(*claimed), *info, disk_counter);
    if (!ctrl) {
      if (ctrl.error() != sys::Error::NotFound) {
        rt::log::error("init failed for bdf {:#x}: {}", info->bdf, sys::to_string(ctrl.error()));
      }

      continue;
    }

    auto* ctrl_ptr = new (std::nothrow_t{}) ahci::AhciController(std::move(*ctrl));
    if (ctrl_ptr == nullptr || !controllers.push_back(ctrl_ptr)) {
      delete ctrl_ptr;
      continue;
    }

    for (const ahci::PortInfo& p : ctrl_ptr->ports()) {
      if (backends.size() >= rt::blk::MAX_DRIVER_DEVICES) {
        break;
      }

      auto* port_backend = new (std::nothrow_t{}) ahci::AhciPortBackend{ctrl_ptr, p};
      if (port_backend == nullptr || !backends.push_back(port_backend)) {
        delete port_backend;
        continue;
      }

      const ahci::PortSstsReg link_ssts{static_cast<std::uint32_t>(p.link_speed) << 4};
      const bool has_flush =
          rt::blk::has_flag(p.dev_info.flags, rt::blk::DeviceFlags::SupportsFlush);
      const bool has_trim =
          rt::blk::has_flag(p.dev_info.flags, rt::blk::DeviceFlags::SupportsDiscard);
      rt::log::info("online {} '{}' (port {}, {}, {} blocks x {} B, {}{}{})",
                    p.dev_info.name_view(), p.model_view(), p.port_index, link_ssts.speed_str(),
                    p.dev_info.block_count, p.dev_info.block_size, p.lba48 ? "LBA48" : "LBA28",
                    has_flush ? ", Flush" : "", has_trim ? ", TRIM" : "");
    }
  }

  (void)sys::cap::remove(sys::NULL_CAP, guard.pci_ep);
  guard.pci_ep = sys::NULL_CAP;

  if (backends.empty()) {
    rt::log::info("no SATA devices found, exiting");
    return 0;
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
    return 1;
  }

  guard.ep = *ep;
  guard.doorbell = *doorbell;

  blk_server::BlockDriverServer drv{guard.doorbell};
  std::array<std::uint32_t, rt::blk::MAX_DRIVER_DEVICES> local_ids{};
  std::uint32_t id_count = 0;

  for (ahci::AhciPortBackend* b : backends) {
    if (const auto id = drv.add_backend(*b)) {
      local_ids[id_count++] = *id;
    }
  }

  if (id_count == 0) {
    rt::log::error("failed to register any backend slots");
    return 1;
  }

  const auto mgr = rt::blk::ManagerClient::connect();
  if (!mgr) {
    rt::log::error("failed to connect to blk_mgr: {}", sys::to_string(mgr.error()));
    return 1;
  }

  auto reg = mgr->register_driver(guard.ep, std::span{local_ids.data(), id_count});
  if (!reg) {
    rt::log::error("register_driver failed: {}", sys::to_string(reg.error()));
    return 1;
  }

  rt::rpc::Server server{guard.ep, guard.doorbell};
  (void)server.run([&](const rt::rpc::Request& req) noexcept { return drv.handle_rpc(req); },
                   [&](std::uint64_t bits) noexcept { drv.handle_doorbell(bits); });

  return 0;
}
}  // namespace user