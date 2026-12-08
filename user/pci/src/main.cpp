#include "ecam.hpp"
#include "power.hpp"
#include "rt/startup.hpp"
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

  auto ep = sys::cap::create_endpoint();
  if (!ep) {
    sys::debug::print("pci: failed to create endpoint: {}", sys::to_string(ep.error()));
    return 1;
  }

  pci::PciService service{
      *ecam,
      *topo,
      *ep,
      si->find_cap("iommu"),
      si->find_cap("irq_control"),
      si->find_cap("device_memory"),
  };

  auto ok = service.init();
  if (!ok) {
    sys::debug::print("pci: service init failed: {}", sys::to_string(ok.error()));
    (void)sys::cap::remove(sys::NULL_CAP, *ep);
    return 1;
  }

  // Hand the unbadged supervisor cap privately to root_task (for Op::ReleaseOwner on child exit).
  const sys::CapId sup = si->find_cap("supervisor");
  if (!sup.is_null()) {
    const sys::CapTransfer admin_cap{
        .src_cap = *ep,
        .rights_mask = sys::CapRights::ClientCall,
    };

    constexpr rt::pci::CountReply reply{.count = 0};
    (void)rt::rpc::send(sup, 0, reply, std::span{&admin_cap, 1});
  }

  // Publish a badged client cap so untrusted clients can never invoke Op::ReleaseOwner.
  auto public_ep = sys::cap::mint(sys::NULL_CAP, *ep, sys::NULL_CAP, sys::CapRights::ClientCall,
                                  PUBLIC_DISCOVERY_BADGE);
  if (!public_ep) {
    sys::debug::print("pci: failed to mint public endpoint: {}\n",
                      sys::to_string(public_ep.error()));
    (void)sys::cap::remove(sys::NULL_CAP, *ep);
    return 1;
  }

  auto pub = rt::registry::publish("pci", *public_ep, sys::CapRights::ClientCall);
  if (!pub) {
    sys::debug::print("pci: failed to publish service: {}\n", sys::to_string(pub.error()));
    (void)sys::cap::remove(sys::NULL_CAP, *public_ep);
    (void)sys::cap::remove(sys::NULL_CAP, *ep);
    return 1;
  }

  (void)sys::cap::remove(sys::NULL_CAP, *public_ep);

  service.run();

  (void)rt::registry::unpublish("pci");
  (void)sys::cap::remove(sys::NULL_CAP, *ep);
  return 0;
}
}  // namespace user