// PCI from user code, the way a user-space driver does it, with nothing from the kernel but what
// the root task finds in its boot information: configuration space through the ECAM windows, a
// device's registers through DeviceMemory, its MSI through IrqControl, and its DMA through a domain
// of the IOMMU's. The device is QEMU's edu, which every test machine has; a machine without it, or
// without an MCFG, skips what needs them.
#include <cstddef>
#include <cstdint>

#include "rt/runtime.hpp"
#include "support.hpp"

namespace user::testing {
namespace {
using sys::BootInfo;
using sys::CapId;
using sys::CapRights;
using sys::Error;
using sys::NULL_CAP;

constexpr std::size_t PAGE = 4096;
constexpr std::uint64_t MILLISECOND = 1'000'000;

// Configuration space.
constexpr std::uint16_t VENDOR_ID = 0x00;
constexpr std::uint16_t COMMAND = 0x04;
constexpr std::uint16_t STATUS = 0x06;
constexpr std::uint16_t BAR0 = 0x10;
constexpr std::uint16_t CAPABILITIES = 0x34;
constexpr std::uint16_t COMMAND_MEMORY = 1u << 1;
constexpr std::uint16_t COMMAND_BUS_MASTER = 1u << 2;
constexpr std::uint16_t COMMAND_INTX_DISABLE = 1u << 10;
constexpr std::uint16_t STATUS_CAPABILITIES = 1u << 4;
constexpr std::uint8_t CAP_MSI = 0x05;
constexpr std::uint16_t MSI_ENABLE = 1u << 0;
constexpr std::uint16_t MSI_MULTIPLE = 0x7u << 4;
constexpr std::uint16_t MSI_64BIT = 1u << 7;

// The edu (QEMU's docs/specs/edu.rst).
constexpr std::uint32_t EDU_IDS = 0x11E8'1234;
constexpr std::size_t EDU_ID = 0x00;
constexpr std::size_t EDU_LIVENESS = 0x04;
constexpr std::size_t EDU_IRQ_STATUS = 0x24;
constexpr std::size_t EDU_IRQ_RAISE = 0x60;
constexpr std::size_t EDU_IRQ_ACK = 0x64;
constexpr std::size_t EDU_DMA_SOURCE = 0x80;
constexpr std::size_t EDU_DMA_DESTINATION = 0x88;
constexpr std::size_t EDU_DMA_COUNT = 0x90;
constexpr std::size_t EDU_DMA_COMMAND = 0x98;
constexpr std::uint64_t EDU_BUFFER = 0x40000;
constexpr std::uint64_t DMA_START = 1u << 0;
constexpr std::uint64_t DMA_TO_MEMORY = 1u << 1;

// The host bridge, which q35 has at 00:00.0.
constexpr std::uint64_t HOST_BRIDGE = sys::dev::pci_function(0, 0, 0, 0);

[[nodiscard]] const BootInfo& boot_info() noexcept {
  // The tests run in the root task, which always has it; a run without would be broken at start.
  const BootInfo* const info = rt::boot_info();
  if (info == nullptr) {
    __builtin_trap();
  }

  return *info;
}

template <typename T>
[[nodiscard]] T read(volatile std::uint8_t* const base, const std::size_t offset) noexcept {
  return *reinterpret_cast<volatile T*>(base + offset);
}

template <typename T>
void write(volatile std::uint8_t* const base, const std::size_t offset, const T value) noexcept {
  *reinterpret_cast<volatile T*>(base + offset) = value;
}

// The configuration space of a function, through the piece of an ECAM window that covers it, or
// null where no piece does: the function is the kernel's, or on no bus the windows have. Every
// piece is mapped the first time, and stays mapped, as a bus driver would have them; where each
// is goes in memory of its own, as there may be any number of them.
[[nodiscard]] volatile std::uint8_t* config(const std::uint16_t segment, const unsigned bus,
                                            const unsigned device,
                                            const unsigned function) noexcept {
  static volatile std::uint8_t** mapped = nullptr;
  static bool tried = false;

  const auto pieces = boot_info().pci_config();
  if (!tried) {
    tried = true;
    const auto table = pieces.empty()
                           ? sys::Result<void*>{nullptr}
                           : sys::mem::allocate(pieces.size() * sizeof(volatile std::uint8_t*));
    mapped = static_cast<volatile std::uint8_t**>(table.value_or(nullptr));
    for (std::size_t i = 0; mapped != nullptr && i < pieces.size(); ++i) {
      mapped[i] =
          static_cast<volatile std::uint8_t*>(sys::dev::mmio_map(pieces[i].mmio).value_or(nullptr));
    }
  }

  for (std::size_t i = 0; mapped != nullptr && i < pieces.size(); ++i) {
    const BootInfo::PciConfig& piece = pieces[i];
    if (mapped[i] == nullptr || piece.segment != segment || bus < piece.start_bus ||
        bus > piece.end_bus) {
      continue;
    }

    const std::uint64_t at = (std::uint64_t{bus - piece.start_bus} << 20) |
                             (std::uint64_t{device} << 15) | (std::uint64_t{function} << 12);
    if (at >= piece.offset && at - piece.offset < piece.bytes) {
      return mapped[i] + (at - piece.offset);
    }
  }

  return nullptr;
}

struct Edu {
  std::uint8_t bus;
  std::uint8_t device;
  volatile std::uint8_t* config;

