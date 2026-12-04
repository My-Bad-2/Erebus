#include <bit>
#include <cstddef>

#include "core/syscall/syscall.hpp"
#include "hal/apic/ioapic.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/smp/smp.hpp"
#include "sched/scheduler.hpp"
#include "utils/assert.hpp"
#include "utils/lock.hpp"
#include "utils/logger.hpp"
#include "utils/maths.hpp"
#include "utils/rcu/rcu.hpp"

namespace kernel::hw::interrupts {
namespace {
// Keeps register_handler() and unregister_handler() out of each other's way. Interrupts only read
// handlers through the RCU read section.
utils::QSpinlock g_update_lock{};

[[nodiscard]] constexpr const char* to_string(EventClass category) noexcept {
  switch (category) {
    case EventClass::Interrupt:
      return "Interrupt (External)";
    case EventClass::Exception:
      return "Exception (Hardware/Software)";
    case EventClass::NMI:
      return "NMI (Non-Maskable)";
    case EventClass::Syscall:
      return "System Call (SYSCALL)";
    default:
      return "Unknown";
  }
}

void dump_event(const Event& event) noexcept {
  utils::logger::debug("================== CPU EVENT DUMP ==================\n");
  utils::logger::debug("Category:   {}\n", to_string(event.category));
  utils::logger::debug("Vector:     {} ({:#04x})\n", event.vector, event.vector);
  utils::logger::debug("CPL:        Ring {}\n", std::to_underlying(event.cpl));
  utils::logger::debug("Error Code: {:#010x}\n", event.error_code);
  utils::logger::debug("Payload:    {:#018x}\n", event.payload);
  utils::logger::debug("----------------------------------------------------\n");
  utils::logger::debug("RIP:        {:#018x}\n", event.rip);
  utils::logger::debug("RSP:        {:#018x}\n", event.rsp);
  utils::logger::debug("RFLAGS:     {:#018x}\n", event.rflags);

  if (event.gprs != nullptr) {
    utils::logger::debug("--------------------- GPR STATE --------------------\n");
    utils::logger::debug("RAX: {:#018x}  RBX: {:#018x}  RCX: {:#018x}\n", event.gprs->rax,
                         event.gprs->rbx, event.gprs->rcx);
    utils::logger::debug("RDX: {:#018x}  RSI: {:#018x}  RDI: {:#018x}\n", event.gprs->rdx,
                         event.gprs->rsi, event.gprs->rdi);
    utils::logger::debug("RBP: {:#018x}  R8:  {:#018x}  R9:  {:#018x}\n", event.gprs->rbp,
                         event.gprs->r8, event.gprs->r9);
    utils::logger::debug("R10: {:#018x}  R11: {:#018x}  R12: {:#018x}\n", event.gprs->r10,
                         event.gprs->r11, event.gprs->r12);
    utils::logger::debug("R13: {:#018x}  R14: {:#018x}  R15: {:#018x}\n", event.gprs->r13,
                         event.gprs->r14, event.gprs->r15);
  }

  utils::logger::debug("====================================================\n");
}

static_assert(DynamicVectors::FIRST % 64 == 0);
static_assert(InterruptManager::MAX_VECTOR_BLOCK <= 64);

[[nodiscard]] DynamicVectors& vectors_of(std::uint32_t cpu) noexcept {
  KASSERT(cpu < smp::possible_cpus());
  PerCpu* area = smp::entry(cpu).area;
  KASSERT(area != nullptr);
  return area->vectors;
}

[[nodiscard]] constexpr std::uint64_t pack_eoi(bool is_lvl, apic::IoApicController* controller,
                                               std::uint8_t ioapic_vector) noexcept {
  if (!is_lvl || controller == nullptr) {
    return 0;
  }

  const auto ptr = reinterpret_cast<std::uintptr_t>(controller);
  return ((ptr << 7) & ~std::uint64_t{0x3FF}) | (std::uint64_t{1} << 8) | ioapic_vector;
}

struct UnpackedEoi {
  apic::IoApicController* controller;
  std::uint8_t ioapic_vector;
};

[[nodiscard]] constexpr UnpackedEoi unpack_eoi(std::uint64_t packed) noexcept {
  if ((packed & (std::uint64_t{1} << 8)) == 0) {
    return {
        .controller = nullptr,
        .ioapic_vector = 0,
    };
  }

  const auto ptr =
      static_cast<std::uintptr_t>(static_cast<std::int64_t>(packed & ~std::uint64_t{0x3FF}) >> 7);
  return {
      .controller = reinterpret_cast<apic::IoApicController*>(ptr),
      .ioapic_vector = static_cast<std::uint8_t>(packed & 0xFF),
  };
}

struct MceGuard {
  bool active;
  explicit MceGuard(bool is_mce) noexcept : active(is_mce) {
    if (active) percpu::mce_enter();
  }

