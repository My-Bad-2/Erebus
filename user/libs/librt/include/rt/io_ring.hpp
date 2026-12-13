#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::rt {
template <typename T>
concept SharedRingMessage = std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

// Single-producer, single-consumer queue living in shared memory (a mapped VmObject).
// Never accessed directly: wrap it in IoRingClient / IoRingDriver so each side keeps private
// shadow indices and validates the peer's index before touching any slot.
template <SharedRingMessage T, std::size_t Capacity>
  requires(std::has_single_bit(Capacity) && Capacity >= 2)
struct alignas(std::hardware_destructive_interference_size) SharedSpscQueue {
  static constexpr std::uint32_t CAPACITY = static_cast<std::uint32_t>(Capacity);
  static constexpr std::uint32_t MASK = CAPACITY - 1;

  alignas(std::hardware_destructive_interference_size) std::atomic<std::uint32_t> tail{0};
  alignas(std::hardware_destructive_interference_size) std::atomic<std::uint32_t> head{0};
  alignas(std::hardware_destructive_interference_size) std::atomic<bool> needs_wakeup{false};
  alignas(std::hardware_destructive_interference_size) std::array<T, Capacity> slots{};
};

template <SharedRingMessage Req, SharedRingMessage Resp, std::size_t Capacity = 64>
  requires(std::has_single_bit(Capacity) && Capacity >= 2)
struct alignas(std::hardware_destructive_interference_size) IoRingLayout {
  SharedSpscQueue<Req, Capacity> sq{};
  SharedSpscQueue<Resp, Capacity> cq{};
};

namespace detail {
template <SharedRingMessage T, std::size_t Capacity>
class RingProducer {
  using Queue = SharedSpscQueue<T, Capacity>;

  Queue* m_queue{nullptr};
  sys::CapId m_doorbell{sys::NULL_CAP};
  std::uint32_t m_local_tail{0};

 public:
  constexpr RingProducer() noexcept = default;
  constexpr RingProducer(Queue* queue, sys::CapId doorbell) noexcept
      : m_queue(queue), m_doorbell(doorbell) {}

