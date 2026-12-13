// End-to-end integration tests for the userspace PCI bus service (user/pci/).
// Boots pci.elf from initrd.tar via ProcessBuilder, connects over ServiceRegistry, and exercises
// discovery, claims, config whitelisting, IOMMU-before-DMA, BAR/MSI-X isolation, and live EDU I/O.
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "ktest.hpp"
#include "root/fault_monitor.hpp"
#include "root/registry.hpp"
#include "rt/pci.hpp"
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
constexpr std::uint16_t EDU_VENDOR = 0x1234;
constexpr std::uint16_t EDU_DEVICE = 0x11E8;

// QEMU EDU MMIO register offsets.
constexpr std::size_t EDU_REG_IDENT = 0x00;
constexpr std::size_t EDU_REG_LIVENESS = 0x04;
constexpr std::size_t EDU_REG_IRQ_RAISE = 0x60;
constexpr std::size_t EDU_REG_IRQ_ACK = 0x64;

// RAII harness that launches ServiceRegistry, FaultMonitor, and pci.elf from initrd.tar,
// and tears everything down cleanly on any exit path.
class PciHarness {
  sys::CapId m_reg_ep{sys::NULL_CAP};
  sys::CapId m_fault_ep{sys::NULL_CAP};
  root::ServiceRegistry* m_registry{nullptr};
  rt::Thread m_reg_thread{};
  rt::Thread m_fault_thread{};
  rt::elf::Spawned m_pci_proc{};
  sys::CapId m_pci_ep{sys::NULL_CAP};
  bool m_ready{false};

 public:
  PciHarness() noexcept = default;
  PciHarness(const PciHarness&) = delete;
  PciHarness& operator=(const PciHarness&) = delete;

  ~PciHarness() noexcept { shutdown(); }

  [[nodiscard]] sys::Result<void> start(const sys::BootInfo& bi) noexcept {
    if (bi.initrd.is_null() || bi.initrd_size == 0 || bi.pci_config_count == 0) {
      return std::unexpected(sys::Error::NotFound);
    }

    const auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
    if (!mapped) {
      return std::unexpected(mapped.error());
    }

    const std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};
    const auto elf_bytes = rt::tar::find(archive, "pci.elf");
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
        "pci-test-reg", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
        m_registry);
    if (!rt_th) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(rt_th.error());
    }
    m_reg_thread = std::move(*rt_th);

    auto ft_th = rt::Thread::spawn(
        "pci-test-flt",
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
        rt::ProcessBuilder::create("pci", *elf_bytes).and_then([&](rt::ProcessBuilder&& b) {
          return std::move(b.with_fault_endpoint(m_fault_ep, 1)
                               .with_registry(m_reg_ep,
                                              sys::CapRights::ClientCall | sys::CapRights::Grant, 1)
                               .grant_cap("iommu", bi.iommu)
                               .grant_cap("irq_control", bi.irq_control)
                               .grant_cap("device_memory", bi.device_memory)
                               .grant_pci_configs(bi))
              .spawn();
        });
    (void)sys::mem::unmap(*mapped);

    if (!spawned) {
      return std::unexpected(spawned.error());
    }
    m_pci_proc = *spawned;

    // Wait until pci.elf finishes ECAM scanning and publishes "pci".
    const auto ep = rt::registry::wait_for("pci", m_reg_ep);
    if (!ep) {
      return std::unexpected(ep.error());
    }
    m_pci_ep = *ep;
    m_ready = true;
    return {};
  }

  [[nodiscard]] rt::pci::Client client() const noexcept { return rt::pci::Client{m_pci_ep}; }

  void shutdown() noexcept {
    if (!m_pci_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_pci_ep);
      m_pci_ep = sys::NULL_CAP;
    }

    if (!m_pci_proc.process.is_null()) {
      const auto pid = sys::proc::id(m_pci_proc.process);
      (void)sys::proc::exit(0, m_pci_proc.process);
      if (pid) {
        (void)sys::proc::wait(*pid);
      }
      (void)sys::cap::remove(sys::NULL_CAP, m_pci_proc.thread);
      (void)sys::cap::remove(sys::NULL_CAP, m_pci_proc.process);
      m_pci_proc = {};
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
    m_ready = false;
  }
};
}  // namespace

