// PCI and the IOMMU, against QEMU's edu device (1234:11e8): a DMA engine with 4 KiB of its own at
// device address 0x40000, and an interrupt it raises on request. The boots that have one, with an
// IOMMU in front (-device intel-iommu or amd-iommu, and -device edu), run all of this; the others
// run what needs neither, and skip the rest.
//
// What it shows: a function reaches the memory its domain maps, as mapped, and nothing else, not
// even with the physical address of a frame; a mapping that is gone is gone for the device too, at
// once; and an MSI arrives through the remapping table, and stops arriving when its entry goes.
#include "hal/iommu/iommu.hpp"

#include <array>
#include <atomic>
#include <chrono.hpp>
#include <cstdint>
#include <optional>

#include "../sched/support.hpp"
#include "core/ipc/driver_caps.hpp"
#include "drivers/pci.hpp"
#include "hal/apic/ioapic.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/io.hpp"
#include "hal/smp/percpu.hpp"
#include "ktest.hpp"
#include "memory/memory.hpp"
#include "memory/pmm.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "pci_support.hpp"
#include "sched/sleep.hpp"

namespace kernel::testing {
namespace {
namespace iommu = hw::iommu;
namespace pci = drivers::pci;
using klib::Duration;
using memory::DirectMap;
using memory::PAGE_SIZE;
using memory::PhysicalAddress;
using memory::vmm::IoAccess;

constexpr std::uint16_t EDU_VENDOR = 0x1234;
constexpr std::uint16_t EDU_DEVICE = 0x11E8;
constexpr std::size_t EDU_ID = 0x00;
constexpr std::size_t EDU_LIVENESS = 0x04;
constexpr std::size_t EDU_IRQ_STATUS = 0x24;
constexpr std::size_t EDU_IRQ_RAISE = 0x60;
constexpr std::size_t EDU_IRQ_ACK = 0x64;
constexpr std::size_t EDU_DMA_SOURCE = 0x80;
constexpr std::size_t EDU_DMA_DESTINATION = 0x88;
constexpr std::size_t EDU_DMA_COUNT = 0x90;
constexpr std::size_t EDU_DMA_COMMAND = 0x98;
constexpr std::uint64_t EDU_BUFFER = 0x40000;  // The device's own memory, as its DMA sees it.
constexpr std::uint64_t DMA_START = 1u << 0;
constexpr std::uint64_t DMA_TO_MEMORY = 1u << 1;

// Nobody else uses it; see tests/kernel/hal/interrupts.cpp for the others.
constexpr std::uint8_t EDU_VECTOR = 0xCC;

// IOVAs below 256 MiB: the edu masks its DMA addresses to 28 bits.
constexpr std::uint64_t IOVA = 0x100000;

struct Edu {
  pci::Address address;
  hw::MmioResource registers;

  [[nodiscard]] iommu::Source source() const noexcept {
    return {address.segment, address.requester_id()};
  }
};

// The edu device with its registers mapped, memory decoding and bus mastering on; mapped once.
[[nodiscard]] std::optional<Edu> edu() noexcept {
  static std::optional<Edu> found;
  if (found) {
    return found;
  }

  const auto function = pci_support::find(EDU_VENDOR, EDU_DEVICE);
  if (!function) {
    return std::nullopt;
  }

  const auto bar = pci_support::memory_bar(*function, 0);
  if (!bar) {
    return std::nullopt;
  }

  // Not map_device_registers(): that would keep the BAR from the user tests' driver for good.
  const auto mapped = memory::vmm::kernel_space()->map_mmio(bar->base, bar->size);
  if (!mapped) {
    return std::nullopt;
  }

  if (!pci_support::set_command(*function,
                                pci_support::COMMAND_MEMORY | pci_support::COMMAND_BUS_MASTER)) {
    return std::nullopt;
  }

  found = Edu{.address = *function, .registers = hw::MmioResource{*mapped}};
  return found;
}

// Copies @p bytes with the edu's DMA engine and waits for it: from memory at @p iova into the
// device's buffer, or back. The engine runs on a 100 ms timer of QEMU's.
[[nodiscard]] bool dma(const Edu& device, const std::uint64_t iova, const std::size_t bytes,
                       const bool to_memory) noexcept {
  device.registers.write<std::uint64_t>(EDU_DMA_SOURCE, to_memory ? EDU_BUFFER : iova);
  device.registers.write<std::uint64_t>(EDU_DMA_DESTINATION, to_memory ? iova : EDU_BUFFER);
  device.registers.write<std::uint64_t>(EDU_DMA_COUNT, bytes);
  device.registers.write<std::uint64_t>(EDU_DMA_COMMAND,
                                        DMA_START | (to_memory ? DMA_TO_MEMORY : 0));
  return support::wait_for(
      [&] { return (device.registers.read<std::uint64_t>(EDU_DMA_COMMAND) & DMA_START) == 0; },
      Duration::seconds(5));
}

// The edu masks the addresses it puts on the bus to 28 bits.
constexpr std::uint64_t EDU_REACH = std::uint64_t{1} << 28;

// A zeroed page of the kernel's, freed again when this goes.
class Frame {
  PhysicalAddress m_phys{};

