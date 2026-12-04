// IOAPIC routing with a real interrupt behind it: an HPET comparator, routed to an IOAPIC pin (the
// HPET says which pins it can drive). Edge-triggered, every firing arrives. Level-triggered, the
// pin stays deaf after an interrupt until the IOAPIC hears it was handled, so a second one only
// arrives if the end of the first was acknowledged right.
//
// Without an IOMMU the pin names the CPU itself. With interrupt remapping it goes through the
// IOMMU's table, and on AMD-Vi the redirection entry holds the table index where the vector would
// be: the acknowledgement has to use that, not the vector the CPU got.
#include "hal/apic/ioapic.hpp"

#include <atomic>
#include <bit>
#include <chrono.hpp>
#include <cstdint>
#include <optional>

#include "../sched/support.hpp"
#include "drivers/acpi.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/io.hpp"
#include "hal/iommu/iommu.hpp"
#include "hal/smp/percpu.hpp"
#include "ktest.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "utils/logger.hpp"

namespace kernel::testing {
namespace {
using klib::Duration;

// Nobody else uses it; see tests/kernel/hal/interrupts.cpp for the others.
constexpr std::uint8_t HPET_VECTOR = 0xCD;

constexpr std::size_t CAPABILITIES = 0x000;
constexpr std::size_t CONFIG = 0x010;
constexpr std::size_t STATUS = 0x020;
constexpr std::size_t COUNTER = 0x0F0;
constexpr std::uint64_t ENABLE = 1u << 0;
constexpr std::uint64_t LEGACY_ROUTES = 1u << 1;

constexpr std::uint64_t TIMER_LEVEL = 1u << 1;
constexpr std::uint64_t TIMER_ENABLE = 1u << 2;
constexpr unsigned TIMER_ROUTE_SHIFT = 9;

[[nodiscard]] constexpr std::size_t timer_config(const unsigned timer) noexcept {
  return 0x100 + 0x20 * timer;
}

[[nodiscard]] constexpr std::size_t timer_comparator(const unsigned timer) noexcept {
  return 0x108 + 0x20 * timer;
}

// A comparator of the HPET and the IOAPIC pin it can drive: the last timer (the first two are
// the legacy ones), and the first PCI interrupt line it lists.
struct Comparator {
  hw::MmioResource registers;
  unsigned timer;
  std::uint32_t gsi;
  std::uint64_t ticks_per_ms;

