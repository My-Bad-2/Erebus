#pragma once

#include <atomic>
#include <concepts>
#include <type_traits>

#include "utils/rcu/rcu.hpp"

namespace kernel::utils::rcu {
template <typename Guard>
concept ReadLockWitness = std::same_as<std::remove_cvref_t<Guard>, ReadGuard> ||
                          requires { std::remove_cvref_t<Guard>::is_rcu_read_guard_witness(); };

template <typename T>
class Ptr {
  std::atomic<T*> m_ptr{nullptr};

 public:
  constexpr Ptr() noexcept = default;
  constexpr explicit Ptr(T* initial) noexcept : m_ptr(initial) {}

  Ptr(const Ptr&) = delete ("RCU Ptr cannot be copied");
  Ptr& operator=(const Ptr&) = delete ("RCU Ptr cannot be copied");
  Ptr(Ptr&&) = delete ("RCU Ptr cannot be moved");
  Ptr& operator=(Ptr&&) = delete ("RCU Ptr cannot be moved");

  template <ReadLockWitness Guard>
  [[nodiscard, gnu::always_inline]] T* load(const Guard&) const noexcept {
    return m_ptr.load(std::memory_order_acquire);
  }

  [[nodiscard, gnu::always_inline]] T* load_writer_locked() const noexcept {
    return m_ptr.load(std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void store(T* desired) noexcept {
    m_ptr.store(desired, std::memory_order_release);
  }

  [[nodiscard, gnu::always_inline]] T* exchange(T* desired) noexcept {
    return m_ptr.exchange(desired, std::memory_order_acq_rel);
  }

  [[nodiscard, gnu::always_inline]] bool compare_exchange_weak(T*& expected, T* desired) noexcept {
    return m_ptr.compare_exchange_weak(expected, desired, std::memory_order_acq_rel,
                                       std::memory_order_acquire);
  }

  [[nodiscard, gnu::always_inline]] bool compare_exchange_strong(T*& expected,
                                                                 T* desired) noexcept {
    return m_ptr.compare_exchange_strong(expected, desired, std::memory_order_acq_rel,
                                         std::memory_order_acquire);
  }

  void replace_and_retire(T* desired) noexcept { retire(exchange(desired)); }
};
}  // namespace kernel::utils::rcu
