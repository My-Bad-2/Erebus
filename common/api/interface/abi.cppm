module;

#include <cstddef>
#include <macros/bitfield.hpp>

export module erebus.api:abi;

import std;
export import erebus.base;
export import :errors;

export namespace erebus::abi {
inline constexpr std::size_t PAGE_SHIFT_4KB = 12;
inline constexpr std::size_t PAGE_SHIFT_2MB = 21;
inline constexpr std::size_t PAGE_SHIFT_1GB = 30;

inline constexpr std::size_t PAGE_SIZE = 1ul << PAGE_SHIFT_4KB;
inline constexpr std::size_t PAGE_SIZE_2MB = 1ul << PAGE_SHIFT_2MB;
inline constexpr std::size_t PAGE_SIZE_1GB = 1ul << PAGE_SHIFT_1GB;

inline constexpr std::size_t MAX_LOG_BYTES = 512;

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

[[nodiscard]] constexpr std::uint32_t make_number(Family family, std::uint8_t function) noexcept {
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
  MemUnmapObjectRange = make_number(Family::Memory, 0x08),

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

[[nodiscard]] constexpr Family family_of(Syscall call) noexcept {
  return static_cast<Family>(std::to_underlying(call) >> FUNCTION_BITS);
}

[[nodiscard]] constexpr std::uint8_t function_of(Syscall call) noexcept {
  return static_cast<std::uint8_t>(std::to_underlying(call) & FUNCTION_MASK);
}

using ProcessId = std::uint32_t;
inline constexpr ProcessId ANY_CHILD = ~0u;

using ThreadId = std::uint64_t;
inline constexpr ThreadId INVALID_THREAD_ID{0};

inline constexpr std::uint32_t NO_PASID = ~0u;

enum class CapType : std::uint8_t {
  Null = 0,           // An empty slot.
  Endpoint = 1,       // Synchronous IPC (ipc::Endpoint).
  Notification = 2,   // Asynchronous signals, a word of bits (ipc::Notification).
  Reply = 3,          // The right to answer one call, once (ipc::Reply).
  VmObject = 4,       // Memory that can be mapped into several address spaces (SharedVmObject).
  Mmio = 5,           // Device registers (ipc::MmioRegion).
  IrqHandler = 6,     // A device interrupt, delivered as a notification (ipc::IrqHandler).
  DmaPool = 7,        // A quota of pinned memory for devices to read and write (ipc::DmaPool).
  CSpace = 8,         // A capability space (ipc::CSpace).
  Thread = 9,         // A thread (ipc::ThreadCap).
  Process = 10,       // A process (ipc::ProcessCap).
  DmaDomain = 11,     // What the devices attached to it reach with DMA (ipc::DmaDomain).
  Iommu = 12,         // Making DMA domains and attaching devices to them (ipc::IommuControl).
  IrqControl = 13,    // Making interrupts for devices to raise (ipc::IrqControl).
  DeviceMemory = 14,  // Making capabilities to device registers (ipc::DeviceMemory).
  IoPort = 15,        // x86 PMIO port range [base, base + count) (ipc::IoPort).
};
static_assert(std::to_underlying(CapType::IoPort) <= 0xFu);

enum class CapRights : std::uint8_t {
  None = 0,
  Read = 1 << 0,        // Receive on endpoint, wait on notification, map read-only.
  Write = 1 << 1,       // Send/call on endpoint, signal notification, map writable.
  Grant = 1 << 2,       // Transfer capabilities in IPC messages or `proc_grant`.
  GrantReply = 1 << 3,  // Let the reply to a call carry capabilities back.
  Mint = 1 << 4,        // Badge a copy or derive a sub-object.
  Revoke = 1 << 5,      // Revoke every capability derived from this original.
  Manage = 1 << 6,      // Configure object: bind, ack, pin, inspect physical mapping, etc.
  Execute = 1 << 7,     // Map executable.

  All = 0xFF,
  ReadWrite = Read | Write,
  ClientCall = Write | GrantReply,
  ServerEndpoint = Read | Write | Grant | GrantReply | Mint | Revoke | Manage,
  DriverFull = Read | Write | Mint | Revoke | Manage,
};

enum class CapFlags : std::uint8_t {
  None = 0,
  OneShot = 1 << 0,   // Used once, by CSpace::consume(). Can be moved, never copied.
  Badged = 1 << 1,    // Carries a badge, which nobody can change anymore.
  Pinned = 1 << 2,    // Cannot be deleted or moved; goes with its CSpace, or by revocation.
  Original = 1 << 3,  // Made by CSpace::insert(); revokes what was derived from it.
};
static_assert(std::to_underlying(CapFlags::Original) <= 0xFu);

enum class CacheMode : std::uint8_t {
  WriteBack = 0,         // Normal RAM
  WriteThrough = 1,      // Writes update cache and RAM synchronously
  UncacheableMinus = 2,  // UC-, can be overridden by MTRRs to WriteCombining
  Uncacheable = 3,       // Strict MMIO
  WriteCombining = 4,    // Framebuffers
  WriteProtected = 5,    // Reads hit cache, writes go to RAM
};

enum class MsgFlags : std::uint8_t {
  None = 0,
  IsAsyncNotification = 1 << 0,  // Not a message: the bits of the receiver's bound notification.
  DonateSchedContext = 1 << 1,   // Reserved for scheduling-context donation.
  KernelError = 1 << 2,          // Something went wrong on the way; `status` says what.
  ReplyRequired = 1 << 3,        // From call(): the sender waits for a reply.
};

enum class VmoUnmapFlags : std::uint32_t {
  None = 0,
  DiscardPages = 1u << 0,
};
}  // namespace erebus::abi

template <>
struct erebus::enable_bitmask_ops<erebus::abi::CapRights> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<erebus::abi::CapFlags> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<erebus::abi::MsgFlags> : std::true_type {};

template <>
struct erebus::enable_bitmask_ops<erebus::abi::VmoUnmapFlags> : std::true_type {};

export namespace erebus::abi {
[[nodiscard]] constexpr bool has_rights(CapRights held, CapRights required) noexcept {
  return erebus::has_all_flags(held, required);
}

class CapId {
  std::uint32_t m_data{0};

