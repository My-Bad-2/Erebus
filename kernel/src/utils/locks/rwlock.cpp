module;

#include <macros/bitfield.hpp>

module erebus.kernel;

import erebus.base;
import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::utils {
namespace {
// RW state word: writer_locked (byte 0, bits 0-7), writer_waiting (bit 8), reader count (bits
// 9-31).
struct RWStateWord {
  std::uint32_t m_data{0};

  constexpr RWStateWord() noexcept = default;
  explicit constexpr RWStateWord(std::uint32_t raw) noexcept : m_data(raw) {}

  BF_RW(std::uint8_t, writer_locked, 0, 8)
  BF_BIT_RW(writer_waiting, 8)
  BF_RW(std::uint32_t, readers, 9, 23)

  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr bool has_writer() const noexcept {
    return get_writer_locked() != 0 || get_writer_waiting();
  }
};

constexpr std::uint32_t QRW_WRITER_LOCKED = RWStateWord{}.with_writer_locked(1).raw();
constexpr std::uint32_t QRW_WRITER_WAITING = RWStateWord{}.with_writer_waiting().raw();
constexpr std::uint32_t QRW_READER_INC = RWStateWord{}.with_readers(1).raw();
}  // namespace

void RWLock::read_lock_slow() noexcept {
  while (true) {
    // Wait without dirtying the cache line while a writer is already active or waiting.
    std::uint32_t state = m_rw_state.load(std::memory_order_relaxed);
    while (RWStateWord{state}.has_writer()) {
      detail::wait_monitor(&m_rw_state, state);
      state = m_rw_state.load(std::memory_order_relaxed);
    }

    state = m_rw_state.fetch_add(QRW_READER_INC, std::memory_order_acquire);
    if (!RWStateWord{state}.has_writer()) [[likely]] {
      return;
    }

    m_rw_state.fetch_sub(QRW_READER_INC, std::memory_order_relaxed);
  }
}

void RWLock::write_lock_slow() noexcept {
  m_write_queue.lock();

  // Announce the waiting writer: keeps fast-path writers out once active writer clears byte 0,
  // and forces new readers to back off cleanly.
  m_rw_state.fetch_or(QRW_WRITER_WAITING, std::memory_order_relaxed);

  while (true) {
    std::uint32_t expected = QRW_WRITER_WAITING;
    if (m_rw_state.compare_exchange_strong(expected, QRW_WRITER_LOCKED, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
      m_write_queue.unlock();
      return;
    }

    detail::wait_monitor(&m_rw_state, expected);
  }
}
}  // namespace kernel::utils