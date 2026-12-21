module;

#include <cstddef>
#include <macros/bitfield.hpp>

export module erebus.kernel:hal_patch_irq;

export import erebus.base;
import std;
export import :base;
export import :hal_cpu_io;

export namespace kernel::hw::interrupts {
namespace fred {
enum class EventType : std::uint8_t {
  ExternalInterrupt = 0,      // Maskable hardware interrupts
  Nmi = 2,                    // Non-Maskable Interrupts
  HardwareException = 3,      // #PF, #GP, #DB, etc.
  SoftwareInterrupt = 4,      // INT n
  PrivSoftwareException = 5,  // INT1 (ICEBP)
  SoftwareException = 6,      // INT3, INTO
  OtherEvent = 7              // SYSCALL, SYSENTER
};

struct CsInfo {
 private:
  std::uint64_t m_data{0};

 public:
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint16_t, cs_selector, 0, 16)
  BF_RW(std::uint8_t, sl, 16, 2)  // Stack level
  BF_BIT_RW(wfe, 18)              // Wait for ENDBR
};

struct EventInfo {
 private:
  std::uint64_t m_data{0};

 public:
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RO(std::uint16_t, ss, 0, 16)
  BF_BIT_RO(stb, 16)  // STI Blocking
  BF_BIT_RO(sys, 17)  // software interrupt triggered by syscall, sysenter, or INT n
  BF_BIT_RO(nmi, 18)  // NMI delivered

  // The local APIC's vector for an external interrupt, 2 for an NMI, the exception number for a
  // fault, n for INT n. For SYSCALL it is 1, for SYSENTER 2.
  BF_RO(std::uint8_t, vector, 32, 8)
  BF_RO(EventType, type, 48, 4)
  BF_BIT_RO(enclave, 56)                 // enclave / SGX context
  BF_BIT_RO(long_mode, 57)               // 1 -> Event happened in x64 mode
  BF_BIT_RO(nst, 58)                     // Nested context
  BF_RO(std::uint8_t, instr_len, 60, 4)  // only for sw (sys) interrupts
};
}  // namespace fred

struct RegisterContext {
  std::uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
  std::uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
};

struct LegacyFrame {
  RegisterContext gprs;

  std::uint64_t vector, error_code;
  std::uint64_t rip, cs, rflags, rsp, ss;
};

struct FredFrame {
  RegisterContext gprs;

  std::uint64_t padding;

  std::uint64_t error_code, rip;
  fred::CsInfo cs_info;
  std::uint64_t rflags, rsp;
  fred::EventInfo event_info;
  std::uint64_t event_data, reserved;
};
static_assert(offsetof(FredFrame, rip) - offsetof(FredFrame, error_code) == 8);
static_assert(offsetof(FredFrame, cs_info) - offsetof(FredFrame, rip) == 8);

void dispatch_legacy(LegacyFrame* frame) noexcept;
void dispatch_legacy_ist(LegacyFrame* frame) noexcept;
void dispatch_fred_ring0(FredFrame* frame) noexcept;
void dispatch_fred_ring3(FredFrame* frame) noexcept;

enum class EventClass : std::uint8_t {
  Interrupt,  // Timer, Keyboard, etc.
  Exception,  // #PF, #GP, etc.
  NMI,        // Non-Maskable Interrupts
  Syscall,    // SYSCALL from 64-bit user code, which only FRED delivers as an event
  Unknown,
};

enum class EventCpl : std::uint8_t {
  Ring0 = 0,
  Ring3 = 3,
};

struct Event {
  EventClass category;
  std::uint8_t vector;
  EventCpl cpl;
  std::uint32_t error_code;

  std::uint64_t payload;
  std::uint64_t rip, rsp, rflags;
  RegisterContext* gprs;
};