  // Returns true if enqueued, false if full, or InvalidState if the peer corrupted head.
  // Pass ring = false when batching and call flush() once at the end.
  [[nodiscard]] sys::Result<bool> try_push(const T& item, const bool ring = true) noexcept {
    if (m_queue == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    const std::uint32_t peer_head = m_queue->head.load(std::memory_order_acquire);
    const std::uint32_t used = m_local_tail - peer_head;
    if (used > Queue::CAPACITY) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    if (used == Queue::CAPACITY) {
      return false;
    }

    m_queue->slots[m_local_tail & Queue::MASK] = item;
    ++m_local_tail;
    m_queue->tail.store(m_local_tail, std::memory_order_release);

    if (ring) {
      flush();
    }

    return true;
  }

  void flush() noexcept {
    if (m_queue == nullptr || m_doorbell.is_null()) {
      return;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (m_queue->needs_wakeup.load(std::memory_order_relaxed)) {
      (void)sys::ipc::signal(m_doorbell);
    }
  }
};

template <SharedRingMessage T, std::size_t Capacity>
class RingConsumer {
  using Queue = SharedSpscQueue<T, Capacity>;

  Queue* m_queue{nullptr};
  sys::CapId m_doorbell{sys::NULL_CAP};
  std::uint32_t m_local_head{0};

 public:
  constexpr RingConsumer() noexcept = default;
  constexpr RingConsumer(Queue* queue, sys::CapId doorbell) noexcept
      : m_queue(queue), m_doorbell(doorbell) {}

  // Returns true if an item was read, false if empty, or InvalidState if the peer corrupted tail.
  [[nodiscard]] sys::Result<bool> try_pop(T& out) noexcept {
    if (m_queue == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    const std::uint32_t peer_tail = m_queue->tail.load(std::memory_order_acquire);
    const std::uint32_t avail = peer_tail - m_local_head;
    if (avail == 0) {
      return false;
    }

    if (avail > Queue::CAPACITY) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    out = m_queue->slots[m_local_head & Queue::MASK];
    ++m_local_head;
    m_queue->head.store(m_local_head, std::memory_order_release);
    return true;
  }

  // Arms wakeup for a caller multiplexing on a shared Notification.
  // Returns true if an item arrived while arming (stored in out), false if safe to wait.
  [[nodiscard]] sys::Result<bool> arm_wakeup(T& out) noexcept {
    if (m_queue == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    m_queue->needs_wakeup.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);

    const auto got = try_pop(out);
    if (!got || *got) {
      m_queue->needs_wakeup.store(false, std::memory_order_relaxed);
    }

    return got;
  }

  void disarm_wakeup() noexcept {
    if (m_queue != nullptr) {
      m_queue->needs_wakeup.store(false, std::memory_order_relaxed);
    }
  }

  [[nodiscard]] sys::Result<void> pop(T& out) noexcept {
    while (true) {
      const auto first = try_pop(out);
      if (!first) [[unlikely]] {
        return std::unexpected(first.error());
      }

      if (*first) {
        return {};
      }

      const auto armed = arm_wakeup(out);
      if (!armed) [[unlikely]] {
        return std::unexpected(armed.error());
      }

      if (*armed) {
        return {};
      }

      const auto rung = sys::ipc::wait(m_doorbell);
      disarm_wakeup();
      if (!rung) [[unlikely]] {
        return std::unexpected(rung.error());
      }
    }
  }
};
}  // namespace detail

template <SharedRingMessage Req, SharedRingMessage Resp, std::size_t Capacity = 64>
class IoRingClient {
  using Layout = IoRingLayout<Req, Resp, Capacity>;

  detail::RingProducer<Req, Capacity> m_sq;
  detail::RingConsumer<Resp, Capacity> m_cq;

 public:
  constexpr IoRingClient(Layout* layout, sys::CapId driver_doorbell,
                         sys::CapId client_doorbell) noexcept
      : m_sq(layout != nullptr ? &layout->sq : nullptr, driver_doorbell),
        m_cq(layout != nullptr ? &layout->cq : nullptr, client_doorbell) {}

  [[nodiscard]] sys::Result<bool> submit(const Req& req, const bool ring = true) noexcept {
    return m_sq.try_push(req, ring);
  }

  void flush() noexcept { m_sq.flush(); }

  [[nodiscard]] sys::Result<bool> try_next_response(Resp& out) noexcept {
    return m_cq.try_pop(out);
  }

  [[nodiscard]] sys::Result<void> next_response(Resp& out) noexcept { return m_cq.pop(out); }

  [[nodiscard]] sys::Result<bool> arm_wakeup(Resp& out) noexcept { return m_cq.arm_wakeup(out); }

  void disarm_wakeup() noexcept { m_cq.disarm_wakeup(); }
};

template <SharedRingMessage Req, SharedRingMessage Resp, std::size_t Capacity = 64>
class IoRingDriver {
  using Layout = IoRingLayout<Req, Resp, Capacity>;

  detail::RingConsumer<Req, Capacity> m_sq;
  detail::RingProducer<Resp, Capacity> m_cq;

 public:
  constexpr IoRingDriver(Layout* layout, sys::CapId driver_doorbell,
                         sys::CapId client_doorbell) noexcept
      : m_sq(layout != nullptr ? &layout->sq : nullptr, driver_doorbell),
        m_cq(layout != nullptr ? &layout->cq : nullptr, client_doorbell) {}

  [[nodiscard]] sys::Result<bool> try_next_request(Req& out) noexcept { return m_sq.try_pop(out); }

  [[nodiscard]] sys::Result<void> next_request(Req& out) noexcept { return m_sq.pop(out); }

  [[nodiscard]] sys::Result<bool> arm_wakeup(Req& out) noexcept { return m_sq.arm_wakeup(out); }

  void disarm_wakeup() noexcept { m_sq.disarm_wakeup(); }

  [[nodiscard]] sys::Result<bool> complete(const Resp& resp, const bool ring = true) noexcept {
    return m_cq.try_push(resp, ring);
  }

  void flush() noexcept { m_cq.flush(); }
};
}  // namespace user::rt