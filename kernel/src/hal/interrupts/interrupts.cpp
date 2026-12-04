#include "hal/interrupts/interrupts.hpp"

#include <atomic>
#include <utility>

#include "hal/hal.hpp"
#include "hal/smp/cpu_info.hpp"
#include "hal/smp/gdt.hpp"
#include "memory/memory.hpp"
#include "utils/logger.hpp"

namespace kernel::hw::interrupts {
namespace {
namespace fred_config {
enum class FredMsr : std::uint32_t {
  Rsp0 = 0x1CC,     // Ring 0 Stack Pointer
  Rsp1 = 0x1CD,     // Ring 1 Stack Pointer
  Rsp2 = 0x1CE,     // Ring 2 Stack Pointer
  Rsp3 = 0x1CF,     // Ring 3 Stack Pointer
  Stklvls = 0x1D0,  // Exception Stack Levels
  Config = 0x1D4    // Master Configuration
};

enum class FredStackLevel : std::uint8_t {
  Level0 = 0,  // Default Kernel Stack
  Level1 = 1,  // Critical Rescue Stack (#DF, #MC, NMI)
  Level2 = 2,  // Unused/Reserved
  Level3 = 3   // Unused/Reserved
};

enum class FredRedzone : std::uint8_t {
  Disabled = 0,      // Used by default
  SystemV_128B = 2,  // 128 bytes = Two 64-byte cache lines
};

// Intel FRED Spec §4.3 (IA32_FRED_CONFIG):
// [1:0] CSL, [2] reserved, [3] SWE (SSP decrement), [5:4] reserved,
// [8:6] redzone (64B lines), [10:9] maskable int stack level, [11] reserved, [63:12] entrypoint.
struct FredConfig {
 private:
  std::uint64_t m_data{0};

 public:
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(FredStackLevel, current_stack_level, 0, 2)
  BF_BIT_RW(ssp_decrement, 3)
  BF_RW(FredRedzone, redzone_reservation, 6, 3)
  BF_RW(FredStackLevel, maskable_int_stack_level, 9, 2)
  BF_RW(std::uint64_t, entrypoint_base, 12, 52)
};

struct FredStklvls {
 private:
  std::uint64_t m_data{0};

 public:
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr std::uint8_t get_exception_level(InterruptVector vector) const noexcept {
    if (vector >= InterruptVector::ExternalInterruptStart) [[unlikely]] {
      return 0;
    }

    return static_cast<std::uint8_t>((m_data >> (std::to_underlying(vector) * 2)) & 0b11);
  }

  [[nodiscard]] constexpr FredStklvls with_exception_level(InterruptVector vector,
                                                           FredStackLevel level) const noexcept {
    FredStklvls copy = *this;
    if (vector < InterruptVector::ExternalInterruptStart) [[likely]] {
      const auto shift = static_cast<std::uint64_t>(std::to_underlying(vector)) * 2;
      copy.m_data =
          (copy.m_data & ~(3ul << shift)) | ((static_cast<std::uint64_t>(level) & 0x3) << shift);
    }

    return copy;
  }
};

void initialize(memory::VirtualAddress ring0_rsp, memory::VirtualAddress nmi_rsp,
                memory::VirtualAddress mc_rsp, memory::VirtualAddress df_rsp) noexcept {
  auto entrypoint_addr = memory::VirtualAddress{&fred_entrypoint};
  if (!entrypoint_addr.is_aligned(memory::PAGE_SIZE)) [[unlikely]] {
    utils::logger::fatal("FRED entrypoint address is not aligned to page size!\n");
  }

  // Intel FRED Spec §4.3: IA32_FRED_RSP0..3 require 64-byte alignment (bits 5:0 == 0).
  constexpr std::size_t FRED_RSP_ALIGN = 64;
  ring0_rsp = ring0_rsp.align_down(FRED_RSP_ALIGN);

  const auto config = FredConfig{}
                          .with_entrypoint_base(entrypoint_addr.value() >> memory::PAGE_SHIFT_4KB)
                          .with_current_stack_level(FredStackLevel::Level0)
                          .with_maskable_int_stack_level(FredStackLevel::Level0)
                          .with_redzone_reservation(FredRedzone::Disabled);
  write::msr(std::to_underlying(FredMsr::Config), config.raw());

  constexpr auto stklvls =
      FredStklvls{}
          .with_exception_level(InterruptVector::NonMaskableInterrupt, FredStackLevel::Level1)
          .with_exception_level(InterruptVector::MachineCheck, FredStackLevel::Level2)
          .with_exception_level(InterruptVector::DoubleFault, FredStackLevel::Level3);
  write::msr(std::to_underlying(FredMsr::Stklvls), stklvls.raw());

  write::msr(std::to_underlying(FredMsr::Rsp0), ring0_rsp.value());
  write::msr(std::to_underlying(FredMsr::Rsp1), nmi_rsp.align_down(FRED_RSP_ALIGN).value());
  write::msr(std::to_underlying(FredMsr::Rsp2), mc_rsp.align_down(FRED_RSP_ALIGN).value());
  write::msr(std::to_underlying(FredMsr::Rsp3), df_rsp.align_down(FRED_RSP_ALIGN).value());

  write::cr4(read::cr4().with_fred());
}
}  // namespace fred_config

namespace legacy {
enum class GateType : std::uint8_t {
  Interrupt = 0xE,  // Clears RFLAGS.IF
  Trap = 0xF,       // Leaves RFLAGS.IF unchanged
};

struct [[gnu::packed]] IDTEntry {
  std::uint16_t offset_low;
  std::uint16_t selector;
  std::uint8_t ist;
  std::uint8_t type_attr;
  std::uint16_t offset_mid;
  std::uint32_t offset_high;
  std::uint32_t reserved;

