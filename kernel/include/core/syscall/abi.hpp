#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "core/errors.hpp"

namespace kernel::core::syscall {
inline constexpr unsigned FUNCTION_BITS = 8;
inline constexpr unsigned FAMILY_BITS = 4;
inline constexpr std::uint64_t FUNCTION_MASK = (1u << FUNCTION_BITS) - 1;

enum class Family : std::uint8_t {
  Ipc = 0x0,     // Endpoints, notifications, and the thread's IPC buffer.
  Cap = 0x1,     // Capabilities and the CSpaces they are in.
  Memory = 0x2,  // Address spaces, and shared memory objects.
  Device = 0x3,  // Interrupts, MMIO, DMA for userspace drivers.
  Process = 0x4,
  Thread = 0x5,  // Threads, and their part in scheduling.
  Time = 0x6,    // The clock, and sleeping.
  Arch = 0x7,    // x86-64 state of the calling thread.
  Debug = 0x8,   // Help while there is nothing better.
};

inline constexpr std::size_t FAMILY_COUNT = 9;
static_assert(FAMILY_COUNT <= (1u << FAMILY_BITS));

[[nodiscard]] constexpr std::uint32_t make_number(const Family family,
                                                  const std::uint8_t function) noexcept {
  return (static_cast<std::uint32_t>(family) << FUNCTION_BITS) | function;
}

enum class Syscall : std::uint32_t {
  IpcCall = make_number(Family::Ipc, 0x00),
  IpcReplyRecv = make_number(Family::Ipc, 0x01),
  IpcSend = make_number(Family::Ipc, 0x02),
  IpcTrySend = make_number(Family::Ipc, 0x03),
  IpcRecv = make_number(Family::Ipc, 0x04),
  IpcTryRecv = make_number(Family::Ipc, 0x05),
  IpcReply = make_number(Family::Ipc, 0x06),
  IpcSaveReply = make_number(Family::Ipc, 0x07),
  IpcSignal = make_number(Family::Ipc, 0x08),
  IpcWait = make_number(Family::Ipc, 0x09),
  IpcPoll = make_number(Family::Ipc, 0x0A),
  IpcSetBuffer = make_number(Family::Ipc, 0x0B),

  CapCreate = make_number(Family::Cap, 0x00),
  CapMint = make_number(Family::Cap, 0x01),
  CapCopy = make_number(Family::Cap, 0x02),
  CapMove = make_number(Family::Cap, 0x03),
  CapDelete = make_number(Family::Cap, 0x04),
  CapRevoke = make_number(Family::Cap, 0x05),

  MemAllocate = make_number(Family::Memory, 0x00),
  MemProtect = make_number(Family::Memory, 0x01),
  MemUnmap = make_number(Family::Memory, 0x02),
  MemMapObject = make_number(Family::Memory, 0x03),
  MemDeriveObject = make_number(Family::Memory, 0x04),
  MemResizeObject = make_number(Family::Memory, 0x05),
  MemTranslateObject = make_number(Family::Memory, 0x06),
  MemInfo = make_number(Family::Memory, 0x07),

  DevIrqBind = make_number(Family::Device, 0x00),
  DevIrqAck = make_number(Family::Device, 0x01),
  DevMmioMap = make_number(Family::Device, 0x02),
  DevMmioDerive = make_number(Family::Device, 0x03),
  DevDmaAlloc = make_number(Family::Device, 0x04),
  DevDmaFree = make_number(Family::Device, 0x05),
  DevDomainCreate = make_number(Family::Device, 0x06),
  DevDomainAttach = make_number(Family::Device, 0x07),
  DevDomainDetach = make_number(Family::Device, 0x08),
  DevDomainMap = make_number(Family::Device, 0x09),
  DevDomainUnmap = make_number(Family::Device, 0x0A),
  DevIrqCreateMsi = make_number(Family::Device, 0x0B),
  DevMemoryCreate = make_number(Family::Device, 0x0C),
  DevIrqMove = make_number(Family::Device, 0x0D),
  DevIrqMoveDone = make_number(Family::Device, 0x0E),
  DevIrqCreateGsi = make_number(Family::Device, 0x0F),
  DevDomainFlush = make_number(Family::Device, 0x10),
  DevIoPortDerive = make_number(Family::Device, 0x11),
  DevIoPortRead = make_number(Family::Device, 0x12),
  DevIoPortWrite = make_number(Family::Device, 0x13),

  ProcCreate = make_number(Family::Process, 0x00),
  ProcFork = make_number(Family::Process, 0x01),
  ProcExit = make_number(Family::Process, 0x02),
  ProcWait = make_number(Family::Process, 0x03),
  ProcId = make_number(Family::Process, 0x04),
  ProcGrant = make_number(Family::Process, 0x05),
  ProcForkHere = make_number(Family::Process, 0x06),