  [[nodiscard]] std::uint64_t function() const noexcept {
    return sys::dev::pci_function(0, bus, device, 0);
  }
};

// The first edu on segment 0, by a sweep of every bus the windows have.
[[nodiscard]] sys::Result<Edu> find_edu() noexcept {
  for (const BootInfo::PciConfig& piece : boot_info().pci_config()) {
    for (unsigned bus = piece.start_bus; piece.segment == 0 && bus <= piece.end_bus; ++bus) {
      for (unsigned device = 0; device < 32; ++device) {
        volatile std::uint8_t* const at = config(0, bus, device, 0);
        if (at != nullptr && read<std::uint32_t>(at, VENDOR_ID) == EDU_IDS) {
          return Edu{.bus = static_cast<std::uint8_t>(bus),
                     .device = static_cast<std::uint8_t>(device),
                     .config = at};
        }
      }
    }
  }

  return std::unexpected(Error::NotFound);
}

struct Bar {
  std::uint64_t base;
  std::uint64_t size;
};

// Memory BAR @p index, sized by the usual write of all ones with decoding off.
[[nodiscard]] sys::Result<Bar> memory_bar(volatile std::uint8_t* const config,
                                          const unsigned index) noexcept {
  const std::size_t reg = BAR0 + index * 4;
  const auto low = read<std::uint32_t>(config, reg);
  if ((low & 1) != 0) {
    return std::unexpected(Error::InvalidArgument);  // I/O ports.
  }

  const bool wide = ((low >> 1) & 0x3) == 0x2;
  const auto command = read<std::uint16_t>(config, COMMAND);
  write<std::uint16_t>(config, COMMAND, static_cast<std::uint16_t>(command & ~COMMAND_MEMORY));

  write<std::uint32_t>(config, reg, 0xFFFFFFFF);
  const auto low_mask = read<std::uint32_t>(config, reg);
  write<std::uint32_t>(config, reg, low);

  std::uint64_t high = 0;
  std::uint64_t high_mask = 0xFFFFFFFF;
  if (wide) {
    high = read<std::uint32_t>(config, reg + 4);
    write<std::uint32_t>(config, reg + 4, 0xFFFFFFFF);
    high_mask = read<std::uint32_t>(config, reg + 4);
    write<std::uint32_t>(config, reg + 4, static_cast<std::uint32_t>(high));
  }

  write<std::uint16_t>(config, COMMAND, command);

  const std::uint64_t mask = (high_mask << 32) | (low_mask & ~0xFu);
  if ((mask & ~std::uint64_t{0xF}) == 0) {
    return std::unexpected(Error::NotFound);
  }

  return Bar{.base = (high << 32) | (low & ~0xFu), .size = ~mask + 1};
}

// Where the MSI capability is, or 0.
[[nodiscard]] std::size_t msi_capability(volatile std::uint8_t* const config) noexcept {
  if ((read<std::uint16_t>(config, STATUS) & STATUS_CAPABILITIES) == 0) {
    return 0;
  }

  // At most 48 capabilities fit in the first 256 bytes, which bounds a list that loops.
  std::size_t at = read<std::uint8_t>(config, CAPABILITIES) & 0xFCu;
  for (int hops = 0; at != 0 && hops < 48; ++hops) {
    const auto header = read<std::uint16_t>(config, at);
    if ((header & 0xFF) == CAP_MSI) {
      return at;
    }

    at = (header >> 8) & 0xFCu;
  }

  return 0;
}

// Points the function's MSI at what irq_create_msi() said, one vector, and turns INTx off.
[[nodiscard]] bool enable_msi(volatile std::uint8_t* const config,
                              const sys::dev::Msi& msi) noexcept {
  const std::size_t at = msi_capability(config);
  if (at == 0) {
    return false;
  }

  const auto control = read<std::uint16_t>(config, at + 2);
  const bool wide = (control & MSI_64BIT) != 0;
  write<std::uint32_t>(config, at + 4, static_cast<std::uint32_t>(msi.address));
  if (wide) {
    write<std::uint32_t>(config, at + 8, static_cast<std::uint32_t>(msi.address >> 32));
  }

  write<std::uint16_t>(config, at + (wide ? 0x0C : 0x08), static_cast<std::uint16_t>(msi.data));
  write<std::uint16_t>(config, at + 2,
                       static_cast<std::uint16_t>((control & ~MSI_MULTIPLE) | MSI_ENABLE));
  write<std::uint16_t>(
      config, COMMAND,
      static_cast<std::uint16_t>(read<std::uint16_t>(config, COMMAND) | COMMAND_INTX_DISABLE));
  return true;
}

void disable_msi(volatile std::uint8_t* const config) noexcept {
  if (const std::size_t at = msi_capability(config); at != 0) {
    write<std::uint16_t>(
        config, at + 2,
        static_cast<std::uint16_t>(read<std::uint16_t>(config, at + 2) & ~MSI_ENABLE));
  }
}

// The bits signalled on @p notification within @p timeout_ns, or 0.
[[nodiscard]] std::uint64_t wait_for_signal(const CapId notification,
                                            const std::uint64_t timeout_ns) noexcept {
  const std::uint64_t deadline = sys::time::now() + timeout_ns;
  while (true) {
    const std::uint64_t bits = sys::ipc::poll(notification).value_or(0);
    if (bits != 0 || sys::time::now() >= deadline) {
      return bits;
    }

    (void)sys::time::sleep_for(MILLISECOND);
  }
}

// Copies @p bytes with the edu's DMA engine and waits for it: from memory at @p address into the
// device's buffer, or back. The engine runs on a 100 ms timer of QEMU's.
[[nodiscard]] bool dma(volatile std::uint8_t* const registers, const std::uint64_t address,
                       const std::size_t bytes, const bool to_memory) noexcept {
  write<std::uint64_t>(registers, EDU_DMA_SOURCE, to_memory ? EDU_BUFFER : address);
  write<std::uint64_t>(registers, EDU_DMA_DESTINATION, to_memory ? address : EDU_BUFFER);
  write<std::uint64_t>(registers, EDU_DMA_COUNT, bytes);
  write<std::uint64_t>(registers, EDU_DMA_COMMAND, DMA_START | (to_memory ? DMA_TO_MEMORY : 0));

  const std::uint64_t deadline = sys::time::now() + 2'000 * MILLISECOND;
  while ((read<std::uint64_t>(registers, EDU_DMA_COMMAND) & DMA_START) != 0) {
    if (sys::time::now() >= deadline) {
      return false;
    }

    (void)sys::time::sleep_for(MILLISECOND);
  }

  return true;
}
}  // namespace

// The page says what it is, and what it lists is the root task's to use.
KTEST(BootInfo, lists_what_the_root_task_gets) {
  const BootInfo* const info = rt::boot_info();
  KREQUIRE(info != nullptr);
  KEXPECT_EQ(info->magic, BootInfo::MAGIC);
  KEXPECT_EQ(info->version, BootInfo::VERSION);
  KEXPECT_GE(info->size, sizeof(BootInfo));
  KEXPECT_GE(info->cpu_count, 1u);
  KEXPECT_NE(info->irq_control, NULL_CAP);
  KEXPECT_NE(info->device_memory, NULL_CAP);

  // The pieces follow the rest, as many as there are, and the size covers them.
  KEXPECT_GE(info->pci_config_offset, sizeof(BootInfo));
  KEXPECT_EQ(info->size, info->pci_config_offset +
                             std::uint64_t{info->pci_config_count} * sizeof(BootInfo::PciConfig));

  // Pieces are whole functions, inside their window, and in order within it without overlapping.
  const auto pieces = info->pci_config();
  for (std::size_t i = 0; i < pieces.size(); ++i) {
    const BootInfo::PciConfig& piece = pieces[i];
    const std::uint64_t window = std::uint64_t{piece.end_bus - piece.start_bus + 1u} << 20;
    KEXPECT_NE(piece.mmio, NULL_CAP);
    KEXPECT_EQ(piece.offset % PAGE, 0u);
    KEXPECT_EQ(piece.bytes % PAGE, 0u);
    KEXPECT_GT(piece.bytes, 0u);
    KEXPECT_LE(piece.offset + piece.bytes, window);
    if (i != 0 && pieces[i - 1].segment == piece.segment &&
        pieces[i - 1].start_bus == piece.start_bus) {
      KEXPECT_LE(pieces[i - 1].offset + pieces[i - 1].bytes, piece.offset);
    }
  }
}

// Configuration space is there to read: the host bridge answers, and a function that is not there
// reads as all ones, as PCI has it.
KTEST(Pci, configuration_space_reaches_the_host_bridge) {
  if (boot_info().pci_config_count == 0) {
    KTEST_SKIP("no ECAM (MCFG) on this machine");
  }

  volatile std::uint8_t* const bridge = config(0, 0, 0, 0);
  KREQUIRE(bridge != nullptr);
  KEXPECT_NE(read<std::uint16_t>(bridge, VENDOR_ID), 0xFFFFu);

  // q35 leaves most slots of bus 0 empty.
  bool empty_slot = false;
  for (unsigned device = 1; device < 32 && !empty_slot; ++device) {
    volatile std::uint8_t* const at = config(0, 0, device, 0);
    if (at != nullptr && read<std::uint16_t>(at, VENDOR_ID) == 0xFFFF) {
      empty_slot = true;
      KEXPECT_EQ(read<std::uint32_t>(at, VENDOR_ID), 0xFFFFFFFFu);
      KEXPECT_EQ(read<std::uint32_t>(at, BAR0), 0xFFFFFFFFu);
    }
  }

  KEXPECT(empty_slot);
}

// What the kernel drives itself is out of reach: no IOMMU function (class 08h, subclass 06h) is in
// any piece, though QEMU's AMD-Vi unit is one on bus 0. Where the kernel keeps one, the pieces
// leave out its 4 KiB and nothing else.
KTEST(Pci, the_kernels_functions_are_left_out) {
  const BootInfo& info = boot_info();
  if (info.pci_config_count == 0) {
    KTEST_SKIP("no ECAM (MCFG) on this machine");
  }

  constexpr std::uint16_t CLASS = 0x08;
  constexpr std::uint16_t HEADER_TYPE = 0x0E;
  constexpr std::uint32_t CLASS_IOMMU = 0x0806;
  for (unsigned device = 0; device < 32; ++device) {
    for (unsigned function = 0; function < 8; ++function) {
      volatile std::uint8_t* const at = config(0, 0, device, function);
      if (at == nullptr || read<std::uint16_t>(at, VENDOR_ID) == 0xFFFF) {
        if (function == 0) {
          break;
        }

        continue;
      }

      KEXPECT_NE(read<std::uint32_t>(at, CLASS) >> 16, CLASS_IOMMU);
      if (function == 0 && (read<std::uint8_t>(at, HEADER_TYPE) & 0x80) == 0) {
        break;
      }
    }
  }

  const auto pieces = info.pci_config();
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    const BootInfo::PciConfig& before = pieces[i - 1];
    const BootInfo::PciConfig& after = pieces[i];
    if (before.segment == after.segment && before.start_bus == after.start_bus) {
      KEXPECT_EQ(after.offset - (before.offset + before.bytes), PAGE);
    }
  }
}

