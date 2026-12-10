#include "core/syscall/syscall.hpp"
#include "hal/hal.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/interrupts/interrupts.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/syscall.hpp"
#include "hal/user.hpp"
#include "register_asm.hpp"
#include "sched/scheduler.hpp"

namespace kernel::hw::interrupts {
namespace {
constexpr std::size_t SAVED_REGISTERS_BYTES = sizeof(RegisterContext);
constexpr std::size_t VECTOR_AND_ERROR_BYTES = 2 * sizeof(std::uint64_t);
constexpr std::size_t CS_BEFORE_PUSHES = VECTOR_AND_ERROR_BYTES + sizeof(std::uint64_t);
constexpr std::size_t HARDWARE_FRAME_BYTES = 5 * sizeof(std::uint64_t);
constexpr std::size_t IST_PERCPU_SLOT =
    SAVED_REGISTERS_BYTES + VECTOR_AND_ERROR_BYTES + HARDWARE_FRAME_BYTES;
static_assert(SAVED_REGISTERS_BYTES == 15 * sizeof(std::uint64_t));

constexpr std::uint32_t IA32_GS_BASE = 0xC0000101;

constexpr std::uint8_t FRED_SYSCALL_VECTOR = 1;
constexpr std::uint32_t IDT_ERROR_CODE = 1u << 1;
}  // namespace

[[gnu::naked, gnu::used]] void legacy_isr_common() noexcept {
  asm volatile(
      "testb $3, %c[cs](%%rsp)\n\t"
      "jz 1f\n\t"
      "swapgs\n\t"
      "1:\n\t"

      ASM_PUSH_ALL_REGISTERS

      "cld\n\t"
      "movq %%rsp, %%rdi\n\t"
      "call %P[dispatch]\n\t"

      ASM_POP_ALL_REGISTERS

      "testb $3, %c[cs](%%rsp)\n\t"
      "jz 2f\n\t"
      "swapgs\n\t"
      "2:\n\t"
      "addq $16, %%rsp\n\t"
      "iretq\n\t"
      :
      : [dispatch] "s"(&dispatch_legacy), [cs] "i"(CS_BEFORE_PUSHES)
      : "memory");
}

// NMI, #MC and #DF: they can arrive between SWAPGS and the return to ring 3, where the CS on the
// frame says nothing about GS. The CPU's PerCpu at the top of the IST stack says what GS should be.
[[gnu::naked, gnu::used]] void legacy_ist_common() noexcept {
  asm volatile(ASM_PUSH_ALL_REGISTERS

               "cld\n\t"
               "movl %[gs_msr], %%ecx\n\t"
               "rdmsr\n\t"
               "shlq $32, %%rdx\n\t"
               "orq %%rax, %%rdx\n\t"
               "movq %%rdx, %%r12\n\t"
               "movq %c[slot](%%rsp), %%rax\n\t"
               "cmpq %%rax, %%r12\n\t"
               "je 1f\n\t"
               "movq %%rax, %%rdx\n\t"
               "shrq $32, %%rdx\n\t"
               "wrmsr\n\t"
               "1:\n\t"

               "movq %%rsp, %%rdi\n\t"
               "call %P[dispatch]\n\t"

               "cmpq %c[slot](%%rsp), %%r12\n\t"
               "je 2f\n\t"
               "movl %[gs_msr], %%ecx\n\t"
               "movl %%r12d, %%eax\n\t"
               "movq %%r12, %%rdx\n\t"
               "shrq $32, %%rdx\n\t"
               "wrmsr\n\t"
               "2:\n\t"

               ASM_POP_ALL_REGISTERS

               "addq $16, %%rsp\n\t"
               "iretq\n\t"
               :
               : [dispatch] "s"(&dispatch_legacy_ist), [slot] "i"(IST_PERCPU_SLOT),
                 [gs_msr] "i"(IA32_GS_BASE)
               : "memory");
}

// FRED enters from ring 0 at +0 and from ring 3 at +256; separating the two keeps ring-3
// syscalls off translate_event/route_event and lets each exit with ERETS/ERETU directly.
[[gnu::naked, gnu::section(".text.fred"), gnu::aligned(4096)]] void fred_entrypoint() noexcept {
  asm volatile(
      "0:\n\t"
      "pushq $0\n\t" ASM_PUSH_ALL_REGISTERS
      "cld\n\t"
      "movq %%rsp, %%rdi\n\t"
      "call %P[ring0]\n\t" ASM_POP_ALL_REGISTERS
      "addq $16, %%rsp\n\t"
      "erets\n\t"

      ".org 0b + 256, 0xcc\n\t"
      "pushq $0\n\t" ASM_PUSH_ALL_REGISTERS
      "cld\n\t"
      "movq %%rsp, %%rdi\n\t"
      "call %P[ring3]\n\t" ASM_POP_ALL_REGISTERS
      "addq $16, %%rsp\n\t"
      "eretu\n\t"
      :
      : [ring0] "s"(&dispatch_fred_ring0), [ring3] "s"(&dispatch_fred_ring3)
      : "memory");
}

namespace {
template <std::size_t Vector>
constexpr bool USES_IST = Vector == std::to_underlying(InterruptVector::NonMaskableInterrupt) ||
                          Vector == std::to_underlying(InterruptVector::MachineCheck) ||
                          Vector == std::to_underlying(InterruptVector::DoubleFault) ||
                          Vector == std::to_underlying(InterruptVector::Debug);

// Ring-3 #DB must run on the thread's kernel stack so fault forwarding can block; Ring-0 #DB
// (including CVE-2018-8897 across SYSCALL entry) stays on DEBUG_IST.
template <std::size_t Vector>
  requires(Vector == std::to_underlying(InterruptVector::Debug))
[[gnu::naked, gnu::used]] void legacy_stub() noexcept {
  asm volatile(
      "pushq $0\n\t"
      "pushq %[vec]\n\t"
      "testb $3, 24(%%rsp)\n\t"
      "jnz 1f\n\t"
      "jmp %P[ist_common]\n\t"
      "1:\n\t"
      "swapgs\n\t"
      "pushq %%rax\n\t"
      "pushq %%rcx\n\t"
      "movq %%gs:%c[kstack], %%rax\n\t"
      "movq 64(%%rsp), %%rcx\n\t"
      "movq %%rcx, -8(%%rax)\n\t"
      "movq 56(%%rsp), %%rcx\n\t"
      "movq %%rcx, -16(%%rax)\n\t"
      "movq 48(%%rsp), %%rcx\n\t"
      "movq %%rcx, -24(%%rax)\n\t"
      "movq 40(%%rsp), %%rcx\n\t"
      "movq %%rcx, -32(%%rax)\n\t"
      "movq 32(%%rsp), %%rcx\n\t"
      "movq %%rcx, -40(%%rax)\n\t"
      "movq 24(%%rsp), %%rcx\n\t"
      "movq %%rcx, -48(%%rax)\n\t"
      "movq 16(%%rsp), %%rcx\n\t"
      "movq %%rcx, -56(%%rax)\n\t"
      "movq 8(%%rsp), %%rcx\n\t"
      "movq %%rcx, -64(%%rax)\n\t"
      "movq 0(%%rsp), %%rcx\n\t"
      "movq %%rcx, -72(%%rax)\n\t"
      "leaq -72(%%rax), %%rsp\n\t"
      "popq %%rcx\n\t"
      "popq %%rax\n\t"
      "swapgs\n\t"
      "jmp %P[isr_common]\n\t"
      :
      : [vec] "i"(Vector), [ist_common] "s"(&legacy_ist_common),
        [isr_common] "s"(&legacy_isr_common), [kstack] "i"(offsetof(PerCpu, syscall_stack))
      : "memory");
}

template <std::size_t Vector>
  requires(USES_IST<Vector> && !has_error_code(InterruptVector{Vector}) &&
           Vector != std::to_underlying(InterruptVector::Debug))
[[gnu::naked, gnu::used]] void legacy_stub() noexcept {
  asm volatile(
      "pushq $0\n\t"
      "pushq %0\n\t"
      "jmp %P1\n\t"
      :
      : "i"(Vector), "s"(&legacy_ist_common)
      : "memory");
}

template <std::size_t Vector>
  requires(USES_IST<Vector> && has_error_code(InterruptVector{Vector}))
[[gnu::naked, gnu::used]] void legacy_stub() noexcept {
  asm volatile(
      "pushq %0\n\t"
      "jmp %P1\n\t"
      :
      : "i"(Vector), "s"(&legacy_ist_common)
      : "memory");
}

template <std::size_t Vector>
  requires(!USES_IST<Vector> && !has_error_code(InterruptVector{Vector}))
[[gnu::naked, gnu::used]] void legacy_stub() noexcept {
  asm volatile(
      "pushq $0\n\t"
      "pushq %0\n\t"
      "jmp %P1\n\t"
      :
      : "i"(Vector), "s"(&legacy_isr_common)
      : "memory");
}

template <std::size_t Vector>
  requires(!USES_IST<Vector> && has_error_code(InterruptVector{Vector}))
[[gnu::naked, gnu::used]] void legacy_stub() noexcept {
  asm volatile(
      "pushq %0\n\t"
      "jmp %P1\n\t"
      :
      : "i"(Vector), "s"(&legacy_isr_common)
      : "memory");
}

template <std::size_t... Is>
consteval auto generate_legacy_stubs(std::index_sequence<Is...>) {
  return std::array<StubPtr, IDT_SIZE>{legacy_stub<Is>...};
}

[[nodiscard]] Event translate_event(LegacyFrame* frame) noexcept {
  Event event{
      .category = EventClass::Unknown,
      .vector = static_cast<std::uint8_t>(frame->vector),
      .cpl = static_cast<EventCpl>(frame->cs & 0x3u),
      .error_code = static_cast<std::uint32_t>(frame->error_code),
      .payload = 0,
      .rip = frame->rip,
      .rsp = frame->rsp,
      .rflags = frame->rflags,
      .gprs = &frame->gprs,
  };

  if (event.vector == 2) {
    event.category = EventClass::NMI;
  } else if (event.vector < 32) {
    event.category = EventClass::Exception;
    if (event.vector == 0xE) {
      event.payload = read::cr2();
    }
  } else {
    event.category = EventClass::Interrupt;
  }

  return event;
}

[[nodiscard]] Event translate_event(FredFrame* frame) noexcept {
  Event event{
      .category = EventClass::Unknown,
      .vector = frame->event_info.get_vector(),
      .cpl = static_cast<EventCpl>(frame->cs_info.get_cs_selector() & 0x3u),
      .error_code = static_cast<std::uint32_t>(frame->error_code),
      .payload = frame->event_data,
      .rip = frame->rip,
      .rsp = frame->rsp,
      .rflags = frame->rflags,
      .gprs = &frame->gprs,
  };

  auto refuse_from_user = [&event] {
    event.category = EventClass::Exception;
    event.error_code = (static_cast<std::uint32_t>(event.vector) << 3) | IDT_ERROR_CODE;
    event.vector = std::to_underlying(InterruptVector::GeneralProtectionFault);
  };

  switch (frame->event_info.get_type()) {
    case fred::EventType::ExternalInterrupt:
      event.category = EventClass::Interrupt;
      break;
    case fred::EventType::Nmi:
      event.category = EventClass::NMI;
      break;
    case fred::EventType::HardwareException:
    case fred::EventType::PrivSoftwareException:  // INT1, which no gate stops either
      event.category = EventClass::Exception;
      break;
    case fred::EventType::SoftwareException:  // INT3 and INTO
    case fred::EventType::SoftwareInterrupt:  // INT n
      if (event.cpl == EventCpl::Ring3) {
        refuse_from_user();
      } else {
        event.category = EventClass::Exception;
      }
      break;
    case fred::EventType::OtherEvent:
      // SYSCALL from 64-bit code is a system call. SYSENTER, and SYSCALL from compatibility mode,
      // get the #UD they would get without FRED, as there is nowhere for them to go.
      if (event.vector == FRED_SYSCALL_VECTOR && frame->event_info.get_long_mode()) [[likely]] {
        event.category = EventClass::Syscall;
      } else {
        event.category = EventClass::Exception;
        event.vector = std::to_underlying(InterruptVector::InvalidOpcode);
        event.error_code = 0;
      }
      break;
    default:
      event.category = EventClass::Unknown;
      break;
  }

  return event;
}
}  // namespace

std::array<StubPtr, IDT_SIZE> legacy_idt_stubs =
    generate_legacy_stubs(std::make_index_sequence<IDT_SIZE>{});

// From ring 3, the kernel first takes back what user code may have changed under it, and on the
// way back makes sure the thread that returns is still meant to.
void dispatch_legacy(LegacyFrame* frame) noexcept {
  user::clear_ac();
  const Event event = translate_event(frame);
  const bool from_user = event.cpl == EventCpl::Ring3;

  InterruptManager::route_event(event);

  if (from_user) {
    sched::Scheduler::return_to_user();
  }
}

// An NMI can arrive anywhere, ring 3 included, and must never switch threads.
void dispatch_legacy_ist(LegacyFrame* frame) noexcept {
  user::clear_ac();

  if (frame->vector == std::to_underlying(InterruptVector::Debug) && (frame->cs & 0x3u) == 0 &&
      syscall::is_entry_ip(frame->rip)) [[unlikely]] {
    asm volatile("movq %0, %%dr6" : : "r"(std::uint64_t{0xFFFF'0FF0ULL}) : "memory");
    frame->rflags |= (std::uint64_t{1} << 16);  // RFLAGS.RF
    return;
  }

  Event event = translate_event(frame);

  InterruptManager::route_event(event);
}

void dispatch_fred_ring0(FredFrame* frame) noexcept {
  user::clear_ac();
  const Event event = translate_event(frame);
  InterruptManager::route_event(event);
}

void dispatch_fred_ring3(FredFrame* frame) noexcept {
  user::clear_ac();
  if (frame->event_info.get_type() == fred::EventType::OtherEvent &&
      frame->event_info.get_vector() == FRED_SYSCALL_VECTOR && frame->event_info.get_long_mode())
      [[likely]] {
    core::syscall::handle(frame->gprs,
                          {.rip = frame->rip, .rsp = frame->rsp, .rflags = frame->rflags});
    sched::Scheduler::return_to_user();
    return;
  }

  const Event event = translate_event(frame);
  InterruptManager::route_event(event);

  if (event.category != EventClass::NMI) {
    sched::Scheduler::return_to_user();
  }
}
}  // namespace kernel::hw::interrupts