 public:
  Frame() noexcept {
    m_phys = memory::pmm::alloc_pages_zeroed(memory::pmm::PageMobility::Unmovable, 0)
                 .value_or(PhysicalAddress{});
  }

  // One the edu can name by its physical address, below 256 MiB: whatever else the allocator
  // offers on the way is held until one comes, and given back then.
  struct Low {};
  explicit Frame(Low) noexcept {
    static std::array<PhysicalAddress, 4096> passed{};
    std::size_t held = 0;
    while (held < passed.size()) {
      const auto page = memory::pmm::alloc_pages_zeroed(memory::pmm::PageMobility::Unmovable, 0);
      if (!page) {
        break;
      }

      if (page->value() < EDU_REACH) {
        m_phys = *page;
        break;
      }

      passed[held++] = *page;
    }

    for (std::size_t i = 0; i < held; ++i) {
      memory::pmm::free_pages(passed[i]);
    }
  }
  ~Frame() noexcept {
    if (!m_phys.is_null()) {
      memory::pmm::free_pages(m_phys);
    }
  }

  Frame(const Frame&) = delete;
  Frame& operator=(const Frame&) = delete;

  [[nodiscard]] bool valid() const noexcept { return !m_phys.is_null(); }
  [[nodiscard]] PhysicalAddress phys() const noexcept { return m_phys; }
  [[nodiscard]] std::uint8_t* bytes() const noexcept {
    return DirectMap::phys_to_virt(m_phys).as<std::uint8_t>();
  }

  void fill(const std::uint8_t seed) const noexcept {
    for (std::size_t i = 0; i < PAGE_SIZE; ++i) {
      bytes()[i] = static_cast<std::uint8_t>(seed + i * 7);
    }
  }

  [[nodiscard]] bool holds(const std::uint8_t seed) const noexcept {
    for (std::size_t i = 0; i < PAGE_SIZE; ++i) {
      if (bytes()[i] != static_cast<std::uint8_t>(seed + i * 7)) {
        return false;
      }
    }

    return true;
  }
};

// A domain for the test, gone with it.
class TestDomain {
  iommu::Domain* m_domain{nullptr};

 public:
  TestDomain() noexcept : m_domain(iommu::create_domain().value_or(nullptr)) {}
  ~TestDomain() noexcept { iommu::destroy_domain(m_domain); }

  TestDomain(const TestDomain&) = delete;
  TestDomain& operator=(const TestDomain&) = delete;