// The bus driver hands a device driver its function's 4 KiB alone, cut from the window.
KTEST(Pci, a_functions_configuration_space_can_be_handed_out_alone) {
  if (boot_info().pci_config_count == 0) {
    KTEST_SKIP("no ECAM (MCFG) on this machine");
  }

  const BootInfo::PciConfig& piece = boot_info().pci_config()[0];
  if (piece.offset != 0) {
    KTEST_SKIP("the first function of the window is the kernel's");
  }

  const auto slice = sys::dev::mmio_derive(piece.mmio, 0, PAGE, sys::CacheMode::Uncacheable,
                                           CapRights::Read | CapRights::Write);
  KREQUIRE_OK(slice);
  KEXPECT_ERROR(sys::dev::mmio_derive(*slice, 0, PAGE), Error::AccessDenied);
  KEXPECT_ERROR(sys::dev::mmio_map(*slice, 0, 2 * PAGE), Error::OutOfBounds);

  const auto mapped = sys::dev::mmio_map(*slice);
  KREQUIRE_OK(mapped);
  KEXPECT_EQ(read<std::uint32_t>(static_cast<volatile std::uint8_t*>(*mapped), VENDOR_ID),
             read<std::uint32_t>(config(piece.segment, piece.start_bus, 0, 0), VENDOR_ID));

  KEXPECT_OK(sys::mem::unmap(*mapped));
  KEXPECT_OK(sys::cap::remove(NULL_CAP, *slice));
}