 public:
  static constexpr std::uint32_t INDEX_BITS = 20;
  static constexpr std::uint32_t GEN_BITS = 12;
  static constexpr std::uint32_t MAX_SLOTS = 1 << INDEX_BITS;
  static constexpr std::uint16_t MAX_GEN = (1 << GEN_BITS) - 1;

  constexpr CapId() noexcept = default;
  constexpr explicit CapId(std::uint32_t raw) noexcept : m_data(raw) {}

  [[nodiscard]] static constexpr CapId make(std::uint32_t index,
                                            std::uint16_t generation) noexcept {
    CapId id{};
    id.set_index(index);
    id.set_generation(generation);
    return id;
  }

  [[nodiscard]] static constexpr CapId null() noexcept { return CapId{0}; }
  [[nodiscard]] static constexpr CapId self() noexcept { return CapId{0}; }

  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr bool is_null() const noexcept { return m_data == 0; }
  [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_data != 0; }

  BF_RW(std::uint32_t, index, 0, INDEX_BITS)
  BF_RW(std::uint16_t, generation, INDEX_BITS, GEN_BITS)

  [[nodiscard]] constexpr bool operator==(const CapId&) const noexcept = default;
};

inline constexpr CapId NULL_CAP = CapId::null();
inline constexpr CapId SELF_CAP = CapId::self();

class MsgTag {
  std::uint64_t m_data{0};

 public:
  static constexpr std::uint8_t MAX_INLINE_WORDS = 6;
  static constexpr std::uint8_t MAX_OVERFLOW_WORDS = 57;
  static constexpr std::uint8_t MAX_TOTAL_WORDS = MAX_INLINE_WORDS + MAX_OVERFLOW_WORDS;
  static constexpr std::uint8_t MAX_EXTRA_CAPS = 4;

  constexpr MsgTag() noexcept = default;
  constexpr explicit MsgTag(std::uint64_t raw) noexcept : m_data(raw) {}

