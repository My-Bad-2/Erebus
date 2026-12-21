module erebus.ktest;

import std;
import erebus.kernel;

namespace {
std::uint32_t g_participants = 1;

// A barrier for the CPUs of a multi-CPU test, which copes with CPUs that leave the test early.
class Barrier {
  kernel::utils::QSpinlock m_lock;
  std::uint32_t m_active = 0;
  std::uint32_t m_arrived = 0;
  std::atomic<std::uint64_t> m_generation{0};

  void release() noexcept {
    m_arrived = 0;
    m_generation.fetch_add(1, std::memory_order_release);
  }

 public:
  void reset(std::uint32_t participants) noexcept {
    kernel::utils::PreemptGuard guard{m_lock};
    m_active = participants;
    m_arrived = 0;
  }

  void arrive() noexcept {
    std::uint64_t generation;
    {
      kernel::utils::PreemptGuard guard{m_lock};
      generation = m_generation.load(std::memory_order_relaxed);
      if (++m_arrived == m_active) {
        release();
        return;
      }
    }

    while (m_generation.load(std::memory_order_acquire) == generation) {
      kernel::hw::pause();
    }
  }

  void leave() noexcept {
    kernel::utils::PreemptGuard guard{m_lock};
    --m_active;
    if (m_arrived != 0 && m_arrived == m_active) {
      release();
    }
  }
};

constinit Barrier g_barrier;

constinit const ktest::detail::TestCase* g_shared_test = nullptr;
std::atomic<std::uint64_t> g_round{0};
std::atomic<std::uint32_t> g_started_aps{0};
std::atomic<std::uint32_t> g_finished_cpus{0};
std::atomic<bool> g_run_over{false};

void run_share(std::uint32_t cpu) noexcept {
  g_shared_test->body(cpu);
  g_barrier.leave();
  g_finished_cpus.fetch_add(1, std::memory_order_release);
}
}  // namespace

// Private hooks shared with tests/framework/kernel.cpp (module erebus.ktest.kernel).
extern "C" void ktest_kernel_finish() noexcept {
  g_run_over.store(true, std::memory_order_release);
}

extern "C" void ktest_kernel_run_on_ap() noexcept {
  std::uint32_t cpu = kernel::hw::percpu::id();
  std::uint64_t seen = 0;

  while (!g_run_over.load(std::memory_order_acquire)) {
    std::uint64_t round = g_round.load(std::memory_order_acquire);
    if (round == seen) {
      kernel::sched::Scheduler::idle_step();
      continue;
    }

    seen = round;
    g_started_aps.fetch_add(1, std::memory_order_acq_rel);
    run_share(cpu);
  }
}

namespace ktest {
std::uint32_t cpu_count() noexcept { return g_participants; }

void sync_cpus() noexcept {
  if (g_participants > 1) {
    g_barrier.arrive();
  }
}

namespace platform {
std::string_view name() noexcept { return "ktest"; }

std::string_view participant_kind() noexcept { return "CPU"; }

std::uint32_t participant() noexcept { return kernel::hw::percpu::id(); }

// Straight to the console, without the logger's level and location prefix: every line already
// says where it comes from.
void write(std::string_view line) noexcept { kernel::utils::logger::write_console(line); }

std::uint64_t now_ns() noexcept { return kernel::drivers::SystemClock::now().raw_ns(); }

void run_everywhere(const detail::TestCase& test) noexcept {
  using namespace kernel;

  g_shared_test = &test;
  g_participants = hw::smp::online_cpus();
  g_barrier.reset(g_participants);
  g_finished_cpus.store(0, std::memory_order_relaxed);
  g_started_aps.store(0, std::memory_order_relaxed);
  g_round.fetch_add(1, std::memory_order_release);

  // The APs are asleep in their idle loops. An IPI can land just before an AP halts, after it took
  // its last look at the round, so this keeps knocking until they have all answered.
  std::uint32_t me = hw::percpu::id();
  while (g_started_aps.load(std::memory_order_acquire) != g_participants - 1) {
    hw::smp::for_each_online([me](std::uint32_t cpu) {
      if (cpu != me) {
        hw::ipi::send_reschedule(cpu);
      }
    });

    drivers::SystemClock::spin_wait(klib::Duration::microseconds(50));
  }

  run_share(me);

  while (g_finished_cpus.load(std::memory_order_acquire) != g_participants) {
    hw::pause();
  }

  g_participants = 1;
}
}  // namespace platform
}  // namespace ktest
