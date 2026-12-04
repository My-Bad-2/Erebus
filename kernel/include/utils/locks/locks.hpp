#pragma once

#include <atomic>
#include <cstdint>
#include <new>

#include "patch/static_call.hpp"

namespace kernel::utils {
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
  std::atomic<std::uint32_t> m_rw_state{0};
  TicketSpinlock m_write_queue;

 public:
  constexpr RWLock() noexcept = default;

  RWLock(const RWLock&) = delete ("RWLocks cannot be copied");
  RWLock& operator=(const RWLock&) = delete ("RWLocks cannot be copied");
  RWLock(RWLock&&) = delete ("RWLocks cannot be moved");
  RWLock& operator=(RWLock&&) = delete ("RWLocks cannot be moved");

  void read_lock() noexcept;
  void read_unlock() noexcept;

  void write_lock() noexcept;
  void write_unlock() noexcept;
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
  std::atomic<std::uint32_t> count{0};   // Node 0 only: how many of the CPU's nodes are taken.
};

class QSpinlock {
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

  void lock() noexcept;
  void unlock() noexcept;
  [[nodiscard]] bool try_lock() noexcept;
};
}  // namespace kernel::utils