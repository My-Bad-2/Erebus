#pragma once

#include <atomic>
#include <avl_tree.hpp>
#include <chrono.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <type_traits>

#include "core/errors.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::hw::timer {
class TimerQueue;

enum class TimerAction : std::uint8_t {
  Done,     // Nothing more: it stays stopped unless somebody starts it.
  Restart,  // Go again at the deadline it has now, which Timer::forward() is for.
};

enum class TimerPrecision : std::uint8_t {
  Normal,  // Runs as soon as the interrupt arrives, which is after the deadline.
  Exact,   // Runs at the deadline, spinning for the last stretch. See docs/timers.md.
};

class Timer {
 public:
  using Callback = TimerAction (*)(Timer& timer, void* context) noexcept;

 private:
  friend class TimerQueue;

  // First member, not a base: keeps Timer standard-layout for the per-CPU area's offsetof()
  // accessors, and makes the links and the timer the same address.
  klib::AvlNode m_node{};

  std::uint64_t m_fire_ns{0};      // Order in the queue: when the hardware has to go off.
  std::uint64_t m_earliest_ns{0};  // Does not run before this, whatever else is going on.
  std::uint64_t m_deadline_ns{0};  // What was asked for.
  std::uint64_t m_slack_ns{0};

  Callback m_callback{nullptr};
  void* m_context{nullptr};
  TimerPrecision m_precision{TimerPrecision::Normal};

  std::atomic<TimerQueue*> m_queue{nullptr};       // Waiting on it. Null when not.
  std::atomic<TimerQueue*> m_running_on{nullptr};  // Whose CPU has the callback going.

 public:
  constexpr Timer() noexcept = default;
  constexpr explicit Timer(const Callback callback, void* context = nullptr,
                           const TimerPrecision precision = TimerPrecision::Normal) noexcept
      : m_callback(callback), m_context(context), m_precision(precision) {}

  // Requires: the timer has not been started.
  constexpr void set_callback(const Callback callback, void* context = nullptr,
                              const TimerPrecision precision = TimerPrecision::Normal) noexcept {
    m_callback = callback;
    m_context = context;
    m_precision = precision;
  }

  bool start_at(klib::TimePoint deadline, klib::Duration slack = {}) noexcept;
  bool start_after(klib::Duration delay, klib::Duration slack = {}) noexcept;
  auto start_on(std::uint32_t cpu, klib::TimePoint deadline, klib::Duration slack = {}) noexcept
      -> std::expected<bool, Error>;

  bool cancel() noexcept;

  // Requires: interrupts are on, or the callback must not be waiting for this CPU to do something.
  void cancel_sync() noexcept;

  std::uint64_t forward(klib::Duration period) noexcept;
  std::uint64_t forward(klib::Duration period, klib::TimePoint now) noexcept;
  [[nodiscard]] bool is_pending() const noexcept {
    return m_queue.load(std::memory_order_acquire) != nullptr;
  }

  [[nodiscard]] klib::TimePoint deadline() const noexcept { return klib::TimePoint{m_deadline_ns}; }
};

class LatencyEstimator {
  std::uint64_t m_mean_ns{DEFAULT_MEAN_NS};
  std::uint64_t m_deviation_ns{DEFAULT_DEVIATION_NS};
  std::uint64_t m_samples{0};

 public:
  static constexpr std::uint64_t DEFAULT_MEAN_NS = 1000;
  static constexpr std::uint64_t DEFAULT_DEVIATION_NS = 250;
  static constexpr std::uint64_t MAX_LATENCY_NS = 50'000;

  constexpr void observe(const std::uint64_t latency_ns) noexcept {
    if (latency_ns > MAX_LATENCY_NS) {
      return;
    }

    const auto error = static_cast<std::int64_t>(latency_ns) - static_cast<std::int64_t>(m_mean_ns);
    const std::int64_t size = error < 0 ? -error : error;

    m_mean_ns = static_cast<std::uint64_t>(static_cast<std::int64_t>(m_mean_ns) + error / 8);
    m_deviation_ns =
        static_cast<std::uint64_t>(static_cast<std::int64_t>(m_deviation_ns) +
                                   (size - static_cast<std::int64_t>(m_deviation_ns)) / 4);
    ++m_samples;
  }

