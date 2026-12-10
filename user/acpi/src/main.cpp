#include <uacpi/event.h>
#include <uacpi/status.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include "osal.hpp"
#include "pci_bridge.hpp"
#include "rt/acpi.hpp"
#include "rt/startup.hpp"
#include "service.hpp"
#include "sys/syscalls.hpp"

namespace user {
namespace {
constexpr std::uint64_t PUBLIC_ACPI_BADGE = 1;
}  // namespace

int main() noexcept {
  const rt::StartupInfo* info = rt::startup_info();
  if (info == nullptr) {
    sys::debug::print("acpi: missing or invalid StartupInfo.");
    return 1;
  }

  const auto res = acpi::osal::init(*info);
  if (!res) {
    sys::debug::print("acpi: osal init failed: {}.", sys::to_string(res.error()));
    return 1;
  }

  struct OsalGuard {
    acpi::PciBridge bridge{};
    bool active{true};

    OsalGuard() noexcept { acpi::osal::set_pci_ops(bridge.ops()); }
    ~OsalGuard() noexcept {
      if (active) {
        acpi::osal::set_pci_ops({});
        acpi::osal::shutdown();
      }
    }
  } osal_guard{};

  struct UacpiResetGuard {
    bool initialized{false};

    ~UacpiResetGuard() noexcept {
      if (initialized) {
        uacpi_state_reset();
      }
    }
  } uacpi_guard{};

  uacpi_status st = uacpi_initialize(0);
  if (uacpi_unlikely_error(st)) {
    sys::debug::print("acpi: uacpi_initialize failed: {}.", uacpi_status_to_string(st));
    return 1;
  }

  uacpi_guard.initialized = true;

  st = uacpi_namespace_load();
  if (uacpi_unlikely_error(st)) {
    sys::debug::print("acpi: uacpi_namespace_load failed: {}.", uacpi_status_to_string(st));
    return 1;
  }

  st = uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
  if (uacpi_unlikely_error(st)) {
    sys::debug::print("acpi: uacpi_set_interrupt_model failed: {}.", uacpi_status_to_string(st));
    return 1;
  }

  st = uacpi_namespace_initialize();
  if (uacpi_unlikely_error(st)) {
    sys::debug::print("acpi: uacpi_namespace_initialize failed: {}.", uacpi_status_to_string(st));
    return 1;
  }

  st = uacpi_finalize_gpe_initialization();
  if (uacpi_unlikely_error(st)) {
    sys::debug::print("acpi: uacpi_finalize_gpe_initialization failed: {}.",
                      uacpi_status_to_string(st));
    return 1;
  }

  sys::CapId ep = info->find_cap("service_ep");
  bool owns_ep = false;
  if (ep.is_null()) {
    const auto created = sys::cap::create_endpoint();
    if (!created) {
      sys::debug::print("acpi: failed to create service endpoint: {}.",
                        sys::to_string(created.error()));
      return 1;
    }

    ep = *created;
    owns_ep = true;
  }

  // Publish a badged client cap (with Grant for SubscribeEvents) so unprivileged registry
  // callers cannot invoke power/eval ops.
  const auto public_ep =
      sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP,
                     sys::CapRights::ClientCall | sys::CapRights::Grant, PUBLIC_ACPI_BADGE);
  if (!public_ep) {
    sys::debug::print("acpi: failed to mint public endpoint: {}.",
                      sys::to_string(public_ep.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  const auto pub = rt::registry::publish(rt::acpi::SERVICE_NAME, *public_ep,
                                         sys::CapRights::ClientCall | sys::CapRights::Grant);
  (void)sys::cap::remove(sys::NULL_CAP, *public_ep);
  if (!pub) {
    sys::debug::print("acpi: failed to publish service: {}\n", sys::to_string(pub.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  {
    acpi::AcpiService service{};
    service.install_event_handlers();

    sys::debug::print("acpi: service online (RSDP {:#x}).", info->rsdp_phys);

    rt::rpc::Server server{ep};
    (void)server.run([&](const rt::rpc::Reader& req) noexcept { return service.handle(req); });
  }

  (void)rt::registry::unpublish(rt::acpi::SERVICE_NAME);
  (void)sys::cap::revoke(sys::NULL_CAP, ep);
  if (owns_ep) {
    (void)sys::cap::remove(sys::NULL_CAP, ep);
  }

  return 0;
}
}  // namespace user