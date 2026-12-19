#pragma once

#include <array>
#include <atomic>
#include <bit/bitfield.hpp>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <utility>

#include "apic.hpp"
#include "core/errors.hpp"
#include "hal/io.hpp"
#include "memory/address.hpp"
#include "utils/lock.hpp"

namespace kernel::hw::apic {
struct IoApicConfig {
  static constexpr std::size_t max_isa_overrides = 16;
  static constexpr std::size_t max_pins_per_controller = 120;
};

enum IoApicOffsets : std::size_t {
  IOREGSEL = 0x00,
  IOWIN = 0x10,
  IOAPICEOI = 0x40,

  IdReg = 0x00,
  VersionReg = 0x01,

  RedirTableBase = 0x10,
  RedirEntryStride = 2,
};

struct IoRegSel {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoRegSel(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint8_t, reg_index, 0, 8)
};

struct IoWin {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoWin(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint32_t, data, 0, 32)
};

struct IoApicEoi {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoApicEoi(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint8_t, vector, 0, 8)
};

struct IoApicId {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoApicId(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint8_t, apic_id, 24, 8)
};

struct IoApicVer {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoApicVer(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RO(std::uint8_t, version, 0, 8)
  BF_RO(std::uint8_t, max_redirection_entries, 16, 8)
};

struct RedirectionEntryLow {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit RedirectionEntryLow(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, vector, 0, 8)
  BF_RW(DeliveryMode, delivery_mode, 8, 3)

  BF_RW(DestinationMode, destination_mode, 11, 1)
  BF_BIT_RW(interrupt_index_15, 11)  // Remappable format: bit 15 of the IRTE index

  BF_BIT_RO(delivery_status, 12)
  BF_RW(PinPolarity, pin_polarity, 13, 1)
  BF_BIT_RO(remote_irr, 14)
  BF_RW(TriggerMode, trigger_mode, 15, 1)
  BF_BIT_RW(mask, 16)
};

struct RedirectionEntryHigh {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit RedirectionEntryHigh(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, destination, 24, 8)

  // Bits 8-14 of the destination, where the hypervisor reads them (apic.hpp).
  BF_RW(std::uint8_t, extended_destination, 17, 7)

  // Remappable format (Intel VT-d 5.1.5.1): bit 48 of the entry selects it, and bits 63:49 hold
  // the low 15 bits of the interrupt remapping table index.
  BF_BIT_RW(remappable_format, 16)
  BF_RW(std::uint16_t, interrupt_index, 17, 15)
};

struct ShadowEntry {
 private:
  RedirectionEntryLow m_low;
  RedirectionEntryHigh m_high;

 public:
  constexpr ShadowEntry(RedirectionEntryLow lo = RedirectionEntryLow{},
                        RedirectionEntryHigh hi = RedirectionEntryHigh{}) noexcept
      : m_low(lo), m_high(hi) {}

  [[nodiscard]] constexpr RedirectionEntryLow low() const noexcept { return m_low; }
  [[nodiscard]] constexpr RedirectionEntryHigh high() const noexcept { return m_high; }

  constexpr void set_low(std::uint32_t lo) noexcept { m_low = RedirectionEntryLow{lo}; }
  constexpr void set_high(std::uint32_t hi) noexcept { m_high = RedirectionEntryHigh{hi}; }

  [[nodiscard]] constexpr std::uint64_t pack() const noexcept {
    return (static_cast<std::uint64_t>(m_high.raw()) << 32) | m_low.raw();
  }

  [[nodiscard]] static constexpr ShadowEntry unpack(std::uint64_t val) noexcept {
    return ShadowEntry{RedirectionEntryLow{static_cast<std::uint32_t>(val)},
                       RedirectionEntryHigh{static_cast<std::uint32_t>(val >> 32)}};
  }
};

class IoApicController {
  MmioResource m_io{};
  std::uint32_t m_gsi_base{0};
  std::uint32_t m_max_entries{0};
  std::uint8_t m_version{0};
  std::uint8_t m_id{0};  // From the MADT: what the IOMMU knows the IOAPIC by.

  std::atomic<std::uint64_t>* m_shadow_table{nullptr};

  // The IOMMU's remapping entry behind each pin, as REMAPPED | unit << 32 | index, or 0.
  std::uint64_t* m_remapped{nullptr};
  mutable utils::QSpinlock m_lock;

  template <typename T>
  [[nodiscard]] T read_direct(std::size_t offset) const noexcept {
    return T{m_io.read<std::uint32_t>(offset)};
  }

  template <typename T>
  void write_direct(std::size_t offset, T val) const noexcept {
    m_io.write<std::uint32_t>(offset, val.raw());
  }

  template <typename Schema>
  [[nodiscard]] Schema read_indirect(std::uint8_t reg) const noexcept {
    utils::IrqSaveGuard guard{m_lock};
    write_direct(IOREGSEL, IoRegSel{}.with_reg_index(reg));
    return Schema{read_direct<IoWin>(IOWIN).get_data()};
  }

  void write_indirect_unsafe(std::uint8_t reg, std::uint32_t data) const noexcept {
    write_direct(IOREGSEL, IoRegSel{}.with_reg_index(reg));
    write_direct(IOWIN, IoWin{}.with_data(data));
  }

 public:
  constexpr IoApicController() noexcept = default;
  ~IoApicController() noexcept;

  IoApicController(const IoApicController&) = delete ("IoApicController cannot be copied");
  IoApicController& operator=(const IoApicController&) =
      delete ("IoApicController cannot be copied");

