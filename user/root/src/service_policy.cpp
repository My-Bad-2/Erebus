#include "root/service_policy.hpp"

#include <string.h>

#include <new>

#include "root/cap_util.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
ServiceContext::~ServiceContext() noexcept {
  drop_ephemeral();

  while (LaunchedName* const node = m_launched.first()) {
    m_launched.erase(*node);
    delete node;
  }
}

sys::Result<void> ServiceContext::init(const sys::BootInfo& bi) noexcept {
  if (bi.pci_config_count > 0 && m_pci_raw_ep.is_null()) {
    const auto raw = sys::cap::create_endpoint();
    if (!raw) [[unlikely]] {
      return std::unexpected(raw.error());
    }

    m_pci_raw_ep = *raw;
  }

  return {};
}

bool ServiceContext::was_launched(std::string_view name) const noexcept {
  const LaunchedName* found = m_launched.lower_bound(
      name,
      [](const LaunchedName& item, std::string_view key) noexcept { return item.view() < key; });
  return found != nullptr && found->view() == name;
}

void ServiceContext::record_launched(std::string_view name) noexcept {
  if (name.empty() || name.size() > rt::registry::MAX_SERVICE_NAME || was_launched(name)) {
    return;
  }

  auto* const node = new (std::nothrow_t{}) LaunchedName{};
  if (node == nullptr) [[unlikely]] {
    return;
  }

  ulib::memcpy(node->buf.data(), name.data(), name.size());
  node->len = name.size();
  m_launched.insert(*node);
}

void ServiceContext::drop_ephemeral() noexcept { close_cap(m_pci_raw_ep); }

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
        .grant_cap("raw_ep", ctx.pci_raw_ep(), sys::CapRights::ServerEndpoint);
  } else if (name == "acpi") {
    builder.with_rsdp(bi.rsdp_phys)
        .grant_cap("device_memory", bi.device_memory)
        .grant_cap("io_port", bi.io_port)
        .grant_cap("irq_control", bi.irq_control)
        .grant_cap("pci_raw", ctx.pci_raw_ep(), sys::CapRights::ClientCall);
  } else if (name == "fb") {
    builder.with_framebuffer(bi);
  }
}
}  // namespace user::root