KTEST(PciService, discovers_topology_and_enforces_exclusive_claims) {
  const auto* const bi = rt::boot_info();
  if (bi == nullptr || bi->pci_config_count == 0 || bi->initrd.is_null()) {
    KTEST_SKIP("no ECAM or initrd on this machine");
  }

  PciHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::pci::Client pci = harness.client();

  const auto count = pci.count();
  KREQUIRE_OK(count);
  KEXPECT_GT(*count, 0u);
  KEXPECT_ERROR(pci.get(*count), sys::Error::OutOfBounds);

  // Locate the Host Bridge (class 0x06, subclass 0x00).
  const auto found = pci.find(rt::pci::FindReq{.class_code = 0x06, .subclass = 0x00});
  KREQUIRE_OK(found);
  KEXPECT_NE(found->info.vendor_id, 0xFFFFu);
  KEXPECT_EQ(found->info.claimed, 0u);

  // First claim succeeds; second claim on the same BDF is rejected.
  auto handle = pci.claim(found->info.bdf);
  KREQUIRE_OK(handle);
  KEXPECT_ERROR(pci.claim(found->info.bdf), sys::Error::InvalidState);

  // Config read matches DeviceInfo; protected config writes are rejected.
  const auto id_reg = handle->read_config(0x00, 4);
  KREQUIRE_OK(id_reg);
  KEXPECT_EQ(*id_reg & 0xFFFFu, found->info.vendor_id);
  KEXPECT_EQ(*id_reg >> 16, found->info.device_id);
  KEXPECT_ERROR(handle->write_config(0x04, 0, 2), sys::Error::AccessDenied);  // COMMAND
  KEXPECT_ERROR(handle->write_config(0x10, 0, 4), sys::Error::AccessDenied);  // BAR0
  KEXPECT_ERROR(handle->read_config(0x01, 4), sys::Error::InvalidArgument);   // unaligned

  // Release and verify re-claim succeeds.
  handle->release();
  auto reclaimed = pci.claim(found->info.bdf);
  KREQUIRE_OK(reclaimed);
}

KTEST(PciService, enforces_iommu_before_bus_master) {
  const auto* const bi = rt::boot_info();
  if (bi == nullptr || bi->pci_config_count == 0 || bi->initrd.is_null()) {
    KTEST_SKIP("no ECAM or initrd on this machine");
  }
  if (bi->iommu.is_null()) {
    KTEST_SKIP("no IOMMU on this machine");
  }

  PciHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::pci::Client pci = harness.client();

  // Prefer QEMU EDU, or fall back to any non-bridge endpoint.
  auto target = pci.find(rt::pci::FindReq{.vendor_id = EDU_VENDOR, .device_id = EDU_DEVICE});
  if (!target) {
    const auto count = pci.count();
    KREQUIRE_OK(count);
    for (std::uint32_t i = 0; i < *count; ++i) {
      const auto dev = pci.get(i);
      if (dev && (dev->header_type & 0x7Fu) == 0 && dev->class_code != 0x06) {
        target = rt::pci::FindReply{.index = i, .info = *dev};
        break;
      }
    }
  }
  if (!target) {
    KTEST_SKIP("no suitable non-bridge PCI endpoint found");
  }

  auto handle = pci.claim(target->info.bdf);
  KREQUIRE_OK(handle);

  // BusMaster must be refused until an IOMMU DmaDomain is attached.
  KEXPECT_ERROR(handle->enable_bus_master(true), sys::Error::SecurityViolation);

  const auto domain = handle->setup_dma();
  KREQUIRE_OK(domain);

  // Duplicate untagged domain attachment is rejected; BusMaster is now permitted.
  KEXPECT_ERROR(handle->setup_dma(), sys::Error::InvalidState);
  KEXPECT_OK(handle->enable_bus_master(true));
  KEXPECT_OK(handle->enable_bus_master(false));

  (void)sys::cap::remove(sys::NULL_CAP, *domain);
}

