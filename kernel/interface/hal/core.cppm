module;

#include <cstddef>
#include <macros/bitfield.hpp>
#include <macros/static_call.hpp>

export module erebus.kernel:hal_core;

export import erebus.base;
export import erebus.crypto;
export import erebus.format;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;

export namespace kernel::crypto {
struct CpuRandomState {
  klib::crypto::ChaChaRng generator{};
  std::uint64_t generation = 0;
};

namespace random {
void initialize() noexcept;
void patch_static_calls() noexcept;
void add_entropy(std::span<const std::byte> data) noexcept;
void fill(std::span<std::byte> out) noexcept;

template <typename T>
  requires(std::integral<T> && !std::is_const_v<T> && !std::is_volatile_v<T>)
[[nodiscard]] T get() noexcept {
  if constexpr (std::same_as<T, bool>) {
    return (get<std::uint8_t>() & 1u) != 0;
  } else {
    T value{};
    fill(std::as_writable_bytes(std::span{&value, 1}));
    return value;
  }
}

[[nodiscard]] std::uint64_t below(std::uint64_t bound) noexcept;
[[nodiscard]] bool has_hardware_seed() noexcept;
}  // namespace random
}  // namespace kernel::crypto

export namespace kernel::hw::apic {
enum class ApicMode : std::uint8_t { Disabled, xAPIC, x2APIC };

enum class DeliveryMode : std::uint8_t {
  Fixed = 0b000,
  LowestPriority = 0b001,
  SMI = 0b010,
  NMI = 0b100,
  INIT = 0b101,
  StartUp = 0b110,
  ExtINT = 0b111
};

enum class DestinationMode : std::uint8_t {
  Physical = 0,
  Logical = 1,
};

enum class TriggerMode : std::uint8_t {
  Edge = 0,
  Level = 1,
};

enum class PinPolarity : std::uint8_t {
  High = 0,
  Low = 1,
};

enum class TimerMode : std::uint8_t {
  OneShot = 0b00,
  Periodic = 0b01,
  TscDeadline = 0b10,
};

enum class DestinationShorthand : std::uint8_t {
  None = 0,
  Self = 1,
  AllIncludingSelf = 2,
  AllExcludingSelf = 3,
};

// The highest APIC ID an interrupt the IOMMU doesn't remap can name: 255, or 32767 where the
// hypervisor reads seven more destination bits (KVM's extended destination ID). Those go in bits
// 49-55 of an IOAPIC entry and bits 5-11 of an MSI address. See docs/cpus-and-interrupts.md.
[[nodiscard]] std::uint32_t max_direct_destination() noexcept;

// The address of an MSI to apic_id: fixed delivery, physical destination, no remapping.
// Requires: apic_id <= max_direct_destination().
[[nodiscard]] std::uint32_t msi_address(std::uint32_t apic_id) noexcept;

enum class TimerDivide : std::uint8_t {
  Div2 = 0b0000,
  Div4 = 0b0001,
  Div8 = 0b0010,
  Div16 = 0b0011,
  Div32 = 0b1000,
  Div64 = 0b1001,
  Div128 = 0b1010,
  Div1 = 0b1011,
};
}  // namespace kernel::hw::apic

export namespace kernel::hw::fpu {
inline constexpr std::uint32_t MSR_IA32_XFD = 0x1C4;
inline constexpr std::uint32_t MSR_IA32_XFD_ERR = 0x1C5;
inline constexpr std::uint32_t MSR_IA32_XSS = 0xDA0;

inline constexpr std::uint16_t DEFAULT_FCW = 0x037F;
inline constexpr std::uint32_t DEFAULT_MXCSR = 0x1F80;

inline constexpr std::size_t AREA_ALIGNMENT = 64;

class Ia32Xfd {
  std::uint64_t m_data{0};

 public:
  constexpr explicit Ia32Xfd(std::uint64_t raw = 0) noexcept : m_data(raw) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(xtiledata, 18)
};

inline constexpr Ia32Xfd XFD_NO_AMX = Ia32Xfd{}.with_xtiledata();

class Ia32XfdErr {
  std::uint64_t m_data{0};

 public:
  constexpr explicit Ia32XfdErr(std::uint64_t raw = 0) noexcept : m_data(raw) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(xtiledata, 18)
};

class Ia32Xss {
  std::uint64_t m_data{0};

