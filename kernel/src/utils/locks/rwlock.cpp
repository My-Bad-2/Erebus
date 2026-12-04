#include <bitfield.hpp>

#include "utils/locks/locks.hpp"

namespace kernel::utils {
namespace {
// RW state word: writer_locked (bit 0), writer_waiting (bit 1), reader count (bits 8-31).
struct RWStateWord {
  std::uint32_t m_data{0};

  constexpr RWStateWord() noexcept = default;
  explicit constexpr RWStateWord(const std::uint32_t raw) noexcept : m_data(raw) {}

  BF_BIT_RW(writer_locked, 0)
  BF_BIT_RW(writer_waiting, 1)
  BF_RW(std::uint32_t, readers, 8, 24)

  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr bool has_writer() const noexcept {
    return get_writer_locked() || get_writer_waiting();
  }
};

constexpr std::uint32_t WRITER_LOCKED = RWStateWord{}.with_writer_locked().raw();
constexpr std::uint32_t WRITER_WAITING = RWStateWord{}.with_writer_waiting().raw();
constexpr std::uint32_t READER_INC = RWStateWord{}.with_readers(1).raw();
}  // namespace

void RWLock::read_lock() noexcept {
  while (true) {
    // Wait without dirtying the cache line if a writer is already active or queued.
    std::uint32_t state = m_rw_state.load(std::memory_order_relaxed);
    while (RWStateWord{state}.has_writer()) {
      detail::wait_monitor(&m_rw_state, state);
      state = m_rw_state.load(std::memory_order_relaxed);
    }

    state = m_rw_state.fetch_add(READER_INC, std::memory_order_acquire);

    // No writer inside or waiting: we are in.
    if (!RWStateWord{state}.has_writer()) [[likely]] {
      return;
    }

    // A writer raced in before our increment. Undo and loop back to wait.
    m_rw_state.fetch_sub(READER_INC, std::memory_order_relaxed);
  }
}

void RWLock::read_unlock() noexcept { m_rw_state.fetch_sub(READER_INC, std::memory_order_release); }

void RWLock::write_lock() noexcept {
  m_write_queue.lock();

  // Announce the writer without touching the reader count: readers already inside must still
  // be counted, new ones back off as soon as they see the bit.
  m_rw_state.fetch_or(WRITER_WAITING, std::memory_order_relaxed);

  // Readers that bump the count and see the bit undo it again, so the count can blip while we
  // wait. Only a CAS from "waiting, no readers" is a safe hand-over.
  while (true) {
    std::uint32_t expected = WRITER_WAITING;
    if (m_rw_state.compare_exchange_strong(expected, WRITER_LOCKED, std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
      return;
    }

    detail::wait_monitor(&m_rw_state, expected);
  }
}

void RWLock::write_unlock() noexcept {
  // Not a plain store: a reader bouncing off right now has its increment in the word too.
  m_rw_state.fetch_and(~WRITER_LOCKED, std::memory_order_release);
  m_write_queue.unlock();
}
}  // namespace kernel::utils