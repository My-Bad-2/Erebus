#pragma once

#include <atomic>
#include <cstdint>

#include "hal/timer/timer.hpp"
#include "utils/linked_list.hpp"

namespace kernel::sched {
class Dpc : public utils::SListNode<Dpc> {
 public:
  using Callback = void (*)(void* context);

 private:
  friend class DpcQueue;

  static constexpr std::uint8_t QUEUED = 1u << 0;
  static constexpr std::uint8_t RUNNING = 1u << 1;

  Callback m_callback{nullptr};
  void* m_context{nullptr};
  std::atomic<std::uint8_t> m_state{0};

 public:
  constexpr explicit Dpc(const Callback callback = nullptr, void* context = nullptr) noexcept
      : m_callback(callback), m_context(context) {}

  Dpc(const Dpc&) = delete;
  Dpc& operator=(const Dpc&) = delete;

  [[nodiscard]] constexpr bool has_callback() const noexcept { return m_callback != nullptr; }
  bool queue() noexcept;

  // Requires: the calling thread can sleep: see hw::percpu::can_sleep().
  void flush() const noexcept;

  [[nodiscard]] bool is_queued() const noexcept {
    return (m_state.load(std::memory_order_acquire) & QUEUED) != 0;
  }
};

class DpcQueue {
  // Looks again this many times for calls that came in during the last ones. After that, the rest
  // goes through a timer. Something that keeps queueing itself must not keep threads off the CPU.
  static constexpr std::uint32_t MAX_PASSES = 4;

  utils::SList<Dpc> m_pending{};
  Dpc* m_last{nullptr};
  hw::timer::Timer m_retry{};
  std::uint64_t m_calls{0};
  bool m_retry_init{false};

  void add(Dpc& dpc) noexcept;
  void run(Dpc& dpc) noexcept;

  friend class Dpc;

 public:
  constexpr DpcQueue() noexcept = default;

  DpcQueue(const DpcQueue&) = delete;
  DpcQueue& operator=(const DpcQueue&) = delete;

  // Requires: interrupts are off, and hw::percpu::ast_pending() would say yes. On return too,
  // though they are on for most of what happens in between.
  void drain() noexcept;
  [[nodiscard]] std::uint64_t calls() const noexcept { return m_calls; }
};
}  // namespace kernel::sched
