#include "topology.hpp"

namespace user::pci {
namespace {
enum class ProbeState : std::uint8_t { Absent, CarvedOut, Present };

[[nodiscard]] sys::Result<ProbeState> probe_function(const EcamSpace& ecam, Bdf bdf,
                                                     ulib::Vector<DeviceDescriptor>& out,
                                                     bool& out_multifunc, bool& out_ari) noexcept {
  out_multifunc = false;
  out_ari = false;

  const auto id_dword = ecam.read<std::uint32_t>(bdf, reg::VENDOR_ID);
  if (!id_dword) {
    return id_dword.error() == sys::Error::NotFound ? ProbeState::CarvedOut : ProbeState::Absent;
  }

  const auto vendor_id = static_cast<std::uint16_t>(*id_dword & 0xFFFF);
  if (vendor_id == INVALID_VENDOR_ID || vendor_id == 0) {
    return ProbeState::Absent;
  }

  const auto device_id = static_cast<std::uint16_t>(*id_dword >> 16);
  const auto status_raw = ecam.read<std::uint16_t>(bdf, reg::STATUS).value_or(0);
  const auto class_dword = ecam.read<std::uint32_t>(bdf, reg::REVISION_ID).value_or(0);
  const auto hdr_type = ecam.read<std::uint8_t>(bdf, reg::HEADER_TYPE).value_or(0);
  const bool has_caps = StatusReg{status_raw}.get_capabilities_list();

  const HeaderKind kind = header_kind(hdr_type);
  std::uint8_t cap_ptr = 0;
  if (has_caps) {
    const std::uint16_t ptr_reg =
        kind == HeaderKind::CardBusBridge ? reg::CARDBUS_CAP_PTR : reg::CAP_PTR;
    cap_ptr = static_cast<std::uint8_t>(ecam.read<std::uint8_t>(bdf, ptr_reg).value_or(0) & 0xFCu);
  }

  DeviceDescriptor desc{
      .bdf = bdf,
      .vendor_id = vendor_id,
      .device_id = device_id,
      .class_code = static_cast<std::uint8_t>((class_dword >> 24) & 0xFFu),
      .subclass = static_cast<std::uint8_t>((class_dword >> 16) & 0xFFu),
      .prog_if = static_cast<std::uint8_t>((class_dword >> 8) & 0xFFu),
      .revision_id = static_cast<std::uint8_t>(class_dword & 0xFFu),
      .header_type = hdr_type,
      .interrupt_pin = ecam.read<std::uint8_t>(bdf, reg::INTERRUPT_PIN).value_or(0),
      .interrupt_line = ecam.read<std::uint8_t>(bdf, reg::INTERRUPT_LINE).value_or(0),
      .has_capabilities = has_caps,
      .cap_ptr = cap_ptr,
  };

  if (kind == HeaderKind::Endpoint) {
    const auto sub = ecam.read<std::uint32_t>(bdf, reg::SUBSYSTEM_VENDOR_ID).value_or(0);
    desc.subsystem_vendor_id = static_cast<std::uint16_t>(sub & 0xFFFFu);
    desc.subsystem_id = static_cast<std::uint16_t>(sub >> 16);
  } else if (kind == HeaderKind::PciBridge) {
    desc.primary_bus = ecam.read<std::uint8_t>(bdf, reg::PRIMARY_BUS).value_or(0);
    desc.secondary_bus = ecam.read<std::uint8_t>(bdf, reg::SECONDARY_BUS).value_or(0);
    desc.subordinate_bus = ecam.read<std::uint8_t>(bdf, reg::SUBORDINATE_BUS).value_or(0);
  }

  out_multifunc = is_multifunction(hdr_type);

  auto caps = DeviceCapabilities::parse(ecam, bdf, cap_ptr);
  if (!caps) [[unlikely]] {
    return std::unexpected(caps.error());
  }

  desc.caps = std::move(*caps);
  desc.ari_capable = desc.caps.ari.present();
  out_ari = desc.ari_capable;

  auto bars = BarSet::probe(ecam, bdf, kind, desc.class_code, desc.subclass);
  if (!bars) [[unlikely]] {
    return std::unexpected(bars.error());
  }

  desc.bars = *bars;

  if (!out.push_back(std::move(desc))) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  return ProbeState::Present;
}

[[nodiscard]] sys::Result<void> scan_bus(const EcamSpace& ecam, std::uint16_t segment,
                                         std::uint8_t bus,
                                         ulib::Vector<DeviceDescriptor>& out) noexcept {
  bool dev0_mf = false;
  bool dev0_ari = false;
  const auto dev0 = probe_function(ecam, Bdf{segment, bus, 0, 0}, out, dev0_mf, dev0_ari);
  if (!dev0) [[unlikely]] {
    return std::unexpected(dev0.error());
  }

  // ARI bus: scan all 256 functions (covers every dev/fn pair on this bus).
  if (*dev0 == ProbeState::Present && dev0_ari) {
    for (std::uint16_t fn = 1; fn < 256; ++fn) {
      bool dummy_mf = false;
      bool dummy_ari = false;
      const auto res =
          probe_function(ecam, Bdf::from_ari(segment, bus, static_cast<std::uint8_t>(fn)), out,
                         dummy_mf, dummy_ari);
      if (!res) [[unlikely]] {
        return std::unexpected(res.error());
      }
    }

    return {};
  }

  // Probe functions 1..7 of device 0 if multi-function OR if fn 0 was kernel-carved.
  if ((*dev0 == ProbeState::Present && dev0_mf) || *dev0 == ProbeState::CarvedOut) {
    for (std::uint8_t fn = 1; fn < 8; ++fn) {
      bool dummy_mf = false;
      bool dummy_ari = false;
      auto res = probe_function(ecam, Bdf{segment, bus, 0, fn}, out, dummy_mf, dummy_ari);
      if (!res) [[unlikely]] {
        return std::unexpected(res.error());
      }
    }
  }

  for (std::uint8_t dev = 1; dev < 32; ++dev) {
    bool mf = false;
    bool ari = false;
    auto st = probe_function(ecam, Bdf{segment, bus, dev, 0}, out, mf, ari);
    if (!st) [[unlikely]] {
      return std::unexpected(st.error());
    }

    if ((*st == ProbeState::Present && mf) || *st == ProbeState::CarvedOut) {
      for (std::uint8_t fn = 1; fn < 8; ++fn) {
        bool dummy_mf = false;
        bool dummy_ari = false;
        const auto res = probe_function(ecam, Bdf{segment, bus, dev, fn}, out, dummy_mf, dummy_ari);
        if (!res) [[unlikely]] {
          return std::unexpected(res.error());
        }
      }
    }
  }

  return {};
}
  void relink_parent_bridges(std::span<DeviceDescriptor> view) noexcept {
    // Link each device on a secondary bus to its innermost enclosing Type 1 bridge.
    for (DeviceDescriptor& dev : view) {
      dev.has_parent_bridge = false;
      dev.parent_bridge = {};

      std::uint16_t best_span = 0xFFFF;
      for (const DeviceDescriptor& bridge : view) {
        if (bridge.kind() != HeaderKind::PciBridge || bridge.bdf.segment != dev.bdf.segment ||
            bridge.bdf == dev.bdf) {
          continue;
        }

        if (bridge.bdf.bus < bridge.secondary_bus &&
            bridge.secondary_bus <= bridge.subordinate_bus &&
            dev.bdf.bus >= bridge.secondary_bus && dev.bdf.bus <= bridge.subordinate_bus) {
          const auto span =
              static_cast<std::uint16_t>(bridge.subordinate_bus - bridge.secondary_bus);
          if (span < best_span) {
            best_span = span;
            dev.has_parent_bridge = true;
            dev.parent_bridge = bridge.bdf;
          }
        }
      }
    }
  }
}  // namespace

sys::Result<Topology> Topology::scan(const EcamSpace& ecam) noexcept {
  Topology topo{};
  if (!topo.m_devices.reserve(32)) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  // Track scanned (segment, bus) pairs so carved pieces of the same bus aren't rescanned.
  struct BusRange {
    std::uint16_t segment;
    std::uint8_t bus;
  };
  ulib::Vector<BusRange> visited;

  const auto already_visited = [&](std::uint16_t segment, std::uint8_t bus) noexcept {
    for (const BusRange& r : visited.view()) [[unlikely]] {
      if (r.segment == segment && r.bus == bus) {
        return true;
      }
    }

    return false;
  };

  for (const EcamSpace::MappedWindow& w : ecam.windows()) {
    // Only visit buses that actually overlap [w.offset, w.offset + w.bytes).
    const std::uint64_t first_rel_bus = w.offset >> 20;
    const std::uint64_t last_rel_bus = (w.offset + w.bytes - 1) >> 20;
    const auto bus_begin = static_cast<std::uint16_t>(w.start_bus + first_rel_bus);
    const auto bus_end =
        std::min<std::uint16_t>(w.end_bus, static_cast<std::uint16_t>(w.start_bus + last_rel_bus));

    for (std::uint16_t bus = bus_begin; bus <= bus_end; ++bus) {
      const auto b = static_cast<std::uint8_t>(bus);
      if (already_visited(w.segment, b)) {
        continue;
      }

      if (!visited.push_back(BusRange{w.segment, b})) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfMemory);
      }

      auto res = scan_bus(ecam, w.segment, b, topo.m_devices);
      if (!res) [[unlikely]] {
        return std::unexpected(res.error());
      }
    }
  }

  auto view = topo.m_devices.view();
  std::ranges::sort(
      view, [](const DeviceDescriptor& a, const DeviceDescriptor& b) { return a.bdf < b.bdf; });
  relink_parent_bridges(view);

  return topo;
}

