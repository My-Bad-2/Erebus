#include "service_policy.hpp"

#include <utility>

#include "cap_util.hpp"
#include "rt/fb.hpp"
#include "rt/pci.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
void TrackedService::close() noexcept {
  close_cap(ep);
  pid = 0;
}

ServiceContext::ServiceContext(ServiceContext&& other) noexcept
    : tracked(other.tracked),
      pci_raw_ep(std::exchange(other.pci_raw_ep, sys::NULL_CAP)),
      acpi_ep(std::exchange(other.acpi_ep, sys::NULL_CAP)),
      acpi_seen(other.acpi_seen) {
  for (TrackedService& svc : other.tracked) {
    svc.ep = sys::NULL_CAP;
    svc.pid = 0;
  }
}

ServiceContext& ServiceContext::operator=(ServiceContext&& other) noexcept {
  if (this != &other) {
    drop_ephemeral();
    for (TrackedService& svc : tracked) {
      svc.close();
    }

    tracked = other.tracked;
    pci_raw_ep = std::exchange(other.pci_raw_ep, sys::NULL_CAP);
    acpi_ep = std::exchange(other.acpi_ep, sys::NULL_CAP);
    acpi_seen = other.acpi_seen;

    for (TrackedService& svc : other.tracked) {
      svc.ep = sys::NULL_CAP;
      svc.pid = 0;
    }
  }

  return *this;
}

ServiceContext::~ServiceContext() noexcept {
  drop_ephemeral();
  for (TrackedService& svc : tracked) {
    svc.close();
  }
}

sys::Result<ServiceContext> ServiceContext::create(const sys::BootInfo& bi) noexcept {
  ServiceContext ctx{};

  const auto pci_ep = sys::cap::create_endpoint();
  if (!pci_ep) [[unlikely]] {
    return std::unexpected(pci_ep.error());
  }

  sys::CapId fb_ep = sys::NULL_CAP;
  if (bi.has_framebuffer()) {
    const auto fb = sys::cap::create_endpoint();
    if (!fb) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *pci_ep);
      return std::unexpected(fb.error());
    }

    fb_ep = *fb;
  }

  ctx.tracked = {{
      {
          .name = "pci",
          .ep = *pci_ep,
          .release_owner =
              [](sys::CapId ep, std::uint64_t badge) noexcept {
                (void)rt::pci::Client{ep}.release_owner(badge);
              },
      },
      {
          .name = "fb",
          .ep = fb_ep,
          .release_owner =
              [](sys::CapId ep, std::uint64_t badge) noexcept {
                (void)rt::fb::Client{ep}.release_owner(badge);
              },
      },
  }};

  const auto pci_raw = sys::cap::create_endpoint();
  if (!pci_raw) [[unlikely]] {
    return std::unexpected(pci_raw.error());
  }

  ctx.pci_raw_ep = *pci_raw;

  const auto acpi = sys::cap::create_endpoint();
  if (!acpi) [[unlikely]] {
    return std::unexpected(acpi.error());
  }

  ctx.acpi_ep = *acpi;

  return ctx;
}

TrackedService* ServiceContext::find_tracked(std::string_view name) noexcept {
  for (TrackedService& svc : tracked) {
    if (svc.name == name) {
      return &svc;
    }
  }

  return nullptr;
}

void ServiceContext::drop_ephemeral() noexcept {
  close_cap(pci_raw_ep);
  close_cap(acpi_ep);
}

void ServiceContext::drop_unlaunched() noexcept {
  for (TrackedService& svc : tracked) {
    if (svc.pid == 0) {
      svc.close();
    }
  }
}

void configure_child_caps(rt::ProcessBuilder& builder, std::string_view name, std::uint64_t badge,
                          const sys::BootInfo& bi, const Supervisors& sup,
                          const ServiceContext& ctx) noexcept {
  constexpr auto CLIENT_GRANT = sys::CapRights::ClientCall | sys::CapRights::Grant;

  builder.with_fault_endpoint(sup.fault_ep, badge)
      .with_registry(sup.registry_ep, CLIENT_GRANT, badge);

  if (name == "pci") {
    builder.grant_cap("iommu", bi.iommu)
        .grant_cap("irq_control", bi.irq_control)
        .grant_cap("device_memory", bi.device_memory)
        .grant_pci_configs(bi)
        .grant_cap("raw_ep", ctx.pci_raw_ep, sys::CapRights::ServerEndpoint);
  } else if (name == "acpi") {
    builder.with_rsdp(bi.rsdp_phys)
        .grant_cap("device_memory", bi.device_memory)
        .grant_cap("io_port", bi.io_port)
        .grant_cap("irq_control", bi.irq_control)
        .grant_cap("service_ep", ctx.acpi_ep, sys::CapRights::ServerEndpoint)
        .grant_cap("pci_raw", ctx.pci_raw_ep, sys::CapRights::ClientCall);
  } else if (name == "fb") {
    builder.with_framebuffer(bi);
  }

  // Grant each tracked service its server endpoint, and every other child a per-child badged
  // client endpoint so ReleaseOwner revokes its claims on exit.
  for (const TrackedService& svc : ctx.tracked) {
    if (svc.ep.is_null()) {
      continue;
    }

    if (name == svc.name) {
      builder.grant_cap("service_ep", svc.ep, sys::CapRights::ServerEndpoint);
    } else {
      builder.grant_cap(svc.name, svc.ep, CLIENT_GRANT, badge);
    }
  }
}
}  // namespace user::root