  IoApicController(IoApicController&& other) noexcept
      : m_io(other.m_io),
        m_gsi_base(other.m_gsi_base),
        m_max_entries(other.m_max_entries),
        m_version(other.m_version),
        m_id(other.m_id),
        m_shadow_table(std::exchange(other.m_shadow_table, nullptr)),
        m_remapped(std::exchange(other.m_remapped, nullptr)),
        m_lock() {}

  IoApicController& operator=(IoApicController&& other) noexcept;

  [[nodiscard]] std::expected<void, Error> initialize(memory::VirtualAddress mmio_base,
                                                      std::uint32_t gsi_base,
                                                      std::uint8_t id) noexcept;

  [[nodiscard]] constexpr std::uint8_t id() const noexcept { return m_id; }

  void configure_gsi_raw(std::uint32_t gsi, std::uint64_t entry) const noexcept {
    configure_gsi(gsi, RedirectionEntryLow{static_cast<std::uint32_t>(entry)},
                  RedirectionEntryHigh{static_cast<std::uint32_t>(entry >> 32)});
  }

  [[nodiscard]] std::uint64_t exchange_remapped(std::uint32_t gsi,
                                                std::uint64_t handle) const noexcept {
    const std::uint32_t pin = gsi - m_gsi_base;
    utils::IrqSaveGuard guard{m_lock};
    return std::exchange(m_remapped[pin], handle);
  }

  [[nodiscard]] constexpr std::uint32_t get_gsi_base() const noexcept { return m_gsi_base; }
  [[nodiscard]] constexpr std::uint32_t get_max_entries() const noexcept { return m_max_entries; }
  [[nodiscard]] constexpr bool handles_gsi(std::uint32_t gsi) const noexcept {
    return gsi >= m_gsi_base && gsi < (m_gsi_base + m_max_entries);
  }

  [[nodiscard]] constexpr std::uint8_t version() const noexcept { return m_version; }

  [[nodiscard]] std::uint64_t get_cached_state(std::uint32_t gsi) const noexcept {
    const std::uint32_t pin = gsi - m_gsi_base;
    return m_shadow_table[pin].load(std::memory_order_acquire);
  }

  void configure_gsi(std::uint32_t gsi, RedirectionEntryLow low,
                     RedirectionEntryHigh high) const noexcept;
  [[nodiscard]] std::uint64_t configure_gsi_and_exchange_remapped(
      std::uint32_t gsi, RedirectionEntryLow low, RedirectionEntryHigh high,
      std::uint64_t handle) const noexcept;
  [[nodiscard]] std::uint64_t configure_gsi_raw_and_exchange_remapped(
      std::uint32_t gsi, std::uint64_t entry, std::uint64_t handle) noexcept {
    return configure_gsi_and_exchange_remapped(
        gsi, RedirectionEntryLow{static_cast<std::uint32_t>(entry)},
        RedirectionEntryHigh{static_cast<std::uint32_t>(entry >> 32)}, handle);
  }

  void set_mask(std::uint32_t gsi, bool mask) const noexcept;
  void send_eoi(std::uint8_t delivered, std::uint8_t entry_vector) const noexcept;
};

struct InterruptOverride {
  std::uint32_t gsi;
  std::uint16_t flags;
  bool active;
};

class IoApicManager {
  klib::Vector<IoApicController> m_controllers{};
  std::array<InterruptOverride, IoApicConfig::max_isa_overrides> m_overrides{};

  [[nodiscard]] std::uint32_t resolve_isa_to_gsi(std::uint8_t isa_irq) const noexcept;
  [[nodiscard]] std::pair<PinPolarity, TriggerMode> resolve_acpi_flags(
      std::uint8_t isa_irq) const noexcept;
  [[nodiscard]] IoApicController* find_controller(std::uint32_t gsi) noexcept;

 public:
  constexpr IoApicManager() noexcept = default;

  void initialize() noexcept;

  [[nodiscard]] std::expected<void, Error> register_controller(memory::VirtualAddress mmio_base,
                                                               std::uint32_t gsi_base,
                                                               std::uint8_t id) noexcept;
  [[nodiscard]] std::expected<void, Error> register_isa_override(std::uint8_t isa_irq,
                                                                 std::uint32_t mapped_gsi,
                                                                 std::uint16_t acpi_flags) noexcept;

  [[nodiscard]] std::expected<void, Error> route_isa_irq(std::uint8_t isa_irq, std::uint8_t vector,
                                                         std::uint32_t apic_id,
                                                         bool masked = false) noexcept;
  [[nodiscard]] std::expected<void, Error> route_direct_gsi(
      std::uint32_t gsi, std::uint8_t vector, std::uint32_t apic_id,
      PinPolarity polarity = PinPolarity::High, TriggerMode trigger = TriggerMode::Edge,
      bool masked = false) noexcept;

  [[nodiscard]] std::expected<void, Error> mask_gsi(std::uint32_t gsi) noexcept;
  [[nodiscard]] std::expected<void, Error> unmask_gsi(std::uint32_t gsi) noexcept;

  [[nodiscard]] bool supports_directed_eoi() const noexcept {
    if (m_controllers.empty()) {
      return false;
    }

    for (const auto& controller : m_controllers) {
      if (controller.version() < 0x20) {
        return false;
      }
    }

    return true;
  }
};

extern IoApicManager io_apic_manager;
}  // namespace kernel::hw::apic