module;

#include <cstddef>
#include <macros/static_call.hpp>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::hw::user {
namespace details {
// Both take the entry point in RDI, the stack in RSI and the argument in RDX, and clear every
// register they are not passing on, so nothing of the kernel's goes along.
#define USER_CLEAR_REGISTERS \
  "xorl %%eax, %%eax\n\t"    \
  "xorl %%ebx, %%ebx\n\t"    \
  "xorl %%ecx, %%ecx\n\t"    \
  "xorl %%edx, %%edx\n\t"    \
  "xorl %%esi, %%esi\n\t"    \
  "xorl %%ebp, %%ebp\n\t"    \
  "xorl %%r8d, %%r8d\n\t"    \
  "xorl %%r9d, %%r9d\n\t"    \
  "xorl %%r10d, %%r10d\n\t"  \
  "xorl %%r11d, %%r11d\n\t"  \
  "xorl %%r12d, %%r12d\n\t"  \
  "xorl %%r13d, %%r13d\n\t"  \
  "xorl %%r14d, %%r14d\n\t"  \
  "xorl %%r15d, %%r15d\n\t"

[[gnu::naked]] void enter_iret(std::uint64_t, std::uint64_t, std::uint64_t) noexcept {
  asm volatile(
      "pushq %[ss]\n\t"
      "pushq %%rsi\n\t"
      "pushq %[flags]\n\t"
      "pushq %[cs]\n\t"
      "pushq %%rdi\n\t"
      "movq %%rdx, %%rdi\n\t"

      USER_CLEAR_REGISTERS

      "swapgs\n\t"
      "iretq\n\t"
      : /* No Output */
      : [ss] "i"(DATA_SELECTOR), [cs] "i"(CODE_SELECTOR), [flags] "i"(INITIAL_RFLAGS));
}

// The frame FRED event delivery leaves, without error code (ERETU pops RIP first). It swaps
// GS the way SWAPGS would.
[[gnu::naked]] void enter_eretu(std::uint64_t, std::uint64_t, std::uint64_t) noexcept {
  asm volatile(
      "andq $-64, %%rsp\n\t"
      "pushq $0\n\t"  // Reserved
      "pushq $0\n\t"  // Event data
      "pushq %[ss]\n\t"
      "pushq %%rsi\n\t"
      "pushq %[flags]\n\t"
      "pushq %[cs]\n\t"
      "pushq %%rdi\n\t"
      "movq %%rdx, %%rdi\n\t"

      USER_CLEAR_REGISTERS

      "eretu\n\t"
      : /* No Output */
      : [ss] "i"(DATA_SELECTOR), [cs] "i"(CODE_SELECTOR), [flags] "i"(INITIAL_RFLAGS));
}

#undef USER_CLEAR_REGISTERS

// Loads the 15 general-purpose registers directly from the ResumeFrame in RDI (RDI itself last).
#define USER_LOAD_FRAME_REGISTERS \
  "movq 112(%%rdi), %%rax\n\t"    \
  "movq 104(%%rdi), %%rbx\n\t"    \
  "movq 96(%%rdi), %%rcx\n\t"     \
  "movq 88(%%rdi), %%rdx\n\t"     \
  "movq 80(%%rdi), %%rsi\n\t"     \
  "movq 64(%%rdi), %%rbp\n\t"     \
  "movq 56(%%rdi), %%r8\n\t"      \
  "movq 48(%%rdi), %%r9\n\t"      \
  "movq 40(%%rdi), %%r10\n\t"     \
  "movq 32(%%rdi), %%r11\n\t"     \
  "movq 24(%%rdi), %%r12\n\t"     \
  "movq 16(%%rdi), %%r13\n\t"     \
  "movq 8(%%rdi), %%r14\n\t"      \
  "movq 0(%%rdi), %%r15\n\t"      \
  "movq 72(%%rdi), %%rdi\n\t"

using Registers = interrupts::RegisterContext;
static_assert(offsetof(Registers, r15) == 0 && offsetof(Registers, r14) == 8 &&
                  offsetof(Registers, r13) == 16 && offsetof(Registers, r12) == 24 &&
                  offsetof(Registers, r11) == 32 && offsetof(Registers, r10) == 40 &&
                  offsetof(Registers, r9) == 48 && offsetof(Registers, r8) == 56 &&
                  offsetof(Registers, rbp) == 64 && offsetof(Registers, rdi) == 72 &&
                  offsetof(Registers, rsi) == 80 && offsetof(Registers, rdx) == 88 &&
                  offsetof(Registers, rcx) == 96 && offsetof(Registers, rbx) == 104 &&
                  offsetof(Registers, rax) == 112,
              "USER_LOAD_FRAME_REGISTERS knows these offsets");

// Both take the frame in RDI, build the return frame below it, then load the saved GPRs directly.
[[gnu::naked]] void resume_iret(const ResumeFrame*) noexcept {
  asm volatile(
      "pushq %[ss]\n\t"
      "pushq %c[rsp](%%rdi)\n\t"
      "pushq %c[rflags](%%rdi)\n\t"
      "pushq %[cs]\n\t"
      "pushq %c[rip](%%rdi)\n\t"

      USER_LOAD_FRAME_REGISTERS

      "swapgs\n\t"
      "iretq\n\t"
      : /* No Output */
      : [ss] "i"(DATA_SELECTOR), [cs] "i"(CODE_SELECTOR), [rip] "i"(offsetof(ResumeFrame, rip)),
        [rsp] "i"(offsetof(ResumeFrame, rsp)), [rflags] "i"(offsetof(ResumeFrame, rflags)));
}

[[gnu::naked]] void resume_eretu(const ResumeFrame*) noexcept {
  asm volatile(
      "andq $-64, %%rsp\n\t"
      "pushq $0\n\t"  // Reserved
      "pushq $0\n\t"  // Event data
      "pushq %[ss]\n\t"
      "pushq %c[rsp](%%rdi)\n\t"
      "pushq %c[rflags](%%rdi)\n\t"
      "pushq %[cs]\n\t"
      "pushq %c[rip](%%rdi)\n\t"

      USER_LOAD_FRAME_REGISTERS

      "eretu\n\t"
      : /* No Output */
      : [ss] "i"(DATA_SELECTOR), [cs] "i"(CODE_SELECTOR), [rip] "i"(offsetof(ResumeFrame, rip)),
        [rsp] "i"(offsetof(ResumeFrame, rsp)), [rflags] "i"(offsetof(ResumeFrame, rflags)));
}

#undef USER_LOAD_FRAME_REGISTERS

void clac() noexcept { asm volatile("clac" ::: "memory"); }
std::uint32_t no_pkru() noexcept { return 0; }
std::uint32_t rdpkru() noexcept {
  std::uint32_t pkru;
  std::uint32_t edx;
  asm volatile("rdpkru" : "=a"(pkru), "=d"(edx) : "c"(0));
  return pkru;
}
}  // namespace details

