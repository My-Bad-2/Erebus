#pragma once

#include <assert.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include "internal/compiler.h"
#include "string.h"

namespace KLIB_NAMESPACE {
namespace detail {
[[gnu::always_inline]] inline void cpu_pause() noexcept { asm volatile("pause" ::: "memory"); }
}  // namespace detail
enum class DequeError : std::uint8_t { Empty, Full };

template <typename T>
concept RingQueable = std::is_nothrow_move_constructible_v<T> && std::is_nothrow_destructible_v<T>;

template <RingQueable T, std::size_t Capacity, bool MultiConsumer, bool PadSlots>
class RingBuffer {
  static_assert(Capacity >= 2 && std::has_single_bit(Capacity),
                "Capacity must be a power of 2 and >= 2");

  static constexpr std::size_t kSlotAlign =
      PadSlots ? std::max(std::hardware_destructive_interference_size, alignof(T))
               : std::max(alignof(std::atomic<std::size_t>), alignof(T));

 public:
  static constexpr std::size_t Mask = Capacity - 1;

  struct WriteTicket {
    T* ptr{nullptr};
    std::size_t head{0};

    [[nodiscard]] explicit operator bool() const noexcept { return ptr != nullptr; }

    // Lifetime-safe construction into the reserved uninitialized slot.
    template <typename... Args>
      requires std::is_nothrow_constructible_v<T, Args...>
    T& emplace(Args&&... args) const noexcept {
      assert(ptr != nullptr);
      return *std::construct_at(ptr, std::forward<Args>(args)...);
    }
  };

 private:
  struct alignas(kSlotAlign) Slot {
    std::atomic<std::size_t> sequence;
    // Only holds a live T between a push and the pop that consumes it.
    union {
      T data;
    };

    constexpr Slot() noexcept : sequence(0) {}
    constexpr ~Slot() noexcept {}
  };

  alignas(std::hardware_destructive_interference_size) std::atomic<std::size_t> m_head{0};
  alignas(std::hardware_destructive_interference_size) std::atomic<std::size_t> m_tail{0};
  alignas(std::hardware_destructive_interference_size) Slot m_slots[Capacity];

 public:
  RingBuffer() noexcept {
    for (std::size_t i = 0; i < Capacity; ++i) {
      m_slots[i].sequence.store(i, std::memory_order_relaxed);
    }
  }

  // Destroys any remaining queued items. Caller must ensure no concurrent producers/consumers.
  ~RingBuffer() noexcept {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      const std::size_t head = m_head.load(std::memory_order_relaxed);
      for (std::size_t pos = m_tail.load(std::memory_order_relaxed); pos != head; ++pos) {
        Slot& slot = m_slots[pos & Mask];
        if (slot.sequence.load(std::memory_order_relaxed) == pos + 1) {
          std::destroy_at(&slot.data);
        }
      }
    }
  }

  RingBuffer(const RingBuffer&) = delete ("Lock-free RingBuffer cannot be copied");
  RingBuffer& operator=(const RingBuffer&) = delete ("Lock-free RingBuffer cannot be copied");
  RingBuffer(RingBuffer&&) = delete ("Lock-free RingBuffer cannot be moved");
  RingBuffer& operator=(RingBuffer&&) = delete ("Lock-free RingBuffer cannot be moved");

  [[nodiscard]] WriteTicket try_reserve() noexcept {
    std::size_t head = m_head.load(std::memory_order_relaxed);

    for (;;) {
      Slot& slot = m_slots[head & Mask];
      const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
      const auto diff = static_cast<std::ptrdiff_t>(seq - head);

      if (diff == 0) {
        if (m_head.compare_exchange_weak(head, head + 1, std::memory_order_relaxed)) [[likely]] {
          return {.ptr = &slot.data, .head = head};
        }

        detail::cpu_pause();
      } else if (diff < 0) {
        return {.ptr = nullptr, .head = 0};  // Buffer full
      } else {
        detail::cpu_pause();
        head = m_head.load(std::memory_order_relaxed);
      }
    }
  }

  void commit(const WriteTicket& ticket) noexcept {
    assert(ticket.ptr != nullptr);
    m_slots[ticket.head & Mask].sequence.store(ticket.head + 1, std::memory_order_release);
  }

  template <typename... Args>
    requires std::is_nothrow_constructible_v<T, Args...>
  [[nodiscard]] bool try_emplace(Args&&... args) noexcept {
    const WriteTicket ticket = try_reserve();
    if (!ticket) [[unlikely]] {
      return false;
    }

    ticket.emplace(std::forward<Args>(args)...);
    commit(ticket);
    return true;
  }

  [[nodiscard]] bool try_enqueue(const T& item) noexcept
    requires std::is_nothrow_copy_constructible_v<T>
  {
    return try_emplace(item);
  }