const DeviceDescriptor* Topology::find(Bdf bdf) const noexcept {
  const auto view = m_devices.view();
  const auto it = std::ranges::lower_bound(view, bdf, {}, &DeviceDescriptor::bdf);
  if (it != view.end() && it->bdf == bdf) {
    return &*it;
  }

  return nullptr;
}

SwizzledIntx Topology::swizzle_intx(const DeviceDescriptor& dev) const noexcept {
  if (dev.interrupt_pin < 1 || dev.interrupt_pin > 4) {
    return {.root_device = dev.bdf, .root_pin = 0};
  }

  std::uint8_t pin = dev.interrupt_pin;
  const DeviceDescriptor* cur = &dev;

  for (int depth = 0; depth < 32 && cur->has_parent_bridge; ++depth) {
    const DeviceDescriptor* parent = find(cur->parent_bridge);
    if (parent == nullptr) {
      break;
    }

    // PCI Local Bus Spec Table 9-1; ARI devices are always logically device 0 (PCIe 6.1.3.2).
    const std::uint8_t dev_num = cur->ari_capable ? 0 : cur->bdf.device;
    pin = static_cast<std::uint8_t>(((pin - 1 + dev_num) & 3) + 1);
    cur = parent;
  }

  return {.root_device = cur->bdf, .root_pin = pin};
}

