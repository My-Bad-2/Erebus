// End-to-end integration tests for the userspace ACPI service (user/acpi/).
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "ktest.hpp"
#include "root/fault_monitor.hpp"
#include "root/registry.hpp"
#include "rt/acpi.hpp"
#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "rt/runtime.hpp"
#include "rt/tar.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::testing {
namespace {
class AcpiHarness {
  sys::CapId m_reg_ep{sys::NULL_CAP};
  sys::CapId m_fault_ep{sys::NULL_CAP};
  root::ServiceRegistry* m_registry{nullptr};
  rt::Thread m_reg_thread{};
  rt::Thread m_fault_thread{};
  rt::elf::Spawned m_acpi_proc{};
  sys::CapId m_acpi_ep{sys::NULL_CAP};

 public:
  AcpiHarness() noexcept = default;
  AcpiHarness(const AcpiHarness&) = delete;
  AcpiHarness& operator=(const AcpiHarness&) = delete;

  ~AcpiHarness() noexcept { shutdown(); }

  [[nodiscard]] sys::Result<void> start(const sys::BootInfo& bi) noexcept {
    if (bi.initrd.is_null() || bi.initrd_size == 0 || bi.rsdp_phys == 0 ||
        bi.device_memory.is_null() || bi.io_port.is_null() || bi.irq_control.is_null()) {
      return std::unexpected(sys::Error::NotFound);
    }

    const auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
    if (!mapped) {
      return std::unexpected(mapped.error());
    }

    const std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};
    const auto elf_bytes = rt::tar::find(archive, "acpi.elf");
    if (!elf_bytes) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(elf_bytes.error());
    }

    const auto reg_ep = sys::cap::create_endpoint();
    const auto fault_ep = sys::cap::create_endpoint();
    if (!reg_ep || !fault_ep) {
      (void)sys::mem::unmap(*mapped);
      if (reg_ep) (void)sys::cap::remove(sys::NULL_CAP, *reg_ep);
      if (fault_ep) (void)sys::cap::remove(sys::NULL_CAP, *fault_ep);
      return std::unexpected(sys::Error::OutOfMemory);
    }
    m_reg_ep = *reg_ep;
    m_fault_ep = *fault_ep;

    m_registry = new root::ServiceRegistry{m_reg_ep};
    if (m_registry == nullptr) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto rt_th = rt::Thread::spawn(
        "acpi-test-reg",
        [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); }, m_registry);
    if (!rt_th) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(rt_th.error());
    }
    m_reg_thread = std::move(*rt_th);

    auto ft_th = rt::Thread::spawn(
        "acpi-test-flt",
        [](void* raw) noexcept {
          const auto ep =
              sys::CapId{static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(raw))};
          root::run_fault_monitor(ep);
        },
        reinterpret_cast<void*>(static_cast<std::uintptr_t>(m_fault_ep.raw())));
    if (!ft_th) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(ft_th.error());
    }
    m_fault_thread = std::move(*ft_th);

    auto spawned =
        rt::ProcessBuilder::create("acpi", *elf_bytes).and_then([&](rt::ProcessBuilder&& b) {
          return std::move(b.with_fault_endpoint(m_fault_ep, 1)
                               .with_registry(m_reg_ep,
                                              sys::CapRights::ClientCall | sys::CapRights::Grant, 1)
                               .with_rsdp(bi.rsdp_phys)
                               .grant_cap("device_memory", bi.device_memory)
                               .grant_cap("io_port", bi.io_port)
                               .grant_cap("irq_control", bi.irq_control))
              .spawn();
        });
    (void)sys::mem::unmap(*mapped);

    if (!spawned) {
      return std::unexpected(spawned.error());
    }
    m_acpi_proc = *spawned;

    const auto ep = rt::registry::wait_for(rt::acpi::SERVICE_NAME, m_reg_ep);
    if (!ep) {
      return std::unexpected(ep.error());
    }
    m_acpi_ep = *ep;
    return {};
  }

  [[nodiscard]] rt::acpi::Client client() const noexcept { return rt::acpi::Client{m_acpi_ep}; }
  [[nodiscard]] sys::CapId registry_endpoint() const noexcept { return m_reg_ep; }

  void shutdown() noexcept {
    if (!m_acpi_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_acpi_ep);
      m_acpi_ep = sys::NULL_CAP;
    }

    if (!m_acpi_proc.process.is_null()) {
      const auto pid = sys::proc::id(m_acpi_proc.process);
      (void)sys::proc::exit(0, m_acpi_proc.process);
      if (pid) {
        (void)sys::proc::wait(*pid);
      }
      (void)sys::cap::remove(sys::NULL_CAP, m_acpi_proc.thread);
      (void)sys::cap::remove(sys::NULL_CAP, m_acpi_proc.process);
      m_acpi_proc = {};
    }

    if (!m_reg_ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, m_reg_ep);
      (void)sys::cap::remove(sys::NULL_CAP, m_reg_ep);
      m_reg_ep = sys::NULL_CAP;
    }
    if (!m_fault_ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, m_fault_ep);
      (void)sys::cap::remove(sys::NULL_CAP, m_fault_ep);
      m_fault_ep = sys::NULL_CAP;
    }

    if (m_reg_thread.joinable()) {
      (void)m_reg_thread.join();
    }
    if (m_fault_thread.joinable()) {
      (void)m_fault_thread.join();
    }

    delete m_registry;
    m_registry = nullptr;
  }
};
}  // namespace

