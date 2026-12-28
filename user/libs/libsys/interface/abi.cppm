export module erebus.sys.abi;

import std;
export import erebus.api;

export namespace user::sys {
using ::erebus::abi::decode_error;
using ::erebus::abi::encode_error;
using ::erebus::abi::Error;
using ::erebus::abi::to_string;

template <typename T = void>
using Result = std::expected<T, Error>;
}  // namespace user::sys

export namespace user::sys {
using ::erebus::abi::ANY_CHILD;
using ::erebus::abi::BootInfo;
using ::erebus::abi::CacheMode;
using ::erebus::abi::CapFlags;
using ::erebus::abi::CapId;
using ::erebus::abi::CapRights;
using ::erebus::abi::CapTransfer;
using ::erebus::abi::CapType;
using ::erebus::abi::DmaSegment;
using ::erebus::abi::Family;
using ::erebus::abi::FAMILY_BITS;
using ::erebus::abi::FAMILY_COUNT;
using ::erebus::abi::FaultLabel;
using ::erebus::abi::FUNCTION_BITS;
using ::erebus::abi::FUNCTION_MASK;
using ::erebus::abi::INVALID_THREAD_ID;
using ::erebus::abi::IpcBuffer;
using ::erebus::abi::make_number;
using ::erebus::abi::MAX_LOG_BYTES;
using ::erebus::abi::MemoryInfo;
using ::erebus::abi::Message;
using ::erebus::abi::MsgFlags;
using ::erebus::abi::MsgTag;
using ::erebus::abi::NULL_CAP;
using ::erebus::abi::PAGE_SHIFT_1GB;
using ::erebus::abi::PAGE_SHIFT_2MB;
using ::erebus::abi::PAGE_SHIFT_4KB;
using ::erebus::abi::PAGE_SIZE;
using ::erebus::abi::PAGE_SIZE_1GB;
using ::erebus::abi::PAGE_SIZE_2MB;
using ::erebus::abi::ProcessId;
using ::erebus::abi::SELF_CAP;
using ::erebus::abi::Syscall;
using ::erebus::abi::ThreadId;
using ::erebus::abi::ThreadStats;
using ::erebus::abi::VmoUnmapFlags;

// Memory & Device Flags (user-restricted subsets kept distinct from kernel internals)

enum class AccessFlags : std::uint16_t {
  None = 0,
  Read = 0x0001,
  Write = 0x0002,
  Execute = 0x0004,
  Stack = 0x0800,     // Grows downward on page fault.
  Populate = 0x1000,  // Fault in backing pages immediately.

  ReadWrite = Read | Write,
  ReadExecute = Read | Execute,
};

enum class PageSize : std::uint8_t {
  Default = 0,  // Treated as 4 KiB by the kernel.
  Size4K = 1,
  Size2M = 2,
  Size1G = 3,
};

// How an IOAPIC pin signals, for dev::irq_create_gsi(): what ACPI's _PRT says of the line. PCI
// INTx lines are level-triggered.
enum class GsiFlags : std::uint64_t {
  EdgeActiveHigh = 0,
  Level = 1 << 0,
  ActiveLow = 1 << 1,
  LevelActiveLow = Level | ActiveLow,
};

enum class SleepFlags : std::uint64_t {
  Relative = 0,
  Absolute = 1 << 0,
};

struct DmaAllocation {
  void* virt_addr{nullptr};
  std::uint64_t first_phys_addr{0};
};

struct ForkResult {
  CapId child_process{NULL_CAP};  // Non-null in parent; `NULL_CAP` (0) in child.
  ProcessId child_pid{0};         // Child's PID in parent; 0 in child.

  [[nodiscard]] constexpr bool is_child() const noexcept { return child_process.is_null(); }
  [[nodiscard]] constexpr bool is_parent() const noexcept { return !child_process.is_null(); }
};

enum class PriorityClass : std::uint8_t {
  Background = 1,
  Normal = 2,
  High = 3,
  RealTime = 4,
};
}  // namespace user::sys

export template <>
struct erebus::enable_bitmask_ops<user::sys::AccessFlags> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::sys::GsiFlags> : std::true_type {};