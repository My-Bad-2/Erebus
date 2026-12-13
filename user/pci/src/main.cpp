#include "pci/ecam.hpp"
#include "pci/power.hpp"
#include "pci/service.hpp"
#include "pci/topology.hpp"
#include "rt/log.hpp"
#include "rt/startup.hpp"
#include "rt/thread.hpp"
#include "sys/syscalls.hpp"

namespace user {

int main() noexcept {
  rt::log::set_tag("pci");

  const auto* si = rt::startup_info();
  if (si == nullptr) {
    rt::log::error("missing StartupInfo");
    return 1;
  }

  const auto windows = si->pci_configs();
  if (windows.empty()) {
    rt::log::info("no ECAM windows delegated");
    return 0;
  }

  auto ecam = pci::EcamSpace::map_all(windows);
  if (!ecam) {
    rt::log::error("failed to map ECAM: {}", sys::to_string(ecam.error()));
    return 1;
  }

  auto topo = pci::Topology::scan(*ecam);
  if (!topo) {
    rt::log::error("topology scan failed: {}", sys::to_string(topo.error()));
    return 1;
  }

  // Program the largest common MaxPayloadSize and Relaxed Ordering across the PCIe tree.
  pci::tune_pcie_tree(*ecam, *topo);
  rt::log::info("discovered {} device(s) across {} ECAM window(s)", topo->devices().size(),
                ecam->windows().size());

  sys::CapId ep = si->find_cap("service_ep");
  bool owns_ep = false;
  if (ep.is_null()) {
    auto created = sys::cap::create_endpoint();
    if (!created) {
      rt::log::error("failed to create endpoint: {}", sys::to_string(created.error()));
      return 1;
    }

    ep = *created;
    owns_ep = true;
  }

  const sys::CapId raw_ep = si->find_cap("raw_ep");

  pci::PciService service{
      *ecam,
      *topo,
      ep,
      raw_ep,
      si->find_cap("iommu"),
      si->find_cap("irq_control"),
      si->find_cap("device_memory"),
  };

  auto ok = service.init();
  if (!ok) {
    rt::log::error("service init failed: {}", sys::to_string(ok.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  // Publish unbadged server cap with PerClientBadge + TrackOwner so ServiceRegistry mints
  // per-client badged caps and Root notifies us via ReleaseOwner on client exit.
  const auto pub = rt::registry::publish_service(
      rt::pci::SERVICE_NAME, rt::pci::PROTOCOL_ID, ep, sys::CapRights::ClientCall,
      rt::registry::ServiceFlags::PerClientBadge | rt::registry::ServiceFlags::TrackOwner,
      std::to_underlying(rt::pci::Op::ReleaseOwner));
  if (!pub) {
    rt::log::error("failed to publish service: {}", sys::to_string(pub.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  // Dedicated server thread on raw_ep prevents pci <-> acpi reentrant deadlocks even when public
  // workers are busy waiting on ACPI _PRT routing.
  rt::Thread raw_worker_th{};
  if (!raw_ep.is_null()) {
    auto rw = rt::Thread::spawn(
        "pci-raw", [](void* raw) noexcept { static_cast<pci::PciService*>(raw)->run_raw(); },
        &service);
    if (rw) {
      raw_worker_th = std::move(*rw);
    } else {
      rt::log::warn("failed to spawn raw config worker: {}", sys::to_string(rw.error()));
    }
  }

  // Second server worker on the discovery/device endpoint prevents head-of-line blocking.
  rt::Thread worker_th{};
  if (auto wk = rt::Thread::spawn(
          "pci-worker", [](void* raw) noexcept { static_cast<pci::PciService*>(raw)->run(); },
          &service)) {
    worker_th = std::move(*wk);
  } else {
    rt::log::warn("failed to spawn worker thread: {}", sys::to_string(wk.error()));
  }

  service.run();

  (void)rt::registry::unpublish("pci");
  // Revoke before removing so all sibling/derived caps close and unblock worker threads cleanly.
  (void)sys::cap::revoke(sys::NULL_CAP, ep);
  (void)sys::cap::remove(sys::NULL_CAP, ep);
  if (!raw_ep.is_null()) {
    (void)sys::cap::revoke(sys::NULL_CAP, raw_ep);
    (void)sys::cap::remove(sys::NULL_CAP, raw_ep);
  }

  if (worker_th.joinable()) {
    (void)worker_th.join();
  }

  if (raw_worker_th.joinable()) {
    (void)raw_worker_th.join();
  }

  return 0;
}
}  // namespace user