  [[nodiscard]] static constexpr MsgTag make(std::uint32_t label, std::uint8_t length = 0,
                                             std::uint8_t extra_caps = 0,
                                             MsgFlags flags = MsgFlags::None,
                                             Error status = Error::Success) noexcept {
    MsgTag tag{};
    tag.set_length(length <= MAX_TOTAL_WORDS ? length : MAX_TOTAL_WORDS);
    tag.set_extra_caps(extra_caps <= MAX_EXTRA_CAPS ? extra_caps : MAX_EXTRA_CAPS);
    tag.set_flags(flags);
    tag.set_status(static_cast<std::uint16_t>(std::to_underlying(status)));
    tag.set_label(label);
    return tag;
  }

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, length, 0, 7)
  BF_RW(std::uint8_t, extra_caps, 7, 3)
  BF_RW(MsgFlags, flags, 10, 6)
  BF_RW(std::uint16_t, status, 16, 16)
  BF_RW(std::uint32_t, label, 32, 32)

  [[nodiscard]] constexpr Error error() const noexcept { return static_cast<Error>(get_status()); }

  [[nodiscard]] constexpr bool has_error() const noexcept {
    return erebus::has_flag(get_flags(), MsgFlags::KernelError) || error() != Error::Success;
  }

  [[nodiscard]] constexpr bool is_notification() const noexcept {
    return erebus::has_flag(get_flags(), MsgFlags::IsAsyncNotification);
  }

  constexpr void fail(Error status) noexcept {
    set_flags(get_flags() | MsgFlags::KernelError);
    set_status(static_cast<std::uint16_t>(std::to_underlying(status)));
  }

  [[nodiscard]] constexpr bool is_fastpath_eligible() const noexcept {
    return get_length() <= MAX_INLINE_WORDS && get_extra_caps() == 0;
  }

  [[nodiscard]] constexpr bool operator==(const MsgTag&) const noexcept = default;
};

static_assert(sizeof(MsgTag) == sizeof(std::uint64_t));
static_assert(MsgTag::MAX_TOTAL_WORDS < (1u << 7), "the length field holds every length");

struct CapTransfer {
  CapId src_cap{NULL_CAP};
  CapRights rights_mask{CapRights::All};
  std::uint8_t move{0};  // 1 = move (delete from sender), 0 = copy/mint
  std::uint16_t reserved{0};
  std::uint64_t new_badge{0};  // Optional badge to stamp if minting (0 = preserve)
};
static_assert(sizeof(CapTransfer) == 16);

struct alignas(64) Message {
  MsgTag tag{};
  std::uint64_t badge{0};  // Populated by kernel on receive with `ep_cap.badge` or IRQ bits
  std::array<std::uint64_t, MsgTag::MAX_INLINE_WORDS> words{};

  constexpr Message() noexcept = default;

  constexpr explicit Message(std::uint32_t label, std::uint64_t w0 = 0, std::uint64_t w1 = 0,
                             std::uint64_t w2 = 0, std::uint64_t w3 = 0, std::uint64_t w4 = 0,
                             std::uint64_t w5 = 0) noexcept
      : tag(MsgTag::make(label, MsgTag::MAX_INLINE_WORDS)), words{w0, w1, w2, w3, w4, w5} {}

  [[nodiscard]] static constexpr Message with_words(std::uint32_t label, std::uint8_t count,
                                                    std::uint64_t w0 = 0, std::uint64_t w1 = 0,
                                                    std::uint64_t w2 = 0, std::uint64_t w3 = 0,
                                                    std::uint64_t w4 = 0,
                                                    std::uint64_t w5 = 0) noexcept {
    Message msg{};
    msg.tag = MsgTag::make(label, count);
    msg.words = {w0, w1, w2, w3, w4, w5};
    return msg;
  }
};
static_assert(sizeof(Message) == 64);

struct alignas(64) IpcBuffer {
  std::array<std::uint64_t, MsgTag::MAX_OVERFLOW_WORDS> overflow_words{};
  std::array<CapTransfer, MsgTag::MAX_EXTRA_CAPS> send_caps{};
  std::array<CapId, MsgTag::MAX_EXTRA_CAPS> recv_caps{};
  std::uint8_t received_cap_count{0};
};
static_assert(offsetof(IpcBuffer, overflow_words) == 0);
static_assert(offsetof(IpcBuffer, send_caps) == 456);
static_assert(offsetof(IpcBuffer, recv_caps) == 520);
static_assert(offsetof(IpcBuffer, received_cap_count) == 536);
static_assert(sizeof(IpcBuffer) == 576);

enum class FaultLabel : std::uint32_t {
  PageFault = 0xFA01u,      // words: [0]=fault_addr, [1]=access_flags, [2]=rip, [3]=tid
  UserException = 0xFA02u,  // words: [0]=vector, [1]=error_code, [2]=rip, [3]=tid
  CapFault = 0xFA03u,       // words: [0]=cap_id, [1]=error_code, [2]=rip, [3]=tid
};

struct DmaSegment {
  std::uint64_t phys_addr{0};
  std::uint64_t size_bytes{0};
};
static_assert(sizeof(DmaSegment) == 16);

struct AttachOptions {
  // The function caches translations (PCI ATS), and is told to forget them on unmap/detach.
  // 0 means 32 entries.
  bool device_iotlb{false};
  std::uint8_t ats_queue_depth{0};

