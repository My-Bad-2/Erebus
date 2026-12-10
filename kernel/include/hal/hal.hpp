#pragma once

#include <atomic>
#include <bitfield.hpp>
#include <cstddef>
#include <cstdint>

#include "memory/address.hpp"
#include "patch/static_call.hpp"

namespace kernel::hw {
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

[[gnu::always_inline]] inline void write_flags(const RFlags flags) noexcept {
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
  const RFlags flags = read_flags();
  disable();
  return flags;
}

[[gnu::always_inline]] inline void restore(const RFlags flags) noexcept {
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
  const auto target_hi = static_cast<std::uint32_t>(tsc_deadline >> 32);
  const auto target_lo = static_cast<std::uint32_t>(tsc_deadline & 0xFFFF'FFFFu);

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

  [[nodiscard]] static constexpr CR3 build_legacy(const memory::PhysicalAddress phys,
                                                  const bool pwt = false,
                                                  const bool pcd = false) noexcept {
    return CR3{0}.with_pfn(phys.pfn()).with_pwt(pwt).with_pcd(pcd);
  }

  [[nodiscard]] static constexpr CR3 build_pcid(const memory::PhysicalAddress phys,
                                                const std::uint16_t pcid,
                                                const bool no_flush = false) noexcept {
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
[[gnu::always_inline]] inline void cr0(const CR0 val) noexcept {
  asm volatile("mov %0, %%cr0" : : "r"(val.raw()) : "memory");
}

[[gnu::always_inline]] inline void cr2(std::uint64_t val) noexcept {
  asm volatile("mov %0, %%cr2" : : "r"(val) : "memory");
}

[[gnu::always_inline]] inline void cr3(const CR3 val) noexcept {
  asm volatile("mov %0, %%cr3" : : "r"(val.raw()) : "memory");
}

[[gnu::always_inline]] inline void cr4(const CR4 val) noexcept {
  asm volatile("mov %0, %%cr4" : : "r"(val.raw()) : "memory");
}

[[gnu::always_inline]] inline void cr8(std::uint64_t val) noexcept {
  asm volatile("mov %0, %%cr8" : : "r"(val) : "memory");
}

[[gnu::always_inline]] inline void msr(std::uint32_t msr, std::uint64_t val) noexcept {
  const auto lo = static_cast<std::uint32_t>(val & 0xFFFF'FFFFu);
  const auto hi = static_cast<std::uint32_t>(val >> 32);
  asm volatile("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

[[gnu::always_inline]] inline void efer(const EFER val) noexcept {
  constexpr std::uint32_t IA32_EFER = 0xC0000080;
  msr(IA32_EFER, val.raw());
}

[[gnu::always_inline]] inline void xcr0(const XCR0 val) noexcept {
  const auto eax = static_cast<std::uint32_t>(val.raw());
  const auto edx = static_cast<std::uint32_t>(val.raw() >> 32);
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

  constexpr void set_address(const memory::VirtualAddress addr) noexcept { address = addr; }
};
static_assert(sizeof(InvpcidDescriptor) == 16, "INVPCID descriptor must be 128 bits");

[[gnu::always_inline]] inline void invpcid(const InvpcidType type,
                                           const InvpcidDescriptor& desc) noexcept {
  asm volatile("invpcid %1, %0" : : "r"(std::to_underlying(type)), "m"(desc) : "memory");
}

[[gnu::always_inline]] inline void invlpg(const std::uintptr_t addr) noexcept {
  asm volatile("invlpg (%0)" : : "r"(addr) : "memory");
}

[[gnu::always_inline]] inline void invlpg(const memory::VirtualAddress addr) noexcept {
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