// Device registers, but never memory, nor registers the kernel drives, nor what no CPU can
// address.
KTEST(DeviceMemory, keeps_ram_and_the_kernels_registers_out) {
  const CapId device_memory = boot_info().device_memory;

  const auto object = sys::cap::create_vmo(PAGE);
  KREQUIRE_OK(object);
  const auto ram = sys::mem::translate_object(*object, 0);
  KREQUIRE_OK(ram);
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, *ram, PAGE), Error::SecurityViolation);

  // The interrupt range, with the local APIC in it, and the I/O APIC where PCs have it.
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, 0xFEE00000, PAGE), Error::SecurityViolation);
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, 0xFEDFF000, 2 * PAGE),
                Error::SecurityViolation);
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, 0xFEC00000, PAGE), Error::SecurityViolation);

  KEXPECT_ERROR(sys::dev::memory_create(device_memory, 0xFEB00010, PAGE), Error::InvalidAlignment);
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, 0, PAGE), Error::InvalidAlignment);
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, ~std::uint64_t{0xFFF}, 2 * PAGE),
                Error::OutOfBounds);
  KEXPECT_ERROR(sys::dev::memory_create(device_memory, std::uint64_t{1} << 52, PAGE),
                Error::OutOfBounds);

  const auto weak = sys::cap::copy(NULL_CAP, device_memory, NULL_CAP, CapRights::Read);
  KREQUIRE_OK(weak);
  KEXPECT_ERROR(sys::dev::memory_create(*weak, 0xFEB00000, PAGE), Error::AccessDenied);
  KEXPECT_ERROR(sys::dev::memory_create(boot_info().irq_control, 0xFEB00000, PAGE),
                Error::InvalidArgument);

  KEXPECT_OK(sys::cap::remove(NULL_CAP, *weak));
  KEXPECT_OK(sys::cap::remove(NULL_CAP, *object));
}

