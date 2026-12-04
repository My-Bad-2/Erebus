#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>

#include "core/errors.hpp"
#include "core/ipc/notification.hpp"
#include "utils/ring_buffer.hpp"

namespace kernel::core::ipc {
template <typename T>
concept SharedRingMessage =
    utils::RingQueable<T> && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

template <SharedRingMessage Req, SharedRingMessage Resp, std::size_t Capacity = 64>
struct alignas(std::hardware_destructive_interference_size) SharedIoRing {
  utils::MpscRingBuffer<Req, Capacity, false> sq{};
  utils::MpscRingBuffer<Resp, Capacity, false> cq{};

  alignas(std::hardware_destructive_interference_size) std::atomic<bool> driver_needs_wakeup{false};
  alignas(std::hardware_destructive_interference_size) std::atomic<bool> client_needs_wakeup{false};

  SharedIoRing() noexcept = default;

  [[nodiscard]] bool submit(const Req& request, Notification* const doorbell = nullptr,
                            const std::uint64_t badge = 1) noexcept {
    return put(sq, request, driver_needs_wakeup, doorbell, badge);
  }

  [[nodiscard]] bool complete(const Resp& response, Notification* const doorbell = nullptr,
                              const std::uint64_t badge = 1) noexcept {
    return put(cq, response, client_needs_wakeup, doorbell, badge);
  }

  [[nodiscard]] std::expected<void, Error> next_request(Req& out, Notification& doorbell) noexcept {
    return take(sq, out, driver_needs_wakeup, doorbell);
  }

  [[nodiscard]] std::expected<void, Error> next_response(Resp& out,
                                                         Notification& doorbell) noexcept {
    return take(cq, out, client_needs_wakeup, doorbell);
  }

  [[nodiscard]] bool try_next_request(Req& out) noexcept { return sq.try_dequeue(out); }
  [[nodiscard]] bool try_next_response(Resp& out) noexcept { return cq.try_dequeue(out); }

  // Arms the wakeup flag for a caller that will wait on a multiplexed Notification.
  // Returns true if an item arrived while arming (so the caller should drain instead of sleeping).
  [[nodiscard]] bool arm_driver_wakeup(Req& out) noexcept {
    return arm(sq, out, driver_needs_wakeup);
  }

  [[nodiscard]] bool arm_client_wakeup(Resp& out) noexcept {
    return arm(cq, out, client_needs_wakeup);
  }

  void disarm_driver_wakeup() noexcept {
    driver_needs_wakeup.store(false, std::memory_order_relaxed);
  }

  void disarm_client_wakeup() noexcept {
    client_needs_wakeup.store(false, std::memory_order_relaxed);
  }

 private:
  template <typename Queue, typename T>
  [[nodiscard]] static bool put(Queue& queue, const T& item, std::atomic<bool>& sleeper,
                                Notification* const doorbell, const std::uint64_t badge) noexcept {
    if (!queue.try_enqueue(item)) [[unlikely]] {
      return false;
    }

    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (doorbell != nullptr && sleeper.load(std::memory_order_relaxed)) {
      doorbell->signal(badge);
    }

    return true;
  }

  template <typename Queue, typename T>
  [[nodiscard]] static std::expected<void, Error> take(Queue& queue, T& out,
                                                       std::atomic<bool>& sleeper,
                                                       Notification& doorbell) noexcept {
    while (!queue.try_dequeue(out)) {
      sleeper.store(true, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);

      // Once more, now that the other side would ring: what it put in before it looked is here.
      if (queue.try_dequeue(out)) {
        sleeper.store(false, std::memory_order_relaxed);
        return {};
      }

      const auto rung = doorbell.wait();
      sleeper.store(false, std::memory_order_relaxed);
      if (!rung) [[unlikely]] {
        return std::unexpected(rung.error());
      }
    }

    return {};
  }

  template <typename Queue, typename T>
  [[nodiscard]] static bool arm(Queue& queue, T& out, std::atomic<bool>& sleeper) noexcept {
    sleeper.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (queue.try_dequeue(out)) {
      sleeper.store(false, std::memory_order_relaxed);
      return true;
    }

    return false;
  }
};
}  // namespace kernel::core::ipc
