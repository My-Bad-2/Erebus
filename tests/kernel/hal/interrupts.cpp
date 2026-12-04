// The interrupt manager: handlers are found without a lock, in an RCU read section, and a handler
// that is taken off is waited for on every CPU before the caller gets it back.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono.hpp>
#include <cstdint>

#include "../sched/support.hpp"
#include "drivers/clock.hpp"
#include "hal/hal.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/smp/smp.hpp"
#include "ktest.hpp"
#include "sched/sleep.hpp"
#include "utils/logger.hpp"

namespace kernel::testing {
namespace {
using hw::interrupts::DynamicVectors;
using hw::interrupts::Event;
using hw::interrupts::InterruptManager;
using hw::interrupts::InterruptRegistration;
using hw::interrupts::InterruptStatus;
using klib::Duration;
using support::wait_for;
namespace percpu = hw::percpu;

// Nobody else registers these; tests/kernel/sched/dpc.cpp has 0xC8.
constexpr std::uint8_t SLOW_VECTOR = 0xC9;
constexpr std::uint8_t BUSY_VECTOR = 0xCA;

void raise(const std::uint8_t vector) noexcept { percpu::lapic().send_self_ipi(vector); }

struct Looked {
  std::atomic<std::uint32_t> calls{0};
  std::atomic<bool> in_read_section{false};
};

InterruptStatus look_around(const Event&, void* context) noexcept {
  auto* looked = static_cast<Looked*>(context);
  looked->in_read_section.store(percpu::in_rcu_read(), std::memory_order_relaxed);
  looked->calls.fetch_add(1, std::memory_order_release);
  return InterruptStatus::Handled;
}

// Stays in the handler, with interrupts off, until told to go, or for two seconds at most.
struct Held {
  std::atomic<bool> inside{false};
  std::atomic<bool> release{false};
  std::atomic<bool> out{false};
  std::atomic<bool> raised{false};
};

InterruptStatus hold_on(const Event&, void* context) noexcept {
  auto* held = static_cast<Held*>(context);
  held->inside.store(true, std::memory_order_release);

  const klib::TimePoint deadline = drivers::SystemClock::now() + Duration::seconds(2);
  while (!held->release.load(std::memory_order_acquire) && drivers::SystemClock::now() < deadline) {
    hw::pause();
  }

  held->out.store(true, std::memory_order_release);
  return InterruptStatus::Handled;
}

// Handlers that know whether they are supposed to be registered. Once unregister_handler() has
// returned, one is marked dead, and no call may find it so.
constexpr std::uint64_t LIVE = 0x4C49'5645'4C49'5645ull;
constexpr std::uint64_t DEAD = 0xDEAD'DEAD'DEAD'DEADull;
constexpr std::uint32_t CHURNED = 4;

std::atomic<std::uint64_t> g_calls{0};
std::atomic<std::uint64_t> g_calls_to_the_dead{0};
std::array<std::atomic<std::uint64_t>, CHURNED> g_states{};

InterruptStatus check_alive(const Event&, void* context) noexcept {
  const auto* state = static_cast<const std::atomic<std::uint64_t>*>(context);
  if (state->load(std::memory_order_relaxed) != LIVE) {
    g_calls_to_the_dead.fetch_add(1, std::memory_order_relaxed);
  }

  g_calls.fetch_add(1, std::memory_order_relaxed);
  return InterruptStatus::Handled;
}

constinit InterruptRegistration g_churned[CHURNED] = {
    {&check_alive, &g_states[0]},
    {&check_alive, &g_states[1]},
    {&check_alive, &g_states[2]},
    {&check_alive, &g_states[3]},
};
}  // namespace

// Which is what lets unregister_handler() wait for them.
KTEST(InterruptManager, handlers_run_in_a_read_section) {
  Looked looked;
  InterruptRegistration registration{&look_around, &looked};
  InterruptManager::register_handler(SLOW_VECTOR, &registration);

  raise(SLOW_VECTOR);
  KEXPECT(wait_for([&] { return looked.calls.load(std::memory_order_acquire) == 1; }));
  KEXPECT(looked.in_read_section.load());
  KEXPECT(!percpu::in_rcu_read());

  // Gone means gone: the next one finds nobody.
  InterruptManager::unregister_handler(SLOW_VECTOR, &registration);
  raise(SLOW_VECTOR);
  support::spin_for(Duration::milliseconds(1));
  KEXPECT_EQ(looked.calls.load(), 1u);
}

// A handler in the middle of a call on another CPU, there for as long as it takes. Taking it off
// must not come back before the call is over: the registration is the caller's again after that.
KTEST(InterruptManager, unregistering_waits_for_a_handler_still_running_elsewhere) {
  if (hw::smp::online_cpus() < 2) {
    KTEST_SKIP("takes a second CPU");
  }

  Held held;
  InterruptRegistration registration{&hold_on, &held};
  InterruptManager::register_handler(SLOW_VECTOR, &registration);

  KREQUIRE(support::start(
               "raise",
               +[](Held* h) noexcept {
                 raise(SLOW_VECTOR);
                 h->raised.store(true, std::memory_order_release);
               },
               &held, support::pinned_to(support::last_cpu())) != nullptr);
  KREQUIRE(wait_for([&] { return held.inside.load(std::memory_order_acquire); }));

  KREQUIRE(support::start(
               "release",
               +[](Held* h) noexcept {
                 (void)sched::sleep_for(Duration::milliseconds(20));
                 h->release.store(true, std::memory_order_release);
               },
               &held) != nullptr);

  InterruptManager::unregister_handler(SLOW_VECTOR, &registration);

  // Back only once the handler was let go, and out of it.
  KEXPECT(held.release.load(std::memory_order_acquire));
  KEXPECT(held.out.load(std::memory_order_acquire));
  KEXPECT(wait_for([&] { return held.raised.load(std::memory_order_acquire); }));
}

// Every other CPU raises the vector as fast as it can, while CPU 0 registers and unregisters
// handlers on it at random, in any order, marking each dead the moment it is back. A call that
// finds a dead one was either still running after unregister_handler() returned, or found a
// handler that had been unlinked already.
KTEST_ALL_CPUS(InterruptManager, handlers_come_and_go_while_interrupts_fly, cpu) {
  constexpr Duration RUN = Duration::milliseconds(300);
  static std::atomic<bool> stop{false};
  static std::atomic<std::uint64_t> raised{0};
  static std::atomic<std::uint64_t> changes{0};

  if (cpu == 0) {
    stop.store(false);
    raised.store(0);
    changes.store(0);
    g_calls.store(0);
    g_calls_to_the_dead.store(0);
    for (auto& state : g_states) {
      state.store(DEAD);
    }
  }

  sync_cpus();

  if (cpu == 0) {
    std::array<bool, CHURNED> registered{};
    Rng rng{0x1A7E};
    const klib::TimePoint end = drivers::SystemClock::now() + RUN;
    std::uint64_t local_changes = 0;

    while (drivers::SystemClock::now() < end) {
      const std::uint32_t i = static_cast<std::uint32_t>(rng.next() % CHURNED);
      if (registered[i]) {
        InterruptManager::unregister_handler(BUSY_VECTOR, &g_churned[i]);
        g_states[i].store(DEAD, std::memory_order_relaxed);
      } else {
        // Before it is published, which is a release.
        g_states[i].store(LIVE, std::memory_order_relaxed);
        InterruptManager::register_handler(BUSY_VECTOR, &g_churned[i]);
      }

      registered[i] = !registered[i];
      ++local_changes;

      // With one CPU, this one is all there is to raise it.
      raise(BUSY_VECTOR);
    }

    stop.store(true, std::memory_order_release);
    for (std::uint32_t i = 0; i < CHURNED; ++i) {
      if (registered[i]) {
        InterruptManager::unregister_handler(BUSY_VECTOR, &g_churned[i]);
        g_states[i].store(DEAD, std::memory_order_relaxed);
      }
    }

    changes.store(local_changes, std::memory_order_relaxed);
  } else {
    std::uint64_t local_raised = 0;
    while (!stop.load(std::memory_order_acquire)) {
      raise(BUSY_VECTOR);
      ++local_raised;
    }

    raised.fetch_add(local_raised, std::memory_order_relaxed);
  }

  sync_cpus();

  if (cpu == 0) {
    KEXPECT_EQ(g_calls_to_the_dead.load(), 0u);
    KEXPECT_GT(g_calls.load(), 0u);
    KEXPECT_GT(changes.load(), 100u);
    utils::logger::info("Interrupts: {} changes, {} raised, {} calls\n", changes.load(),
                        raised.load(), g_calls.load());
  }

  sync_cpus();
}

// Each dynamic vector of a CPU goes to one taker at a time, the lowest free one first, and comes
// back when given back; a block is in a row and aligned to its size. Whatever else holds some of
// them right now keeps them.
KTEST(InterruptManager, hands_out_aligned_blocks_of_a_cpus_own_vectors) {
  constexpr std::size_t RANGE =
      InterruptManager::LAST_DYNAMIC_VECTOR - InterruptManager::FIRST_DYNAMIC_VECTOR + 1;
  const std::uint32_t cpu = percpu::id();

  KEXPECT(!InterruptManager::allocate_vectors(cpu, 0).has_value());
  KEXPECT(!InterruptManager::allocate_vectors(cpu, 3).has_value());
  KEXPECT(!InterruptManager::allocate_vectors(cpu, 64).has_value());

  std::array<bool, RANGE> mine{};
  std::size_t taken = 0;
  std::uint8_t lowest = 0xFF;
  while (const auto vector = InterruptManager::allocate_vectors(cpu)) {
    KREQUIRE(InterruptManager::is_dynamic_vector(*vector));
    const std::size_t index = *vector - InterruptManager::FIRST_DYNAMIC_VECTOR;
    KEXPECT(!mine[index]);
    mine[index] = true;
    lowest = std::min(lowest, *vector);
    ++taken;
  }

  KEXPECT_GT(taken, 0u);
  KEXPECT_LE(taken, RANGE);

  InterruptManager::free_vectors(cpu, lowest);
  const auto again = InterruptManager::allocate_vectors(cpu);
  KEXPECT(again.has_value() && *again == lowest);
  KEXPECT(!InterruptManager::allocate_vectors(cpu).has_value());

  for (std::size_t i = 0; i < RANGE; ++i) {
    if (mine[i]) {
      InterruptManager::free_vectors(
          cpu, static_cast<std::uint8_t>(InterruptManager::FIRST_DYNAMIC_VECTOR + i));
    }
  }

  // Blocks: aligned, and apart from each other.
  const auto four = InterruptManager::allocate_vectors(cpu, 4);
  const auto thirty_two = InterruptManager::allocate_vectors(cpu, 32);
  KREQUIRE(four.has_value() && thirty_two.has_value());
  KEXPECT_EQ(*four % 4, 0u);
  KEXPECT_EQ(*thirty_two % 32, 0u);
  KEXPECT(*four + 4 <= *thirty_two || *thirty_two + 32 <= *four);
  InterruptManager::free_vectors(cpu, *four, 4);
  InterruptManager::free_vectors(cpu, *thirty_two, 32);

  // No more blocks of 32 than fit.
  std::array<std::uint8_t, RANGE / 32> blocks{};
  std::size_t block_count = 0;
  while (const auto block = InterruptManager::allocate_vectors(cpu, 32)) {
    KREQUIRE(block_count < blocks.size());
    KEXPECT_EQ(*block % 32, 0u);
    blocks[block_count++] = *block;
  }

  for (std::size_t i = 0; i < block_count; ++i) {
    InterruptManager::free_vectors(cpu, blocks[i], 32);
  }

  const auto after = InterruptManager::allocate_vectors(cpu);
  KEXPECT(after.has_value());
  if (after) {
    InterruptManager::free_vectors(cpu, *after);
  }
}

namespace {
InterruptStatus count_call(const Event&, void* const context) noexcept {
  static_cast<std::atomic<std::uint32_t>*>(context)->fetch_add(1, std::memory_order_release);
  return InterruptStatus::Handled;
}
}  // namespace

// A dynamic vector is its CPU's own: the same number on two CPUs is two interrupts, each with its
// own handler, which is what gives a machine 128 of them per CPU.
KTEST(InterruptManager, a_dynamic_vector_is_its_cpus_own) {
  const std::uint32_t self = percpu::id();
  const std::uint32_t other = support::last_cpu();
  if (other == self) {
    KTEST_SKIP("needs a second CPU");
  }

  const auto vector = InterruptManager::allocate_vectors(self);
  KREQUIRE(vector.has_value());

  // The same number on the other CPU: the lowest free one there, unless something holds it.
  std::array<std::uint8_t, DynamicVectors::COUNT> extra{};
  std::size_t extra_count = 0;
  bool same = false;
  while (const auto taken = InterruptManager::allocate_vectors(other)) {
    if (*taken == *vector) {
      same = true;
      break;
    }

    extra[extra_count++] = *taken;
    if (*taken > *vector) {
      break;
    }
  }

  for (std::size_t i = 0; i < extra_count; ++i) {
    InterruptManager::free_vectors(other, extra[i]);
  }

  if (!same) {
    InterruptManager::free_vectors(self, *vector);
    KTEST_SKIP("the vector is taken on the other CPU");
  }

  std::atomic<std::uint32_t> here{0};
  std::atomic<std::uint32_t> there{0};
  InterruptRegistration mine{&count_call, &here};
  InterruptRegistration theirs{&count_call, &there};
  InterruptManager::register_handler(self, *vector, 1, &mine);
  InterruptManager::register_handler(other, *vector, 1, &theirs);

  raise(*vector);
  KEXPECT(
      wait_for([&] { return here.load(std::memory_order_acquire) == 1; }, Duration::seconds(2)));
  percpu::lapic().send_ipi(hw::smp::entry(other).apic_id, *vector);
  KEXPECT(
      wait_for([&] { return there.load(std::memory_order_acquire) == 1; }, Duration::seconds(2)));
  KEXPECT_EQ(here.load(), 1u);
  KEXPECT_EQ(there.load(), 1u);

  InterruptManager::unregister_handler(self, *vector, 1, &mine);
  InterruptManager::unregister_handler(other, *vector, 1, &theirs);
  InterruptManager::free_vectors(self, *vector);
  InterruptManager::free_vectors(other, *vector);
}
}  // namespace kernel::testing