// An MSI for each that asks, each with a message of its own, for CPUs that are there.
KTEST(IrqControl, makes_msis_for_cpus_that_are_there) {
  const BootInfo& info = boot_info();

  KEXPECT_ERROR(sys::dev::irq_create_msi(info.irq_control, HOST_BRIDGE, info.cpu_count),
                Error::InvalidArgument);
  KEXPECT_ERROR(sys::dev::irq_create_msi(info.irq_control, std::uint64_t{1} << 32, 0),
                Error::InvalidArgument);

  KEXPECT_ERROR(sys::dev::irq_create_msi(info.irq_control, HOST_BRIDGE, 0, 3),
                Error::InvalidArgument);
  KEXPECT_ERROR(sys::dev::irq_create_msi(info.irq_control, HOST_BRIDGE, 0, 64),
                Error::InvalidArgument);

  const auto weak = sys::cap::copy(NULL_CAP, info.irq_control, NULL_CAP, CapRights::Read);
  KREQUIRE_OK(weak);
  KEXPECT_ERROR(sys::dev::irq_create_msi(*weak, HOST_BRIDGE, 0), Error::AccessDenied);

  const auto first = sys::dev::irq_create_msi(info.irq_control, HOST_BRIDGE, 0);
  const auto second = sys::dev::irq_create_msi(info.irq_control, HOST_BRIDGE, info.cpu_count - 1);
  KREQUIRE_OK(first);
  KREQUIRE_OK(second);
  KEXPECT_NE(first->irq, NULL_CAP);
  KEXPECT_EQ(first->address & 0xFFF00000u, 0xFEE00000u);
  KEXPECT_EQ(second->address & 0xFFF00000u, 0xFEE00000u);
  KEXPECT(first->address != second->address || first->data != second->data);

  // An MSI handler is bound and acknowledged as any other.
  const auto notification = sys::cap::create_notification();
  KREQUIRE_OK(notification);
  KEXPECT_OK(sys::dev::irq_bind(first->irq, *notification));
  KEXPECT_OK(sys::dev::irq_ack(first->irq));
  KEXPECT_OK(sys::dev::irq_unbind(first->irq));

  // A block of eight is bound with eight bits in a row, or without a badge to bits 0-7.
  const auto block = sys::dev::irq_create_msi(info.irq_control, HOST_BRIDGE, 0, 8);
  KREQUIRE_OK(block);
  KEXPECT_ERROR(sys::dev::irq_bind(block->irq, *notification, 0x1), Error::InvalidArgument);
  KEXPECT_ERROR(sys::dev::irq_bind(block->irq, *notification, 0xF0F), Error::InvalidArgument);
  KEXPECT_OK(sys::dev::irq_bind(block->irq, *notification, 0xFF00));
  KEXPECT_OK(sys::dev::irq_bind(block->irq, *notification));

  for (const CapId cap : {*weak, first->irq, second->irq, block->irq, *notification}) {
    KEXPECT_OK(sys::cap::remove(NULL_CAP, cap));
  }
}

