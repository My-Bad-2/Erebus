#include "pci/service.hpp"

#include <cstddef>
#include <cstdint>
#include <erebus/pci_regs.hpp>
#include <new>
#include <span>

#include "pci/power.hpp"
#include "pci/regs.hpp"
#include "pci/sriov.hpp"
#include "rt/log.hpp"
#include "sys/syscalls.hpp"

namespace user::pci {
namespace {
[[nodiscard]] bool is_active_boot_display(const EcamSpace& ecam,
                                          const DeviceDescriptor& dev) noexcept {
  if (dev.kind() != HeaderKind::Endpoint || dev.class_code != erebus::pci::CLASS_DISPLAY) {
    return false;
  }

  const auto cmd_raw = ecam.read<std::uint16_t>(dev.bdf, reg::COMMAND);
  return cmd_raw && CommandReg{*cmd_raw}.get_memory_space();
}
}  // namespace

PciService::PciService(const EcamSpace& ecam, const Topology& topo, sys::CapId endpoint,
                       sys::CapId raw_endpoint, sys::CapId iommu, sys::CapId irq_control,
                       sys::CapId device_memory) noexcept
    : m_ecam(ecam),
      m_topo(topo),
      m_endpoint(endpoint),
      m_raw_endpoint(raw_endpoint),
      m_iommu(iommu),
      m_irq_control(irq_control),
      m_device_memory(device_memory) {}

PciService::~PciService() noexcept {
  for (std::size_t i = 0; i < m_slots.size(); ++i) {
    Slot* slot = m_slots[i];
    if (slot != nullptr) {
      rt::LockGuard guard{slot->lock};
      if (slot->claimed.load(std::memory_order_relaxed)) {
        release_slot_locked(i, *slot);
      }

      delete slot;
      m_slots[i] = nullptr;
    }
  }
}

sys::Result<void> PciService::init() noexcept {
  const std::size_t count = m_topo.devices().size();
  if (!m_slots.reserve(count)) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  const auto devs = m_topo.devices();
  for (std::size_t i = 0; i < count; ++i) {
    Slot* slot = new (std::nothrow_t{}) Slot{};
    if (slot == nullptr || !m_slots.push_back(slot)) [[unlikely]] {
      delete slot;
      for (Slot* s : m_slots.view()) {
        delete s;
      }

      m_slots.clear();
      return std::unexpected(sys::Error::OutOfMemory);
    }

    if (is_active_boot_display(m_ecam, devs[i])) {
      slot->boot_display = true;
      rt::log::info("protecting active boot display {:04x}:{:02x}:{:02x}.{}", devs[i].bdf.segment,
                    devs[i].bdf.bus, devs[i].bdf.device, devs[i].bdf.function);
    }
  }

  return {};
}

rt::pci::DeviceInfo PciService::describe(std::size_t idx) const noexcept {
  const DeviceDescriptor& d = m_topo.devices()[idx];
  rt::pci::DeviceInfo out{
      .bdf = d.bdf.packed(),
      .segment = d.bdf.segment,
      .bus = d.bdf.bus,
      .device = d.bdf.device,
      .function = d.bdf.function,
      .header_type = d.header_type,
      .vendor_id = d.vendor_id,
      .device_id = d.device_id,
      .subsystem_vendor_id = d.subsystem_vendor_id,
      .subsystem_id = d.subsystem_id,
      .class_code = d.class_code,
      .subclass = d.subclass,
      .prog_if = d.prog_if,
      .revision_id = d.revision_id,
      .interrupt_pin = d.interrupt_pin,
      .interrupt_line = d.interrupt_line,
      .msix_vectors = d.caps.msix.table_size,
      .msi_vectors = d.caps.msi.max_vectors,
      .flr_capable = d.caps.pcie.flr_capable ? std::uint8_t{1} : std::uint8_t{0},
      .ats_capable = d.caps.ats.present() ? std::uint8_t{1} : std::uint8_t{0},
      .pasid_width = d.caps.pasid.max_pasid_width,
      .vendor_cap_count = static_cast<std::uint8_t>(d.caps.vendor_caps.size()),
      .claimed =
          (m_slots[idx]->claimed.load(std::memory_order_acquire) || m_slots[idx]->boot_display)
              ? std::uint8_t{1}
              : std::uint8_t{0},
  };

  for (std::size_t i = 0; i < MAX_BARS; ++i) {
    const BarInfo& b = d.bars.bars[i];
    out.bars[i] = rt::pci::BarDesc{
        .base = b.base,
        .size = b.size,
        .present = b.present ? std::uint8_t{1} : std::uint8_t{0},
        .is_io = b.is_io ? std::uint8_t{1} : std::uint8_t{0},
        .is_64bit = b.is_64bit ? std::uint8_t{1} : std::uint8_t{0},
        .prefetchable = b.prefetchable ? std::uint8_t{1} : std::uint8_t{0},
    };
  }

  return out;
}

bool PciService::is_write_allowed(const DeviceDescriptor& dev, std::uint16_t offset,
                                  std::uint8_t width) const noexcept {
  if (offset == reg::CACHE_LINE_SIZE && width == 1) {
    return true;
  }

  // Allow driver writes inside its own 0x09 Vendor-Specific capability payloads after the 3-byte
  // standard header (id, next, length), except VirtIO PCI_CFG (cfg_type == 5) indirect window.
  constexpr std::uint16_t VIRTIO_VENDOR_ID = 0x1AF4;
  constexpr std::uint8_t VIRTIO_PCI_CAP_PCI_CFG = 5;

  for (const VendorCap& vc : dev.caps.vendor_caps.view()) {
    if (vc.length >= 4 && offset >= static_cast<std::uint16_t>(vc.offset + 3) &&
        std::uint32_t{offset} + width <= std::uint32_t{vc.offset} + vc.length) {
      if (dev.vendor_id == VIRTIO_VENDOR_ID) {
        const auto cfg_type = m_ecam.read<std::uint8_t>(dev.bdf, vc.offset + 3);
        if (cfg_type && *cfg_type == VIRTIO_PCI_CAP_PCI_CFG) {
          return false;
        }
      }

      return true;
    }
  }

  return false;
}

void PciService::release_slot_locked(std::size_t idx, Slot& slot) const noexcept {
  const DeviceDescriptor& dev = m_topo.devices()[idx];

  // Quiesce DMA and interrupts.
  (void)m_ecam.modify<std::uint16_t>(dev.bdf, reg::COMMAND, [](std::uint16_t raw) {
    return CommandReg{raw}.without_bus_master().with_interrupt_disable().raw();
  });

  slot.irq.release_all(m_ecam, dev.bdf, dev.caps);

  // Reset function (FLR with SBR fallback) to quiesce in-flight DMA before detaching IOMMU.
  (void)reset_device(m_ecam, m_topo, dev);

  // Detach IOMMU domains and revoke all derived BAR/domain capabilities.
  slot.iommu.detach_all(m_ecam, m_iommu, dev.bdf, dev.caps);
  slot.bars.revoke_all();

  slot.owner_badge = 0;
  slot.claimed.store(false, std::memory_order_release);
  slot.generation.fetch_add(1, std::memory_order_release);
}

rt::rpc::Reply PciService::handle_raw_config(const rt::rpc::Request& req) const noexcept {
  using namespace rt::pci;
  req.release_caps(0);

  switch (static_cast<Op>(req.label())) {
    case Op::RawConfigRead: {
      const auto args = req.read<RawConfigReq>();
      if (!args || args->device >= 32 || args->function >= 8 ||
          (args->width != 1 && args->width != 2 && args->width != 4) ||
          args->offset > CONFIG_SPACE_BYTES - args->width ||
          !ulib::maths::is_aligned(args->offset, args->width)) {
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      const Bdf bdf{
          .segment = args->segment,
          .bus = args->bus,
          .device = args->device,
          .function = args->function,
      };

      std::uint32_t val;
      if (args->width == 1) {
        auto res = m_ecam.read<std::uint8_t>(bdf, args->offset);
        if (!res) {
          return rt::rpc::Reply::error(res.error());
        }

        val = *res;
      } else if (args->width == 2) {
        auto res = m_ecam.read<std::uint16_t>(bdf, args->offset);
        if (!res) {
          return rt::rpc::Reply::error(res.error());
        }

        val = *res;
      } else {
        auto res = m_ecam.read<std::uint32_t>(bdf, args->offset);
        if (!res) {
          return rt::rpc::Reply::error(res.error());
        }

        val = *res;
      }

      return rt::rpc::Reply::ok(ValueReply{.value = val});
    }

    case Op::RawConfigWrite: {
      const auto args = req.read<RawConfigReq>();
      if (!args || args->device >= 32 || args->function >= 8 ||
          (args->width != 1 && args->width != 2 && args->width != 4) ||
          args->offset > CONFIG_SPACE_BYTES - args->width ||
          !ulib::maths::is_aligned(args->offset, args->width)) {
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      const Bdf bdf{
          .segment = args->segment,
          .bus = args->bus,
          .device = args->device,
          .function = args->function,
      };

      sys::Result<void> res;
      if (args->width == 1) {
        res = m_ecam.write<std::uint8_t>(bdf, args->offset, static_cast<std::uint8_t>(args->value));
      } else if (args->width == 2) {
        res =
            m_ecam.write<std::uint16_t>(bdf, args->offset, static_cast<std::uint16_t>(args->value));
      } else {
        res = m_ecam.write<std::uint32_t>(bdf, args->offset, args->value);
      }

      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    default:
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }
}

rt::rpc::Reply PciService::handle_discovery(const rt::rpc::Request& req) noexcept {
  using namespace rt::pci;
  req.release_caps(0);

  switch (static_cast<Op>(req.label())) {
    case Op::Count: {
      const CountReply reply{.count = static_cast<std::uint32_t>(m_slots.size())};
      return rt::rpc::Reply::ok(reply);
    }

    case Op::GetByIndex: {
      const auto args = req.read<IndexReq>();
      if (!args || args->index >= m_slots.size()) {
        return rt::rpc::Reply::error(sys::Error::OutOfBounds);
      }

      return rt::rpc::Reply::ok(describe(args->index));
    }

    case Op::Find: {
      auto args = req.read<FindReq>();
      if (!args) {
        return rt::rpc::Reply::error(args.error());
      }

      const DeviceFilter filter{
          .vendor_id = args->vendor_id,
          .device_id = args->device_id,
          .class_code = args->class_code,
          .subclass = args->subclass,
          .prog_if = args->prog_if,
      };

      const auto devs = m_topo.devices();
      for (std::size_t i = args->start_index; i < devs.size(); ++i) {
        if (filter.matches(devs[i])) {
          const FindReply reply{.index = static_cast<std::uint32_t>(i), .info = describe(i)};
          return rt::rpc::Reply::ok(reply);
        }
      }

      return rt::rpc::Reply::error(sys::Error::NotFound);
    }

    case Op::Claim: {
      auto args = req.read<BdfReq>();
      if (!args) {
        return rt::rpc::Reply::error(args.error());
      }

      const auto devs = m_topo.devices();
      for (std::size_t i = 0; i < devs.size(); ++i) {
        if (devs[i].bdf.packed() != args->bdf) {
          continue;
        }

        // Only Type 0 endpoints may be claimed by userspace drivers; bridges belong to bus/root.
        if (devs[i].kind() != HeaderKind::Endpoint) {
          return rt::rpc::Reply::error(sys::Error::AccessDenied);
        }

        Slot& slot = *m_slots[i];
        rt::LockGuard guard{slot.lock};
        if (slot.boot_display) {
          return rt::rpc::Reply::error(sys::Error::AccessDenied);
        }

        if (slot.claimed.load(std::memory_order_relaxed)) {
          return rt::rpc::Reply::error(sys::Error::InvalidState);
        }

        // Bring to D0 and clear stale AER status before handing off.
        (void)set_power_state(m_ecam, devs[i].bdf, devs[i].caps, PowerState::D0);
        clear_aer_errors(m_ecam, devs[i].bdf, devs[i].caps);

        slot.owner_badge = req.badge();
        slot.claimed.store(true, std::memory_order_release);
        const std::uint64_t badge = make_badge(i, slot.generation.load(std::memory_order_relaxed));
        return rt::rpc::Reply::ok_cap(m_endpoint, sys::CapRights::ClientCall, badge);
      }

      return rt::rpc::Reply::error(sys::Error::NotFound);
    }

    case Op::ReleaseOwner: {
      if (req.badge() != 0) {
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      const auto args = req.read<rt::rpc::OwnerReq>();
      if (!args || args->owner_badge == 0) {
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      for (std::size_t i = 0; i < m_slots.size(); ++i) {
        Slot* slot = m_slots[i];
        if (!slot->claimed.load(std::memory_order_acquire)) {
          continue;
        }

        rt::LockGuard guard{slot->lock};
        if (slot->claimed.load(std::memory_order_relaxed) &&
            slot->owner_badge == args->owner_badge) {
          release_slot_locked(i, *slot);
        }
      }

      return rt::rpc::Reply::ok();
    }

    case Op::RawConfigRead:
    case Op::RawConfigWrite:
      // Unprivileged public discovery clients must never touch raw PCI config space; root/acpi
      // use the dedicated raw endpoint (or badge 0 supervisor).
      if (req.badge() != 0) {
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }
      return handle_raw_config(req);

    default:
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }
}

rt::rpc::Reply PciService::handle_device(std::size_t idx, std::uint32_t expected_gen,
                                         const rt::rpc::Request& req) noexcept {
  using namespace rt::pci;
  req.release_caps(0);

  const DeviceDescriptor& dev = m_topo.devices()[idx];
  Slot& slot = *m_slots[idx];
  const bool is_host_bridge = (dev.class_code == 0x06 && dev.subclass == 0x00);

  slot.lock.lock();
  if (!slot.claimed.load(std::memory_order_relaxed) ||
      slot.generation.load(std::memory_order_relaxed) != expected_gen) {
    slot.lock.unlock();
    return rt::rpc::Reply::error(sys::Error::AccessDenied);
  }

  switch (static_cast<Op>(req.label())) {
    case Op::Release:
      release_slot_locked(idx, slot);
      slot.lock.unlock();
      return rt::rpc::Reply::ok();

    case Op::GetBar: {
      auto args = req.read<BarReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      const auto phys_range = DeviceBarRegions::requested_phys_pages(
          dev.bars, args->bar_index, args->sub_offset, args->sub_length);
      if (!phys_range) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(phys_range.error());
      }

      if (m_topo.bar_page_overlaps_other(dev.bdf, phys_range->start, phys_range->end)) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::SecurityViolation);
      }

      const auto bar = slot.bars.acquire(m_device_memory, dev.bars, dev.caps.msix, args->bar_index,
                                         args->sub_offset, args->sub_length, args->want_wc != 0);
      slot.lock.unlock();
      if (!bar) {
        return rt::rpc::Reply::error(bar.error());
      }

      const sys::CapTransfer xfer{
          .src_cap = bar->mmio,
          .rights_mask = sys::CapRights::ReadWrite,
          .move = 1,
      };

      const BarReply reply{
          .offset = bar->offset,
          .size = bar->size,
          .write_combining = bar->write_combining ? std::uint8_t{1} : std::uint8_t{0},
      };

      return rt::rpc::Reply::ok(reply, std::span{&xfer, 1});
    }

    case Op::SetupDma: {
      if (is_host_bridge) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      auto args = req.read<DomainReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      const DomainRequest dreq{
          .first_stage = args->first_stage != 0,
          .enable_ats = args->enable_ats != 0,
          .pasid = args->pasid,
          .pasid_exec = args->pasid_exec != 0,
          .pasid_priv = args->pasid_priv != 0,
          .nested = args->nested != 0,
          .first_stage_root = args->first_stage_root,
          .gcr3_levels = args->gcr3_levels,
          .untagged_first_stage = args->untagged_first_stage != 0,
      };

      auto dom = slot.iommu.attach(m_ecam, m_iommu, dev.bdf, dev.caps, dreq);
      slot.lock.unlock();
      if (!dom) {
        return rt::rpc::Reply::error(dom.error());
      }

      const sys::CapTransfer xfer{
          .src_cap = *dom,
          .rights_mask = sys::CapRights::ReadWrite | sys::CapRights::Manage,
          .move = 1,
      };

      constexpr CountReply reply{.count = 0};
      return rt::rpc::Reply::ok(reply, std::span{&xfer, 1});
    }

    case Op::EnableBusMaster: {
      if (is_host_bridge) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      const auto args = req.read<BusMasterReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      // Enforce IOMMU-before-DMA whenever an IOMMU is active.
      if (args->enable_bus_master != 0 && !m_iommu.is_null() && !slot.iommu.has_attachments()) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::SecurityViolation);
      }

      auto res = m_ecam.modify<std::uint16_t>(dev.bdf, reg::COMMAND, [&](std::uint16_t raw) {
        CommandReg cmd{raw};
        cmd = args->enable_bus_master ? cmd.with_bus_master() : cmd.without_bus_master();
        cmd = args->enable_memory_space ? cmd.with_memory_space() : cmd.without_memory_space();
        return cmd.raw();
      });
      slot.lock.unlock();

      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::AllocMsix: {
      auto args = req.read<MsixReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      auto irq = slot.irq.alloc_msix(m_ecam, dev.bdf, m_irq_control, m_device_memory, dev.bars,
                                     dev.caps, args->vector_index, args->target_cpu);
      slot.lock.unlock();
      if (!irq) {
        return rt::rpc::Reply::error(irq.error());
      }

      const sys::CapTransfer xfer{
          .src_cap = *irq,
          .rights_mask = sys::CapRights::Read | sys::CapRights::Manage,
          .move = 1,
      };

      constexpr CountReply reply{.count = 0};
      return rt::rpc::Reply::ok(reply, std::span{&xfer, 1});
    }

    case Op::AllocMsi: {
      auto args = req.read<MsiReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      auto irq = slot.irq.alloc_msi(m_ecam, dev.bdf, m_irq_control, dev.caps, args->target_cpu,
                                    args->count);
      slot.lock.unlock();
      if (!irq) {
        return rt::rpc::Reply::error(irq.error());
      }

      const sys::CapTransfer xfer{
          .src_cap = *irq,
          .rights_mask = sys::CapRights::Read | sys::CapRights::Manage,
          .move = 1,
      };
      constexpr CountReply reply{.count = 0};
      return rt::rpc::Reply::ok(reply, std::span{&xfer, 1});
    }

    case Op::AllocGsi: {
      auto args = req.read<GsiReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      const SwizzledIntx swizzled = m_topo.swizzle_intx(dev);
      if (swizzled.root_pin < 1 || swizzled.root_pin > 4) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      slot.lock.unlock();
      const auto routed = m_acpi_irq.route(swizzled.root_device.segment, swizzled.root_device.bus,
                                           swizzled.root_device.device, swizzled.root_pin);
      if (!routed || routed->gsi != args->gsi ||
          std::to_underlying(routed->gsi_flags()) != args->flags) {
        return rt::rpc::Reply::error(routed ? sys::Error::AccessDenied : routed.error());
      }

      slot.lock.lock();
      if (!slot.claimed.load(std::memory_order_relaxed) ||
          slot.generation.load(std::memory_order_relaxed) != expected_gen) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::InvalidState);
      }

      auto irq = slot.irq.alloc_gsi(m_ecam, dev.bdf, m_irq_control, dev.caps, args->gsi,
                                    args->target_cpu, routed->gsi_flags());
      slot.lock.unlock();
      if (!irq) {
        return rt::rpc::Reply::error(irq.error());
      }

      const sys::CapTransfer xfer{
          .src_cap = *irq,
          .rights_mask = sys::CapRights::Read | sys::CapRights::Manage,
          .move = 1,
      };

      constexpr CountReply reply{.count = 0};
      return rt::rpc::Reply::ok(reply, std::span{&xfer, 1});
    }

    case Op::MoveIrq: {
      auto args = req.read<MoveIrqReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      auto res = slot.irq.move_vector(m_ecam, dev.bdf, dev.caps, args->vector_index, args->new_cpu);
      slot.lock.unlock();
      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::MaskIrq: {
      auto args = req.read<MaskIrqReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      auto res =
          slot.irq.set_masked(m_ecam, dev.bdf, dev.caps, args->vector_index, args->masked != 0);
      slot.lock.unlock();
      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::ReleaseIrqs: {
      slot.irq.release_all(m_ecam, dev.bdf, dev.caps);
      slot.lock.unlock();
      return rt::rpc::Reply::ok();
    }

    case Op::GetVendorCap: {
      auto args = req.read<IndexReq>();
      if (!args || args->index >= dev.caps.vendor_caps.size()) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::OutOfBounds);
      }

      const VendorCap& vc = dev.caps.vendor_caps[args->index];
      const VendorCapReply reply{.offset = vc.offset, .length = vc.length};
      slot.lock.unlock();
      return rt::rpc::Reply::ok(reply);
    }

    case Op::FindCap: {
      auto args = req.read<FindCapReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      std::uint16_t found_off = 0;
      if (args->extended == 0) {
        switch (static_cast<std::uint8_t>(args->cap_id & 0xFFu)) {
          case cap_id::PM:
            found_off = dev.caps.pm.offset;
            break;
          case cap_id::MSI:
            found_off = dev.caps.msi.offset;
            break;
          case cap_id::PCIE:
            found_off = dev.caps.pcie.offset;
            break;
          case cap_id::MSIX:
            found_off = dev.caps.msix.offset;
            break;
          case cap_id::VENDOR:
            if (!dev.caps.vendor_caps.empty()) {
              found_off = dev.caps.vendor_caps[0].offset;
            }
            break;
          default:
            break;
        }
      } else {
        switch (args->cap_id) {
          case ext_cap_id::AER:
            found_off = dev.caps.aer.offset;
            break;
          case ext_cap_id::ACS:
            found_off = dev.caps.acs.offset;
            break;
          case ext_cap_id::ARI:
            found_off = dev.caps.ari.offset;
            break;
          case ext_cap_id::ATS:
            found_off = dev.caps.ats.offset;
            break;
          case ext_cap_id::SRIOV:
            found_off = dev.caps.sriov.offset;
            break;
          case ext_cap_id::PRI:
            found_off = dev.caps.pri.offset;
            break;
          case ext_cap_id::PASID:
            found_off = dev.caps.pasid.offset;
            break;
          default:
            break;
        }
      }

      slot.lock.unlock();
      return rt::rpc::Reply::ok(FindCapReply{
          .offset = found_off,
          .present = found_off != 0 ? std::uint8_t{1} : std::uint8_t{0},
      });
    }

    case Op::ReadConfig: {
      auto args = req.read<ConfigReadReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      sys::Result<std::uint32_t> val = std::unexpected(sys::Error::InvalidArgument);
      if (args->width == 1) {
        val = m_ecam.read<std::uint8_t>(dev.bdf, args->offset).transform([](std::uint8_t v) {
          return std::uint32_t{v};
        });
      } else if (args->width == 2) {
        val = m_ecam.read<std::uint16_t>(dev.bdf, args->offset).transform([](std::uint16_t v) {
          return std::uint32_t{v};
        });
      } else if (args->width == 4) {
        val = m_ecam.read<std::uint32_t>(dev.bdf, args->offset);
      }
      slot.lock.unlock();

      if (!val) {
        return rt::rpc::Reply::error(val.error());
      }

      return rt::rpc::Reply::ok(ConfigReadReply{.value = *val});
    }

    case Op::WriteConfig: {
      auto args = req.read<ConfigWriteReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      if (!is_write_allowed(dev, args->offset, args->width)) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      sys::Result<> res = std::unexpected(sys::Error::InvalidArgument);
      if (args->width == 1) {
        res = m_ecam.write<std::uint8_t>(dev.bdf, args->offset,
                                         static_cast<std::uint8_t>(args->value));
      } else if (args->width == 2) {
        res = m_ecam.write<std::uint16_t>(dev.bdf, args->offset,
                                          static_cast<std::uint16_t>(args->value));
      } else if (args->width == 4) {
        res = m_ecam.write<std::uint32_t>(dev.bdf, args->offset, args->value);
      }

      slot.lock.unlock();
      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::ResetFlr: {
      if (is_host_bridge) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      slot.irq.release_all(m_ecam, dev.bdf, dev.caps);
      auto res = reset_device(m_ecam, m_topo, dev);
      if (res) {
        slot.iommu.resync_after_reset(m_ecam, dev.bdf, dev.caps);
      }

      slot.lock.unlock();
      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::SetPower: {
      if (is_host_bridge) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      auto args = req.read<PowerReq>();
      if (!args || args->state > 3) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      auto res = set_power_state(m_ecam, dev.bdf, dev.caps, static_cast<PowerState>(args->state));
      slot.lock.unlock();
      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::SetMrrs: {
      if (is_host_bridge) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      auto args = req.read<MrrsReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      const auto res = set_mrrs(m_ecam, dev.bdf, dev.caps, args->bytes);
      slot.lock.unlock();
      return res ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(res.error());
    }

    case Op::SwizzleIntx: {
      const SwizzledIntx sw = m_topo.swizzle_intx(dev);
      slot.lock.unlock();
      const SwizzleIntxReply reply{.root_bdf = sw.root_device.packed(), .root_pin = sw.root_pin};
      return rt::rpc::Reply::ok(reply);
    }

    case Op::EnableSriov: {
      if (is_host_bridge) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      auto args = req.read<SriovReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(args.error());
      }

      ulib::Vector<Bdf> vf_bdfs;
      auto res = configure_sriov(m_ecam, dev.bdf, dev.caps, args->num_vfs, vf_bdfs);
      slot.lock.unlock();
      if (!res) {
        return rt::rpc::Reply::error(res.error());
      }

      const CountReply reply{.count = static_cast<std::uint32_t>(vf_bdfs.size())};
      return rt::rpc::Reply::ok(reply);
    }

    case Op::EnableIntx: {
      const auto args = req.read<IntxReq>();
      if (!args) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      const SwizzledIntx swizzled = m_topo.swizzle_intx(dev);
      slot.lock.unlock();
      if (swizzled.root_pin < 1 || swizzled.root_pin > 4) {
        return rt::rpc::Reply::error(sys::Error::NotFound);
      }

      // Unlocked IPC to "acpi" so a concurrent worker can serve AML RawConfigRead callbacks.
      const auto routed = m_acpi_irq.route(swizzled.root_device.segment, swizzled.root_device.bus,
                                           swizzled.root_device.device, swizzled.root_pin);
      if (!routed) {
        return rt::rpc::Reply::error(routed.error());
      }

      slot.lock.lock();
      if (!slot.claimed.load(std::memory_order_relaxed) ||
          slot.generation.load(std::memory_order_relaxed) != expected_gen) {
        slot.lock.unlock();
        return rt::rpc::Reply::error(sys::Error::InvalidState);
      }

      const auto irq_cap = slot.irq.alloc_gsi(m_ecam, dev.bdf, m_irq_control, dev.caps, routed->gsi,
                                              args->cpu, routed->gsi_flags());
      slot.lock.unlock();
      if (!irq_cap) {
        return rt::rpc::Reply::error(irq_cap.error());
      }

      const IntxReply reply{
          .gsi = routed->gsi,
          .level_triggered = routed->level_triggered,
          .active_low = routed->active_low,
          .shared = routed->shared,
          .pin = swizzled.root_pin,
      };

      const sys::CapTransfer xfer{
          .src_cap = *irq_cap,
          .rights_mask = sys::CapRights::Read | sys::CapRights::Manage,
          .move = 1,
      };

      return rt::rpc::Reply::ok(reply, std::span{&xfer, 1});
    }

    default:
      slot.lock.unlock();
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }
}

rt::rpc::Reply PciService::handle(const rt::rpc::Request& req) noexcept {
  if ((req.badge() & DEVICE_BADGE_BIT) == 0) {
    return handle_discovery(req);
  }

  const std::size_t raw_idx = req.badge() & DEVICE_INDEX_MASK;
  const auto gen =
      static_cast<std::uint32_t>((req.badge() & ~DEVICE_BADGE_BIT) >> DEVICE_INDEX_BITS);
  if (raw_idx == 0 || raw_idx > m_slots.size()) {
    req.release_caps(0);
    return rt::rpc::Reply::error(sys::Error::AccessDenied);
  }

  return handle_device(raw_idx - 1, gen, req);
}

void PciService::run() noexcept {
  rt::rpc::Server server{m_endpoint};
  (void)server.run([this](const rt::rpc::Request& req) { return handle(req); });
}

void PciService::run_raw() const noexcept {
  if (m_raw_endpoint.is_null()) {
    return;
  }

  rt::rpc::Server server{m_raw_endpoint};
  (void)server.run([this](const rt::rpc::Request& req) { return handle_raw_config(req); });
}
}  // namespace user::pci