  ~MceGuard() noexcept {
    if (active) percpu::mce_exit();
  }
};

struct NmiGuard {
  NmiGuard() noexcept { percpu::nmi_enter(); }
  ~NmiGuard() noexcept { percpu::nmi_exit(); }
};
}  // namespace

std::optional<std::uint8_t> InterruptManager::allocate_vectors(std::uint32_t cpu,
                                                               std::uint32_t count) noexcept {
  if (count == 0 || count > MAX_VECTOR_BLOCK || !std::has_single_bit(count)) [[unlikely]] {
    return std::nullopt;
  }

  DynamicVectors& vectors = vectors_of(cpu);
  const std::uint64_t block = utils::maths::bit_mask<std::uint64_t>(count);
  for (std::size_t word = 0; word < vectors.taken.size(); ++word) {
    std::uint64_t taken = vectors.taken[word].load(std::memory_order_relaxed);
    while (true) {
      unsigned bit = 0;
      while (bit < 64 && (taken & (block << bit)) != 0) {
        bit += count;
      }

      if (bit >= 64) {
        break;
      }

      if (vectors.taken[word].compare_exchange_weak(taken, taken | (block << bit),
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
        return static_cast<std::uint8_t>(FIRST_DYNAMIC_VECTOR + word * 64 + bit);
      }
    }
  }

  return std::nullopt;
}

void InterruptManager::free_vectors(std::uint32_t cpu, std::uint8_t first,
                                    std::uint32_t count) noexcept {
  KASSERT(is_dynamic_vector(first) && count != 0 && count <= MAX_VECTOR_BLOCK &&
          std::has_single_bit(count) && first + count - 1 <= LAST_DYNAMIC_VECTOR);
  const unsigned index = first - FIRST_DYNAMIC_VECTOR;
  KASSERT(index % count == 0);

  DynamicVectors& vectors = vectors_of(cpu);
  for (std::uint32_t i = 0; i < count; ++i) {
    KASSERT(vectors.handlers[index + i].load(std::memory_order_relaxed) == nullptr);
  }

  const std::uint64_t block = utils::maths::bit_mask<std::uint64_t>(count) << (index % 64);
  [[maybe_unused]] const std::uint64_t was =
      vectors.taken[index / 64].fetch_and(~block, std::memory_order_release);
  KASSERT((was & block) == block);
}

void InterruptManager::register_handler(std::uint32_t cpu, std::uint8_t first, std::uint32_t count,
                                        InterruptRegistration* reg) noexcept {
  KASSERT(reg != nullptr && count != 0 && is_dynamic_vector(first) &&
          first + count - 1 <= LAST_DYNAMIC_VECTOR);
  DynamicVectors& vectors = vectors_of(cpu);

  utils::IrqSaveGuard guard{g_update_lock};
  KASSERT(!reg->m_registered);
  reg->m_registered = true;
  reg->m_next.store(nullptr);

  // Each store publishes all of it, being a release, to an interrupt that finds it.
  for (std::uint32_t i = 0; i < count; ++i) {
    std::atomic<InterruptRegistration*>& slot = vectors.handlers[first - FIRST_DYNAMIC_VECTOR + i];
    KASSERT(slot.load(std::memory_order_relaxed) == nullptr);
    slot.store(reg, std::memory_order_release);
  }
}

void InterruptManager::unregister_handler(std::uint32_t cpu, std::uint8_t first,
                                          std::uint32_t count,
                                          InterruptRegistration* reg) noexcept {
  KASSERT(percpu::can_sleep() && reg != nullptr && count != 0 && is_dynamic_vector(first) &&
          first + count - 1 <= LAST_DYNAMIC_VECTOR);
  DynamicVectors& vectors = vectors_of(cpu);
  {
    utils::IrqSaveGuard guard{g_update_lock};
    KASSERT(reg->m_registered);
    for (std::uint32_t i = 0; i < count; ++i) {
      std::atomic<InterruptRegistration*>& slot =
          vectors.handlers[first - FIRST_DYNAMIC_VECTOR + i];
      if (slot.load(std::memory_order_relaxed) != reg) [[unlikely]] {
        utils::logger::fatal(
            "Interrupts: unregistering a handler vector {} of CPU {} does not have\n", first + i,
            cpu);
      }

      slot.store(nullptr, std::memory_order_release);
    }

    reg->m_registered = false;
  }

  // As for a fixed vector: every call to it is in a read section that started before this.
  utils::rcu::synchronize();
  reg->m_dpc.flush();
}

void InterruptManager::set_eoi_strategy(std::uint8_t vector, bool is_lvl,
                                        apic::IoApicController* controller,
                                        std::uint8_t ioapic_vector) noexcept {
  KASSERT(!is_dynamic_vector(vector));
  KASSERT(controller == nullptr || (reinterpret_cast<std::intptr_t>(controller) < 0 &&
                                    (reinterpret_cast<std::uintptr_t>(controller) & 7u) == 0));
  s_slots[vector].eoi_packed.store(pack_eoi(is_lvl, controller, ioapic_vector),
                                   std::memory_order_release);
}

void InterruptManager::register_handler(std::uint8_t vector, InterruptRegistration* reg) noexcept {
  KASSERT(reg != nullptr && !is_dynamic_vector(vector));
  utils::IrqSaveGuard guard{g_update_lock};
  KASSERT(!reg->m_registered);
  reg->m_registered = true;

  // Linked in before it is published, and the store that publishes it is a release, so an
  // interrupt that finds it finds all of it.
  utils::rcu::Ptr<InterruptRegistration>& head = s_slots[vector].handlers;
  reg->m_next.store(head.load_writer_locked());
  head.store(reg);
}

void InterruptManager::unregister_handler(std::uint8_t vector,
                                          InterruptRegistration* reg) noexcept {
  KASSERT(percpu::can_sleep() && reg != nullptr && !is_dynamic_vector(vector));

  {
    utils::IrqSaveGuard guard{g_update_lock};
    KASSERT(reg->m_registered);

    utils::rcu::Ptr<InterruptRegistration>* link = &s_slots[vector].handlers;
    for (InterruptRegistration* at = link->load_writer_locked(); at != reg;
         at = link->load_writer_locked()) {
      if (at == nullptr) [[unlikely]] {
        utils::logger::fatal("Interrupts: unregistering a handler vector {} does not have\n",
                             vector);
      }

      link = &at->m_next;
    }

    // An interrupt that is at it right now goes on from it to the rest, so its own link stays.
    link->store(reg->m_next.load_writer_locked());
    reg->m_registered = false;
  }

  // Every interrupt that could still see it, and every call to it, is in a read section that
  // started before it was unlinked.
  utils::rcu::synchronize();

  // No new interrupt gets to it from here on, so this ends.
  reg->m_dpc.flush();
}

void InterruptManager::route_event(const Event& event) noexcept {
  if (event.category == EventClass::Interrupt) [[likely]] {
    // The local APIC raises the spurious vector when an interrupt goes away before it could be
    // delivered. Nothing is in service, so there is nothing to acknowledge either.
    if (event.vector == std::to_underlying(InterruptVector::LocalApicSpurious)) [[unlikely]] {
      return;
    }

    percpu::hardirq_enter();
    const bool dynamic = is_dynamic_vector(event.vector);
    const VectorSlot& slot = s_slots[event.vector];

    bool handled = false;
    bool yield = false;

    // Handlers run in the read section so unregister_handler() can wait for them. It ends
    // before the deferred calls and the scheduler run below.
    {
      utils::rcu::ReadGuard rcu;
      InterruptRegistration* first =
          dynamic ? percpu::self()->vectors.handlers[event.vector - FIRST_DYNAMIC_VECTOR].load(
                        std::memory_order_acquire)
                  : slot.handlers.load(rcu);
      for (InterruptRegistration* reg = first; reg != nullptr; reg = reg->m_next.load(rcu)) {
        InterruptStatus status = reg->m_callback(event, reg->m_ctx);

        if (sched::Dpc* deferred = reg->deferred_call();
            status == InterruptStatus::ScheduleDPC && deferred != nullptr) [[unlikely]] {
          (void)deferred->queue();
          handled = true;
          continue;
        }

        handled |= status != InterruptStatus::Unhandled;
        yield |= status == InterruptStatus::YieldRequested;
      }
    }

    percpu::lapic().eoi();

    if (!dynamic) {
      const auto eoi = unpack_eoi(slot.eoi_packed.load(std::memory_order_acquire));
      if (eoi.controller != nullptr) [[unlikely]] {
        eoi.controller->send_eoi(event.vector, eoi.ioapic_vector);
      }
    }

    if (!handled) [[unlikely]] {
      // Spurious, or for a handler that has just gone.
    }

    if (yield) [[unlikely]] {
      percpu::request_reschedule();
    }

    percpu::hardirq_exit();

    // The interrupt frame is on this thread's stack, so deferred calls and a switch can run on top
    // of it. Only the outermost interrupt gets here.
    if (percpu::ast_pending()) [[unlikely]] {
      sched::Scheduler::handle_ast();
    }

    return;
  }

  // FRED's way in for SYSCALL. The kernel makes no system calls, so one from ring 0 is a bug.
  if (event.category == EventClass::Syscall) {
    if (event.cpl != EventCpl::Ring3 || event.gprs == nullptr) [[unlikely]] {
      dump_event(event);
      utils::logger::fatal("Interrupts: system call from ring 0 at {:#x}\n", event.rip);
    }

    core::syscall::handle(*event.gprs,
                          {.rip = event.rip, .rsp = event.rsp, .rflags = event.rflags});
    return;
  }

  if (event.category == EventClass::Exception) [[unlikely]] {
    handle_exception(event);
  } else if (event.category == EventClass::NMI) [[unlikely]] {
    handle_nmi(event);
  }
}

void InterruptManager::handle_exception(const Event& event) noexcept {
  const auto vector = static_cast<InterruptVector>(event.vector);
  const MceGuard mce_guard{vector == InterruptVector::MachineCheck};

  Callback callback = nullptr;
  void* ctx = nullptr;
  {
    const utils::rcu::ReadGuard rcu;
    if (const InterruptRegistration* reg = s_slots[event.vector].handlers.load(rcu)) {
      callback = reg->m_callback;
      ctx = reg->m_ctx;
    }
  }

  if (callback && callback(event, ctx) != InterruptStatus::Unhandled) {
    return;
  }

  if (event.cpl == EventCpl::Ring3 && vector != InterruptVector::MachineCheck &&
      vector != InterruptVector::DoubleFault) {
    if (const UserFaultHandler handler = s_user_fault_handler.load(std::memory_order_acquire)) {
      handler(event);
      return;
    }
  }

  dump_event(event);
  utils::logger::fatal("Unhandled exception: {}\n", event.vector);
}

void InterruptManager::handle_nmi(const Event& event) noexcept {
  const NmiGuard nmi_guard{};

  // A panicking CPU stops the others with NMIs; those never come back from here.
  if (smp::handle_stop_nmi()) {
    std::unreachable();
  }

  dump_event(event);
  utils::logger::fatal("NMI triggered!\n");
}
}  // namespace kernel::hw::interrupts