// A driver in ring 3 finds the edu in configuration space, maps its BAR, takes its MSI, and has it
// copy memory through a DMA domain of its own: everything a PCI driver does, with nothing in the
// kernel that knows about PCI past the ECAM windows.
KTEST(Pci, a_driver_in_ring_3_drives_the_edu) {
  const BootInfo& info = boot_info();
  const auto edu = find_edu();
  if (!edu) {
    KTEST_SKIP("no edu device (-device edu)");
  }

  const auto bar = memory_bar(edu->config, 0);
  KREQUIRE_OK(bar);
  const auto region = sys::dev::memory_create(info.device_memory, bar->base, bar->size);
  KREQUIRE_OK(region);
  const auto mapped = sys::dev::mmio_map(*region);
  KREQUIRE_OK(mapped);
  auto* const registers = static_cast<volatile std::uint8_t*>(*mapped);
  write<std::uint16_t>(edu->config, COMMAND,
                       static_cast<std::uint16_t>(read<std::uint16_t>(edu->config, COMMAND) |
                                                  COMMAND_MEMORY | COMMAND_BUS_MASTER));

  KEXPECT_EQ(read<std::uint32_t>(registers, EDU_ID) & 0xFF, 0xEDu);
  write<std::uint32_t>(registers, EDU_LIVENESS, 0x1234'5678);
  KEXPECT_EQ(read<std::uint32_t>(registers, EDU_LIVENESS), ~0x1234'5678u);

  // The MSI: bound first, then turned on in the function, then raised by the device.
  constexpr std::uint64_t BADGE = 0x40;
  constexpr std::uint32_t RAISED = 0x1234;
  const auto msi = sys::dev::irq_create_msi(info.irq_control, edu->function(), 0);
  const auto notification = sys::cap::create_notification();
  KREQUIRE_OK(msi);
  KREQUIRE_OK(notification);
  KREQUIRE_OK(sys::dev::irq_bind(msi->irq, *notification, BADGE));
  KREQUIRE(enable_msi(edu->config, *msi));

  write<std::uint32_t>(registers, EDU_IRQ_RAISE, RAISED);
  KEXPECT_EQ(wait_for_signal(*notification, 2'000 * MILLISECOND), BADGE);
  KEXPECT_EQ(read<std::uint32_t>(registers, EDU_IRQ_STATUS), RAISED);
  write<std::uint32_t>(registers, EDU_IRQ_ACK, read<std::uint32_t>(registers, EDU_IRQ_STATUS));
  KEXPECT_OK(sys::dev::irq_ack(msi->irq));

  // DMA, which only an IOMMU makes safe to hand a driver: it reaches what its domain maps, at the
  // addresses the domain has it at.
  if (!info.iommu.is_null()) {
    constexpr std::uint64_t IOVA = 0x200000;
    constexpr std::uint8_t PATTERN = 0x5A;
    const auto domain = sys::dev::domain_create(info.iommu);
    const auto object = sys::cap::create_vmo(2 * PAGE);
    KREQUIRE_OK(domain);
    KREQUIRE_OK(object);
    const auto memory = sys::mem::map_object(*object);
    KREQUIRE_OK(memory);
    auto* const bytes = static_cast<volatile std::uint8_t*>(*memory);
    for (std::size_t i = 0; i < PAGE; ++i) {
      bytes[i] = static_cast<std::uint8_t>(PATTERN ^ i);
      bytes[PAGE + i] = 0;
    }

    KEXPECT_OK(sys::dev::domain_attach(*domain, info.iommu, edu->function()));
    KEXPECT_OK(sys::dev::domain_map(*domain, *object, 0, 2, IOVA, true));
    KEXPECT(dma(registers, IOVA, PAGE, false));
    KEXPECT(dma(registers, IOVA + PAGE, PAGE, true));

    bool same = true;
    for (std::size_t i = 0; i < PAGE; ++i) {
      same = same && bytes[PAGE + i] == static_cast<std::uint8_t>(PATTERN ^ i);
    }

    KEXPECT(same);
    KEXPECT_OK(sys::dev::domain_unmap(*domain, IOVA));
    KEXPECT_OK(sys::dev::domain_detach(*domain, info.iommu, edu->function()));
    KEXPECT_OK(sys::mem::unmap(*memory));
    KEXPECT_OK(sys::cap::remove(NULL_CAP, *object));
    KEXPECT_OK(sys::cap::remove(NULL_CAP, *domain));
  }

  disable_msi(edu->config);
  KEXPECT_OK(sys::dev::irq_unbind(msi->irq));
  KEXPECT_OK(sys::mem::unmap(*mapped));
  for (const CapId cap : {msi->irq, *notification, *region}) {
    KEXPECT_OK(sys::cap::remove(NULL_CAP, cap));
  }
}

// A function with several MSI messages tells them apart by its message number in the low bits of
// the data, and each signals its own bit of the badge. The edu has one message, so it stands in
// for a function with four by sending each number in turn: the driver writes the data as the
// function would make it. With an IOMMU, each number picks a remapping entry of its own; without,
// a vector of its own.
KTEST(Pci, each_message_of_a_multi_message_msi_signals_its_own_bit) {
  const BootInfo& info = boot_info();
  const auto edu = find_edu();
  if (!edu) {
    KTEST_SKIP("no edu device (-device edu)");
  }

  const auto bar = memory_bar(edu->config, 0);
  KREQUIRE_OK(bar);
  const auto region = sys::dev::memory_create(info.device_memory, bar->base, bar->size);
  KREQUIRE_OK(region);
  const auto mapped = sys::dev::mmio_map(*region);
  KREQUIRE_OK(mapped);
  auto* const registers = static_cast<volatile std::uint8_t*>(*mapped);
  write<std::uint16_t>(edu->config, COMMAND,
                       static_cast<std::uint16_t>(read<std::uint16_t>(edu->config, COMMAND) |
                                                  COMMAND_MEMORY | COMMAND_BUS_MASTER));

  constexpr std::uint32_t MESSAGES = 4;
  constexpr std::uint64_t BADGE = 0xF0;
  const auto msi = sys::dev::irq_create_msi(info.irq_control, edu->function(), 0, MESSAGES);
  const auto notification = sys::cap::create_notification();
  KREQUIRE_OK(msi);
  KREQUIRE_OK(notification);
  KEXPECT_EQ(msi->data % MESSAGES, 0u);
  KREQUIRE_OK(sys::dev::irq_bind(msi->irq, *notification, BADGE));

  for (std::uint32_t i = 0; i < MESSAGES; ++i) {
    sys::dev::Msi message = *msi;
    message.data |= i;
    KREQUIRE(enable_msi(edu->config, message));
    write<std::uint32_t>(registers, EDU_IRQ_RAISE, 1u << i);
    KEXPECT_EQ(wait_for_signal(*notification, 2'000 * MILLISECOND), std::uint64_t{0x10} << i);
    write<std::uint32_t>(registers, EDU_IRQ_ACK, read<std::uint32_t>(registers, EDU_IRQ_STATUS));
  }

  disable_msi(edu->config);
  KEXPECT_OK(sys::mem::unmap(*mapped));
  for (const CapId cap : {msi->irq, *notification, *region}) {
    KEXPECT_OK(sys::cap::remove(NULL_CAP, cap));
  }
}

// A driver moves its MSI to another CPU. With interrupt remapping the message stays and the move
// is done; without, the driver writes the new message into the function, and then says so. The
// edu's interrupts arrive before the move, while it is half done (on the old message), and after.
KTEST(Pci, a_driver_moves_its_msi_to_another_cpu) {
  const BootInfo& info = boot_info();
  if (info.cpu_count < 2) {
    KTEST_SKIP("needs a second CPU");
  }

  const auto edu = find_edu();
  if (!edu) {
    KTEST_SKIP("no edu device (-device edu)");
  }

  const auto bar = memory_bar(edu->config, 0);
  KREQUIRE_OK(bar);
  const auto region = sys::dev::memory_create(info.device_memory, bar->base, bar->size);
  KREQUIRE_OK(region);
  const auto mapped = sys::dev::mmio_map(*region);
  KREQUIRE_OK(mapped);
  auto* const registers = static_cast<volatile std::uint8_t*>(*mapped);
  write<std::uint16_t>(edu->config, COMMAND,
                       static_cast<std::uint16_t>(read<std::uint16_t>(edu->config, COMMAND) |
                                                  COMMAND_MEMORY | COMMAND_BUS_MASTER));

  constexpr std::uint64_t BADGE = 0x8;
  const auto msi = sys::dev::irq_create_msi(info.irq_control, edu->function(), 0);
  const auto notification = sys::cap::create_notification();
  KREQUIRE_OK(msi);
  KREQUIRE_OK(notification);
  KREQUIRE_OK(sys::dev::irq_bind(msi->irq, *notification, BADGE));
  KREQUIRE(enable_msi(edu->config, *msi));

  const auto raise = [&] {
    write<std::uint32_t>(registers, EDU_IRQ_RAISE, 1);
    const std::uint64_t bits = wait_for_signal(*notification, 2'000 * MILLISECOND);
    write<std::uint32_t>(registers, EDU_IRQ_ACK, read<std::uint32_t>(registers, EDU_IRQ_STATUS));
    return bits;
  };

  KEXPECT_EQ(raise(), BADGE);

  KEXPECT_ERROR(sys::dev::irq_move(msi->irq, info.cpu_count), Error::InvalidArgument);
  const auto weak = sys::cap::copy(NULL_CAP, msi->irq, NULL_CAP, CapRights::Read);
  KREQUIRE_OK(weak);
  KEXPECT_ERROR(sys::dev::irq_move(*weak, info.cpu_count - 1), Error::AccessDenied);

  const auto moved = sys::dev::irq_move(msi->irq, info.cpu_count - 1);
  KREQUIRE_OK(moved);
  if (moved->address != msi->address || moved->data != msi->data) {
    // Half done: the function sends the old message yet, which still arrives.
    KEXPECT_EQ(raise(), BADGE);
    KREQUIRE(enable_msi(edu->config, *moved));
  }

  KEXPECT_OK(sys::dev::irq_move_done(msi->irq));
  KEXPECT_EQ(raise(), BADGE);

  disable_msi(edu->config);
  KEXPECT_OK(sys::mem::unmap(*mapped));
  for (const CapId cap : {*weak, msi->irq, *notification, *region}) {
    KEXPECT_OK(sys::cap::remove(NULL_CAP, cap));
  }
}
}  // namespace user::testing