  ThreadSpawn = make_number(Family::Thread, 0x00),
  ThreadExit = make_number(Family::Thread, 0x01),
  ThreadConfigure = make_number(Family::Thread, 0x02),
  ThreadYield = make_number(Family::Thread, 0x03),
  ThreadSetPriority = make_number(Family::Thread, 0x04),
  ThreadId = make_number(Family::Thread, 0x05),
  ThreadStats = make_number(Family::Thread, 0x06),
  ThreadCpus = make_number(Family::Thread, 0x07),

  TimeNow = make_number(Family::Time, 0x00),
  TimeSleep = make_number(Family::Time, 0x01),

  ArchSetFsBase = make_number(Family::Arch, 0x00),
  ArchGetFsBase = make_number(Family::Arch, 0x01),
  ArchSetGsBase = make_number(Family::Arch, 0x02),
  ArchGetGsBase = make_number(Family::Arch, 0x03),
  ArchEnableAmx = make_number(Family::Arch, 0x04),

  DebugLog = make_number(Family::Debug, 0x00),
};

struct MemoryInfo {
  std::uint64_t total_bytes;      // RAM the kernel manages, in use or not.
  std::uint64_t free_bytes;       // RAM free right now, about.
  std::uint64_t quota_used;       // What the caller's tree of processes is charged.
  std::uint64_t quota_limit;      // How far the tree's quota goes.
  std::uint64_t quota_available;  // What the caller can be charged more, right now.
};
static_assert(sizeof(MemoryInfo) == 40, "user code has the same layout");

struct BootInfo {
  static constexpr std::uint64_t MAGIC = 0x4F464E49544F4F42;  // "BOOTINFO"
  static constexpr std::uint32_t VERSION = 5;

  struct PciConfig {
    std::uint32_t mmio;  // An Mmio capability to the piece, uncached.
    std::uint16_t segment;
    std::uint8_t start_bus;  // The window's first bus.
    std::uint8_t end_bus;    // The window's last bus.
    std::uint64_t offset;    // Where in the window the piece starts.
    std::uint64_t bytes;
  };

  struct Framebuffer {
    std::uint32_t mmio;          // WriteCombining MmioRegion capability, or 0 if absent.
    std::uint32_t page_offset;   // Byte offset from aligned MMIO base to pixel (0, 0).
    std::uint32_t mapped_bytes;  // Page-aligned total size of the MmioRegion.
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t pitch;  // Bytes per scanline.
    std::uint16_t bpp;    // Bits per pixel (16, 24, or 32).
    std::uint8_t red_mask_size;
    std::uint8_t red_mask_shift;
    std::uint8_t green_mask_size;
    std::uint8_t green_mask_shift;
    std::uint8_t blue_mask_size;
    std::uint8_t blue_mask_shift;
    std::uint16_t edid_width_mm;   // Physical panel width in mm (from EDID), or 0.
    std::uint16_t edid_height_mm;  // Physical panel height in mm (from EDID), or 0.
    std::uint8_t rotation;         // 0=0°, 1=90°, 2=180°, 3=270°.
    std::uint8_t reserved[3];
  };

  std::uint64_t magic;
  std::uint32_t version;
  std::uint32_t size;   // Of all of it, the pieces included.
  std::uint32_t iommu;  // IommuControl, or 0 without an IOMMU that translates DMA.
  std::uint32_t irq_control;
  std::uint32_t device_memory;
  std::uint32_t cpu_count;  // CPUs are 0 to this, for IrqControl.
  std::uint32_t pci_config_count;
  std::uint32_t pci_config_offset;  // From the start of this: where the pieces are, in a row.

  std::uint32_t initrd;       // Read-only SharedVmObject capability, or 0 if absent
  std::uint32_t io_port;      // Root IoPort [0, 65536) capability (DriverFull)
  std::uint64_t initrd_size;  // Exact byte length of the archive.
  std::uint64_t rsdp_phys;    // Physical address of ACPI RSDP, or 0 if absent.
  Framebuffer framebuffer;    // Boot GOP framebuffer, zeroed when headless.
};
static_assert(sizeof(BootInfo) == 104, "user code has the same");
static_assert(sizeof(BootInfo::PciConfig) == 24, "user code has the same");
static_assert(sizeof(BootInfo::Framebuffer) == 40, "user code has the same");

[[nodiscard]] constexpr Family family_of(const Syscall call) noexcept {
  return static_cast<Family>(std::to_underlying(call) >> FUNCTION_BITS);
}

[[nodiscard]] constexpr std::uint8_t function_of(const Syscall call) noexcept {
  return static_cast<std::uint8_t>(std::to_underlying(call) & FUNCTION_MASK);
}

[[nodiscard]] constexpr std::int64_t encode_error(const Error error) noexcept {
  return -static_cast<std::int64_t>(std::to_underlying(error));
}

[[nodiscard]] constexpr Error decode_error(const std::int64_t rax) noexcept {
  return rax < 0 ? static_cast<Error>(std::uint64_t{0} - static_cast<std::uint64_t>(rax))
                 : Error::Success;
}
}  // namespace kernel::core::syscall