  [[nodiscard]] std::uint64_t mask() const noexcept { return std::uint64_t{1} << timer; }
};

[[nodiscard]] std::optional<Comparator> comparator() noexcept {
  auto table = drivers::acpi::Table::find<"HPET">();
  if (!table) {
    return std::nullopt;
  }

  const auto hpet = table->as<acpi_hpet>();
  if (!hpet || (*hpet)->address.address == 0) {
    return std::nullopt;
  }

  static std::optional<memory::VirtualAddress> mapped;
  if (!mapped) {
    // The HPET driver keeps the block for the kernel already: a mapping of the test's own is all
    // this needs.
    const memory::PhysicalAddress registers{(*hpet)->address.address};
    const memory::PhysicalAddress page = registers.align_down(memory::PAGE_SIZE);
    const auto at = memory::vmm::kernel_space()->map_mmio(page, memory::PAGE_SIZE);
    if (!at || registers.value() - page.value() + 0x400 > memory::PAGE_SIZE) {
      return std::nullopt;
    }

    mapped =
        *at + static_cast<memory::VirtualAddress::OffsetType>(registers.value() - page.value());
  }

  const hw::MmioResource registers{*mapped};
  const auto capabilities = registers.read<std::uint64_t>(CAPABILITIES);
  const unsigned timer = static_cast<unsigned>((capabilities >> 8) & 0x1F);
  const auto period_fs = static_cast<std::uint32_t>(capabilities >> 32);
  const auto routes =
      static_cast<std::uint32_t>(registers.read<std::uint64_t>(timer_config(timer)) >> 32);

  // Pins 16-23 are the PCI lines, which nothing else here drives.
  const std::uint32_t pci_lines = routes & 0x00FF0000u;
  if (timer < 2 || pci_lines == 0 || period_fs == 0) {
    return std::nullopt;
  }

  return Comparator{.registers = registers,
                    .timer = timer,
                    .gsi = static_cast<std::uint32_t>(std::countr_zero(pci_lines)),
                    .ticks_per_ms = 1'000'000'000'000ull / period_fs};
}

struct Fired {
  const Comparator* comparator;
  std::atomic<std::uint32_t> count{0};
};

// Clears the comparator's status, which lets go of a level-triggered line: the IOAPIC still waits
// for the end of the interrupt, which the interrupt manager sends after this.
hw::interrupts::InterruptStatus on_fire(const hw::interrupts::Event&,
                                        void* const context) noexcept {
  auto* fired = static_cast<Fired*>(context);
  fired->comparator->registers.write<std::uint64_t>(STATUS, fired->comparator->mask());
  fired->count.fetch_add(1, std::memory_order_release);
  return hw::interrupts::InterruptStatus::Handled;
}

void arm(const Comparator& comparator, const bool level) noexcept {
  const hw::MmioResource& registers = comparator.registers;
  const std::uint64_t config = registers.read<std::uint64_t>(timer_config(comparator.timer));
  const std::uint64_t armed = (config & ~(TIMER_LEVEL | (0x1Full << TIMER_ROUTE_SHIFT))) |
                              TIMER_ENABLE | (level ? TIMER_LEVEL : 0) |
                              (std::uint64_t{comparator.gsi} << TIMER_ROUTE_SHIFT);
  registers.write<std::uint64_t>(timer_config(comparator.timer), armed);
  registers.write<std::uint64_t>(timer_comparator(comparator.timer),
                                 registers.read<std::uint64_t>(COUNTER) + comparator.ticks_per_ms);
}

void disarm(const Comparator& comparator) noexcept {
  const hw::MmioResource& registers = comparator.registers;
  const std::uint64_t config = registers.read<std::uint64_t>(timer_config(comparator.timer));
  registers.write<std::uint64_t>(timer_config(comparator.timer), config & ~TIMER_ENABLE);
  registers.write<std::uint64_t>(STATUS, comparator.mask());
}

// Fires the comparator twice through its pin in one trigger mode, and says how many arrived.
[[nodiscard]] std::uint32_t fire_twice(const Comparator& comparator, const bool level) noexcept {
  Fired fired{.comparator = &comparator};
  hw::interrupts::InterruptRegistration registration{&on_fire, &fired};
  hw::interrupts::InterruptManager::register_handler(HPET_VECTOR, &registration);

  const auto trigger = level ? hw::apic::TriggerMode::Level : hw::apic::TriggerMode::Edge;
  const auto routed = hw::apic::io_apic_manager.route_direct_gsi(
      comparator.gsi, HPET_VECTOR, hw::percpu::lapic().id(), hw::apic::PinPolarity::High, trigger,
      false);
  KEXPECT(routed.has_value());

  for (std::uint32_t round = 1; routed && round <= 2; ++round) {
    arm(comparator, level);
    KEXPECT(support::wait_for([&] { return fired.count.load(std::memory_order_acquire) >= round; },
                              Duration::seconds(2)));
  }

  disarm(comparator);
  (void)hw::apic::io_apic_manager.mask_gsi(comparator.gsi);
  hw::interrupts::InterruptManager::unregister_handler(HPET_VECTOR, &registration);
  return fired.count.load();
}
}  // namespace

KTEST(IoApic, an_hpet_comparator_interrupts_through_its_pin) {
  const auto found = comparator();
  if (!found) {
    KTEST_SKIP("no HPET comparator that can drive a PCI interrupt line");
  }

  // The counter has to run, and the legacy routes must not take the comparators over.
  const std::uint64_t config = found->registers.read<std::uint64_t>(CONFIG);
  found->registers.write<std::uint64_t>(CONFIG, (config | ENABLE) & ~LEGACY_ROUTES);

  utils::logger::info("IoApic: HPET timer {} on GSI {}, remapped: {}\n", found->timer, found->gsi,
                      hw::iommu::status().interrupt_remapping);
  KEXPECT_EQ(fire_twice(*found, false), 2u);
  KEXPECT_EQ(fire_twice(*found, true), 2u);

  found->registers.write<std::uint64_t>(CONFIG, config);
}
}  // namespace kernel::testing