  // Only requests tagged with this PASID. On AMD-Vi, into a first-stage domain only.
  std::uint32_t pasid{NO_PASID};

  // Nested translation: first_stage_root lives in the domain's IOVA space.
  bool nested{false};
  std::uint64_t first_stage_root{0};
  std::uint8_t gcr3_levels{0};
  bool untagged_first_stage{false};
};

struct ThreadStats {
  std::uint64_t switch_count{0};          // Total times scheduled onto a CPU
  std::uint64_t voluntary_switches{0};    // Cooperative yields / blocks
  std::uint64_t involuntary_switches{0};  // Preemptions
  std::uint64_t total_runtime_ns{0};      // Cumulative CPU execution time
  std::uint64_t last_switch_in_ns{0};     // Timestamp of last switch-in
  std::uint64_t creation_time_ns{0};      // Timestamp when TCB was constructed
};
static_assert(sizeof(ThreadStats) == 48);

struct MemoryInfo {
  std::uint64_t total_bytes{0};      // RAM the kernel manages, in use or not.
  std::uint64_t free_bytes{0};       // RAM free right now, about.
  std::uint64_t quota_used{0};       // What the caller's tree of processes is charged.
  std::uint64_t quota_limit{0};      // How far the tree's quota goes.
  std::uint64_t quota_available{0};  // What the caller can be charged more, right now.
};
static_assert(sizeof(MemoryInfo) == 40);

struct BootInfo {
  static constexpr std::uint64_t MAGIC = 0x4F464E49544F4F42;  // "BOOTINFO"
  static constexpr std::uint32_t VERSION = 5;

  struct PciConfig {
    CapId mmio;  // An Mmio capability to the piece, uncached.
    std::uint16_t segment;
    std::uint8_t start_bus;  // The window's first bus.
    std::uint8_t end_bus;    // The window's last bus.
    std::uint64_t offset;    // Where in the window the piece starts.
    std::uint64_t bytes;
  };

  struct Framebuffer {
    CapId mmio;                  // WriteCombining MmioRegion capability, or null if absent.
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

    [[nodiscard]] constexpr bool valid() const noexcept { return !mmio.is_null(); }
  };

  std::uint64_t magic;
  std::uint32_t version;
  std::uint32_t size;  // Of all of it, the pieces included.
  CapId iommu;         // IommuControl, or null without an IOMMU that translates DMA.
  CapId irq_control;
  CapId device_memory;
  std::uint32_t cpu_count;  // CPUs are 0 to this, for IrqControl.
  std::uint32_t pci_config_count;
  std::uint32_t pci_config_offset;  // From the start of this: where the pieces are, in a row.

  CapId initrd;               // Read-only SharedVmObject capability, or null if absent.
  CapId io_port;              // Root IoPort [0, 65536) capability (DriverFull).
  std::uint64_t initrd_size;  // Exact byte length of the archive.
  std::uint64_t rsdp_phys;    // Physical address of ACPI RSDP, or 0 if absent.
  Framebuffer framebuffer;    // Boot GOP framebuffer, zeroed when headless.

  [[nodiscard]] constexpr bool has_framebuffer() const noexcept { return framebuffer.valid(); }
  [[nodiscard]] std::span<const PciConfig> pci_config() const noexcept {
    return {
        reinterpret_cast<const PciConfig*>(reinterpret_cast<const std::byte*>(this) +
                                           pci_config_offset),
        pci_config_count,
    };
  }
};
static_assert(sizeof(BootInfo) == 104);
static_assert(sizeof(BootInfo::PciConfig) == 24);
static_assert(sizeof(BootInfo::Framebuffer) == 40);
}  // namespace erebus::abi
