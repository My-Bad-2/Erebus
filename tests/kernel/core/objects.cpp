// The objects drivers, threads and processes are handed as capabilities: interrupts, registers,
// DMA buffers, shared memory, threads and processes, and the limits each of them keeps.
#include <boot/limine.h>

#include <macros/ktest.hpp>

import std;
import erebus.base;
import erebus.kernel;
import erebus.ktest.kernel;

#include "../sched/support.hpp"

namespace kernel::testing {
namespace {
namespace ipc = core::ipc;
using ipc::CapId;
using ipc::CapRef;
using ipc::CapRights;
using ipc::CSpace;
using ipc::Endpoint;
using ipc::Message;
using klib::Duration;
using memory::PAGE_SIZE;
using memory::PhysicalAddress;
using memory::VirtualAddress;
using memory::vmm::AccessFlags;
using support::A_MOMENT;
using support::start;
using support::wait_for;

// Nobody else uses it; see tests/kernel/hal/interrupts.cpp for the ones next to it.
constexpr std::uint8_t IRQ_TEST_VECTOR = 0xCB;
constexpr VirtualAddress USER_BASE{0x0000100000000000ul};

template <typename T>
[[nodiscard]] CapRef<T> made(std::expected<CapRef<T>, Error> result) noexcept {
  KEXPECT(result.has_value());
  return result ? std::move(*result) : CapRef<T>{};
}

// Everything let go of so far is destroyed by the time this returns, unless the reclaim worker
// took it first and is still at it: what has to see a destructor done waits for what it does.
void settle() noexcept {
  utils::rcu::barrier();
  ipc::reclaim_now();
}

// Device registers every machine has, and no RAM: the local APIC's.
[[nodiscard]] PhysicalAddress lapic_base() noexcept {
  return PhysicalAddress{
      hw::apic::BaseMsrSchema{hw::read::msr(hw::apic::IA32_APIC_BASE)}.get_base_address()
      << memory::PAGE_SHIFT_4KB};
}
}  // namespace

// A device interrupt arrives as a signal, with the badge it was given, and stops arriving once the
// handler is gone. Vectors that are not meant for devices are refused.
KTEST(IrqHandler, an_interrupt_arrives_as_a_signal) {
  KEXPECT(ipc::IrqHandler::create_vector(14).error() == Error::InvalidArgument);
  KEXPECT(ipc::IrqHandler::create_vector(0xFD).error() == Error::InvalidArgument);

  auto notification = made(ipc::Notification::create());
  auto handler = made(ipc::IrqHandler::create_vector(IRQ_TEST_VECTOR));
  KREQUIRE(notification && handler);

  KEXPECT(handler->set_notification(CapRights::Read, *notification, 8).error() ==
          Error::AccessDenied);
  KEXPECT(handler->set_notification(CapRights::Manage, *notification, 0).error() ==
          Error::InvalidArgument);
  KEXPECT(handler->set_notification(CapRights::Manage, *notification, 8).has_value());

  hw::percpu::lapic().send_self_ipi(IRQ_TEST_VECTOR);
  auto bits = notification->wait_for(Duration::seconds(2));
  KEXPECT(bits && *bits == 8);
  KEXPECT_EQ(handler->irq_count(), 1u);
  KEXPECT(handler->acknowledge(CapRights::Manage).has_value());

  KEXPECT(handler->clear_notification(CapRights::Manage).has_value());
  hw::percpu::lapic().send_self_ipi(IRQ_TEST_VECTOR);
  support::spin_for(Duration::milliseconds(1));
  KEXPECT_EQ(handler->irq_count(), 2u);
  KEXPECT_EQ(notification->poll(), 0u);

  // Gone, it takes its registration along: the vector is nobody's again.
  handler.reset();
  settle();
  hw::percpu::lapic().send_self_ipi(IRQ_TEST_VECTOR);
  support::spin_for(Duration::milliseconds(1));
}

// Device registers, never RAM, and nothing past the end of the region, however it is asked for.
KTEST(MmioRegion, maps_registers_and_never_ram) {
  void* ram = memory::heap::kmalloc(PAGE_SIZE, PAGE_SIZE);
  KREQUIRE(ram != nullptr);
  auto ram_phys =
      memory::DirectMap::virt_to_phys(VirtualAddress{reinterpret_cast<std::uintptr_t>(ram)});
  KREQUIRE(ram_phys.has_value());
  KEXPECT(ipc::MmioRegion::create(*ram_phys, PAGE_SIZE).error() == Error::SecurityViolation);
  memory::heap::kfree(ram);

  KEXPECT(ipc::MmioRegion::create(PhysicalAddress{0xFEE00010}, PAGE_SIZE).error() ==
          Error::InvalidAlignment);
  KEXPECT(ipc::MmioRegion::create(PhysicalAddress{~0xFFFul}, 2 * PAGE_SIZE).error() ==
          Error::OutOfBounds);

  PhysicalAddress lapic = lapic_base();
  auto region = made(ipc::MmioRegion::create(lapic, PAGE_SIZE));
  KREQUIRE(region);

  KEXPECT(region->derive(CapRights::Read, 0, PAGE_SIZE, region->cache()).error() ==
          Error::AccessDenied);
  KEXPECT(region->derive(CapRights::Mint, 0, 2 * PAGE_SIZE, region->cache()).error() ==
          Error::OutOfBounds);
  KEXPECT(region->derive(CapRights::Mint, PAGE_SIZE, PAGE_SIZE, region->cache()).error() ==
          Error::OutOfBounds);
  KEXPECT(region->derive(CapRights::Mint, 0, ~0ul, region->cache()).error() == Error::OutOfBounds);

  auto* space = new memory::vmm::AddressSpace(USER_BASE);
  KEXPECT(region->map_into(*space, CapRights::Write).error() == Error::AccessDenied);
  KEXPECT(region->map_into(*space, CapRights::Read, 0, 2 * PAGE_SIZE).error() ==
          Error::OutOfBounds);
  KEXPECT(region->map_into(*space, CapRights::Read, PAGE_SIZE).error() == Error::OutOfBounds);

  auto mapped = region->map_into(*space, CapRights::Read);
  KREQUIRE(mapped.has_value());
  auto found = space->pagemap().translate(*mapped);
  KEXPECT(found && found->phys_address == lapic);
  KEXPECT(found && !memory::vmm::has_flag(found->flags, AccessFlags::Write));
  delete space;
}

// An MSI gets a vector of its own on its CPU, which nobody may name as a fixed one, and gives it
// back when it goes. Without interrupt remapping, its message names the CPU and the vector
// outright.
KTEST(IrqHandler, an_msi_has_a_vector_of_its_own) {
  using hw::interrupts::InterruptManager;
  hw::iommu::Source host_bridge{};
  std::uint32_t cpu = hw::percpu::id();

  KEXPECT(ipc::IrqHandler::create_msi(host_bridge, hw::smp::possible_cpus()).error() ==
          Error::InvalidArgument);

  auto notification = made(ipc::Notification::create());
  auto first = made(ipc::IrqHandler::create_msi(host_bridge, cpu));
  auto second = made(ipc::IrqHandler::create_msi(host_bridge, cpu));
  KREQUIRE(notification && first && second);

  std::uint8_t vector = first->vector();
  KEXPECT(InterruptManager::is_dynamic_vector(vector));
  KEXPECT(InterruptManager::is_dynamic_vector(second->vector()));
  KEXPECT_NE(vector, second->vector());
  KEXPECT(first->cpu() == std::optional<std::uint32_t>{cpu});
  KEXPECT_EQ(first->vector_count(), 1u);
  KEXPECT(!first->gsi().has_value());
  KEXPECT(ipc::IrqHandler::create_vector(vector).error() == Error::InvalidArgument);

  auto message = first->msi_message();
  KEXPECT_EQ(message.address & 0xFFF00000u, 0xFEE00000u);
  if (!hw::iommu::status().interrupt_remapping) {
    KEXPECT_EQ(message.address, hw::apic::msi_address(hw::smp::entry(cpu).apic_id));
    KEXPECT_EQ(message.data, std::uint32_t{vector});
  }

  // Delivered as any handler's: an IPI to the vector stands in for the device.
  KEXPECT(first->set_notification(CapRights::Manage, *notification, 4).has_value());
  hw::percpu::lapic().send_self_ipi(vector);
  auto bits = notification->wait_for(Duration::seconds(2));
  KEXPECT(bits && *bits == 4);
  KEXPECT(first->acknowledge(CapRights::Manage).has_value());

  // Gone, it gives the vector back: the lowest free one again, so the next to ask gets it. The
  // reclaim worker may be the one destroying it, and taking a remapping entry away waits for the
  // IOMMU, so the vector may take a moment.
  first.reset();
  settle();
  KEXPECT(wait_for(
      [vector, cpu] {
        auto again = InterruptManager::allocate_vectors(cpu);
        if (again) {
          InterruptManager::free_vectors(cpu, *again);
        }

        return again.has_value() && *again <= vector;
      },
      Duration::seconds(2)));
}

// A multi-message MSI has a block of vectors in a row, aligned to its size, as the function puts
// its message number in the low bits of the data. Each message signals its own bit of the badge,
// which therefore has one for each, in a row.
KTEST(IrqHandler, each_message_of_a_multi_message_msi_signals_its_own_bit) {
  hw::iommu::Source host_bridge{};
  std::uint32_t cpu = hw::percpu::id();

  KEXPECT(ipc::IrqHandler::create_msi(host_bridge, cpu, 0).error() == Error::InvalidArgument);
  KEXPECT(ipc::IrqHandler::create_msi(host_bridge, cpu, 3).error() == Error::InvalidArgument);
  KEXPECT(ipc::IrqHandler::create_msi(host_bridge, cpu, 64).error() == Error::InvalidArgument);

  constexpr std::uint32_t MESSAGES = 4;
  auto notification = made(ipc::Notification::create());
  auto block = made(ipc::IrqHandler::create_msi(host_bridge, cpu, MESSAGES));
  KREQUIRE(notification && block);
  KEXPECT_EQ(block->vector_count(), MESSAGES);
  KEXPECT_EQ(block->vector() % MESSAGES, 0u);
  KEXPECT_EQ(block->default_badge(), 0xFu);
  if (!hw::iommu::status().interrupt_remapping) {
    KEXPECT_EQ(block->msi_message().data, std::uint32_t{block->vector()});
  }

  // As many bits as messages, in a row, and nothing else.
  for (std::uint64_t badge : {0x1ul, 0x7ul, 0x1Ful, 0x55ul, 0x0F0Ful}) {
    KEXPECT(block->set_notification(CapRights::Manage, *notification, badge).error() ==
            Error::InvalidArgument);
  }

  KEXPECT(block->set_notification(CapRights::Manage, *notification, 0xF0).has_value());
  for (std::uint32_t i = 0; i < MESSAGES; ++i) {
    hw::percpu::lapic().send_self_ipi(static_cast<std::uint8_t>(block->vector() + i));
    auto bits = notification->wait_for(Duration::seconds(2));
    KEXPECT(bits && *bits == (std::uint64_t{0x10} << i));
  }

  KEXPECT_EQ(block->irq_count(), MESSAGES);
}

// An MSI handler moves to another CPU with its interrupts, onto vectors of that CPU's own, and
// gives the old ones back once nothing can wait on them. With interrupt remapping the message
// stays and the move is done at once; without, the handler takes interrupts on both blocks until
// the driver says the function has the new message. IPIs stand in for the device.
KTEST(IrqHandler, an_msi_moves_to_another_cpu) {
  using hw::interrupts::InterruptManager;
  std::uint32_t self = hw::percpu::id();
  std::uint32_t other = support::last_cpu();
  if (other == self) {
    KTEST_SKIP("needs a second CPU");
  }

  hw::iommu::Source host_bridge{};
  constexpr std::uint32_t MESSAGES = 4;
  auto notification = made(ipc::Notification::create());
  auto block = made(ipc::IrqHandler::create_msi(host_bridge, self, MESSAGES));
  auto fixed = made(ipc::IrqHandler::create_vector(IRQ_TEST_VECTOR));
  KREQUIRE(notification && block && fixed);

  KEXPECT(fixed->move_to(CapRights::Manage, other).error() == Error::NotImplemented);
  fixed.reset();
  KEXPECT(block->move_to(CapRights::Read, other).error() == Error::AccessDenied);
  KEXPECT(block->move_to(CapRights::Manage, hw::smp::possible_cpus()).error() ==
          Error::InvalidArgument);
  KREQUIRE(block->set_notification(CapRights::Manage, *notification, 0xF0).has_value());

  // Staying where it is moves nothing.
  std::uint8_t old_vector = block->vector();
  auto before = block->msi_message();
  auto stay = block->move_to(CapRights::Manage, self);
  KEXPECT(stay && stay->address == before.address && stay->data == before.data);
  KEXPECT_EQ(block->vector(), old_vector);

  auto moved = block->move_to(CapRights::Manage, other);
  KREQUIRE(moved.has_value());
  KEXPECT(block->cpu() == std::optional<std::uint32_t>{other});
  KEXPECT_EQ(block->vector() % MESSAGES, 0u);
  KEXPECT_EQ(block->vector_count(), MESSAGES);

  if (hw::iommu::status().interrupt_remapping) {
    KEXPECT(moved->address == before.address && moved->data == before.data);
    KEXPECT(!block->is_moving());
  } else {
    KEXPECT_EQ(moved->address, hw::apic::msi_address(hw::smp::entry(other).apic_id));
    KEXPECT_EQ(moved->data, std::uint32_t{block->vector()});
    KEXPECT(block->is_moving());
    KEXPECT(block->move_to(CapRights::Manage, self).error() == Error::InvalidState);

    // The old block still listens, for a function that sends the old message yet.
    hw::percpu::lapic().send_self_ipi(static_cast<std::uint8_t>(old_vector + 1));
    auto bits = notification->wait_for(Duration::seconds(2));
    KEXPECT(bits && *bits == 0x20);
    KEXPECT(block->finish_move(CapRights::Manage).has_value());
    KEXPECT(!block->is_moving());
  }

  // The old block is free again here: it, or a lower one, is the lowest free block of four.
  auto again = InterruptManager::allocate_vectors(self, MESSAGES);
  KEXPECT(again.has_value() && *again <= old_vector);
  if (again) {
    InterruptManager::free_vectors(self, *again, MESSAGES);
  }

  // The new block, on the other CPU, each vector with its bit.
  for (std::uint32_t i = 0; i < MESSAGES; ++i) {
    hw::percpu::lapic().send_ipi(hw::smp::entry(other).apic_id,
                                 static_cast<std::uint8_t>(block->vector() + i));
    auto bits = notification->wait_for(Duration::seconds(2));
    KEXPECT(bits && *bits == (std::uint64_t{0x10} << i));
  }

  KEXPECT(block->finish_move(CapRights::Manage).has_value());

  // And back again.
  KEXPECT(block->move_to(CapRights::Manage, self).has_value());
  KEXPECT(block->finish_move(CapRights::Manage).has_value());
  KEXPECT(block->cpu() == std::optional<std::uint32_t>{self});
}

namespace {
// Keeps the CPU it runs on busy with interrupts off for a while, as an IPI call does.
void keep_busy(void*) noexcept { support::spin_for(Duration::milliseconds(50)); }
}  // namespace

// An interrupt that came in on the old vectors before a move, and waits at the old CPU because
// that CPU has interrupts off, is still taken, and signals, before the vectors are given back:
// the move waits for it. Given back first, it would find nothing on the vector, or whoever has it
// next.
KTEST(IrqHandler, a_move_waits_for_what_is_pending_at_the_old_cpu) {
  std::uint32_t self = hw::percpu::id();
  std::uint32_t other = support::last_cpu();
  if (other == self) {
    KTEST_SKIP("needs a second CPU");
  }

  hw::iommu::Source host_bridge{};
  auto notification = made(ipc::Notification::create());
  auto handler = made(ipc::IrqHandler::create_msi(host_bridge, other));
  KREQUIRE(notification && handler);
  KREQUIRE(handler->set_notification(CapRights::Manage, *notification, 2).has_value());
  std::uint8_t vector = handler->vector();

  // The other CPU busy with interrupts off, and an interrupt waiting there for it.
  KREQUIRE(hw::ipi::call(other, &keep_busy, nullptr, hw::ipi::Wait::No).has_value());
  support::spin_for(Duration::milliseconds(5));
  hw::percpu::lapic().send_ipi(hw::smp::entry(other).apic_id, vector);

  KREQUIRE(handler->move_to(CapRights::Manage, self).has_value());
  KEXPECT(handler->finish_move(CapRights::Manage).has_value());
  KEXPECT_EQ(notification->poll(), 2u);
  KEXPECT_EQ(handler->irq_count(), 1u);
}

// DeviceMemory hands out registers, but not memory, not the interrupt range, not the registers
// the kernel drives (the local APIC, the ECAM windows), and not what the CPU cannot address.
KTEST(DeviceMemory, keeps_ram_and_the_kernels_registers_out) {
  auto device = made(ipc::DeviceMemory::create());
  KREQUIRE(device);
  auto create = [&](PhysicalAddress base, std::size_t size, CapRights rights = CapRights::Manage) {
    return device->create_region(rights, base, size, memory::vmm::CacheMode::Uncacheable, nullptr);
  };

  void* ram = memory::heap::kmalloc(PAGE_SIZE, PAGE_SIZE);
  KREQUIRE(ram != nullptr);
  auto ram_phys =
      memory::DirectMap::virt_to_phys(VirtualAddress{reinterpret_cast<std::uintptr_t>(ram)});
  KREQUIRE(ram_phys.has_value());
  KEXPECT(create(*ram_phys, PAGE_SIZE).error() == Error::SecurityViolation);
  memory::heap::kfree(ram);

  KEXPECT(memory::vmm::is_kernel_device(lapic_base(), 1));
  KEXPECT(create(lapic_base(), PAGE_SIZE).error() == Error::SecurityViolation);
  KEXPECT(create(PhysicalAddress{0xFEEFF000}, PAGE_SIZE).error() == Error::SecurityViolation);

  std::array<drivers::pci::ConfigPiece, 4> pieces{};
  if (drivers::pci::user_config(pieces) != 0) {
    KEXPECT(memory::vmm::is_kernel_device(pieces[0].base, PAGE_SIZE));
    KEXPECT(create(pieces[0].base, PAGE_SIZE).error() == Error::SecurityViolation);
  }

  KEXPECT(create(PhysicalAddress{0xFEB00000}, PAGE_SIZE, CapRights::Read).error() ==
          Error::AccessDenied);
  KEXPECT(create(PhysicalAddress{0xFEB00010}, PAGE_SIZE).error() == Error::InvalidAlignment);
  KEXPECT(create(PhysicalAddress{std::uint64_t{1} << 52}, PAGE_SIZE).error() == Error::OutOfBounds);
  KEXPECT(create(PhysicalAddress{~0xFFFul}, 2 * PAGE_SIZE).error() == Error::OutOfBounds);

  // Registers nobody has: a region like any other.
  KEXPECT(!memory::vmm::is_kernel_device(PhysicalAddress{0xFEB00000}, PAGE_SIZE));
  auto region = made(create(PhysicalAddress{0xFEB00000}, PAGE_SIZE));
  KEXPECT(region && region->base() == PhysicalAddress{0xFEB00000} && region->size() == PAGE_SIZE);
}

// Shared memory: two mappings of one object see the same bytes; a part of it sees only its part,
// and no offset, however large, gets anything outside.
KTEST(SharedVmObject, mappings_share_and_a_part_stays_within_its_window) {
  auto shared = made(ipc::SharedVmObject::create(4 * PAGE_SIZE));
  KREQUIRE(shared);
  KEXPECT_EQ(shared->pages(), 4u);

  memory::vmm::AddressSpace& kernel = *memory::vmm::kernel_space();
  AccessFlags rw = AccessFlags::Read | AccessFlags::Write;
  auto one = shared->map_into(kernel, CapRights::ReadWrite, rw);
  auto two = shared->map_into(kernel, CapRights::ReadWrite, rw);
  KREQUIRE(one && two);

  for (std::uint64_t page = 0; page < 4; ++page) {
    (*one + static_cast<VirtualAddress::OffsetType>(page * PAGE_SIZE))
        .as<volatile std::uint64_t>()[0] = 0xF00 + page;
  }

  KEXPECT_EQ((*two + 2 * PAGE_SIZE).as<volatile std::uint64_t>()[0], 0xF02u);

  // A window onto pages 1 and 2.
  auto slice = made(shared->derive(CapRights::Mint, 1, 2));
  KREQUIRE(slice);
  auto in_slice = slice->map_into(kernel, CapRights::Read, AccessFlags::Read);
  KREQUIRE(in_slice.has_value());
  KEXPECT_EQ(in_slice->as<volatile std::uint64_t>()[0], 0xF01u);
  KEXPECT_EQ((*in_slice + PAGE_SIZE).as<volatile std::uint64_t>()[0], 0xF02u);

  // Physical addresses take Manage as well, which a mapping alone does not.
  constexpr CapRights TRANSLATE = CapRights::Read | CapRights::Manage;
  auto page_one = shared->translate(TRANSLATE, 1);
  auto slice_zero = slice->translate(TRANSLATE, 0);
  KEXPECT(page_one && slice_zero && *page_one == *slice_zero);
  KEXPECT(shared->translate(CapRights::Read, 1).error() == Error::AccessDenied);

  // Out of the window, by any route: first pages, page counts, and sizes that would wrap.
  constexpr std::size_t HUGE = std::size_t{1} << 52;
  KEXPECT(slice->translate(TRANSLATE, 2).error() == Error::OutOfBounds);
  KEXPECT(slice->map_into(kernel, CapRights::Read, AccessFlags::Read, HUGE).error() ==
          Error::OutOfBounds);
  KEXPECT(slice->map_into(kernel, CapRights::Read, AccessFlags::Read, 1, HUGE).error() ==
          Error::OutOfBounds);
  KEXPECT(slice->derive(CapRights::Mint, HUGE, 1).error() == Error::OutOfBounds);
  KEXPECT(slice->derive(CapRights::Mint, 1, HUGE).error() == Error::OutOfBounds);
  KEXPECT(slice->derive(CapRights::Mint, 0, 3).error() == Error::OutOfBounds);
  KEXPECT(slice->resize(CapRights::All, 8).error() == Error::InvalidState);

  // And no more than the capability allows.
  KEXPECT(slice->map_into(kernel, CapRights::Read, rw).error() == Error::AccessDenied);
  KEXPECT(shared->map_into(kernel, CapRights::ReadWrite, AccessFlags::Read | AccessFlags::Execute)
              .error() == Error::AccessDenied);
  KEXPECT(shared->derive(CapRights::ReadWrite, 0, 1).error() == Error::AccessDenied);

  KEXPECT(shared->resize(CapRights::Write | CapRights::Manage, 6).has_value());
  KEXPECT_EQ(shared->pages(), 6u);
  KEXPECT(shared->translate(TRANSLATE, 5).has_value());

  KEXPECT(kernel.free(*one).has_value());
  KEXPECT(kernel.free(*two).has_value());
  KEXPECT(kernel.free(*in_slice).has_value());
}

KTEST(SharedVmObject, unmap_range_enforces_rights_bounds_and_discards_pages) {
  auto shared = made(ipc::SharedVmObject::create(2 * PAGE_SIZE));
  KREQUIRE(shared);

  memory::vmm::AddressSpace& kernel = *memory::vmm::kernel_space();
  AccessFlags rw = AccessFlags::Read | AccessFlags::Write;
  auto view = shared->map_into(kernel, CapRights::ReadWrite, rw);
  KREQUIRE(view);

  auto* p0 = view->as<volatile std::uint64_t>();
  auto* p1 = (*view + PAGE_SIZE).as<volatile std::uint64_t>();
  p0[0] = 0x1122334455667788ul;
  p1[0] = 0xAABBCCDDEEFF0011ul;

  // Shootdown/discard requires both Write and Manage rights.
  KEXPECT(shared->unmap_range(CapRights::Read, 0, 1, false).error() == Error::AccessDenied);
  KEXPECT(shared->unmap_range(CapRights::Write, 0, 1, false).error() == Error::AccessDenied);
  KEXPECT(shared->unmap_range(CapRights::Read | CapRights::Manage, 0, 1, true).error() ==
          Error::AccessDenied);

  // Bounds validation including overflow.
  constexpr CapRights FULL = CapRights::Write | CapRights::Manage;
  KEXPECT(shared->unmap_range(FULL, 3, 0, false).error() == Error::OutOfBounds);
  KEXPECT(shared->unmap_range(FULL, 1, 2, false).error() == Error::OutOfBounds);
  KEXPECT(shared->unmap_range(FULL, 0, 3, true).error() == Error::OutOfBounds);

  // Shootdown-only clears PTEs while keeping backing frames intact on re-fault.
  KEXPECT(shared->unmap_range(FULL, 0, 1, false).has_value());
  KEXPECT_EQ(p0[0], 0x1122334455667788ul);
  KEXPECT_EQ(p1[0], 0xAABBCCDDEEFF0011ul);

  // Discard clears PTEs and frees unpinned frames so re-fault returns zeroes.
  KEXPECT(shared->unmap_range(FULL, 1, 1, true).has_value());
  KEXPECT_EQ(p0[0], 0x1122334455667788ul);
  KEXPECT_EQ(p1[0], 0u);

  KEXPECT(kernel.free(*view).has_value());
}

// DMA buffers come out of a quota, stay where the device was told they are, and only the pool's
// own buffers can be freed through it.
KTEST(DmaPool, buffers_come_from_a_quota_and_stay_put) {
  auto pool = made(ipc::DmaPool::create(4 * PAGE_SIZE));
  KREQUIRE(pool);
  memory::vmm::AddressSpace& kernel = *memory::vmm::kernel_space();
  constexpr CapRights ALL = CapRights::ReadWrite | CapRights::Manage;

  std::array<ipc::DmaSegment, 3> segments{};
  KEXPECT(pool->allocate(kernel, CapRights::ReadWrite, PAGE_SIZE).error() == Error::AccessDenied);
  auto buffer = pool->allocate(kernel, ALL, 3 * PAGE_SIZE, false, memory::vmm::CacheMode::WriteBack,
                               segments);
  KREQUIRE(buffer.has_value());
  KEXPECT_EQ(pool->allocated(), 3 * PAGE_SIZE);
  KEXPECT(buffer->first_phys_addr.value() == segments[0].phys_addr);

  for (std::size_t i = 0; i < segments.size(); ++i) {
    VirtualAddress page =
        buffer->virt_addr + static_cast<VirtualAddress::OffsetType>(i * PAGE_SIZE);
    page.as<volatile std::uint64_t>()[0] = 0xD0 + i;
    auto found = kernel.pagemap().translate(page);
    KEXPECT(found && found->phys_address.value() == segments[i].phys_addr);
  }

  KEXPECT(pool->allocate(kernel, ALL, 2 * PAGE_SIZE).error() == Error::OutOfMemory);
  KEXPECT(pool->free(kernel, ALL, buffer->virt_addr + PAGE_SIZE).error() == Error::NotFound);
  KEXPECT(pool->free(kernel, CapRights::Read, buffer->virt_addr).error() == Error::AccessDenied);
  KEXPECT(pool->free(kernel, ALL, buffer->virt_addr).has_value());
  KEXPECT_EQ(pool->allocated(), 0u);

  auto whole = pool->allocate(kernel, ALL, 4 * PAGE_SIZE, false);
  KREQUIRE(whole.has_value());
  pool.reset();
  settle();

  // The mapping holds the pages of its own: still there, until it goes.
  whole->virt_addr.as<volatile std::uint64_t>()[0] = 1;
  KEXPECT(kernel.free(whole->virt_addr).has_value());
}

// A kernel thread with a ThreadCap does IPC through its own context, and the cap knows when it is
// gone. A call it was to answer when it went fails instead of waiting forever.
KTEST(ThreadCap, follows_its_thread_and_fails_what_it_left_unanswered) {
  auto cspace = made(CSpace::create());
  auto endpoint = made(Endpoint::create());
  KREQUIRE(cspace && endpoint);

  struct Scene {
    Endpoint* endpoint;
    std::atomic<std::uint32_t> answered{0};
  } scene{.endpoint = endpoint.get()};

  // Answers one call, then takes another and leaves without answering it.
  auto thread = made(ipc::ThreadCap::create_kernel_thread(
      "server",
      [](void* arg) noexcept {
        auto* s = static_cast<Scene*>(arg);
        ipc::ThreadIpcContext* ctx = ipc::ThreadCap::current_context();
        KEXPECT(ctx != nullptr);

        Message request{};
        KEXPECT(s->endpoint->recv(*ctx, request, CapRights::Read).has_value());
        KEXPECT(Endpoint::reply(*ctx, Message{0xE1, request.words[0] * 2}).has_value());
        s->answered.fetch_add(1, std::memory_order_release);
        KEXPECT(s->endpoint->recv(*ctx, request, CapRights::Read).has_value());
      },
      &scene, cspace.get()));
  KREQUIRE(thread);
  KEXPECT(thread->is_alive());
  KEXPECT(thread->read_stats(CapRights::Read).has_value());
  KEXPECT(thread->read_stats(CapRights::Write).error() == Error::AccessDenied);

  ipc::ThreadIpcContext ctx;
  Message answer{};
  KEXPECT(endpoint->call(ctx, Message{0xE0, 21}, answer, 0, CapRights::Write).has_value());
  KEXPECT_EQ(answer.words[0], 42u);

  // This one the thread takes and leaves with: the answer never comes, and the call says so once
  // the thread is destroyed.
  auto unanswered = endpoint->call(ctx, Message{0xE0, 1}, answer, 0, CapRights::Write);
  KEXPECT(!unanswered && unanswered.error() == Error::NotFound);

  KEXPECT(wait_for([&] { return !thread->is_alive(); }));
  KEXPECT(thread->read_stats(CapRights::Read).error() == Error::InvalidState);
  KEXPECT(thread->request_exit(CapRights::Write).error() == Error::InvalidState);
}

// A ThreadCap stored in its own CSpace must release its CSpace ref when the thread dies, or the
// cycle keeps every capability in that CSpace alive forever.
KTEST(ThreadCap, exiting_thread_releases_its_cspace_even_when_stored_in_it) {
  auto cspace = made(CSpace::create());
  auto endpoint = made(Endpoint::create());
  KREQUIRE(cspace && endpoint);
  KREQUIRE(cspace->insert(*endpoint, CapRights::All).has_value());

  auto thread = made(ipc::ThreadCap::create_kernel_thread(
      "self-cspace", [](void*) noexcept {}, nullptr, cspace.get()));
  KREQUIRE(thread);
  KREQUIRE(cspace->insert(*thread, CapRights::All).has_value());

  KEXPECT(wait_for([&] { return !thread->is_alive(); }));
  KEXPECT_EQ(endpoint->cap_count(), 1u);

  thread.reset();
  cspace.reset();
  settle();
  KEXPECT(wait_for([&] { return endpoint->cap_count() == 0u; }));
}

// A thread's faults go to its fault endpoint, as calls; the handler's answer is what the thread
// gets back.
KTEST(ThreadCap, faults_go_to_the_fault_endpoint) {
  auto handler_ep = made(Endpoint::create());
  KREQUIRE(handler_ep);

  struct Scene {
    ipc::ThreadCap* self{nullptr};
    std::atomic<bool> go{false};
    Error first{Error::InvalidState};
    Error second{Error::InvalidState};
    std::atomic<bool> done{false};
  };

  static Scene scene;
  scene.self = nullptr;
  scene.go.store(false);
  scene.first = Error::InvalidState;
  scene.second = Error::InvalidState;
  scene.done.store(false);

  auto thread = made(ipc::ThreadCap::create_kernel_thread(
      "faulty",
      [](void* arg) noexcept {
        auto* s = static_cast<Scene*>(arg);
        support::sleep_until_set(s->go);
        auto first = s->self->send_fault(ipc::FaultMsgLabel::PageFault, 0x1000, 2, 0x4000);
        s->first = first ? Error::Success : first.error();
        auto second = s->self->send_fault(ipc::FaultMsgLabel::UserException, 6, 0, 0x4004);
        s->second = second ? Error::Success : second.error();
        s->done.store(true, std::memory_order_release);
      },
      &scene, nullptr));
  KREQUIRE(thread);

  KEXPECT(thread->set_fault_endpoint(CapRights::Read, handler_ep.get(), 7).error() ==
          Error::AccessDenied);
  KEXPECT(thread->set_fault_endpoint(CapRights::Manage, handler_ep.get(), 0x77).has_value());
  scene.self = thread.get();
  scene.go.store(true, std::memory_order_release);

  ipc::ThreadIpcContext ctx;
  Message fault{};
  KEXPECT(handler_ep->recv(ctx, fault, CapRights::Read).has_value());
  KEXPECT_EQ(fault.tag.get_label(), std::to_underlying(ipc::FaultMsgLabel::PageFault));
  KEXPECT_EQ(fault.badge, 0x77u);
  KEXPECT_EQ(fault.words[0], 0x1000u);
  KEXPECT_EQ(fault.words[3], thread->tid());
  KEXPECT(Endpoint::reply(ctx, Message{0}).has_value());

  KEXPECT(handler_ep->recv(ctx, fault, CapRights::Read).has_value());
  KEXPECT_EQ(fault.tag.get_label(), std::to_underlying(ipc::FaultMsgLabel::UserException));
  Message refusal{0};
  refusal.tag.fail(Error::AccessDenied);
  KEXPECT(Endpoint::reply(ctx, refusal).has_value());

  KEXPECT(wait_for([&] { return scene.done.load(std::memory_order_acquire); }));
  KEXPECT(scene.first == Error::Success);
  KEXPECT(scene.second == Error::AccessDenied);
  KEXPECT(wait_for([&] { return !thread->is_alive(); }));
}

// A process as a capability: memory in it, shared objects and capabilities handed to it, and its
// end, after which the capability still holds it, Dead, with nothing left to do to it.
KTEST(ProcessCap, gives_its_holder_the_process_and_outlives_it_safely) {
  auto process = made(ipc::ProcessCap::create("capped"));
  KREQUIRE(process);
  proc::ProcessId pid = process->pid();
  constexpr CapRights MANAGE = CapRights::Write | CapRights::Manage;
  AccessFlags user_rw = AccessFlags::Read | AccessFlags::Write | AccessFlags::User;

  KEXPECT(process->allocate(CapRights::Write, PAGE_SIZE, user_rw).error() == Error::AccessDenied);
  auto memory = process->allocate(MANAGE, 4 * PAGE_SIZE, user_rw);
  KREQUIRE(memory.has_value());
  KEXPECT(!memory->is_upper_half());
  KEXPECT(process->unmap(MANAGE, *memory).has_value());

  // A shared object the holder has a read-only capability to maps read-only, and no other way.
  auto mine = made(CSpace::create());
  auto shared = made(ipc::SharedVmObject::create(2 * PAGE_SIZE));
  KREQUIRE(mine && shared);
  auto read_only = mine->insert(*shared, CapRights::Read);
  KREQUIRE(read_only.has_value());
  KEXPECT(process->map_shared(MANAGE, *mine, *read_only, user_rw).error() == Error::AccessDenied);
  auto mapped =
      process->map_shared(MANAGE, *mine, *read_only, AccessFlags::Read | AccessFlags::User);
  KEXPECT(mapped.has_value());

  // Handing it a capability takes Grant, and gives no more than the mask.
  KEXPECT(process->grant(MANAGE, *mine, *read_only).error() == Error::AccessDenied);
  auto granted = process->grant(CapRights::Grant, *mine, *read_only, CapRights::Read);
  KREQUIRE(granted.has_value());
  {
    utils::rcu::ReadGuard rcu;
    auto entry = process->cspace().lookup(*granted, rcu);
    KEXPECT(entry && entry->rights() == CapRights::Read && entry->object() == shared.get());
  }

  KEXPECT(process->terminate(CapRights::Write, 1).error() == Error::AccessDenied);
  KEXPECT(process->terminate(MANAGE, 5).has_value());
  int status = 0;
  KEXPECT(proc::kernel_process()->wait_child(pid, &status).has_value());
  KEXPECT_EQ(status, 5);

  // Collected, and still held: Dead, without an address space.
  KEXPECT(process->process().state() == proc::ProcessState::Dead);
  KEXPECT(process->allocate(MANAGE, PAGE_SIZE, user_rw).error() == Error::InvalidState);
  KEXPECT(process->unmap(MANAGE, *memory).error() == Error::InvalidState);
  process.reset();
  settle();
}

KTEST(IoPort, enforces_bounds_rights_and_reserved_ports) {
  auto root = made(ipc::IoPort::create(0, ipc::IoPort::MAX_PORTS));
  KREQUIRE(root);

  // Reserved 8259 PIC ranges cannot be derived or accessed directly.
  KEXPECT(root->derive(CapRights::Mint, 0x20, 2).error() == Error::SecurityViolation);
  KEXPECT(root->derive(CapRights::Mint, 0x1F, 2).error() == Error::SecurityViolation);
  KEXPECT(root->derive(CapRights::Mint, 0xA0, 2).error() == Error::SecurityViolation);
  KEXPECT(root->read(CapRights::Read, 0x20, 1).error() == Error::SecurityViolation);
  KEXPECT(root->write(CapRights::Write, 0xA1, 1, 0xFF).error() == Error::SecurityViolation);

  // Bounds and overflow checks on create/derive.
  KEXPECT(ipc::IoPort::create(0x80, 0).error() == Error::OutOfBounds);
  KEXPECT(ipc::IoPort::create(0xFFFF, 2).error() == Error::OutOfBounds);
  KEXPECT(root->derive(CapRights::Read, 0x80, 1).error() == Error::AccessDenied);

  // Derive safe POST port 0x80 (1 byte) and verify rights, width, and overflow bounds.
  auto post = root->derive(CapRights::Mint, 0x80, 1);
  KREQUIRE(post);
  KEXPECT((*post)->base() == 0x80);
  KEXPECT((*post)->count() == 1);

  KEXPECT((*post)->read(CapRights::Write, 0, 1).error() == Error::AccessDenied);
  KEXPECT((*post)->write(CapRights::Read, 0, 1, 0).error() == Error::AccessDenied);
  KEXPECT((*post)->read(CapRights::Read, 0, 3).error() == Error::InvalidArgument);
  KEXPECT((*post)->read(CapRights::Read, 0, 2).error() == Error::OutOfBounds);
  KEXPECT((*post)->read(CapRights::Read, 1, 1).error() == Error::OutOfBounds);
  KEXPECT((*post)->write(CapRights::Write, 0, 1, 0x100).error() == Error::InvalidArgument);

  // Actual 8-bit read from port 0x80 succeeds.
  KEXPECT((*post)->read(CapRights::Read, 0, 1).has_value());
}

KTEST(DeviceMemory, allows_acpi_regions_while_blocking_ram) {
  auto device = made(ipc::DeviceMemory::create());
  KREQUIRE(device);

  const limine_memmap_response* memmap = boot::memmap_request.response;
  KREQUIRE(memmap != nullptr);

  bool checked_ram = false;
  for (std::uint64_t i = 0; i < memmap->entry_count; ++i) {
    const limine_memmap_entry& e = *memmap->entries[i];
    if (e.length < PAGE_SIZE) {
      continue;
    }

    std::uint64_t min_base = std::max(e.base, static_cast<std::uint64_t>(PAGE_SIZE));
    PhysicalAddress aligned{klib::maths::align_up(min_base, PAGE_SIZE)};
    if (aligned.value() >= e.base + e.length || (e.base + e.length - aligned.value()) < PAGE_SIZE) {
      continue;
    }

    if (e.type == LIMINE_MEMMAP_ACPI_RECLAIMABLE || e.type == LIMINE_MEMMAP_ACPI_NVS) {
      if (!memory::vmm::is_kernel_device(aligned, PAGE_SIZE)) {
        auto region = device->create_region(CapRights::Manage, aligned, PAGE_SIZE,
                                            memory::vmm::CacheMode::Uncacheable, nullptr);
        KEXPECT(region.has_value());
      }
    } else if (e.type == LIMINE_MEMMAP_USABLE && !checked_ram) {
      auto region = device->create_region(CapRights::Manage, aligned, PAGE_SIZE,
                                          memory::vmm::CacheMode::Uncacheable, nullptr);
      KEXPECT(!region.has_value());
      KEXPECT(region.error() == Error::SecurityViolation);
      checked_ram = true;
    }
  }

  KEXPECT(checked_ram);
}
}  // namespace kernel::testing