bool Topology::bar_page_overlaps_other(Bdf owner, std::uint64_t phys_page_start,
                                       std::uint64_t phys_page_end) const noexcept {
  constexpr std::uint64_t PAGE_SIZE = 4096;
  for (const DeviceDescriptor& dev : m_devices.view()) {
    if (dev.bdf == owner) {
      continue;
    }

    for (const BarInfo& bar : dev.bars.bars) {
      if (!bar.present || bar.is_io || bar.base == 0 || bar.size == 0) {
        continue;
      }

      const std::uint64_t other_start = ulib::maths::align_down(bar.base, PAGE_SIZE);
      const auto other_raw_end = ulib::maths::checked_add(bar.base, bar.size);
      const auto other_end = other_raw_end ? ulib::maths::align_up_checked(*other_raw_end, PAGE_SIZE)
                                           : std::optional<std::uint64_t>{};
      if (!other_end) {
        continue;
      }

      if (phys_page_start < *other_end && other_start < phys_page_end) {
        return true;
      }
    }
  }

  return false;
}

sys::Result<void> Topology::upsert_device(DeviceDescriptor desc) noexcept {
  const auto view = m_devices.view();
  const auto it = std::ranges::lower_bound(view, desc.bdf, {}, &DeviceDescriptor::bdf);
  if (it != view.end() && it->bdf == desc.bdf) {
    const bool bridge_changed = it->kind() != desc.kind() || it->secondary_bus != desc.secondary_bus ||
                                it->subordinate_bus != desc.subordinate_bus;
    *it = std::move(desc);
    if (bridge_changed) {
      relink_parent_bridges(m_devices.view());
    }
    return {};
  }

  if (!m_devices.push_back(std::move(desc))) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  auto updated = m_devices.view();
  std::ranges::sort(
      updated, [](const DeviceDescriptor& a, const DeviceDescriptor& b) { return a.bdf < b.bdf; });
  relink_parent_bridges(updated);
  return {};
}

void Topology::remove_device(Bdf bdf) noexcept {
  const auto view = m_devices.view();
  const auto it = std::ranges::lower_bound(view, bdf, {}, &DeviceDescriptor::bdf);
  if (it == view.end() || it->bdf != bdf) {
    return;
  }

  const bool was_bridge = it->kind() == HeaderKind::PciBridge;
  m_devices.erase(m_devices.begin() + std::distance(view.begin(), it));
  if (was_bridge) {
    relink_parent_bridges(m_devices.view());
  }
}
  void relink_parent_bridges(std::span<DeviceDescriptor> view) noexcept {
    // Link each device on a secondary bus to its innermost enclosing Type 1 bridge.
    for (DeviceDescriptor& dev : view) {
      dev.has_parent_bridge = false;
      dev.parent_bridge = {};

      std::uint16_t best_span = 0xFFFF;
      for (const DeviceDescriptor& bridge : view) {
        if (bridge.kind() != HeaderKind::PciBridge || bridge.bdf.segment != dev.bdf.segment ||
            bridge.bdf == dev.bdf) {
          continue;
        }

        if (bridge.bdf.bus < bridge.secondary_bus &&
            bridge.secondary_bus <= bridge.subordinate_bus &&
            dev.bdf.bus >= bridge.secondary_bus && dev.bdf.bus <= bridge.subordinate_bus) {
          const auto span =
              static_cast<std::uint16_t>(bridge.subordinate_bus - bridge.secondary_bus);
          if (span < best_span) {
            best_span = span;
            dev.has_parent_bridge = true;
            dev.parent_bridge = bridge.bdf;
          }
        }
      }
    }
  }
}  // namespace user::pci