  void set_handler(void* handler, gdt::Selector sel, GateType type, EventCpl dpl,
                   std::uint8_t ist_idx = 0) noexcept {
    const auto addr = reinterpret_cast<std::uint64_t>(handler);

    offset_low = static_cast<std::uint16_t>(addr & 0xFFFFu);
    offset_mid = static_cast<std::uint16_t>((addr >> 16) & 0xFFFFu);
    offset_high = static_cast<std::uint32_t>(addr >> 32);

    selector = static_cast<std::uint16_t>(sel);
    ist = ist_idx & 0x07u;
    reserved = 0;

    constexpr std::uint8_t PRESENT_BIT = 1u << 7;
    type_attr = static_cast<std::uint8_t>(PRESENT_BIT | (std::to_underlying(dpl) << 5) |
                                          std::to_underlying(type));
  }
};
static_assert(sizeof(IDTEntry) == 16);

struct [[gnu::packed]] IDTR {
  std::uint16_t limit;
  std::uint64_t base;
};

alignas(16) std::array<IDTEntry, IDT_SIZE> g_idt_table{};
// 0 = uninitialized, 1 = building, 2 = ready
constinit std::atomic<std::uint8_t> g_idt_state{0};

void build_idt() noexcept {
  for (std::size_t vec = 0; vec < IDT_SIZE; ++vec) {
    const auto handler = reinterpret_cast<void*>(legacy_idt_stubs[vec]);

    auto ist = gdt::IstIndex::None;
    switch (static_cast<InterruptVector>(vec)) {
      case InterruptVector::DoubleFault:
        ist = gdt::DOUBLE_FAULT_IST;
        break;
      case InterruptVector::NonMaskableInterrupt:
        ist = gdt::NMI_IST;
        break;
      case InterruptVector::MachineCheck:
        ist = gdt::MACHINE_CHECK_IST;
        break;
      case InterruptVector::Debug:
        ist = gdt::DEBUG_IST;
        break;
      default:
        break;
    }

    g_idt_table[vec].set_handler(handler, gdt::Selector::KernelCode, GateType::Interrupt,
                                 EventCpl::Ring0, std::to_underlying(ist));
  }
}

void initialize() noexcept {
  std::uint8_t state = g_idt_state.load(std::memory_order_acquire);
  if (state == 0 && g_idt_state.compare_exchange_strong(state, 1, std::memory_order_acq_rel,
                                                        std::memory_order_acquire)) {
    build_idt();
    g_idt_state.store(2, std::memory_order_release);
  } else {
    while (g_idt_state.load(std::memory_order_acquire) != 2) {
      pause();
    }
  }

  IDTR idtr{
      .limit = static_cast<std::uint16_t>(sizeof(g_idt_table) - 1),
      .base = reinterpret_cast<std::uint64_t>(g_idt_table.data()),
  };

  asm volatile("lidt %0" : : "m"(idtr) : "memory");
}
}  // namespace legacy
}  // namespace

void initialize(memory::VirtualAddress ring0_stack, memory::VirtualAddress nmi_stack,
                memory::VirtualAddress mc_stack, memory::VirtualAddress df_stack) noexcept {
  if (profile_manager.get_current()->has<Feature::FRED>()) {
    fred_config::initialize(ring0_stack, nmi_stack, mc_stack, df_stack);
  } else {
    legacy::initialize();
  }
}
}  // namespace kernel::hw::interrupts