  [[nodiscard]] bool try_enqueue(T&& item) noexcept { return try_emplace(std::move(item)); }

 private:
  template <typename ConsumeFn>
  [[nodiscard]] bool try_dequeue_with(ConsumeFn&& consume) noexcept {
    std::size_t tail = m_tail.load(std::memory_order_relaxed);

    if constexpr (!MultiConsumer) {
      Slot& slot = m_slots[tail & Mask];
      const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
      if (seq != tail + 1) {
        return false;
      }

      consume(slot.data);
      std::destroy_at(&slot.data);
      slot.sequence.store(tail + Capacity, std::memory_order_release);
      m_tail.store(tail + 1, std::memory_order_relaxed);
      return true;
    }

    for (;;) {
      Slot& slot = m_slots[tail & Mask];
      const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
      const auto diff = static_cast<std::ptrdiff_t>(seq - (tail + 1));

      if (diff == 0) {
        if (!m_tail.compare_exchange_weak(tail, tail + 1, std::memory_order_relaxed)) {
          detail::cpu_pause();
          continue;
        }

        consume(slot.data);
        std::destroy_at(&slot.data);
        slot.sequence.store(tail + Capacity, std::memory_order_release);
        return true;
      }

      if (diff < 0) {
        return false;  // Buffer empty
      }

      detail::cpu_pause();
      tail = m_tail.load(std::memory_order_relaxed);
    }
  }

 public:
  [[nodiscard]] std::optional<T> try_dequeue() noexcept {
    std::optional<T> out;
    (void)try_dequeue_with([&out](T& slot_data) noexcept { out.emplace(std::move(slot_data)); });
    return out;
  }

  [[nodiscard]] bool try_dequeue(T& out) noexcept
    requires std::is_nothrow_move_assignable_v<T>
  {
    return try_dequeue_with([&out](T& slot_data) noexcept { out = std::move(slot_data); });
  }

  [[nodiscard]] std::size_t enqueue_bulk(const std::span<const T> items) noexcept
    requires std::is_nothrow_copy_constructible_v<T>
  {
    std::size_t written = 0;
    for (const auto& item : items) {
      if (!try_enqueue(item)) {
        break;
      }

      ++written;
    }

    return written;
  }

  [[nodiscard]] std::size_t dequeue_bulk(const std::span<T> out_items) noexcept
    requires std::is_nothrow_move_assignable_v<T>
  {
    std::size_t read = 0;
    for (auto& dest : out_items) {
      if (!try_dequeue(dest)) {
        break;
      }

      ++read;
    }

    return read;
  }

  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

  [[nodiscard]] std::size_t size_approx() const noexcept {
    const std::size_t head = m_head.load(std::memory_order_relaxed);
    const std::size_t tail = m_tail.load(std::memory_order_relaxed);
    const auto diff = static_cast<std::ptrdiff_t>(head - tail);
    return diff > 0 ? static_cast<std::size_t>(diff) : 0;
  }

  [[nodiscard]] bool empty_approx() const noexcept { return size_approx() == 0; }
  [[nodiscard]] bool full_approx() const noexcept { return size_approx() >= Capacity; }
};

template <RingQueable T, std::size_t Capacity>
  requires(std::has_single_bit(Capacity) && Capacity >= 2)
class RingDeque {
 protected:
  static constexpr std::size_t Mask = Capacity - 1;

  union Slot {
    T value;
    constexpr Slot() noexcept {}
    constexpr ~Slot() noexcept {}
  };

  // Single-threaded ownership: no cache-line padding needed between indices.
  std::size_t m_head{0};
  std::size_t m_tail{0};
  Slot m_slots[Capacity];

  [[nodiscard]] constexpr T* ptr(const std::size_t index) noexcept {
    return &m_slots[index & Mask].value;
  }

  [[nodiscard]] constexpr const T* ptr(const std::size_t index) const noexcept {
    return &m_slots[index & Mask].value;
  }

 public:
  constexpr RingDeque() noexcept = default;
  constexpr ~RingDeque() noexcept { clear(); }

  RingDeque(const RingDeque&) = delete ("RingDeque cannot be copied implicitly");
  RingDeque& operator=(const RingDeque&) = delete ("RingDeque cannot be copied implicitly");
  RingDeque(RingDeque&&) = delete ("RingDeque with inline storage cannot be moved");
  RingDeque& operator=(RingDeque&&) = delete ("RingDeque with inline storage cannot be moved");