  [[nodiscard]] constexpr std::uint64_t samples() const noexcept { return m_samples; }
  [[nodiscard]] constexpr std::uint64_t advance_ns() const noexcept {
    const std::uint64_t advance = m_mean_ns + 4 * m_deviation_ns;
    return advance < MAX_LATENCY_NS ? advance : MAX_LATENCY_NS;
  }
};

struct TimerStats {
  std::uint64_t expired{0};        // Callbacks run.
  std::uint64_t hardware_arms{0};  // Writes to the hardware timer.
  std::uint64_t idle_wakeups{0};   // Interrupts that found nothing to do.
  std::uint64_t max_late_ns{0};    // The latest a callback has started after its deadline.
};

class TimerQueue {
  struct Order {
    [[nodiscard]] static bool less(const Timer& a, const Timer& b) noexcept {
      return a.m_fire_ns < b.m_fire_ns;
    }

    static void update(Timer&) noexcept {}
    [[nodiscard]] static const klib::AvlNode& node(const Timer& timer) noexcept {
      return timer.m_node;
    }

    // The links are the first member of a standard-layout class, so the two pointers are
    // interconvertible.
    [[nodiscard]] static const Timer* item(const klib::AvlNode* node) noexcept {
      return reinterpret_cast<const Timer*>(node);
    }
  };

  static_assert(std::is_standard_layout_v<Timer> && offsetof(Timer, m_node) == 0);
  using Tree = klib::AvlTree<Timer, Order>;
  static constexpr std::uint64_t NOT_ARMED = ~std::uint64_t{0};

  // A pass ends here and the rest goes through another interrupt, so that a timer whose callback
  // keeps restarting it in the past cannot keep the CPU from everything else.
  static constexpr std::uint32_t MAX_EXPIRIES_PER_PASS = 64;

  utils::QSpinlock m_lock{};
  Tree m_tree{};
  Timer* m_first{nullptr};
  bool m_expiring{false};  // In a pass, which programs the hardware when it is done.

  bool m_has_hardware{false};
  std::uint32_t m_cpu{0};
  std::atomic<std::uint64_t> m_armed_ns{NOT_ARMED};  // When the hardware goes off.
  std::uint64_t m_hardware_limit_ns{~std::uint64_t{0}};

  LatencyEstimator m_latency{};
  TimerStats m_stats{};

  void link_locked(Timer& timer) noexcept;
  void unlink_locked(Timer& timer) noexcept;
  void reprogram_locked() noexcept;
  std::uint32_t expire_locked(std::uint64_t now_ns) noexcept;
  void run(Timer& timer, std::uint64_t& now_ns) noexcept;

  friend class Timer;

 public:
  constexpr TimerQueue() noexcept = default;
  TimerQueue(const TimerQueue&) = delete;
  TimerQueue& operator=(const TimerQueue&) = delete;

  void attach(std::uint32_t cpu, std::uint64_t limit_ns) noexcept;
  void limit_hardware_wait(std::uint64_t limit_ns) noexcept;

  void lock() noexcept { m_lock.lock(); }
  void unlock() noexcept { m_lock.unlock(); }

  bool add(Timer& timer, klib::TimePoint deadline, klib::Duration slack = {}) noexcept;
  std::uint32_t expire(std::uint64_t now_ns) noexcept;

  // Requires: on the queue's CPU, with interrupts off.
  void on_interrupt() noexcept;

  // Requires: on the queue's CPU.
  void reprogram() noexcept;

  // Requires: on the queue's CPU.
  void prepare_for_idle() noexcept;

  [[nodiscard]] const Timer* first() const noexcept { return m_first; }
  [[nodiscard]] std::uint64_t advance_ns() const noexcept { return m_latency.advance_ns(); }
  [[nodiscard]] std::uint64_t latency_samples() const noexcept { return m_latency.samples(); }
  [[nodiscard]] TimerStats stats() const noexcept { return m_stats; }
  [[nodiscard]] bool is_consistent() const noexcept;
};

void initialize() noexcept;

// Requires: its local APIC is up, and the clock is calibrated.
void initialize_cpu() noexcept;
}  // namespace kernel::hw::timer