enum class InterruptVector : std::uint8_t {
  DivideError = 0,                    // #DE
  Debug = 1,                          // #DB
  NonMaskableInterrupt = 2,           // NMI
  Breakpoint = 3,                     // #BP
  Overflow = 4,                       // #OF
  BoundRangeExceeded = 5,             // #BR
  InvalidOpcode = 6,                  // #UD
  DeviceNotAvailable = 7,             // #NM (FPU/Math Coprocessor missing)
  DoubleFault = 8,                    // #DF (Has Error Code)
  CoprocessorSegmentOverrun = 9,      // Legacy (Unsupported on modern x86)
  InvalidTSS = 10,                    // #TS (Has Error Code)
  SegmentNotPresent = 11,             // #NP (Has Error Code)
  StackSegmentFault = 12,             // #SS (Has Error Code)
  GeneralProtectionFault = 13,        // #GP (Has Error Code)
  PageFault = 14,                     // #PF (Has Error Code)
  x87FloatingPointException = 16,     // #MF (Math Fault)
  AlignmentCheck = 17,                // #AC (Has Error Code)
  MachineCheck = 18,                  // #MC (Fatal Hardware Error)
  SIMDFloatingPointException = 19,    // #XM/#XF
  VirtualizationException = 20,       // #VE
  ControlProtectionException = 21,    // #CP (Has Error Code, CET related)
  HypervisorInjectionException = 28,  // #HV
  VMMCommunicationException = 29,     // #VC (Has Error Code)
  SecurityException = 30,             // #SX (Has Error Code)

  ExternalInterruptStart = 32,

  // Vectors 0xF0-0xFF are reserved for the kernel's own interrupts.
  LocalApicSpurious = 255,  // Must not be acknowledged with an EOI
  LocalApicTimer = 254,
  IpiSchedule = 253,
  IpiCall = 252,     // Cross-CPU function calls
  IommuFault = 240,  // An IOMMU recorded a fault
};

[[nodiscard]] consteval bool has_error_code(InterruptVector vector) noexcept {
  auto v = static_cast<std::uint8_t>(vector);
  return v == 8 || (v >= 10 && v <= 14) || v == 17 || v == 21 || v == 29 || v == 30;
}

[[nodiscard]] consteval bool is_exception(InterruptVector vector) noexcept {
  return static_cast<std::uint8_t>(vector) <
         static_cast<std::uint8_t>(InterruptVector::ExternalInterruptStart);
}

using StubPtr = void (*)();
constexpr std::size_t IDT_SIZE = 256;
extern std::array<StubPtr, IDT_SIZE> legacy_idt_stubs;

[[gnu::naked]] void fred_entrypoint() noexcept;
void initialize(memory::VirtualAddress ring0_stack, memory::VirtualAddress nmi_stack,
                memory::VirtualAddress mc_stack, memory::VirtualAddress df_stack) noexcept;
}  // namespace kernel::hw::interrupts

export namespace kernel::core::syscall {
struct UserReturn {
  std::uint64_t rip;  // The instruction after the SYSCALL.
  std::uint64_t rsp;
  std::uint64_t rflags;
};

// Requires: entry from ring 3, on the thread's kernel stack, with interrupts off and nothing
// else keeping it from sleeping. Returns with interrupts off again.
void handle(hw::interrupts::RegisterContext& regs, const UserReturn& from) noexcept;
}  // namespace kernel::core::syscall

export namespace kernel::hw::interrupts {
class InterruptRegistration;

struct DynamicVectors {
  static constexpr std::uint8_t FIRST = 0x40;
  static constexpr std::uint8_t LAST = 0xBF;
  static constexpr std::size_t COUNT = LAST - FIRST + 1;

  std::array<std::atomic<std::uint64_t>, COUNT / 64> taken{};
  std::array<std::atomic<InterruptRegistration*>, COUNT> handlers{};
};

static_assert(DynamicVectors::COUNT % 64 == 0, "whole words of bits");
}  // namespace kernel::hw::interrupts

// One aligned 8-byte store rewrites a trampoline, so it must not cross 8 bytes. The section is
// named like a C identifier because lld never folds those, and --icf would merge trampolines.
// clang-format off

// `jmp rel32` to the operand, and `ret; nopl 0(%rax)`, each padded to 8 bytes with int3.
// clang-format on

// The entries live in a section named like a C identifier for the same reason as the
// trampolines, and are kept by the linker script although nothing refers to them by name.

export namespace kernel::patch {
template <typename>
inline constexpr bool is_void_fn_ptr_v = false;

template <typename... Args>
inline constexpr bool is_void_fn_ptr_v<void (*)(Args...)> = true;

template <typename... Args>
inline constexpr bool is_void_fn_ptr_v<void (*)(Args...) noexcept> = true;

inline constexpr std::size_t MAX_FEATURE_REQUIREMENTS = 4;

struct FeatureReq {
  hw::Feature feature = hw::Feature::ALWAYS;
  bool negated = false;