  [[nodiscard]] bool valid() const noexcept { return m_domain != nullptr; }
  [[nodiscard]] iommu::Domain& operator*() const noexcept { return *m_domain; }
};

// Puts @p seed's pattern into the edu's own buffer, through a domain of its own for the moment.
[[nodiscard]] bool load_device_buffer(const Edu& device, const std::uint8_t seed) noexcept {
  const Frame source;
  const TestDomain domain;
  if (!source.valid() || !domain.valid()) {
    return false;
  }

  source.fill(seed);
  return iommu::map(*domain, IOVA, source.phys(), PAGE_SIZE, IoAccess::Read) &&
         iommu::attach(*domain, device.source()) && dma(device, IOVA, PAGE_SIZE, false) &&
         iommu::detach(*domain, device.source());
}

// What a fault record says beyond who faulted. QEMU's AMD-Vi logs IO_PAGE_FAULT events with the
// address left 0 and its own permission bits where the spec has the RW flag, and logs nothing for
// an interrupt that a disabled remapping entry blocks; the kernel reads events as the spec has
// them, so those details are only checked on VT-d.
[[nodiscard]] bool faults_say_where() noexcept {
  return iommu::status().kind == iommu::Kind::IntelVtd;
}

#define REQUIRE_DMA_REMAPPING_AND_EDU(device)                                         \
  const auto device = edu();                                                          \
  if (!device || !iommu::status().dma_remapping) {                                    \
    KTEST_SKIP("needs the edu device behind an IOMMU (-device edu, an IOMMU first)"); \
  }
}  // namespace

// Configuration space through ECAM, which is all the kernel does of PCI: the host bridge is at
// 00:00.0, a function that is not there reads as all ones, and what no window covers, or does not
// fit in a function's 4 KiB, is refused.
KTEST(Pci, configuration_space_answers_through_ecam) {
  const pci::Address host{};
  const auto class_code = pci::read<std::uint32_t>(host, pci_support::CLASS);
  if (!class_code) {
    KTEST_SKIP("no ECAM (MCFG) on this machine");
  }

  KEXPECT_EQ(*class_code >> 16, 0x0600u);  // Bridge, host.
  KEXPECT_EQ(pci::read<std::uint16_t>(pci::Address{.bus = 255, .device = 31, .function = 7},
                                      pci_support::VENDOR_ID)
                 .value_or(0),
             0xFFFFu);
  KEXPECT_EQ(pci::read<std::uint32_t>(host, 0x1000).error_or(Error::Success), Error::OutOfBounds);
  KEXPECT_EQ(pci::read<std::uint32_t>(host, 0x0002).error_or(Error::Success), Error::OutOfBounds);
  KEXPECT_EQ(pci::read<std::uint8_t>(pci::Address{.segment = 0x7FFF}, 0).error_or(Error::Success),
             Error::OutOfBounds);
}

// The edu's registers through BAR 0: its ID, and the liveness register, which hands back the
// complement of what was written.
KTEST(Pci, the_edu_answers_through_its_bar) {
  const auto device = edu();
  if (!device) {
    KTEST_SKIP("no edu device (-device edu)");
  }

  KEXPECT_EQ(device->registers.read<std::uint32_t>(EDU_ID) & 0xFF, 0xEDu);
  device->registers.write<std::uint32_t>(EDU_LIVENESS, 0x12345678);
  KEXPECT_EQ(device->registers.read<std::uint32_t>(EDU_LIVENESS), ~0x12345678u);
  KEXPECT(pci_support::capability(device->address, pci_support::CAP_MSI).has_value());
}

// A domain's tables, without a device: what is mapped translates, nothing is mapped twice, and
// addresses out of reach are refused.
KTEST(Iommu, a_domain_maps_and_unmaps) {
  if (!iommu::status().dma_remapping) {
    KTEST_SKIP("no IOMMU translating DMA");
  }

  const TestDomain domain;
  const Frame frame;
  KREQUIRE(domain.valid() && frame.valid());

  KEXPECT(iommu::map(*domain, IOVA, frame.phys(), PAGE_SIZE, IoAccess::ReadWrite));
  KEXPECT_EQ(iommu::translate(*domain, IOVA + 0x123).value_or(PhysicalAddress{}),
             frame.phys() + 0x123);
  KEXPECT_EQ(
      iommu::map(*domain, IOVA, frame.phys(), PAGE_SIZE, IoAccess::Read).error_or(Error::Success),
      Error::AlreadyMapped);
  KEXPECT_EQ(iommu::map(*domain, IOVA + 1, frame.phys(), PAGE_SIZE, IoAccess::Read)
                 .error_or(Error::Success),
             Error::InvalidAlignment);
  KEXPECT_EQ(
      iommu::map(*domain, iommu::status().iova_limit, frame.phys(), PAGE_SIZE, IoAccess::Read)
          .error_or(Error::Success),
      Error::OutOfBounds);

  iommu::unmap(*domain, IOVA, PAGE_SIZE);
  KEXPECT(!iommu::translate(*domain, IOVA).has_value());
}

// The device reads one page through its domain and writes another: what lands is what was there.
KTEST(Iommu, a_device_reaches_what_its_domain_maps) {
  REQUIRE_DMA_REMAPPING_AND_EDU(device);

  const TestDomain domain;
  const Frame from;
  const Frame to;
  KREQUIRE(domain.valid() && from.valid() && to.valid());
  from.fill(0x31);

  KREQUIRE(iommu::map(*domain, IOVA, from.phys(), PAGE_SIZE, IoAccess::Read));
  KREQUIRE(iommu::map(*domain, IOVA + PAGE_SIZE, to.phys(), PAGE_SIZE, IoAccess::ReadWrite));
  KREQUIRE(iommu::attach(*domain, device->source()));

  KEXPECT(dma(*device, IOVA, PAGE_SIZE, false));
  KEXPECT(dma(*device, IOVA + PAGE_SIZE, PAGE_SIZE, true));
  KEXPECT(to.holds(0x31));

  // One domain at a time.
  const TestDomain other;
  KREQUIRE(other.valid());
  KEXPECT_EQ(iommu::attach(*other, device->source()).error_or(Error::Success), Error::InvalidState);
  KEXPECT(iommu::detach(*domain, device->source()));
  KEXPECT_EQ(iommu::detach(*domain, device->source()).error_or(Error::Success), Error::NotFound);
}

// Deny by default: a device in no domain cannot write to memory, not even at a frame's physical
// address, which is what it would have reached without an IOMMU. The IOMMU says so.
KTEST(Iommu, a_device_in_no_domain_reaches_nothing) {
  REQUIRE_DMA_REMAPPING_AND_EDU(device);

  const Frame target{Frame::Low{}};
  if (!target.valid()) {
    KTEST_SKIP("no free page below 256 MiB for the edu to aim at");
  }

  KREQUIRE(load_device_buffer(*device, 0x47));
  target.fill(0x99);

  const std::uint64_t faults = iommu::fault_count();
  KEXPECT(dma(*device, target.phys().value(), PAGE_SIZE, true));
  KEXPECT(target.holds(0x99));
  KEXPECT_GT(iommu::fault_count(), faults);

  const auto fault = iommu::last_fault();
  KREQUIRE(fault.has_value());
  KEXPECT(fault->source == device->source());
  KEXPECT(fault->write || !faults_say_where());
}

// A fault raises an interrupt of its own: it is counted without anyone asking for the count.
KTEST(Iommu, a_fault_raises_an_interrupt) {
  REQUIRE_DMA_REMAPPING_AND_EDU(device);
  if (!iommu::status().fault_interrupts) {
    KTEST_SKIP("the IOMMU cannot interrupt the CPU that set it up");
  }

  const Frame target{Frame::Low{}};
  if (!target.valid()) {
    KTEST_SKIP("no free page below 256 MiB for the edu to aim at");
  }

  (void)iommu::fault_count();  // What the IOMMU recorded so far is out of the way.
  const std::uint64_t interrupts = iommu::fault_interrupts();
  KEXPECT(dma(*device, target.phys().value(), PAGE_SIZE, true));
  KEXPECT(support::wait_for([&] { return iommu::fault_interrupts() > interrupts; },
                            Duration::seconds(2)));
}

// Within a domain, only what is mapped and only as mapped: a write to a page mapped read-only,
// and a write where nothing is mapped, both fault and change nothing.
KTEST(Iommu, a_device_gets_only_what_is_mapped_as_mapped) {
  REQUIRE_DMA_REMAPPING_AND_EDU(device);

  const TestDomain domain;
  const Frame read_only;
  KREQUIRE(domain.valid() && read_only.valid());
  KREQUIRE(load_device_buffer(*device, 0x10));
  read_only.fill(0xC3);

  KREQUIRE(iommu::map(*domain, IOVA, read_only.phys(), PAGE_SIZE, IoAccess::Read));
  KREQUIRE(iommu::attach(*domain, device->source()));

  std::uint64_t faults = iommu::fault_count();
  KEXPECT(dma(*device, IOVA, PAGE_SIZE, true));
  KEXPECT(read_only.holds(0xC3));
  KEXPECT_GT(iommu::fault_count(), faults);

  faults = iommu::fault_count();
  KEXPECT(dma(*device, IOVA + 16 * PAGE_SIZE, PAGE_SIZE, true));
  KEXPECT_GT(iommu::fault_count(), faults);
  const auto fault = iommu::last_fault();
  KREQUIRE(fault.has_value());
  KEXPECT(fault->source == device->source());
  if (faults_say_where()) {
    KEXPECT_EQ(fault->address, IOVA + 16 * PAGE_SIZE);
  }

  KEXPECT(iommu::detach(*domain, device->source()));
}

// Once unmap() is back, the device cannot use the mapping any more, though it used it a moment
// ago and the IOMMU may well have cached it: the frame could go to someone else now.
KTEST(Iommu, an_unmapped_page_is_gone_for_the_device_at_once) {
  REQUIRE_DMA_REMAPPING_AND_EDU(device);

  const TestDomain domain;
  const Frame frame;
  const Frame next;
  KREQUIRE(domain.valid() && frame.valid() && next.valid());
  KREQUIRE(load_device_buffer(*device, 0x55));
  next.fill(0x66);

  KREQUIRE(iommu::map(*domain, IOVA, frame.phys(), PAGE_SIZE, IoAccess::ReadWrite));
  KREQUIRE(iommu::map(*domain, IOVA + PAGE_SIZE, next.phys(), PAGE_SIZE, IoAccess::Read));
  KREQUIRE(iommu::attach(*domain, device->source()));
  KEXPECT(dma(*device, IOVA, PAGE_SIZE, true));
  KEXPECT(frame.holds(0x55));

  // Something else in the device's buffer, for a write that went through to show.
  KEXPECT(dma(*device, IOVA + PAGE_SIZE, PAGE_SIZE, false));
  iommu::unmap(*domain, IOVA, PAGE_SIZE);
  const std::uint64_t faults = iommu::fault_count();
  KEXPECT(dma(*device, IOVA, PAGE_SIZE, true));
  KEXPECT(frame.holds(0x55));
  KEXPECT_GT(iommu::fault_count(), faults);
  KEXPECT(iommu::detach(*domain, device->source()));
}

// A buffer from a DMA pool, in a domain: the pool hands out IOVAs rather than physical addresses,
// the device reaches the buffer through them, and loses it once the buffer is freed.
KTEST(Iommu, a_pool_buffer_in_a_domain_is_reached_at_its_iovas) {
  REQUIRE_DMA_REMAPPING_AND_EDU(device);

  constexpr auto ALL = core::ipc::CapRights::DriverFull;
  auto pool = core::ipc::DmaPool::create(4 * PAGE_SIZE);
  auto raw = iommu::create_domain();
  KREQUIRE(pool.has_value() && raw.has_value());
  auto domain = core::ipc::DmaDomain::create(*raw);
  if (!domain) {
    iommu::destroy_domain(*raw);
    KREQUIRE(domain.has_value());
  }

  memory::vmm::AddressSpace& space = *memory::vmm::kernel_space();
  std::array<core::ipc::DmaSegment, 2> segments{};
  const auto buffer =
      (*pool)->allocate(space, ALL, 2 * PAGE_SIZE, false, memory::vmm::CacheMode::WriteBack,
                        segments, &**domain, ALL);
  KREQUIRE(buffer.has_value());

  const std::uint64_t first = segments[0].phys_addr.value();
  KEXPECT_EQ(buffer->first_phys_addr.value(), first);
  KEXPECT_EQ(segments[1].phys_addr.value(), first + PAGE_SIZE);
  KEXPECT(first >= (std::uint64_t{1} << 20) && first + 2 * PAGE_SIZE <= EDU_REACH);
  KEXPECT(iommu::translate((*domain)->domain(), first).has_value());

  auto* const bytes = buffer->virt_addr.as<std::uint8_t>();
  for (std::size_t i = 0; i < PAGE_SIZE; ++i) {
    bytes[i] = static_cast<std::uint8_t>(0x29 + i * 7);
    bytes[PAGE_SIZE + i] = 0;
  }

  KREQUIRE(iommu::attach((*domain)->domain(), device->source()));
  KEXPECT(dma(*device, first, PAGE_SIZE, false));
  KEXPECT(dma(*device, first + PAGE_SIZE, PAGE_SIZE, true));
  bool copied = true;
  for (std::size_t i = 0; i < PAGE_SIZE; ++i) {
    copied = copied && bytes[PAGE_SIZE + i] == static_cast<std::uint8_t>(0x29 + i * 7);
  }

  KEXPECT(copied);
  KEXPECT((*pool)->free(space, ALL, buffer->virt_addr));
  KEXPECT(!iommu::translate((*domain)->domain(), first).has_value());

  const std::uint64_t faults = iommu::fault_count();
  KEXPECT(dma(*device, first, PAGE_SIZE, true));
  KEXPECT_GT(iommu::fault_count(), faults);
  KEXPECT(iommu::detach((*domain)->domain(), device->source()));
}

// The edu's MSI, through an entry of the remapping table, arrives at the vector and CPU the entry
// names. Once the entry is released, the same message is refused.
KTEST(Iommu, an_msi_arrives_through_its_remapping_entry) {
  const auto device = edu();
  if (!device || !iommu::status().interrupt_remapping) {
    KTEST_SKIP("needs the edu device and interrupt remapping");
  }

  static std::atomic<std::uint32_t> arrived{0};
  arrived.store(0);
  hw::interrupts::InterruptRegistration registration{
      +[](const hw::interrupts::Event&, void*) noexcept {
        arrived.fetch_add(1, std::memory_order_release);
        return hw::interrupts::InterruptStatus::Handled;
      },
      nullptr};
  hw::interrupts::InterruptManager::register_handler(EDU_VECTOR, &registration);

  const auto route = iommu::remap_msi(
      device->source(),
      iommu::Interrupt{.destination = hw::percpu::lapic().id(), .vector = EDU_VECTOR});
  KREQUIRE(route.has_value());
  KREQUIRE(pci_support::enable_msi(device->address, route->address, route->data));

  constexpr std::uint32_t RAISED = 0x1234;
  device->registers.write<std::uint32_t>(EDU_IRQ_RAISE, RAISED);
  KEXPECT(support::wait_for([] { return arrived.load(std::memory_order_acquire) != 0; },
                            Duration::seconds(2)));
  device->registers.write<std::uint32_t>(EDU_IRQ_ACK,
                                         device->registers.read<std::uint32_t>(EDU_IRQ_STATUS));

  iommu::release(route->handle);
  const std::uint32_t before = arrived.load();
  const std::uint64_t faults = iommu::fault_count();
  device->registers.write<std::uint32_t>(EDU_IRQ_RAISE, RAISED);
  (void)sched::sleep_for(Duration::milliseconds(100));
  KEXPECT_EQ(arrived.load(), before);
  if (faults_say_where()) {
    KEXPECT_GT(iommu::fault_count(), faults);
  }

  device->registers.write<std::uint32_t>(EDU_IRQ_ACK,
                                         device->registers.read<std::uint32_t>(EDU_IRQ_STATUS));

  KEXPECT(pci_support::disable_msi(device->address));
  hw::interrupts::InterruptManager::unregister_handler(EDU_VECTOR, &registration);
}

// A multi-message MSI goes through a block of entries: the function's message number, in the low
// bits of the data, picks the entry, and each delivers its own vector. The edu has one message,
// so it stands in for a function with four by sending each number in turn, which is all a
// function with Multiple Message Enable does to the data.
KTEST(Iommu, each_message_of_a_multi_message_msi_has_an_entry_of_its_own) {
  const auto device = edu();
  if (!device || !iommu::status().interrupt_remapping) {
    KTEST_SKIP("needs the edu device and interrupt remapping");
  }

  using hw::interrupts::InterruptManager;
  constexpr std::uint32_t MESSAGES = 4;
  const std::uint32_t cpu = hw::percpu::id();
  const auto first = InterruptManager::allocate_vectors(cpu, MESSAGES);
  KREQUIRE(first.has_value());

  static std::array<std::atomic<std::uint32_t>, MESSAGES> arrived{};
  static std::atomic<std::uint8_t> base{0};
  for (auto& count : arrived) {
    count.store(0);
  }

  base.store(*first);
  hw::interrupts::InterruptRegistration registration{
      +[](const hw::interrupts::Event& event, void*) noexcept {
        arrived[event.vector - base.load()].fetch_add(1, std::memory_order_release);
        return hw::interrupts::InterruptStatus::Handled;
      },
      nullptr};
  InterruptManager::register_handler(cpu, *first, MESSAGES, &registration);

  const auto route = iommu::remap_msi(
      device->source(), iommu::Interrupt{.destination = hw::percpu::lapic().id(), .vector = *first},
      MESSAGES);
  KREQUIRE(route.has_value());
  KEXPECT_EQ(route->handle.count, MESSAGES);
  KEXPECT_EQ(route->data % MESSAGES, 0u);
  KEXPECT(iommu::remap_msi(
              device->source(),
              iommu::Interrupt{.destination = hw::percpu::lapic().id(), .vector = *first}, 3)
              .error() == Error::InvalidArgument);

  constexpr std::uint32_t RAISED = 0x55;
  for (std::uint32_t i = 0; i < MESSAGES; ++i) {
    KREQUIRE(pci_support::enable_msi(device->address, route->address, route->data | i));
    device->registers.write<std::uint32_t>(EDU_IRQ_RAISE, RAISED);
    KEXPECT(support::wait_for([i] { return arrived[i].load(std::memory_order_acquire) == 1; },
                              Duration::seconds(2)));
    device->registers.write<std::uint32_t>(EDU_IRQ_ACK,
                                           device->registers.read<std::uint32_t>(EDU_IRQ_STATUS));
  }

  for (std::uint32_t i = 0; i < MESSAGES; ++i) {
    KEXPECT_EQ(arrived[i].load(), 1u);
  }

  KEXPECT(pci_support::disable_msi(device->address));
  iommu::release(route->handle);
  InterruptManager::unregister_handler(cpu, *first, MESSAGES, &registration);
  InterruptManager::free_vectors(cpu, *first, MESSAGES);
}

// With interrupt remapping, moving an MSI to another CPU changes nothing for the function: its
// message stays, and the IOMMU entries point at the other CPU's vectors. The old vectors are gone
// once the move returns, so an interrupt the edu raises after it arrives only if the entries took
// it to the new ones.
KTEST(Iommu, an_msi_moves_to_another_cpu_with_its_message_unchanged) {
  const auto device = edu();
  if (!device || !iommu::status().interrupt_remapping) {
    KTEST_SKIP("needs the edu device and interrupt remapping");
  }

  const std::uint32_t self = hw::percpu::id();
  const std::uint32_t other = support::last_cpu();
  if (other == self) {
    KTEST_SKIP("needs a second CPU");
  }

  auto notification = core::ipc::Notification::create();
  auto handler = core::ipc::IrqHandler::create_msi(device->source(), self);
  KREQUIRE(notification.has_value() && handler.has_value());
  KREQUIRE(
      (*handler)->set_notification(core::ipc::CapRights::Manage, **notification, 1).has_value());

  const auto message = (*handler)->msi_message();
  KREQUIRE(pci_support::enable_msi(device->address, message.address, message.data));

  constexpr std::uint32_t RAISED = 0x77;
  const auto raise = [&] {
    device->registers.write<std::uint32_t>(EDU_IRQ_RAISE, RAISED);
    const auto bits = (*notification)->wait_for(Duration::seconds(2));
    device->registers.write<std::uint32_t>(EDU_IRQ_ACK,
                                           device->registers.read<std::uint32_t>(EDU_IRQ_STATUS));
    return bits && *bits == 1;
  };

  KEXPECT(raise());

  // The lowest free vector of the other CPU taken first, which is likely the number the handler
  // has here, so that the entries have to change their vector as well as their CPU.
  using hw::interrupts::InterruptManager;
  const std::uint8_t old_vector = (*handler)->vector();
  const auto in_the_way = InterruptManager::allocate_vectors(other);
  KREQUIRE(in_the_way.has_value());

  const auto moved = (*handler)->move_to(core::ipc::CapRights::Manage, other);
  KREQUIRE(moved.has_value());
  KEXPECT(moved->address == message.address && moved->data == message.data);
  KEXPECT(!(*handler)->is_moving());
  KEXPECT_NE((*handler)->vector(), old_vector);
  KEXPECT(raise());
  KEXPECT_EQ((*handler)->irq_count(), 2u);

  KEXPECT(pci_support::disable_msi(device->address));
  InterruptManager::free_vectors(other, *in_the_way);
}

// A device takes as many remapping entries as it needs, up to what one function's MSIs can have:
// on AMD-Vi past the page its table starts with, to 512 (2048 in 2048-entry mode, which QEMU does
// not have), and on VT-d as far as the table every device behind the unit shares. An MSI through
// the last entry arrives as any other: on AMD-Vi, that is the device table entry having moved
// with the table as it grew.
KTEST(Iommu, a_device_takes_as_many_remapping_entries_as_it_needs) {
  const auto device = edu();
  if (!device || !iommu::status().interrupt_remapping) {
    KTEST_SKIP("needs the edu device and interrupt remapping");
  }

  using hw::interrupts::InterruptManager;
  const std::uint32_t cpu = hw::percpu::id();
  const auto vector = InterruptManager::allocate_vectors(cpu);
  KREQUIRE(vector.has_value());

  static std::atomic<std::uint32_t> arrived{0};
  arrived.store(0);
  hw::interrupts::InterruptRegistration registration{
      +[](const hw::interrupts::Event&, void*) noexcept {
        arrived.fetch_add(1, std::memory_order_release);
        return hw::interrupts::InterruptStatus::Handled;
      },
      nullptr};
  InterruptManager::register_handler(cpu, *vector, 1, &registration);

  // Every entry the device can have, each pointing at the one vector; too many for the stack.
  static std::array<iommu::Remapped, 2048> taken{};
  const iommu::Interrupt target{.destination = hw::percpu::lapic().id(), .vector = *vector};
  std::size_t count = 0;
  iommu::MsiRoute last{};
  Error stopped = Error::Success;
  while (count < taken.size()) {
    const auto route = iommu::remap_msi(device->source(), target);
    if (!route) {
      stopped = route.error();
      break;
    }

    taken[count++] = route->handle;
    last = *route;
  }

  KEXPECT_GT(count, 256u);
  KEXPECT_LE(count, iommu::status().msi_entries);
  KEXPECT(count == taken.size() || stopped == Error::OutOfMemory);
  if (iommu::status().kind == iommu::Kind::AmdVi) {
    KEXPECT_GE(last.data, 256u);
    KEXPECT_LT(last.data, iommu::status().msi_entries);
    KEXPECT(!iommu::remap_msi(device->source(), target).has_value());
  }

  KREQUIRE(count != 0);
  KREQUIRE(pci_support::enable_msi(device->address, last.address, last.data));
  device->registers.write<std::uint32_t>(EDU_IRQ_RAISE, 1);
  KEXPECT(support::wait_for([] { return arrived.load(std::memory_order_acquire) == 1; },
                            Duration::seconds(2)));
  device->registers.write<std::uint32_t>(EDU_IRQ_ACK,
                                         device->registers.read<std::uint32_t>(EDU_IRQ_STATUS));
  KEXPECT(pci_support::disable_msi(device->address));

  for (std::size_t i = 0; i < count; ++i) {
    iommu::release(taken[i]);
  }

  // All back: the device can have one again.
  const auto again = iommu::remap_msi(device->source(), target);
  KEXPECT(again.has_value());
  if (again) {
    iommu::release(again->handle);
  }

  InterruptManager::unregister_handler(cpu, *vector, 1, &registration);
  InterruptManager::free_vectors(cpu, *vector);
}

// An IOAPIC pin goes through the table too, which can name any APIC ID the IOMMU can: an x2APIC ID
// too wide for a plain redirection entry is fine with extended IDs, and refused without, unless the
// hypervisor reads the extended destination bits of a plain entry.
KTEST(Iommu, ioapic_pins_name_cpus_through_the_table) {
  constexpr std::uint32_t GSI = 22;  // A PCI interrupt line on q35 that nothing here routes.
  constexpr std::uint32_t WIDE_APIC_ID = 300;

  const bool extended = iommu::status().interrupt_remapping
                            ? iommu::status().x2apic_destinations
                            : WIDE_APIC_ID <= hw::apic::max_direct_destination();
  const auto routed = hw::apic::io_apic_manager.route_direct_gsi(
      GSI, EDU_VECTOR, WIDE_APIC_ID, hw::apic::PinPolarity::Low, hw::apic::TriggerMode::Level,
      true);
  if (routed.error_or(Error::Success) == Error::UnmappedGSI) {
    KTEST_SKIP("no IOAPIC pin 22 on this machine");
  }

  KEXPECT_EQ(routed.has_value(), extended);

  // Again, for this CPU: the entry is replaced, and the old one given back.
  KEXPECT(hw::apic::io_apic_manager.route_direct_gsi(GSI, EDU_VECTOR, hw::percpu::lapic().id(),
                                                     hw::apic::PinPolarity::Low,
                                                     hw::apic::TriggerMode::Level, true));
  KEXPECT(hw::apic::io_apic_manager.mask_gsi(GSI));
}
}  // namespace kernel::testing
