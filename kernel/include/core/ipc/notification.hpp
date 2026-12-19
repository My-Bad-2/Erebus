#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <time/chrono.hpp>

#include "core/cap.hpp"
#include "core/errors.hpp"
#include "sched/wait_queue.hpp"
#include "utils/lock.hpp"

namespace kernel::core::ipc {
class ThreadIpcContext;

class alignas(std::hardware_destructive_interference_size) Notification final
    : public TypedCapObject<Notification, CapType::Notification> {
 public:
  constexpr Notification() noexcept = default;
  ~Notification() noexcept;

  void signal(std::uint64_t bits) noexcept;

  [[nodiscard]] std::uint64_t poll() noexcept {
    return m_word.exchange(0, std::memory_order_acq_rel);
  }

  [[nodiscard]] std::uint64_t peek() const noexcept {
    return m_word.load(std::memory_order_seq_cst);
  }

  // Requires: the caller can sleep.
  [[nodiscard]] std::expected<std::uint64_t, Error> wait() noexcept;
  [[nodiscard]] std::expected<std::uint64_t, Error> wait_for(klib::Duration timeout) noexcept;

  [[nodiscard]] std::expected<void, Error> bind(ThreadIpcContext& ctx) noexcept;
  void unbind(ThreadIpcContext& ctx) noexcept;

  void on_unreachable() noexcept;

 private:
  void pass_on_if_killed(bool killed) noexcept;

  std::atomic<std::uint64_t> m_word{0};
  std::atomic<bool> m_closed{false};
  sched::WaitQueue m_waiters{};

  utils::QSpinlock m_lock{};  // For the binding. Signals take it from interrupt handlers.
  std::atomic<ThreadIpcContext*> m_bound{nullptr};
};
}  // namespace kernel::core::ipc