namespace {
std::uint64_t msr_read_gs_base() noexcept { return read::msr(MSR_IA32_KERNEL_GS_BASE); }
void msr_write_gs_base(std::uint64_t base) noexcept { write::msr(MSR_IA32_KERNEL_GS_BASE, base); }

std::uint64_t rdgsbase_kernel() noexcept {
  auto flags = irq::save();
  std::uint64_t base;
  asm volatile("swapgs; rdgsbase %0; swapgs" : "=r"(base) : : "memory");
  irq::restore(flags);
  return base;
}

void wrgsbase_kernel(std::uint64_t base) noexcept {
  auto flags = irq::save();
  asm volatile("swapgs; wrgsbase %0; swapgs" : : "r"(base) : "memory");
  irq::restore(flags);
}
}  // namespace

DECLARE_STATIC_CALL(void, enter_user_mode, std::uint64_t, std::uint64_t, std::uint64_t);
DEFINE_STATIC_CALL(enter_user_mode, details::enter_iret);
REGISTER_STATIC_CALL_ALT(enter_user_mode, details::enter_eretu, Feature::FRED);

DECLARE_STATIC_CALL(void, resume_user_mode, const ResumeFrame*);
DEFINE_STATIC_CALL(resume_user_mode, details::resume_iret);
REGISTER_STATIC_CALL_ALT(resume_user_mode, details::resume_eretu, Feature::FRED);

DEFINE_STATIC_CALL_NOP(clear_ac);
REGISTER_STATIC_CALL_ALT(clear_ac, details::clac, Feature::SMAP);

DEFINE_STATIC_CALL(read_pkru, details::no_pkru);
REGISTER_STATIC_CALL_ALT(read_pkru, details::rdpkru, Feature::PKU);

DEFINE_STATIC_CALL(read_user_gs_base, msr_read_gs_base);
REGISTER_STATIC_CALL_ALT(read_user_gs_base, rdgsbase_kernel, Feature::FSGSBASE, !Feature::FRED);

DEFINE_STATIC_CALL(write_user_gs_base, msr_write_gs_base);
REGISTER_STATIC_CALL_ALT(write_user_gs_base, wrgsbase_kernel, Feature::FSGSBASE, !Feature::FRED);

void enter(memory::VirtualAddress pc, memory::VirtualAddress sp, std::uint64_t arg) noexcept {
  enter_user_mode(pc.value(), sp.value(), arg);
  std::unreachable();
}

void resume(const ResumeFrame& frame) noexcept {
  // The frame lives on this stack, above where the return frame goes, so it is copied first:
  // sanitised, and out of the way of whoever passed it.
  ResumeFrame copy = frame;
  copy.rflags = user_rflags(frame.rflags);
  resume_user_mode(&copy);
  std::unreachable();
}

bool can_change_bases() noexcept { return fsgsbase_enabled(); }
}  // namespace kernel::hw::user