 public:
  constexpr explicit Ia32Xss(std::uint64_t raw = 0) noexcept : m_data(raw) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(pt, 8)
  BF_BIT_RW(pasid, 10)
  BF_BIT_RW(cet_u, 11)
  BF_BIT_RW(cet_s, 12)
  BF_BIT_RW(hdc, 13)
  BF_BIT_RW(uintr, 14)
  BF_BIT_RW(lbr, 15)
  BF_BIT_RW(hwp, 16)
};

struct LegacyArea {
  std::uint16_t fcw{DEFAULT_FCW};
  std::array<std::uint8_t, 22> unused{};
  std::uint32_t mxcsr{DEFAULT_MXCSR};
};
static_assert(offsetof(LegacyArea, mxcsr) == 24);
static_assert(sizeof(LegacyArea) == 28);
static_assert(std::is_trivially_copyable_v<LegacyArea>);

struct alignas(64) XSaveHeader {
  std::uint64_t xstate_bv{0};  // Bitmask of state components currently holding non-initial state
  std::uint64_t xcomp_bv{0};   // Bit 63 = Compacted format; bits [62:0] = components in layout
  std::array<std::uint64_t, 6> reserved{};
};
static_assert(sizeof(XSaveHeader) == 64, "XSaveHeader must be exactly 64 bytes");

inline constexpr std::size_t XSAVE_HEADER_OFFSET = 512;

void initialize() noexcept;

[[nodiscard]] std::uint64_t state_mask(bool amx = false) noexcept;
[[nodiscard]] std::size_t area_size(bool amx = false) noexcept;
[[nodiscard]] bool amx_available() noexcept;

// Requires: area is 64-byte aligned, and area_size() bytes of it are zero.
void init_area(void* area, std::uint64_t mask) noexcept;
void set_area_mask(void* area, std::uint64_t mask) noexcept;

DECLARE_STATIC_CALL(void, save, void* buffer, std::uint64_t mask);
DECLARE_STATIC_CALL(void, restore, const void* buffer, std::uint64_t mask);
DECLARE_STATIC_CALL(void, saves, void* buffer, std::uint64_t mask);
DECLARE_STATIC_CALL(void, restores, const void* buffer, std::uint64_t mask);
}  // namespace kernel::hw::fpu

export namespace kernel::hw {
inline constexpr std::uint32_t RELAX_TSC_DELAY = 250;

namespace detail {
[[nodiscard]] std::uint64_t read_tsc_mfence() noexcept;
[[nodiscard]] std::uint64_t read_tsc_lfence() noexcept;
[[nodiscard]] std::uint64_t read_tsc_rdtscp() noexcept;
}  // namespace detail

// The TSC, read once everything before it has executed.
DECLARE_STATIC_CALL(std::uint64_t, read_tsc);

[[gnu::always_inline]] inline void pause(std::uint32_t = 1,
                                         std::uint64_t = RELAX_TSC_DELAY) noexcept {
  asm volatile("pause" ::: "memory");
}

// Sleeps in C0.1/C0.2 for `delay` TSC cycles from now.
void tpause(std::uint32_t state = 1, std::uint64_t delay = RELAX_TSC_DELAY) noexcept;

DECLARE_STATIC_CALL(void, cpu_relax_impl, std::uint32_t, std::uint64_t);

[[gnu::always_inline]] inline void cpu_relax(std::uint32_t state = 1,
                                             std::uint64_t delay = RELAX_TSC_DELAY) noexcept {
  cpu_relax_impl(state, delay);
}

class RFlags {
  std::uint64_t m_data{0};

