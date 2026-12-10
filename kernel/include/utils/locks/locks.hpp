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
  // qrwlock word: writer_locked in byte 0 (0..7), writer_waiting at bit 8, readers at bits 9..31.
  static constexpr std::uint32_t WRITER_LOCKED = 1u << 0;
  static constexpr std::uint32_t WRITER_WAITING = 1u << 8;
  static constexpr std::uint32_t WRITER_MASK = 0x1FFu;
  static constexpr std::uint32_t READER_INC = 1u << 9;

  std::atomic<std::uint32_t> m_rw_state{0};
  TicketSpinlock m_write_queue;

  [[gnu::cold]] void read_lock_slow() noexcept;
  [[gnu::cold]] void write_lock_slow() noexcept;

 public:
  constexpr RWLock() noexcept = default;

  RWLock(const RWLock&) = delete ("RWLocks cannot be copied");
  RWLock& operator=(const RWLock&) = delete ("RWLocks cannot be copied");
  RWLock(RWLock&&) = delete ("RWLocks cannot be moved");
  RWLock& operator=(RWLock&&) = delete ("RWLocks cannot be moved");

  [[gnu::always_inline]] void read_lock() noexcept {
    if ((m_rw_state.load(std::memory_order_relaxed) & WRITER_MASK) == 0) [[likely]] {
      const std::uint32_t prev = m_rw_state.fetch_add(READER_INC, std::memory_order_acquire);
      if ((prev & WRITER_MASK) == 0) [[likely]] {
        return;
      }

      m_rw_state.fetch_sub(READER_INC, std::memory_order_relaxed);
    }

    read_lock_slow();
  }

  [[gnu::always_inline]] void read_unlock() noexcept {
    m_rw_state.fetch_sub(READER_INC, std::memory_order_release);
  }

  [[gnu::always_inline]] void write_lock() noexcept {
    std::uint32_t expected = 0;
    if (m_rw_state.compare_exchange_strong(expected, WRITER_LOCKED, std::memory_order_acquire,
                                           std::memory_order_relaxed)) [[likely]] {
      return;
    }

    write_lock_slow();
  }

  [[gnu::always_inline]] void write_unlock() noexcept {
    // Only the active writer touches byte 0; bit 8 (writer_waiting) and bits 9..31 (readers)
    // sit outside byte 0, so a 1-byte release store safely clears WRITER_LOCKED alone.
    __atomic_store_n(reinterpret_cast<std::uint8_t*>(&m_rw_state), std::uint8_t{0},
                     __ATOMIC_RELEASE);
  }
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
};

class QSpinlock {
  static constexpr std::uint32_t LOCKED_VAL = 1u;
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

  [[gnu::always_inline]] void lock() noexcept {
    std::uint32_t val = 0;
    if (m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_acquire,
                                      std::memory_order_relaxed)) [[likely]] {
      return;
    }

    slow_path_lock(val);
  }

  [[gnu::always_inline]] void unlock() noexcept {
    // 32-bit release sub avoids an 8->32 store-forwarding stall on immediate re-acquire.
    m_val.fetch_sub(LOCKED_VAL, std::memory_order_release);
  }

  [[nodiscard, gnu::always_inline]] bool try_lock() noexcept {
    std::uint32_t val = m_val.load(std::memory_order_relaxed);
    return val == 0 && m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_acquire,
                                                     std::memory_order_relaxed);
  }
};
}  // namespace kernel::utils