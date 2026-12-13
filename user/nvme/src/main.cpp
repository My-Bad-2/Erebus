#include <array>
#include <new>
#include <vector.hpp>

#include "blk_server/server.hpp"
#include "nvme/controller.hpp"
#include "nvme/regs.hpp"
#include "rt/blk.hpp"
#include "rt/log.hpp"
#include "rt/pci.hpp"
#include "rt/rpc.hpp"
#include "sys/syscalls.hpp"

namespace user {
namespace {
struct CleanupGuard {
  ulib::Vector<nvme::NvmeNamespaceBackend*>& backends;
  ulib::Vector<nvme::NvmeController*>& controllers;
  sys::CapId pci_ep{sys::NULL_CAP};
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId doorbell{sys::NULL_CAP};

  ~CleanupGuard() noexcept {
    for (nvme::NvmeNamespaceBackend* b : backends) {
      delete b;
    }

    for (nvme::NvmeController* c : controllers) {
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
};
}  // namespace

int main() noexcept {
  rt::log::set_tag("nvme");

  const auto pci = rt::pci::Client::connect();
  if (!pci) {
    rt::log::error("failed to connect to pci: {}", sys::to_string(pci.error()));
    return 1;
  }

  ulib::Vector<nvme::NvmeController*> controllers{};
  ulib::Vector<nvme::NvmeNamespaceBackend*> backends{};

  CleanupGuard guard{backends, controllers, pci->endpoint()};

  const auto count = pci->count();
  if (!count) {
    return 1;
  }

  for (std::uint32_t i = 0; i < *count && backends.size() < rt::blk::MAX_DRIVER_DEVICES; ++i) {
    const auto info = pci->get(i);
    if (!info || info->claimed != 0 || info->class_code != nvme::PCI_CLASS_STORAGE ||
        info->subclass != nvme::PCI_SUBCLASS_NVME || info->prog_if != nvme::PCI_PROGIF_NVME) {
      continue;
    }

    auto claimed = pci->claim(info->bdf);
    if (!claimed) {
      continue;
    }

    auto ctrl = nvme::NvmeController::create(std::move(*claimed), *info, controllers.size());
    if (!ctrl) {
      rt::log::error("init failed for bdf {:#x}: {}", info->bdf, sys::to_string(ctrl.error()));
      continue;
    }

    auto* ctrl_ptr = new (std::nothrow_t{}) nvme::NvmeController(std::move(*ctrl));
    if (ctrl_ptr == nullptr || !controllers.push_back(ctrl_ptr)) {
      delete ctrl_ptr;
      continue;
    }

    for (const nvme::NamespaceInfo& ns : ctrl_ptr->namespaces()) {
      if (backends.size() >= rt::blk::MAX_DRIVER_DEVICES) {
        break;
      }

      auto* ns_backend = new (std::nothrow_t{}) nvme::NvmeNamespaceBackend{ctrl_ptr, ns};
      if (ns_backend == nullptr || !backends.push_back(ns_backend)) {
        delete ns_backend;
        continue;
      }

      bool has_flush = rt::blk::has_flag(ns.dev_info.flags, rt::blk::DeviceFlags::SupportsFlush);
      bool has_dsm = rt::blk::has_flag(ns.dev_info.flags, rt::blk::DeviceFlags::SupportsDiscard);
      rt::log::info("online {} '{}' (v{}.{}, {} blocks x {} B, MDTS {} KiB{}{})",
                    ns.dev_info.name_view(), ns.model_view(), ns.version.get_mjr(),
                    ns.version.get_mnr(), ns.dev_info.block_count, ns.dev_info.block_size,
                    ns.max_transfer_bytes / 1024, has_flush ? ", Flush" : "",
                    has_dsm ? ", Deallocate" : "");
    }
  }

  (void)sys::cap::remove(sys::NULL_CAP, guard.pci_ep);
  guard.pci_ep = sys::NULL_CAP;

  if (backends.empty()) {
    rt::log::info("no devices found, exiting");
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

  for (nvme::NvmeNamespaceBackend* b : backends) {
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