  consteval FeatureReq() noexcept = default;
  consteval FeatureReq(hw::Feature f) noexcept : feature{f} {}
  consteval FeatureReq(hw::Feature f, bool neg) noexcept : feature{f}, negated{neg} {}
};

struct FeaturePack {
  std::array<hw::Feature, MAX_FEATURE_REQUIREMENTS> list{};
  std::uint8_t count = 0;
  std::uint8_t negate_mask = 0;

  [[nodiscard]] constexpr bool is_met_by(const hw::CpuInfo& info) const noexcept {
    for (std::uint8_t i = 0; i < count; ++i) {
      bool present = list[i] == hw::Feature::ALWAYS || info.has(list[i]);
      bool must_be_absent = (negate_mask & (1u << i)) != 0;

      if (present == must_be_absent) {
        return false;
      }
    }

    return true;
  }
};

template <std::convertible_to<FeatureReq>... Reqs>
  requires(sizeof...(Reqs) >= 1 && sizeof...(Reqs) <= MAX_FEATURE_REQUIREMENTS)
[[nodiscard]] consteval FeaturePack make_feature_pack(Reqs... reqs) noexcept {
  std::array<FeatureReq, sizeof...(Reqs)> parsed{FeatureReq{reqs}...};
  FeaturePack pack{};
  pack.count = static_cast<std::uint8_t>(sizeof...(Reqs));

  for (std::size_t i = 0; i < parsed.size(); ++i) {
    pack.list[i] = parsed[i].feature;
    if (parsed[i].negated) {
      pack.negate_mask |= static_cast<std::uint8_t>(1u << i);
    }
  }

  return pack;
}

template <typename FnPtr>
struct TypedStaticCallEntry {
  FnPtr site;
  FnPtr target;
  FeaturePack requirements;
  std::uint16_t priority;
};

struct StaticCallEntry {
  std::uintptr_t site;
  std::uintptr_t target;
  FeaturePack requirements;
  std::uint16_t priority;
};

template <typename FnPtr>
[[nodiscard]] consteval TypedStaticCallEntry<FnPtr> make_static_call_entry(
    FnPtr site, FnPtr target, std::uint16_t priority, const FeaturePack& requirements) noexcept {
  static_assert(sizeof(FnPtr) == sizeof(std::uintptr_t));
  static_assert(sizeof(TypedStaticCallEntry<FnPtr>) == sizeof(StaticCallEntry) &&
                    alignof(TypedStaticCallEntry<FnPtr>) == alignof(StaticCallEntry),
                "the patcher would misread the static call table");
  return {.site = site, .target = target, .requirements = requirements, .priority = priority};
}

struct PatchOp {
  std::uintptr_t site;
  std::uintptr_t target;
};

template <typename FnPtr>
[[nodiscard]] constexpr PatchOp make_patch_op(FnPtr site, FnPtr target) noexcept {
  static_assert(std::is_pointer_v<FnPtr> && std::is_function_v<std::remove_pointer_t<FnPtr>>);
  return {.site = reinterpret_cast<std::uintptr_t>(site),
          .target = reinterpret_cast<std::uintptr_t>(target)};
}

template <typename VoidFnPtr>
  requires is_void_fn_ptr_v<VoidFnPtr>
[[nodiscard]] constexpr PatchOp make_nop_op(VoidFnPtr site) noexcept {
  return {.site = reinterpret_cast<std::uintptr_t>(site), .target = 0};
}

class StaticCallPatcher {
 public:
  static std::expected<void, Error> apply_patches() noexcept;
  static std::expected<void, Error> patch(std::span<const PatchOp> ops) noexcept;

  template <typename FnPtr>
  static std::expected<void, Error> update(FnPtr site, FnPtr target) noexcept {
    std::array ops{make_patch_op(site, target)};
    return patch(ops);
  }

  template <typename VoidFnPtr>
    requires is_void_fn_ptr_v<VoidFnPtr>
  static std::expected<void, Error> disable(VoidFnPtr site) noexcept {
    std::array ops{make_nop_op(site)};
    return patch(ops);
  }
};
}  // namespace kernel::patch

export namespace kernel::hw {
[[nodiscard]] consteval patch::FeatureReq operator!(Feature f) noexcept {
  return patch::FeatureReq{f, true};
}
}  // namespace kernel::hw