KTEST(PciService, drives_edu_mmio_msi_and_live_cpu_migration) {
  const auto* const bi = rt::boot_info();
  if (bi == nullptr || bi->pci_config_count == 0 || bi->initrd.is_null()) {
    KTEST_SKIP("no ECAM or initrd on this machine");
  }

  PciHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::pci::Client pci = harness.client();

  const auto edu = pci.find(rt::pci::FindReq{.vendor_id = EDU_VENDOR, .device_id = EDU_DEVICE});
  if (!edu) {
    KTEST_SKIP("no edu device (-device edu)");
  }

  auto handle = pci.claim(edu->info.bdf);
  KREQUIRE_OK(handle);

  // 1. Scoped BAR0 MMIO read/write (EDU identification & liveness inversion register).
  const auto bar = handle->get_bar(0);
  KREQUIRE_OK(bar);
  KEXPECT_GE(bar->size, 0x100u);

  const auto mapped = sys::dev::mmio_map(bar->mmio);
  KREQUIRE_OK(mapped);
  auto* const regs = static_cast<volatile std::byte*>(*mapped) + bar->offset;

  const auto read32 = [regs](const std::size_t off) noexcept {
    return *reinterpret_cast<const volatile std::uint32_t*>(regs + off);
  };
  const auto write32 = [regs](const std::size_t off, const std::uint32_t val) noexcept {
    *reinterpret_cast<volatile std::uint32_t*>(regs + off) = val;
  };

  KEXPECT_EQ(read32(EDU_REG_IDENT) >> 24, 0x01u);
  constexpr std::uint32_t PROBE = 0x1234'5678u;
  write32(EDU_REG_LIVENESS, PROBE);
  KEXPECT_EQ(read32(EDU_REG_LIVENESS), ~PROBE);

  // 2. Allocate MSI vector via pci.elf, bind to Notification, enable Bus Master (and attach an
  // IOMMU domain first when required), and trigger an interrupt.
  sys::CapId dma_domain = sys::NULL_CAP;
  if (!bi->iommu.is_null()) {
    const auto dom = handle->setup_dma();
    KREQUIRE_OK(dom);
    dma_domain = *dom;
  }
  KREQUIRE_OK(handle->enable_bus_master(true, true));

  const auto notif = sys::cap::create_notification();
  KREQUIRE_OK(notif);
  const auto irq = handle->alloc_msi(0, 1);
  KREQUIRE_OK(irq);
  KREQUIRE_OK(sys::dev::irq_bind(*irq, *notif, 0x1));

  write32(EDU_REG_IRQ_RAISE, 0x1);
  const auto bits = sys::ipc::wait(*notif);
  KREQUIRE_OK(bits);
  KEXPECT_EQ(*bits, 0x1u);
  write32(EDU_REG_IRQ_ACK, 0x1);
  KEXPECT_OK(sys::dev::irq_ack(*irq));

  // 3. Live two-phase CPU migration if a second CPU is online.
  if (sys::thread::cpu_count() >= 2) {
    KREQUIRE_OK(handle->move_irq(0, 1));
    write32(EDU_REG_IRQ_RAISE, 0x2);
    const auto moved_bits = sys::ipc::wait(*notif);
    KREQUIRE_OK(moved_bits);
    KEXPECT_EQ(*moved_bits, 0x1u);
    write32(EDU_REG_IRQ_ACK, 0x2);
    KEXPECT_OK(sys::dev::irq_ack(*irq));
  }

  (void)sys::dev::irq_unbind(*irq);
  (void)sys::cap::remove(sys::NULL_CAP, *irq);
  (void)sys::cap::remove(sys::NULL_CAP, *notif);
  (void)handle->enable_bus_master(false, true);
  if (!dma_domain.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, dma_domain);
  }
  (void)sys::mem::unmap(*mapped);
  (void)sys::cap::remove(sys::NULL_CAP, bar->mmio);
}

