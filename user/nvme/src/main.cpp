#include <containers/vector.hpp>
#include <new>
#include <span>

#include "blk_server/server.hpp"
#include "nvme/controller.hpp"
#include "nvme/regs.hpp"
#include "rt/blk.hpp"
#include "rt/cap.hpp"
#include "rt/log.hpp"
#include "rt/pci.hpp"

namespace user {
namespace {
struct CleanupGuard {
  ulib::Vector<blk_server::BlockBackend*>& backends;
  ulib::Vector<nvme::NvmeController*>& controllers;
  rt::UniqueCap pci_ep;

  ~CleanupGuard() noexcept {
    for (blk_server::BlockBackend* b : backends) {
      delete b;
    }

    for (nvme::NvmeController* c : controllers) {
      delete c;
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
  ulib::Vector<blk_server::BlockBackend*> backends{};

  CleanupGuard guard{backends, controllers, rt::UniqueCap{pci->endpoint()}};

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

  guard.pci_ep.reset();

  if (backends.empty()) {
    rt::log::info("no devices found, exiting");
    return 0;
  }

  return blk_server::serve_driver(backends.view());
}
}  // namespace user