 public:
  constexpr RFlags() noexcept = default;
  constexpr explicit RFlags(std::uint64_t data) noexcept : m_data(data) {}

  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(carry_flag, 0)
  BF_BIT_RW(parity_flag, 2)
  BF_BIT_RW(auxiliary_flag, 4)
  BF_BIT_RW(zero_flag, 6)
  BF_BIT_RW(sign_flag, 7)
  BF_BIT_RW(trap_flag, 8)
  BF_BIT_RW(interrupt_flag, 9)
  BF_BIT_RW(direction_flag, 10)
  BF_BIT_RW(overflow_flag, 11)
  BF_RW(std::uint8_t, io_privilege_level, 12, 2)
  BF_BIT_RW(nested_task, 14)
  BF_BIT_RW(resume_flag, 16)
  BF_BIT_RW(virtual_8086_mode, 17)
  BF_BIT_RW(alignment_check, 18)
  BF_BIT_RW(virtual_interrupt_flag, 19)
  BF_BIT_RW(virtual_interrupt_pending, 20)
  BF_BIT_RW(id_flag, 21)
};

namespace irq {
[[gnu::always_inline]] inline void disable() noexcept { asm volatile("cli" ::: "memory"); }

[[gnu::always_inline]] inline void enable() noexcept { asm volatile("sti" ::: "memory"); }

[[nodiscard, gnu::always_inline]] inline RFlags read_flags() noexcept {
  std::uint64_t rflags;
  asm volatile(
      "pushfq\n\t"
      "popq %0"
      : "=r"(rflags)
      :
      : "memory");
  return RFlags{rflags};
}

[[gnu::always_inline]] inline void write_flags(RFlags flags) noexcept {
  asm volatile(
      "pushq %0\n\t"
      "popfq"
      :
      : "r"(flags.raw())
      : "cc", "memory");
}

[[nodiscard, gnu::always_inline]] inline bool is_enabled() noexcept {
  return read_flags().get_interrupt_flag();
}

[[nodiscard, gnu::always_inline]] inline RFlags save() noexcept {
  RFlags flags = read_flags();
  disable();
  return flags;
}

[[gnu::always_inline]] inline void restore(RFlags flags) noexcept {
  if (flags.get_interrupt_flag()) {
    enable();
  }
}
}  // namespace irq

[[gnu::always_inline]] inline void wait_for_interrupt() noexcept {
  asm volatile(
      "sti\n\t"
      "hlt\n\t"
      :
      :
      : "memory");
}

[[gnu::always_inline, noreturn]] inline void dead_loop() noexcept {
  while (true) {
    asm volatile(
        "cli\n\t"
        "hlt\n\t"
        :
        :
        : "memory");
  }
}

DECLARE_STATIC_CALL(void, cpu_idle, const std::atomic<std::uint32_t>*);
DECLARE_STATIC_CALL(void, kick_idle_cpu, std::uint32_t);
DECLARE_STATIC_CALL(void, cache_flush_range, const void*, std::size_t);

[[noreturn]] void panic_halt() noexcept;

[[gnu::always_inline]] inline void umonitor(const volatile void* addr) noexcept {
  asm volatile("umonitor %0" : : "r"(addr) : "memory");
}

[[gnu::always_inline]] inline void umwait(std::uint32_t state,
                                          std::uint64_t tsc_deadline) noexcept {
  auto target_hi = static_cast<std::uint32_t>(tsc_deadline >> 32);
  auto target_lo = static_cast<std::uint32_t>(tsc_deadline & 0xFFFF'FFFFu);

  asm volatile("umwait %2" : : "a"(target_lo), "d"(target_hi), "r"(state & 1u) : "cc", "memory");
}

[[gnu::always_inline]] inline void monitorx(const volatile void* addr, std::uint32_t extensions,
                                            std::uint32_t hints) noexcept {
  asm volatile("monitorx" : : "a"(addr), "c"(extensions), "d"(hints) : "memory");
}

[[gnu::always_inline]] inline void mwaitx(std::uint32_t extension, std::uint32_t hints,
                                          std::uint32_t timeout) noexcept {
  asm volatile("mwaitx" : : "a"(hints), "c"(extension), "b"(timeout) : "memory");
}

class CR0 {
  std::uint64_t m_data{0};

 public:
  constexpr explicit CR0(std::uint64_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(pe, 0)   // protection mode enable
  BF_BIT_RW(mp, 1)   // monitor co-processor
  BF_BIT_RW(em, 2)   // emulation
  BF_BIT_RW(ts, 3)   // task switch
  BF_BIT_RW(et, 4)   // extension type
  BF_BIT_RW(ne, 5)   // numeric error
  BF_BIT_RW(wp, 16)  // write protected
  BF_BIT_RW(am, 18)  // alignment mask
  BF_BIT_RW(nw, 29)  // not write through
  BF_BIT_RW(cd, 30)  // cache disable
  BF_BIT_RW(pg, 31)  // paging
};

class CR4 {
  std::uint64_t m_data{0};

 public:
  constexpr explicit CR4(std::uint64_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(vme, 0)          // Virtual 8086 mode extensions
  BF_BIT_RW(pvi, 1)          // Protected-mode virtual interrupts
  BF_BIT_RW(tsd, 2)          // Timestamp disabled (except in ring-0)
  BF_BIT_RW(de, 3)           // Debugging extensions
  BF_BIT_RW(pse, 4)          // Page Size extension
  BF_BIT_RW(pae, 5)          // Physical Address Extension
  BF_BIT_RW(mce, 6)          // Machine check exception
  BF_BIT_RW(pge, 7)          // Page global enabled
  BF_BIT_RW(pce, 8)          // Performance-monitoring Counter enable
  BF_BIT_RW(osfxsr, 9)       // Enabled SSE and FPU save & restore
  BF_BIT_RW(osxmmexcpt, 10)  // enables unmasked SSE exceptions
  BF_BIT_RW(umip, 11)
  BF_BIT_RW(la57, 12)      // 5-lvl paging
  BF_BIT_RW(vmxe, 13)      // Virtual machine extensions enable
  BF_BIT_RW(smxe, 14)      // Safer mode extensions enable
  BF_BIT_RW(fsgsbase, 16)  // enables rdfsbase, rdgsbase, wrfsbase, wrgsbase
  BF_BIT_RW(pcide, 17)     // enables pcids
  BF_BIT_RW(osxsave, 18)   // xsave and processor extended states enable
  BF_BIT_RW(kl, 19)        // Key locker enable
  BF_BIT_RW(smep, 20)      // execution of code in a higher ring generates a fault
  BF_BIT_RW(smap, 21)      // access of data in a higher ring generates a fault
  BF_BIT_RW(pke, 22)       // Protection key enable
  BF_BIT_RW(cet, 23)       // Control-flow enforcement
  BF_BIT_RW(pks, 24)       // Enable protection keys for supervisor pages
  BF_BIT_RW(uintr, 25)     // User interrupts enable
  BF_BIT_RW(lass, 27)      // Linear Address space separation
  BF_BIT_RW(lam_sup, 28)   // Linear address masking for supervisor pointers
  BF_BIT_RW(fred, 32)      // Flexible return and event delivery
};

class CR3 {
  std::uint64_t m_data{0};

 public:
  constexpr explicit CR3(std::uint64_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  // PCID Mode Fields (when CR4.PCIDE = 1)
  BF_RW(std::uint16_t, pcid, 0, 12)  // Process-context identifier
  BF_BIT_RW(no_flush, 63)            // Preserve old TLB entries on CR3 write

  // Legacy Mode Fields (when CR4.PCIDE = 0)
  BF_BIT_RW(pwt, 3)  // Page-level write-through
  BF_BIT_RW(pcd, 4)  // Page-level cache disable

  BF_RW(std::uint64_t, pfn, 12, 40)  // Page frame number

  [[nodiscard]] constexpr memory::PhysicalAddress extract_address() const noexcept {
    return memory::PhysicalAddress::from_pfn(get_pfn());
  }

  [[nodiscard]] static constexpr CR3 build_legacy(memory::PhysicalAddress phys, bool pwt = false,
                                                  bool pcd = false) noexcept {
    return CR3{0}.with_pfn(phys.pfn()).with_pwt(pwt).with_pcd(pcd);
  }

  [[nodiscard]] static constexpr CR3 build_pcid(memory::PhysicalAddress phys, std::uint16_t pcid,
                                                bool no_flush = false) noexcept {
    return CR3{0}.with_pfn(phys.pfn()).with_pcid(pcid & 0xFFFu).with_no_flush(no_flush);
  }
};

class EFER {
  std::uint64_t m_data{0};

 public:
  constexpr explicit EFER(std::uint64_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_BIT_RW(sce, 0)     // enables syscalls
  BF_BIT_RW(lme, 8)     // Enables IA-32e mode operation
  BF_BIT_RO(lma, 10)    // IA-32e mode is active
  BF_BIT_RW(nxe, 11)    // No execute enabled
  BF_BIT_RW(svme, 12)   // enables amd virtualization
  BF_BIT_RW(ffxsr, 14)  // enables optimized versions of fxsave and fxrstor
  BF_BIT_RW(tce, 15)    // enables translation cache extension
};

class XCR0 {
  std::uint64_t m_data{0};

 public:
  constexpr explicit XCR0(std::uint64_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  static constexpr std::uint64_t XTILECFG = 1ull << 17;
  static constexpr std::uint64_t XTILEDATA = 1ull << 18;

  static constexpr std::uint64_t STANDARD_MASK = 0x2e7ull | XTILECFG;
  static constexpr std::uint64_t STANDARD_AMX_MASK = STANDARD_MASK | XTILEDATA;

  BF_BIT_RW(x87, 0)
  BF_BIT_RW(sse, 1)
  BF_BIT_RW(avx, 2)
  BF_BIT_RW(bndreg, 3)
  BF_BIT_RW(bndcsr, 4)
  BF_BIT_RW(opmask, 5)
  BF_BIT_RW(zmm_hi256, 6)
  BF_BIT_RW(hi16_zmm, 7)
  BF_BIT_RW(processor_trace, 8)
  BF_BIT_RW(pkru, 9)
  BF_BIT_RW(pasid, 10)
  BF_BIT_RW(user_cet, 11)
  BF_BIT_RW(supervisor_cet, 12)
  BF_BIT_RW(hdc, 13)
  BF_BIT_RW(uintr, 14)
  BF_BIT_RW(lbr, 15)
  BF_BIT_RW(hwp, 16)
  BF_BIT_RW(xtilecfg, 17)
  BF_BIT_RW(xtiledata, 18)
  BF_BIT_RW(apx, 19)
  BF_BIT_RW(bsr0, 20)
};

namespace read {
[[nodiscard, gnu::always_inline]] inline CR0 cr0() noexcept {
  std::uint64_t val;
  asm volatile("mov %%cr0, %0" : "=r"(val) : : "memory");
  return CR0{val};
}

[[nodiscard, gnu::always_inline]] inline std::uint64_t cr2() noexcept {
  std::uint64_t val;
  asm volatile("mov %%cr2, %0" : "=r"(val) : : "memory");
  return val;
}

[[nodiscard, gnu::always_inline]] inline CR3 cr3() noexcept {
  std::uint64_t val;
  asm volatile("mov %%cr3, %0" : "=r"(val) : : "memory");
  return CR3{val};
}

[[nodiscard, gnu::always_inline]] inline CR4 cr4() noexcept {
  std::uint64_t val;
  asm volatile("mov %%cr4, %0" : "=r"(val) : : "memory");
  return CR4{val};
}

[[nodiscard, gnu::always_inline]] inline std::uint64_t cr8() noexcept {
  std::uint64_t val;
  asm volatile("mov %%cr8, %0" : "=r"(val) : : "memory");
  return val;
}

[[nodiscard, gnu::always_inline]] inline std::uint64_t msr(std::uint32_t msr) noexcept {
  std::uint32_t lo, hi;
  asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr) : "memory");
  return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

[[nodiscard, gnu::always_inline]] inline EFER efer() noexcept {
  constexpr std::uint32_t IA32_EFER = 0xC0000080;
  return EFER{msr(IA32_EFER)};
}

[[nodiscard, gnu::always_inline]] inline XCR0 xcr0() noexcept {
  std::uint32_t eax, edx;
  asm volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0) : "memory");
  return XCR0{(static_cast<std::uint64_t>(edx) << 32) | eax};
}

DECLARE_STATIC_CALL(std::uint64_t, read_gs_base);
DECLARE_STATIC_CALL(std::uint64_t, read_fs_base);

[[nodiscard, gnu::always_inline]] inline std::uint64_t gs_base() noexcept { return read_gs_base(); }
[[nodiscard, gnu::always_inline]] inline std::uint64_t fs_base() noexcept { return read_fs_base(); }
}  // namespace read

namespace write {
[[gnu::always_inline]] inline void cr0(CR0 val) noexcept {
  asm volatile("mov %0, %%cr0" : : "r"(val.raw()) : "memory");
}

[[gnu::always_inline]] inline void cr2(std::uint64_t val) noexcept {
  asm volatile("mov %0, %%cr2" : : "r"(val) : "memory");
}

[[gnu::always_inline]] inline void cr3(CR3 val) noexcept {
  asm volatile("mov %0, %%cr3" : : "r"(val.raw()) : "memory");
}

[[gnu::always_inline]] inline void cr4(CR4 val) noexcept {
  asm volatile("mov %0, %%cr4" : : "r"(val.raw()) : "memory");
}

[[gnu::always_inline]] inline void cr8(std::uint64_t val) noexcept {
  asm volatile("mov %0, %%cr8" : : "r"(val) : "memory");
}

[[gnu::always_inline]] inline void msr(std::uint32_t msr, std::uint64_t val) noexcept {
  auto lo = static_cast<std::uint32_t>(val & 0xFFFF'FFFFu);
  auto hi = static_cast<std::uint32_t>(val >> 32);
  asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

[[gnu::always_inline]] inline void efer(EFER val) noexcept {
  constexpr std::uint32_t IA32_EFER = 0xC0000080;
  msr(IA32_EFER, val.raw());
}

[[gnu::always_inline]] inline void xcr0(XCR0 val) noexcept {
  auto eax = static_cast<std::uint32_t>(val.raw());
  auto edx = static_cast<std::uint32_t>(val.raw() >> 32);
  asm volatile("xsetbv" : : "a"(eax), "d"(edx), "c"(0) : "memory");
}

DECLARE_STATIC_CALL(void, gs_base, std::uint64_t);
DECLARE_STATIC_CALL(void, fs_base, std::uint64_t);
}  // namespace write

enum class InvpcidType : std::uint64_t {
  IndividualAddress = 0,
  SingleContext = 1,
  AllContexts = 2,
  AllContextsRetainGlobals = 3
};

struct alignas(16) InvpcidDescriptor {
  std::uint64_t m_data{0};
  BF_RW(std::uint16_t, pcid, 0, 12);
  memory::VirtualAddress address{};

  constexpr void set_address(memory::VirtualAddress addr) noexcept { address = addr; }
};
static_assert(sizeof(InvpcidDescriptor) == 16, "INVPCID descriptor must be 128 bits");

[[gnu::always_inline]] inline void invpcid(InvpcidType type,
                                           const InvpcidDescriptor& desc) noexcept {
  asm volatile("invpcid %1, %0" : : "r"(std::to_underlying(type)), "m"(desc) : "memory");
}

[[gnu::always_inline]] inline void invlpg(std::uintptr_t addr) noexcept {
  asm volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

[[gnu::always_inline]] inline void invlpg(memory::VirtualAddress addr) noexcept {
  invlpg(addr.value());
}

// Maps to RAX
class InvlpgbAddress {
  std::uint64_t m_data{0};

 public:
  constexpr explicit InvlpgbAddress(std::uint64_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  // Layout per the AMD APM (INVLPGB): there is no separate "global only" bit.
  BF_BIT_RW(va_valid, 0)        // Flush specific VA
  BF_BIT_RW(pcid_valid, 1)      // Match the PCID
  BF_BIT_RW(asid_valid, 2)      // Match the ASID
  BF_BIT_RW(include_global, 3)  // Also flush global translations
  BF_BIT_RW(final_only, 4)      // Flush only the leaf PTE, keep paging-structure caches
  BF_BIT_RW(include_nested, 5)  // Flush guest hypervisor translations

  BF_RW(std::uint64_t, virt_addr, 12, 52)  // Target Virtual Address
};

// Maps to EDX
class InvlpgbContext {
  std::uint32_t m_data{0};

 public:
  constexpr explicit InvlpgbContext(std::uint32_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint16_t, asid, 0, 16)   // Guest Address Space ID
  BF_RW(std::uint16_t, pcid, 16, 12)  // Process-Context ID
};

// Maps to ECX
class InvlpgbCount {
  std::uint32_t m_data{0};

 public:
  constexpr explicit InvlpgbCount(std::uint32_t val = 0) noexcept : m_data(val) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint16_t, extra_count, 0, 16)  // No. of additional pages to flush
  BF_BIT_RW(large_page_stride, 31)          // Increment VA by 2MB/1GB per count
};

[[gnu::always_inline]] inline void invlpgb(InvlpgbAddress rax, InvlpgbCount ecx,
                                           InvlpgbContext edx) noexcept {
  asm volatile("invlpgb" : : "a"(rax.raw()), "c"(ecx.raw()), "d"(edx.raw()) : "memory");
}

[[gnu::always_inline]] inline void tlbsync() noexcept { asm volatile("tlbsync" : : : "memory"); }

[[noreturn, gnu::naked, gnu::noinline]] inline void execute_on_new_stack(
    std::uint64_t new_stack_top, void* payload, void (*target_function)(void*)) noexcept {
  asm("andq $-16, %rdi\n\t"
      "movq %rdi, %rsp\n\t"
      "movq %rsi, %rdi\n\t"
      "xorl %ebp, %ebp\n\t"
      "pushq $0\n\t"
      "jmp *%rdx\n\t");
}

void initialize() noexcept;
void initialize_secondary() noexcept;
void patch_static_calls() noexcept;
[[nodiscard]] bool fsgsbase_enabled() noexcept;
}  // namespace kernel::hw

export namespace kernel::hw::timer {
enum class Source : std::uint8_t {
  None,
  HypervisorLeaf,        // VMware / KVM / QEMU paravirtualized timing leaf
  IntelCpuid15,          // Intel SDM Vol. 2A Leaf 15H (Crystal Clock ratio)
  IntelCpuid16,          // Intel SDM Vol. 2A Leaf 16H (Processor Base MHz)
  IntelMsrPlatformInfo,  // Intel SDM Vol. 4 MSR_PLATFORM_INFO (0xCE)
  AmdMsrPstateDef,       // AMD BKDG / PPR MSRC001_00[6B:64] P-State 0
  HpetSoftware,          // Software-timed TSC against HPET Main Counter
  HpetDirect,            // Direct HPET Main Counter timekeeping
  PmTimerSoftware,       // Software-timed TSC against the ACPI PM timer
  PmTimerDirect,         // Direct ACPI PM timer timekeeping
};

struct Result {
  std::uint64_t tsc_hz{0};
  std::uint64_t apic_bus_hz{0};
  Source source{Source::None};
};

[[nodiscard]] bool is_tsc_invariant(const CpuInfo& cpu) noexcept;
[[nodiscard]] Result probe_hardware_frequencies(const CpuInfo& cpu) noexcept;
}  // namespace kernel::hw::timer

export namespace kernel::hw::user {
inline constexpr std::uint16_t CODE_SELECTOR =
    std::to_underlying(gdt::with_rpl(gdt::Selector::UserCode, gdt::PrivilegeLevel::Ring3));
inline constexpr std::uint16_t DATA_SELECTOR =
    std::to_underlying(gdt::with_rpl(gdt::Selector::UserData, gdt::PrivilegeLevel::Ring3));
inline constexpr std::uint64_t INITIAL_RFLAGS = 0x202;

[[nodiscard, gnu::always_inline]] inline std::uintptr_t lower_half_end() noexcept {
  return memory::vmm::g_paging_features.lower_half_end;
}

[[nodiscard, gnu::always_inline]] inline std::uintptr_t user_space_end() noexcept {
  return lower_half_end() - memory::PAGE_SIZE;
}

[[nodiscard]] inline bool is_user_address(memory::VirtualAddress addr) noexcept {
  return addr.value() >= memory::PAGE_SIZE && addr.value() < user_space_end();
}

[[nodiscard]] inline bool is_user_range(memory::VirtualAddress addr, std::size_t size) noexcept {
  return size == 0 || (is_user_address(addr) && size <= user_space_end() - addr.value());
}

struct ResumeFrame {
  interrupts::RegisterContext regs;
  std::uint64_t rip;
  std::uint64_t rsp;
  std::uint64_t rflags;
};

[[nodiscard]] constexpr std::uint64_t user_rflags(std::uint64_t rflags) noexcept {
  constexpr std::uint64_t USER_CHANGEABLE = 0x0000'0000'0024'0DD5;  // CF PF AF ZF SF TF DF OF AC ID
  return (rflags & USER_CHANGEABLE) | INITIAL_RFLAGS;
}

// Requires: interrupts are off, and GS is the kernel's. The thread is a user thread whose address
// space is loaded, with its GS base in IA32_KERNEL_GS_BASE.
[[noreturn]] void enter(memory::VirtualAddress pc, memory::VirtualAddress sp,
                        std::uint64_t arg) noexcept;

// Requires: as for enter(), and frame.rip and frame.rsp are canonical lower-half addresses: a
// return to anything else would fault before ring 3, with the user's GS already loaded.
[[noreturn]] void resume(const ResumeFrame& frame) noexcept;
DECLARE_STATIC_CALL(void, clear_ac);

// Requires: in the kernel, with interrupts off or the thread otherwise unable to move.
DECLARE_STATIC_CALL(std::uint64_t, read_user_gs_base);
DECLARE_STATIC_CALL(void, write_user_gs_base, std::uint64_t base);
[[nodiscard, gnu::always_inline]] inline std::uint64_t read_gs_base() noexcept {
  return read_user_gs_base();
}

[[gnu::always_inline]] inline void write_gs_base(std::uint64_t base) noexcept {
  write_user_gs_base(base);
}

[[nodiscard]] bool can_change_bases() noexcept;
DECLARE_STATIC_CALL(std::uint32_t, read_pkru);
}  // namespace kernel::hw::user

export namespace kernel::utils {
namespace detail {
DECLARE_STATIC_CALL(void, wait_monitor, std::atomic<std::uint32_t>*, std::uint32_t);
DECLARE_STATIC_CALL(void, wait_time, std::uint32_t);
}  // namespace detail

class TicketSpinlock {
  std::atomic<std::uint32_t> m_now_serving{0};
  std::atomic<std::uint32_t> m_next_ticket{0};

 public:
  constexpr TicketSpinlock() noexcept = default;

  TicketSpinlock(const TicketSpinlock&) = delete ("Spinlocks cannot be copied");
  TicketSpinlock& operator=(const TicketSpinlock&) = delete ("Spinlocks cannot be copied");
  TicketSpinlock(TicketSpinlock&&) = delete ("Spinlocks cannot be moved");
  TicketSpinlock& operator=(TicketSpinlock&&) = delete ("Spinlocks cannot be moved");

  void lock() noexcept;
  void unlock() noexcept;
  [[nodiscard]] bool try_lock() noexcept;
};

class RWLock {
  // qrwlock word: writer_locked in byte 0 (0..7), writer_waiting at bit 8, readers at bits 9..31.
  static constexpr std::uint32_t WRITER_LOCKED = 1u << 0;
  static constexpr std::uint32_t WRITER_WAITING = 1u << 8;
  static constexpr std::uint32_t WRITER_MASK = 0x1FFu;
  static constexpr std::uint32_t READER_INC = 1u << 9;

  std::atomic<std::uint32_t> m_rw_state{0};
  TicketSpinlock m_write_queue;

  [[gnu::cold]] void read_lock_slow() noexcept;
  [[gnu::cold]] void write_lock_slow() noexcept;

 public:
  constexpr RWLock() noexcept = default;

  RWLock(const RWLock&) = delete ("RWLocks cannot be copied");
  RWLock& operator=(const RWLock&) = delete ("RWLocks cannot be copied");
  RWLock(RWLock&&) = delete ("RWLocks cannot be moved");
  RWLock& operator=(RWLock&&) = delete ("RWLocks cannot be moved");

  [[gnu::always_inline]] void read_lock() noexcept {
    if ((m_rw_state.load(std::memory_order_relaxed) & WRITER_MASK) == 0) [[likely]] {
      std::uint32_t prev = m_rw_state.fetch_add(READER_INC, std::memory_order_acquire);
      if ((prev & WRITER_MASK) == 0) [[likely]] {
        return;
      }

      m_rw_state.fetch_sub(READER_INC, std::memory_order_relaxed);
    }

    read_lock_slow();
  }

  [[gnu::always_inline]] void read_unlock() noexcept {
    m_rw_state.fetch_sub(READER_INC, std::memory_order_release);
  }

  [[gnu::always_inline]] void write_lock() noexcept {
    std::uint32_t expected = 0;
    if (m_rw_state.compare_exchange_strong(expected, WRITER_LOCKED, std::memory_order_acquire,
                                           std::memory_order_relaxed)) [[likely]] {
      return;
    }

    write_lock_slow();
  }

  [[gnu::always_inline]] void write_unlock() noexcept {
    // Only the active writer touches byte 0; bit 8 (writer_waiting) and bits 9..31 (readers)
    // sit outside byte 0, so a 1-byte release store safely clears WRITER_LOCKED alone.
    __atomic_store_n(reinterpret_cast<std::uint8_t*>(&m_rw_state), std::uint8_t{0},
                     __ATOMIC_RELEASE);
  }
};

struct NullLock {
  constexpr void lock() noexcept {}
  constexpr void unlock() noexcept {}
  [[nodiscard]] constexpr bool try_lock() noexcept { return true; }

  constexpr void read_lock() noexcept {}
  constexpr void read_unlock() noexcept {}
  constexpr void write_lock() noexcept {}
  constexpr void write_unlock() noexcept {}
};

struct alignas(std::hardware_destructive_interference_size) McsNode {
  std::atomic<McsNode*> next{nullptr};
  std::atomic<std::uint32_t> locked{0};  // Set by the predecessor when we reach the front.
};

class QSpinlock {
  static constexpr std::uint32_t LOCKED_VAL = 1u;
  std::atomic<std::uint32_t> m_val{0};

  [[gnu::cold]] void slow_path_lock(std::uint32_t val) noexcept;
  void queue_and_lock() noexcept;

 public:
  static constexpr std::uint32_t MAX_NESTING = 4;
  static constexpr std::uint32_t MAX_CPUS = (1u << 21) - 1;

  constexpr QSpinlock() noexcept = default;

  QSpinlock(const QSpinlock&) = delete ("QSpinlocks cannot be copied");
  QSpinlock& operator=(const QSpinlock&) = delete ("QSpinlocks cannot be copied");
  QSpinlock(QSpinlock&&) = delete ("QSpinlocks cannot be moved");
  QSpinlock& operator=(QSpinlock&&) = delete ("QSpinlocks cannot be moved");

  [[gnu::always_inline]] void lock() noexcept {
    std::uint32_t val = 0;
    if (m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_acquire,
                                      std::memory_order_relaxed)) [[likely]] {
      return;
    }

    slow_path_lock(val);
  }

  [[gnu::always_inline]] void unlock() noexcept {
    // 32-bit release sub avoids an 8->32 store-forwarding stall on immediate re-acquire.
    m_val.fetch_sub(LOCKED_VAL, std::memory_order_release);
  }

  [[nodiscard, gnu::always_inline]] bool try_lock() noexcept {
    std::uint32_t val = m_val.load(std::memory_order_relaxed);
    return val == 0 && m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_acquire,
                                                     std::memory_order_relaxed);
  }
};
}  // namespace kernel::utils

export namespace kernel::drivers::uart {
class SerialPort;
}

export namespace kernel::utils::logger {
using Level = klib::log::Level;
constexpr auto ACTIVE_LOG_LEVEL = Level::Trace;

void initialize(const drivers::uart::SerialPort& port) noexcept;

void write_console(std::string_view msg, bool urgent = false) noexcept;

namespace detail {
struct StreamState {
  hw::RFlags flags{};
  bool locked{false};
};

void begin_stream(bool urgent, StreamState& state) noexcept;
void write_stream(std::string_view msg) noexcept;
void end_stream(StreamState& state) noexcept;

// Stack-buffered line sink that formats without holding the console lock for lines fitting in
// LINE_BUFFER_SIZE, and seamlessly transitions to locked streaming for arbitrarily long lines.
class ConsoleLineSink {
  char m_buf[klib::log::LINE_BUFFER_SIZE];
  std::size_t m_len{0};
  char m_last{'\0'};
  bool m_urgent;
  bool m_streaming{false};
  StreamState m_stream{};

  void flush_buffer() noexcept {
    if (m_len == 0) {
      return;
    }

    write_stream(std::string_view{m_buf, m_len});
    m_len = 0;
  }

  void ensure_streaming() noexcept {
    if (!m_streaming) [[unlikely]] {
      m_streaming = true;
      begin_stream(m_urgent, m_stream);
    }

    flush_buffer();
  }

 public:
  explicit ConsoleLineSink(bool urgent) noexcept : m_urgent(urgent) {}

  ConsoleLineSink(const ConsoleLineSink&) = delete;
  ConsoleLineSink& operator=(const ConsoleLineSink&) = delete;

  void push(char ch) noexcept {
    if (m_len == sizeof(m_buf)) [[unlikely]] {
      ensure_streaming();
    }

    m_buf[m_len++] = ch;
    m_last = ch;
  }

  void append(std::string_view sv) noexcept {
    if (sv.empty()) {
      return;
    }

    if (sv.size() <= sizeof(m_buf) - m_len) [[likely]] {
      std::copy_n(sv.data(), sv.size(), m_buf + m_len);
      m_len += sv.size();
      m_last = sv.back();
      return;
    }

    ensure_streaming();
    if (sv.size() >= sizeof(m_buf)) {
      write_stream(sv);
      m_last = sv.back();
      return;
    }

    std::copy_n(sv.data(), sv.size(), m_buf);
    m_len = sv.size();
    m_last = sv.back();
  }

  void finish() noexcept {
    if (m_last != '\n') {
      push('\n');
    }

    if (m_streaming) [[unlikely]] {
      flush_buffer();
      end_stream(m_stream);
    } else if (m_len > 0) {
      write_console(std::string_view{m_buf, m_len}, m_urgent);
    }
  }
};
}  // namespace detail

template <Level Lvl, typename... Args>
void log(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  if constexpr (Lvl >= ACTIVE_LOG_LEVEL) {
    detail::ConsoleLineSink buf(Lvl == Level::Fatal);

    klib::log::begin_line<Lvl>(buf);
    klib::format_to(buf, "{}:{} | ", klib::dyn(fmt.file, klib::log::FILE_WIDTH),
                    klib::dyn(fmt.line, klib::log::LINE_WIDTH));
    klib::format_to(buf, fmt.fmt, std::forward<Args>(args)...);
    buf.finish();
  }
}

template <Level Lvl, typename... Args>
void log_from(std::string_view origin, klib::format_string<std::type_identity_t<Args>...> fmt,
              Args&&... args) noexcept {
  if constexpr (Lvl >= ACTIVE_LOG_LEVEL) {
    detail::ConsoleLineSink buf(Lvl == Level::Fatal);

    klib::log::begin_line<Lvl>(buf);
    klib::format_to(buf, "{} | ", klib::dyn(origin, klib::log::ORIGIN_WIDTH));
    klib::format_to(buf, fmt, std::forward<Args>(args)...);
    buf.finish();
  }
}

template <typename... Args>
void info_from(std::string_view origin, klib::format_string<std::type_identity_t<Args>...> fmt,
               Args&&... args) noexcept {
  log_from<Level::Info>(origin, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void trace(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Trace>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void debug(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Debug>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void info(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Info>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void warn(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Warn>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[gnu::cold]] void error(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt,
                         Args&&... args) noexcept {
  log<Level::Error>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[noreturn, gnu::cold]] void fatal(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt,
                                   Args&&... args) noexcept {
  log<Level::Fatal>(fmt, std::forward<Args>(args)...);
  hw::panic_halt();
}
}  // namespace kernel::utils::logger