KTEST(PciService, rejects_bar_mapping_overlapping_msix_table) {
  const auto* const bi = rt::boot_info();
  if (bi == nullptr || bi->pci_config_count == 0 || bi->initrd.is_null()) {
    KTEST_SKIP("no ECAM or initrd on this machine");
  }

  PciHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::pci::Client pci = harness.client();

  const auto count = pci.count();
  KREQUIRE_OK(count);

  for (std::uint32_t i = 0; i < *count; ++i) {
    const auto dev = pci.get(i);
    if (!dev || dev->msix_vectors == 0) {
      continue;
    }

    auto handle = pci.claim(dev->bdf);
    if (!handle) {
      continue;
    }

    // Walk standard caps via read_config to find MSI-X cap (0x11) and its table BIR/offset.
    const auto cap_ptr = handle->read_config(0x34, 1);
    KREQUIRE_OK(cap_ptr);
    std::uint16_t off = static_cast<std::uint16_t>(*cap_ptr & 0xFCu);
    for (int hop = 0; hop < 48 && off >= 0x40; ++hop) {
      const auto hdr = handle->read_config(off, 2);
      if (!hdr) break;
      if ((*hdr & 0xFFu) == 0x11u) {
        const auto tbl = handle->read_config(static_cast<std::uint16_t>(off + 4), 4);
        KREQUIRE_OK(tbl);
        const auto bir = static_cast<std::uint8_t>(*tbl & 0x7u);
        const std::uint32_t tbl_off = *tbl & ~0x7u;
        KEXPECT_ERROR(handle->get_bar(bir, tbl_off, 16), sys::Error::SecurityViolation);
        return;
      }
      off = static_cast<std::uint16_t>((*hdr >> 8) & 0xFCu);
    }
  }

  KTEST_SKIP("no MSI-X capable PCI device on this machine");
}

KTEST(PciService, isolates_raw_config_bridges_and_supports_cap_lookup_and_irq_release) {
  const auto* const bi = rt::boot_info();
  if (bi == nullptr || bi->pci_config_count == 0 || bi->initrd.is_null()) {
    KTEST_SKIP("no ECAM or initrd on this machine");
  }

  PciHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::pci::Client pci = harness.client();

  // Public badged discovery endpoint must reject raw config access.
  KEXPECT_ERROR(pci.raw_config_read(0, 0, 0, 0, 0, 4), sys::Error::AccessDenied);

  const auto count = pci.count();
  KREQUIRE_OK(count);

  // Type 1 bridges cannot be claimed by unprivileged clients; Host Bridge rejects DMA/PM/Reset.
  for (std::uint32_t i = 0; i < *count; ++i) {
    const auto dev = pci.get(i);
    if (!dev) {
      continue;
    }
    if ((dev->header_type & 0x7Fu) == 1) {
      KEXPECT_ERROR(pci.claim(dev->bdf), sys::Error::AccessDenied);
    }
  }

  const auto hb = pci.find(rt::pci::FindReq{.class_code = 0x06, .subclass = 0x00});
  KREQUIRE_OK(hb);
  auto hb_handle = pci.claim(hb->info.bdf);
  KREQUIRE_OK(hb_handle);
  KEXPECT_ERROR(hb_handle->enable_bus_master(true), sys::Error::AccessDenied);
  KEXPECT_ERROR(hb_handle->set_power(0), sys::Error::AccessDenied);
  KEXPECT_ERROR(hb_handle->reset_flr(), sys::Error::AccessDenied);
  KEXPECT_OK(hb_handle->release_irqs());

  // Verify Op::FindCap and Op::ReleaseIrqs re-allocation on EDU if present.
  const auto edu = pci.find(rt::pci::FindReq{.vendor_id = EDU_VENDOR, .device_id = EDU_DEVICE});
  if (edu) {
    hb_handle->release();
    auto handle = pci.claim(edu->info.bdf);
    KREQUIRE_OK(handle);
    const auto msi_cap = handle->find_cap(0x05, false);
    KREQUIRE_OK(msi_cap);
    KEXPECT_EQ(msi_cap->present, 1u);
    KEXPECT_GE(msi_cap->offset, 0x40u);

    const auto irq1 = handle->alloc_msi(0, 1);
    KREQUIRE_OK(irq1);
    (void)sys::cap::remove(sys::NULL_CAP, *irq1);
    KEXPECT_OK(handle->release_irqs());

    const auto irq2 = handle->alloc_msi(0, 1);
    KREQUIRE_OK(irq2);
    (void)sys::cap::remove(sys::NULL_CAP, *irq2);
  }
}
}  // namespace user::testing