KTEST(AcpiService, queries_tables_devices_routes_and_enforces_privilege_boundaries) {
  const auto* bi = rt::boot_info();
  if (bi == nullptr || bi->rsdp_phys == 0 || bi->initrd.is_null()) {
    KTEST_SKIP("no RSDP or initrd on this machine");
  }

  AcpiHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::acpi::Client acpi = harness.client();

  const auto info = acpi.get_info();
  KREQUIRE_OK(info);
  KEXPECT_GE(info->fadt_revision, 1u);

  // Table queries return real FADT and MADT bytes.
  const auto facp = acpi.get_table_chunk("FACP");
  KREQUIRE_OK(facp);
  KEXPECT_GE(facp->total_length, 44u);
  KEXPECT_GT(facp->chunk_length, 0u);
  KEXPECT_EQ(static_cast<char>(facp->data[0]), 'F');
  KEXPECT_EQ(static_cast<char>(facp->data[1]), 'A');
  KEXPECT_EQ(static_cast<char>(facp->data[2]), 'C');
  KEXPECT_EQ(static_cast<char>(facp->data[3]), 'P');

  const auto apic = acpi.read_table("APIC");
  KREQUIRE_OK(apic);
  KEXPECT_GE(apic->size(), 44u);
  KEXPECT_ERROR(acpi.get_table_chunk("XXXX"), sys::Error::NotFound);

  // Namespace device queries.
  const auto dev0 = acpi.list_device(0);
  KREQUIRE_OK(dev0);
  KEXPECT_GT(dev0->path_view().size(), 0u);

  auto root_bridge = acpi.find_device_by_hid("PNP0A08");
  if (!root_bridge) {
    root_bridge = acpi.find_device_by_hid("PNP0A03");
  }
  KREQUIRE_OK(root_bridge);

  // Public badged client must be denied raw eval/power operations.
  KEXPECT_ERROR(acpi.eval_integer("\\_SB_"), sys::Error::AccessDenied);
  KEXPECT_ERROR(acpi.set_power_state(rt::acpi::PowerAction::Shutdown), sys::Error::AccessDenied);

  // Event subscription requires Mint right for per-event badge minting; unsubscription cleans up.
  const auto notif = sys::cap::create_notification();
  KREQUIRE_OK(notif);
  const auto no_mint = sys::cap::copy(sys::NULL_CAP, *notif, sys::NULL_CAP, sys::CapRights::Write);
  KREQUIRE_OK(no_mint);
  KEXPECT_ERROR(acpi.subscribe_events(*no_mint), sys::Error::AccessDenied);
  (void)sys::cap::remove(sys::NULL_CAP, *no_mint);

  KEXPECT_OK(acpi.subscribe_events(*notif));
  KEXPECT_OK(acpi.unsubscribe_events());
  (void)sys::cap::remove(sys::NULL_CAP, *notif);

  // Scalability: subscribe >16 distinct badged clients (past old MAX_SUBSCRIBERS = 16).
  ulib::Vector<sys::CapId> badged_clients{};
  ulib::Vector<sys::CapId> notifs{};
  KREQUIRE(badged_clients.reserve(20));
  KREQUIRE(notifs.reserve(20));
  for (std::uint64_t i = 1; i <= 20; ++i) {
    const auto reg_cap =
        sys::cap::mint(sys::NULL_CAP, harness.registry_endpoint(), sys::NULL_CAP,
                       sys::CapRights::ClientCall | sys::CapRights::Grant, 1000 + i);
    KREQUIRE_OK(reg_cap);
    const auto cli_cap = rt::registry::wait_for(rt::acpi::SERVICE_NAME, *reg_cap);
    (void)sys::cap::remove(sys::NULL_CAP, *reg_cap);
    const auto n = sys::cap::create_notification();
    KREQUIRE_OK(cli_cap);
    KREQUIRE_OK(n);
    KREQUIRE(badged_clients.push_back(*cli_cap));
    KREQUIRE(notifs.push_back(*n));
    KEXPECT_OK(rt::acpi::Client{*cli_cap}.subscribe_events(*n));
  }

  for (std::size_t i = 0; i < badged_clients.size(); ++i) {
    KEXPECT_OK(rt::acpi::Client{badged_clients[i]}.unsubscribe_events());
    (void)sys::cap::remove(sys::NULL_CAP, notifs[i]);
    (void)sys::cap::remove(sys::NULL_CAP, badged_clients[i]);
  }
}
}  // namespace user::testing
