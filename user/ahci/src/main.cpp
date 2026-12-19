#include <containers/vector.hpp>
#include <new>
#include <span>

#include "ahci/controller.hpp"
#include "ahci/regs.hpp"
#include "blk_server/server.hpp"
#include "rt/blk.hpp"
#include "rt/cap.hpp"
#include "rt/log.hpp"
#include "rt/pci.hpp"

namespace user {
int main() noexcept {
  rt::log::set_tag("ahci");

  const auto pci = rt::pci::Client::connect();
  if (!pci) {
    rt::log::error("failed to connect to pci: {}", sys::to_string(pci.error()));
    return 1;
  }

  ulib::Vector<ahci::AhciController*> controllers{};
  ulib::Vector<blk_server::BlockBackend*> backends{};

  struct CleanupGuard {
    ulib::Vector<blk_server::BlockBackend*>& backends;
    ulib::Vector<ahci::AhciController*>& controllers;
    rt::UniqueCap pci_ep;

    ~CleanupGuard() noexcept {
      for (blk_server::BlockBackend* b : backends) {
        delete b;
      }

      for (ahci::AhciController* c : controllers) {
        delete c;
      }
    }
  } guard{backends, controllers, rt::UniqueCap{pci->endpoint()}};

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

  guard.pci_ep.reset();

  if (backends.empty()) {
    rt::log::info("no SATA devices found, exiting");
    return 0;
  }

  return blk_server::serve_driver(backends.view());
}
}  // namespace user