  [[nodiscard]] constexpr std::size_t size() const noexcept { return m_tail - m_head; }
  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }
  [[nodiscard]] constexpr bool empty() const noexcept { return m_head == m_tail; }
  [[nodiscard]] constexpr bool full() const noexcept { return size() == Capacity; }

  template <typename... Args>
    requires std::is_nothrow_constructible_v<T, Args...>
  [[nodiscard]] constexpr std::expected<void, DequeError> emplace_back(Args&&... args) noexcept {
    if (full()) [[unlikely]] {
      return std::unexpected(DequeError::Full);
    }

    std::construct_at(ptr(m_tail++), std::forward<Args>(args)...);
    return {};
  }

  template <typename... Args>
    requires std::is_nothrow_constructible_v<T, Args...>
  [[nodiscard]] constexpr std::expected<void, DequeError> emplace_front(Args&&... args) noexcept {
    if (full()) [[unlikely]] {
      return std::unexpected(DequeError::Full);
    }

    const std::size_t new_head = m_head - 1;
    std::construct_at(ptr(new_head), std::forward<Args>(args)...);
    m_head = new_head;
    return {};
  }

  [[nodiscard]] constexpr std::expected<T, DequeError> pop_back() noexcept {
    if (empty()) [[unlikely]] {
      return std::unexpected(DequeError::Empty);
    }

    T* p = ptr(--m_tail);
    T val = std::move(*p);
    std::destroy_at(p);
    return val;
  }

  [[nodiscard]] constexpr std::expected<T, DequeError> pop_front() noexcept {
    if (empty()) [[unlikely]] {
      return std::unexpected(DequeError::Empty);
    }

    T* p = ptr(m_head);
    T val = std::move(*p);
    std::destroy_at(p);
    ++m_head;
    return val;
  }

  template <typename Self>
  [[nodiscard]] constexpr auto& front(this Self& self) noexcept {
    if !consteval {
      assert(!self.empty());
    }

    return *self.ptr(self.m_head);
  }

  template <typename Self>
  [[nodiscard]] constexpr auto& back(this Self& self) noexcept {
    if !consteval {
      assert(!self.empty());
    }

    return *self.ptr(self.m_tail - 1);
  }

  [[nodiscard]] constexpr std::size_t push_back_bulk(const std::span<const T> items) noexcept
    requires std::is_nothrow_copy_constructible_v<T>
  {
    const std::size_t to_write = std::min(items.size(), Capacity - size());
    if (to_write == 0) [[unlikely]] {
      return 0;
    }

    const std::size_t start = m_tail & Mask;
    const std::size_t first = std::min(to_write, Capacity - start);
    const std::size_t second = to_write - first;

    if constexpr (std::is_trivially_copyable_v<T>) {
      if !consteval {
        KLIB_NAMESPACE::memcpy(ptr(start), items.data(), first * sizeof(T));
        if (second > 0) {
          KLIB_NAMESPACE::memcpy(ptr(0), items.data() + first, second * sizeof(T));
        }

        m_tail += to_write;
        return to_write;
      }
    }

    for (std::size_t i = 0; i < first; ++i) {
      std::construct_at(ptr(start + i), items[i]);
    }
    for (std::size_t i = 0; i < second; ++i) {
      std::construct_at(ptr(i), items[first + i]);
    }
    m_tail += to_write;
    return to_write;
  }

  [[nodiscard]] constexpr std::size_t pop_front_bulk(const std::span<T> out) noexcept
    requires std::is_nothrow_move_assignable_v<T>
  {
    const std::size_t to_read = std::min(out.size(), size());
    if (to_read == 0) [[unlikely]] {
      return 0;
    }

    const std::size_t start = m_head & Mask;
    const std::size_t first = std::min(to_read, Capacity - start);
    const std::size_t second = to_read - first;

    if constexpr (std::is_trivially_copyable_v<T>) {
      if !consteval {
        KLIB_NAMESPACE::memcpy(out.data(), ptr(start), first * sizeof(T));
        if (second > 0) {
          KLIB_NAMESPACE::memcpy(out.data() + first, ptr(0), second * sizeof(T));
        }

        m_head += to_read;
        return to_read;
      }
    }

    for (std::size_t i = 0; i < first; ++i) {
      T* p = ptr(start + i);
      out[i] = std::move(*p);
      std::destroy_at(p);
    }

    for (std::size_t i = 0; i < second; ++i) {
      T* p = ptr(i);
      out[first + i] = std::move(*p);
      std::destroy_at(p);
    }

    m_head += to_read;
    return to_read;
  }

  constexpr void clear() noexcept {
    if constexpr (std::is_trivially_destructible_v<T>) {
      m_head = m_tail;
    } else {
      while (!empty()) {
        std::destroy_at(ptr(m_head++));
      }
    }
  }
};

template <RingQueable T, std::size_t Capacity, bool PadSlots = true>
using MpscRingBuffer = RingBuffer<T, Capacity, false, PadSlots>;

template <RingQueable T, std::size_t Capacity, bool PadSlots = true>
using MpmcRingBuffer = RingBuffer<T, Capacity, true, PadSlots>;
}  // namespace KLIB_NAMESPACE