#include "hal/apic/ioapic.hpp"

#include <algorithm>
#include <limits>
#include <memory>

#include "drivers/acpi.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/iommu/iommu.hpp"
#include "memory/heap.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "utils/logger.hpp"

namespace kernel::hw::apic {
namespace {
// Marks a pin's remembered IOMMU entry as one (IoApicController::exchange_remapped()).
constexpr std::uint64_t REMAPPED = std::uint64_t{1} << 63;

void disable_legacy_pic() noexcept {
  constexpr PmioResource master{0x20};
  constexpr PmioResource slave{0xA0};

  constexpr std::uint8_t ICW1_INIT_WITH_ICW4 = 0x11;
  constexpr std::uint8_t ICW4_8086 = 0x01;

  auto out = [](PmioResource port, std::size_t reg, std::uint8_t val) {
    port.write<std::uint8_t>(reg, val);
    pmio::io_wait();
  };

  out(master, 0, ICW1_INIT_WITH_ICW4);
  out(slave, 0, ICW1_INIT_WITH_ICW4);
  out(master, 1, 0x20);  // ICW2: vectors 0x20-0x27
  out(slave, 1, 0x28);   // ICW2: vectors 0x28-0x2F
  out(master, 1, 0x04);  // ICW3: slave on IRQ 2
  out(slave, 1, 0x02);   // ICW3: cascade identity
  out(master, 1, ICW4_8086);
  out(slave, 1, ICW4_8086);

  out(master, 1, 0xFF);
  out(slave, 1, 0xFF);
}
}  // namespace

[[clang::no_destroy]] IoApicManager io_apic_manager;

IoApicController::~IoApicController() noexcept {
  memory::heap::kfree(m_shadow_table);
  memory::heap::kfree(m_remapped);
}

IoApicController& IoApicController::operator=(IoApicController&& other) noexcept {
  if (this != &other) {
    memory::heap::kfree(m_shadow_table);
    memory::heap::kfree(m_remapped);
    m_io = other.m_io;
    m_gsi_base = other.m_gsi_base;
    m_max_entries = other.m_max_entries;
    m_version = other.m_version;
    m_id = other.m_id;
    m_shadow_table = std::exchange(other.m_shadow_table, nullptr);
    m_remapped = std::exchange(other.m_remapped, nullptr);
  }

  return *this;
}

void IoApicController::configure_gsi(std::uint32_t gsi, RedirectionEntryLow low,
                                     RedirectionEntryHigh high) const noexcept {
  const std::uint32_t pin = gsi - m_gsi_base;
  const ShadowEntry entry{low, high};

  utils::IrqSaveGuard guard{m_lock};

  const auto prev = ShadowEntry::unpack(m_shadow_table[pin].load(std::memory_order_relaxed));
  const auto offset = static_cast<std::uint8_t>(RedirTableBase + (pin * RedirEntryStride));

  // Mask first if currently unmasked so high/low never tear mid-update.
  if (!prev.low().get_mask()) {
    write_indirect_unsafe(offset, prev.low().with_mask(true).raw());
  }

  m_shadow_table[pin].store(entry.pack(), std::memory_order_release);
  write_indirect_unsafe(static_cast<std::uint8_t>(offset + 1), entry.high().raw());
  write_indirect_unsafe(offset, entry.low().raw());
}

std::uint64_t IoApicController::configure_gsi_and_exchange_remapped(
    std::uint32_t gsi, RedirectionEntryLow low, RedirectionEntryHigh high,
    std::uint64_t handle) const noexcept {
  const std::uint32_t pin = gsi - m_gsi_base;
  const ShadowEntry entry{low, high};

  utils::IrqSaveGuard guard{m_lock};

  const auto prev = ShadowEntry::unpack(m_shadow_table[pin].load(std::memory_order_relaxed));
  const auto offset = static_cast<std::uint8_t>(RedirTableBase + (pin * RedirEntryStride));

  if (!prev.low().get_mask()) {
    write_indirect_unsafe(offset, prev.low().with_mask(true).raw());
  }

  m_shadow_table[pin].store(entry.pack(), std::memory_order_release);
  write_indirect_unsafe(static_cast<std::uint8_t>(offset + 1), entry.high().raw());
  write_indirect_unsafe(offset, entry.low().raw());

  return std::exchange(m_remapped[pin], handle);
}

void IoApicController::send_eoi(std::uint8_t delivered, std::uint8_t entry_vector) const noexcept {
  if (m_version >= 0x20) {
    write_direct(IOAPICEOI, IoApicEoi{}.with_vector(entry_vector));
    return;
  }

  if (delivered == entry_vector) {
    return;  // The broadcast found it.
  }

  utils::IrqSaveGuard guard{m_lock};
  for (std::uint32_t pin = 0; pin < m_max_entries; ++pin) {
    auto entry = ShadowEntry::unpack(m_shadow_table[pin].load(std::memory_order_relaxed));
    RedirectionEntryLow low = entry.low();
    if (low.get_vector() != entry_vector || low.get_trigger_mode() != TriggerMode::Level) {
      continue;
    }

    // Masked and edge-triggered, the pin drops Remote IRR; then it is what it was.
    const auto offset = static_cast<std::uint8_t>(RedirTableBase + (pin * RedirEntryStride));
    RedirectionEntryLow edge = low.with_mask(true).with_trigger_mode(TriggerMode::Edge);
    write_indirect_unsafe(offset, edge.raw());
    write_indirect_unsafe(offset, low.raw());
  }
}

void IoApicController::set_mask(std::uint32_t gsi, bool mask) const noexcept {
  const std::uint32_t pin = gsi - m_gsi_base;
  utils::IrqSaveGuard guard{m_lock};

  auto entry = ShadowEntry::unpack(m_shadow_table[pin].load(std::memory_order_relaxed));
  RedirectionEntryLow low = entry.low();

  if (low.get_mask() == mask) {
    return;
  }

  low.set_mask(mask);
  entry.set_low(low.raw());
  m_shadow_table[pin].store(entry.pack(), std::memory_order_release);

  const auto reg_offset = static_cast<std::uint8_t>(RedirTableBase + (pin * RedirEntryStride));
  write_indirect_unsafe(reg_offset, entry.low().raw());
}

std::expected<void, Error> IoApicController::initialize(memory::VirtualAddress mmio_base,
                                                        std::uint32_t gsi_base,
                                                        std::uint8_t id) noexcept {
  m_io.set_base(mmio_base);
  m_gsi_base = gsi_base;
  m_id = id;

  const auto ver = read_indirect<IoApicVer>(VersionReg);
  if (ver.raw() == std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(Error::HardwareError);
  }

  m_version = ver.get_version();
  m_max_entries = ver.get_max_redirection_entries() + 1u;

  if (m_max_entries > IoApicConfig::max_pins_per_controller) [[unlikely]] {
    utils::logger::warn("IOAPIC at GSI {} claims {} pins, using the first {}\n", gsi_base,
                        m_max_entries, IoApicConfig::max_pins_per_controller);
    m_max_entries = IoApicConfig::max_pins_per_controller;
  }

  m_shadow_table = static_cast<std::atomic<std::uint64_t>*>(
      memory::heap::kmalloc(sizeof(std::atomic<std::uint64_t>) * m_max_entries));
  m_remapped =
      static_cast<std::uint64_t*>(memory::heap::kmalloc(sizeof(std::uint64_t) * m_max_entries));

  if (!m_shadow_table || !m_remapped) [[unlikely]] {
    memory::heap::kfree(std::exchange(m_shadow_table, nullptr));
    memory::heap::kfree(std::exchange(m_remapped, nullptr));
    m_max_entries = 0;
    return std::unexpected(Error::OutOfMemory);
  }

  constexpr auto masked_low = RedirectionEntryLow{}.with_mask(true);
  constexpr auto init_packed = ShadowEntry{masked_low, RedirectionEntryHigh{}}.pack();
  for (std::uint32_t pin = 0; pin < m_max_entries; ++pin) {
    // Mask hardware pin first in case firmware left it unmasked before updating high/shadow.
    const auto offset = static_cast<std::uint8_t>(RedirTableBase + (pin * RedirEntryStride));
    {
      utils::IrqSaveGuard guard{m_lock};
      write_indirect_unsafe(offset, masked_low.raw());
      write_indirect_unsafe(static_cast<std::uint8_t>(offset + 1), 0);
    }
    std::construct_at(&m_shadow_table[pin], init_packed);
    m_remapped[pin] = 0;
  }

  return {};
}

std::pair<PinPolarity, TriggerMode> IoApicManager::resolve_acpi_flags(
    std::uint8_t isa_irq) const noexcept {
  auto polarity = PinPolarity::High;
  auto trigger = TriggerMode::Edge;

  if (isa_irq < m_overrides.size() && m_overrides[isa_irq].active) {
    std::uint16_t flags = m_overrides[isa_irq].flags;

    if ((flags & ACPI_MADT_POLARITY_MASK) == ACPI_MADT_POLARITY_ACTIVE_LOW) {
      polarity = PinPolarity::Low;
    }

    if ((flags & ACPI_MADT_TRIGGERING_MASK) == ACPI_MADT_TRIGGERING_LEVEL) {
      trigger = TriggerMode::Level;
    }
  }

  return {polarity, trigger};
}

std::uint32_t IoApicManager::resolve_isa_to_gsi(std::uint8_t isa_irq) const noexcept {
  if (isa_irq < m_overrides.size() && m_overrides[isa_irq].active) {
    return m_overrides[isa_irq].gsi;
  }

  return isa_irq;  // 1-to-1 mapping
}

IoApicController* IoApicManager::find_controller(std::uint32_t gsi) noexcept {
  for (auto& controller : m_controllers) {
    if (controller.handles_gsi(gsi)) {
      return &controller;
    }
  }

  return nullptr;
}

std::expected<void, Error> IoApicManager::register_controller(memory::VirtualAddress mmio_base,
                                                              std::uint32_t gsi_base,
                                                              std::uint8_t id) noexcept {
  IoApicController controller;
  auto controller_res = controller.initialize(mmio_base, gsi_base, id);
  if (!controller_res) {
    return controller_res;
  }

  auto res = m_controllers.push_back(std::move(controller));
  if (!res) {
    return std::unexpected(Error::OutOfMemory);
  }

  return {};
}

std::expected<void, Error> IoApicManager::register_isa_override(std::uint8_t isa_irq,
                                                                std::uint32_t mapped_gsi,
                                                                std::uint16_t acpi_flags) noexcept {
  // ISA has 16 IRQs. Anything else in the MADT is firmware nonsense.
  if (isa_irq >= m_overrides.size()) {
    return std::unexpected(Error::OverrideLimitReached);
  }

  m_overrides[isa_irq] = {
      .gsi = mapped_gsi,
      .flags = acpi_flags,
      .active = true,
  };

  return {};
}

std::expected<void, Error> IoApicManager::route_isa_irq(std::uint8_t isa_irq, std::uint8_t vector,
                                                        std::uint32_t apic_id,
                                                        bool masked) noexcept {
  const std::uint32_t gsi = resolve_isa_to_gsi(isa_irq);
  auto [polarity, trigger] = resolve_acpi_flags(isa_irq);
  return route_direct_gsi(gsi, vector, apic_id, polarity, trigger, masked);
}

std::expected<void, Error> IoApicManager::route_direct_gsi(std::uint32_t gsi, std::uint8_t vector,
                                                           std::uint32_t apic_id,
                                                           PinPolarity polarity,
                                                           TriggerMode trigger,
                                                           bool masked) noexcept {
  IoApicController* controller = find_controller(gsi);
  if (!controller) {
    return std::unexpected(Error::UnmappedGSI);
  }

  const bool level = trigger == TriggerMode::Level;
  std::uint64_t old = 0;
  if (iommu::status().interrupt_remapping) {
    auto route =
        iommu::remap_ioapic(controller->id(), iommu::Interrupt{
                                                  .destination = apic_id,
                                                  .vector = vector,
                                                  .level_triggered = level,
                                                  .active_low = polarity == PinPolarity::Low,
                                              });
    if (!route) [[unlikely]] {
      return std::unexpected(route.error());
    }

    constexpr std::uint64_t MASK = 1ul << 16;
    const std::uint64_t remapped =
        REMAPPED | (std::uint64_t{route->handle.unit} << 32) | route->handle.index;
    old = controller->configure_gsi_raw_and_exchange_remapped(
        gsi, route->redirection_entry | (masked ? MASK : 0), remapped);
  } else {
    // Compatibility format names the CPU in 8 bits, or 15 with the hypervisor's help.
    if (apic_id > max_direct_destination()) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    const auto low = RedirectionEntryLow{}
                         .with_vector(vector)
                         .with_delivery_mode(DeliveryMode::Fixed)
                         .with_destination_mode(DestinationMode::Physical)
                         .with_pin_polarity(polarity)
                         .with_trigger_mode(trigger)
                         .with_mask(masked);
    const auto high = RedirectionEntryHigh{}
                          .with_destination(static_cast<std::uint8_t>(apic_id))
                          .with_extended_destination(static_cast<std::uint8_t>(apic_id >> 8));
    old = controller->configure_gsi_and_exchange_remapped(gsi, low, high, 0);
  }

  // The "pin" points at the new entry already, so the old one can go.
  if (old != 0) {
    iommu::release(iommu::Remapped{.unit = static_cast<std::uint32_t>((old >> 32) & 0x7FFF'FFFFu),
                                   .index = static_cast<std::uint32_t>(old)});
  }

  // The IOAPIC acknowledges by the vector in the entry, which an IOMMU may have made something
  // else than the one the CPU gets.
  const auto entry_vector = static_cast<std::uint8_t>(controller->get_cached_state(gsi) & 0xFFu);
  interrupts::InterruptManager::set_eoi_strategy(vector, level, controller, entry_vector);
  return {};
}

std::expected<void, Error> IoApicManager::mask_gsi(std::uint32_t gsi) noexcept {
  const IoApicController* controller = find_controller(gsi);
  if (!controller) {
    return std::unexpected(Error::UnmappedGSI);
  }

  controller->set_mask(gsi, true);
  return {};
}

std::expected<void, Error> IoApicManager::unmask_gsi(std::uint32_t gsi) noexcept {
  const IoApicController* controller = find_controller(gsi);
  if (!controller) {
    return std::unexpected(Error::UnmappedGSI);
  }

  controller->set_mask(gsi, false);
  return {};
}

void IoApicManager::initialize() noexcept {
  using namespace drivers::acpi;

  auto madt_res = Table::find<ACPI_MADT_SIGNATURE>();
  if (!madt_res) {
    utils::logger::fatal("MADT missing: {}\n", madt_res.error());
  }

  const Table& madt = *madt_res;
  const auto madt_hdr = madt.as<acpi_madt>();
  if (!madt_hdr) {
    utils::logger::fatal("MADT header invalid: {}\n", madt_hdr.error());
  }

  if (((*madt_hdr)->flags & ACPI_PCAT_COMPAT) != 0) {
    disable_legacy_pic();
  }

  auto payload_res = madt.payload<acpi_madt>();
  if (!payload_res) {
    utils::logger::fatal("MADT invalid: {}\n", payload_res.error());
  }

  // The register window is two 32-bit registers, IOREGSEL and IOWIN, 16 bytes apart. The EOI
  // register of newer IOAPICs sits at 0x40.
  constexpr std::size_t IOAPIC_REGISTER_BYTES = 0x44;

  for (const auto* hdr : *payload_res) {
    if (hdr->type == ACPI_MADT_ENTRY_TYPE_IOAPIC) {
      const auto* ioapic = entry_as<acpi_madt_ioapic>(hdr);
      if (!ioapic) {
        continue;
      }

      auto mapped_base = memory::vmm::map_device_registers(memory::PhysicalAddress{ioapic->address},
                                                           IOAPIC_REGISTER_BYTES);
      if (!mapped_base) {
        utils::logger::fatal("Failed to map the IOAPIC at {:#x}\n", ioapic->address);
      }

      if (auto res = register_controller(*mapped_base, ioapic->gsi_base, ioapic->id); !res) {
        utils::logger::fatal("Failed to register the IOAPIC at {:#x}: {}\n", ioapic->address,
                             std::to_underlying(res.error()));
      }
    } else if (hdr->type == ACPI_MADT_ENTRY_TYPE_INTERRUPT_SOURCE_OVERRIDE) {
      const auto* iso = entry_as<acpi_madt_interrupt_source_override>(hdr);

      // Only bus 0 (ISA) is defined.
      if (iso && iso->bus == 0 && !register_isa_override(iso->source, iso->gsi, iso->flags)) {
        utils::logger::warn("Ignoring MADT override for ISA IRQ {}\n", iso->source);
      }
    }
  }

  utils::logger::info("IOAPIC: {} controller(s), directed EOI {}\n", m_controllers.size(),
                      supports_directed_eoi() ? "on" : "off");
}
}  // namespace kernel::hw::apic