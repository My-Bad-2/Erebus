#include "ecam.hpp"
#include "power.hpp"
#include "rt/startup.hpp"
#include "rt/thread.hpp"
#include "service.hpp"
#include "sys/syscalls.hpp"
#include "topology.hpp"

namespace user {
namespace {
// Non-zero badge for public "pci" clients so badge == 0 stays strictly supervisor-only.
constexpr std::uint64_t PUBLIC_DISCOVERY_BADGE = 1;
}  // namespace

int main() noexcept {
  const auto* si = rt::startup_info();
  if (si == nullptr) {
    sys::debug::print("pci: missing StartupInfo");
    return 1;
  }

  const auto windows = si->pci_configs();
  if (windows.empty()) {
    sys::debug::print("pci: no ECAM windows delegated");
    return 0;
  }

  auto ecam = pci::EcamSpace::map_all(windows);
  if (!ecam) {
    sys::debug::print("pci: failed to map ECAM: {}", sys::to_string(ecam.error()));
    return 1;
  }

  auto topo = pci::Topology::scan(*ecam);
  if (!topo) {
    sys::debug::print("pci: topology scan failed: {}", sys::to_string(topo.error()));
    return 1;
  }

  // Program the largest common MaxPayloadSize and Relaxed Ordering across the PCIe tree.
  pci::tune_pcie_tree(*ecam, *topo);
  sys::debug::print("pci: discovered {} device(s) across {} ECAM window(s)", topo->devices().size(),
                    ecam->windows().size());

  sys::CapId ep = si->find_cap("service_ep");
  bool owns_ep = false;
  if (ep.is_null()) {
    auto created = sys::cap::create_endpoint();
    if (!created) {
      sys::debug::print("pci: failed to create endpoint: {}", sys::to_string(created.error()));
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
    sys::debug::print("pci: service init failed: {}", sys::to_string(ok.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  // Publish a badged client cap so untrusted registry clients cannot invoke Op::ReleaseOwner.
  auto public_ep = sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP, sys::CapRights::ClientCall,
                                  PUBLIC_DISCOVERY_BADGE);
  if (!public_ep) {
    sys::debug::print("pci: failed to mint public endpoint: {}\n",
                      sys::to_string(public_ep.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  auto pub = rt::registry::publish("pci", *public_ep, sys::CapRights::ClientCall);
  if (!pub) {
    sys::debug::print("pci: failed to publish service: {}\n", sys::to_string(pub.error()));
    (void)sys::cap::remove(sys::NULL_CAP, *public_ep);
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  (void)sys::cap::remove(sys::NULL_CAP, *public_ep);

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
      sys::debug::print("pci: warning: failed to spawn raw config worker: {}\n",
                        sys::to_string(rw.error()));
    }
  }

  // Second server worker on the discovery/device endpoint prevents head-of-line blocking.
  rt::Thread worker_th{};
  if (auto wk = rt::Thread::spawn(
          "pci-worker", [](void* raw) noexcept { static_cast<pci::PciService*>(raw)->run(); },
          &service)) {
    worker_th = std::move(*wk);
  } else {
    sys::debug::print("pci: warning: failed to spawn worker thread: {}\n",
                      sys::to_string(wk.error()));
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