#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <new>

#include "hal/timer/timer.hpp"
#include "sched/dpc.hpp"
#include "utils/rcu/rcu.hpp"

namespace kernel::utils::rcu::detail {
struct Entry {
  RetireFn fn;
  void* arg;
};

struct Waiter {
  std::uint32_t cpu;
  std::uint64_t reader;
};

struct alignas(std::hardware_destructive_interference_size) RetireBatch {
  static constexpr std::uint16_t CAPACITY = 48;
  static constexpr std::uint32_t INLINE_WAITERS = 6;

  RetireBatch* next{nullptr};  // In a queue, or on the way to being freed.
  std::uint64_t sequence{0};   // Its place among the batches of its CPU, from 1.
  std::uint16_t count{0};
  std::uint16_t callbacks{0};  // Entries with a function, which can only run in a DPC.
  std::uint32_t waiter_count{0};
  Waiter* waiters{nullptr};  // inline_waiters, or an array from the heap.

  std::array<Entry, CAPACITY> entries;
  std::array<Waiter, INLINE_WAITERS> inline_waiters;

  [[nodiscard]] constexpr bool empty() const noexcept { return count == 0; }
  [[nodiscard]] constexpr bool full() const noexcept { return count == CAPACITY; }
  [[nodiscard]] constexpr bool frees_only() const noexcept { return callbacks == 0; }
};

struct BatchQueue {
  RetireBatch* head{nullptr};
  RetireBatch* tail{nullptr};

  [[nodiscard]] constexpr bool empty() const noexcept { return head == nullptr; }

  void push_back(RetireBatch* batch) noexcept {
    KASSERT(batch != nullptr);
    batch->next = nullptr;
    (tail != nullptr ? tail->next : head) = batch;
    tail = batch;
  }

  [[nodiscard]] RetireBatch* pop_front() noexcept {
    RetireBatch* batch = head;
    if (batch != nullptr) {
      head = batch->next;
      if (head == nullptr) {
        tail = nullptr;
      }

      batch->next = nullptr;
    }

    return batch;
  }
};

struct alignas(std::hardware_destructive_interference_size) CpuState {
  RetireBatch* current{nullptr};  // Being filled. Null if allocating one failed.
  RetireBatch* spare{nullptr};    // So that sealing seldom has to wait for the slab allocator.
  BatchQueue waiting{};           // Sealed, with readers left to wait for.
  BatchQueue ready{};             // Done waiting, with callbacks to run.
  BatchQueue deferred_seal{};     // Detached from current, waiting to capture readers.
  bool reclaiming{false};         // A DPC/drainer is running a batch it took off `ready`.
  std::uint64_t sealed{0};        // Batches sealed so far.
  std::uint64_t sealing{0};       // Detached batches not yet appended to waiting.

  hw::timer::Timer timer{};  // Seals and looks again while anything waits.
  sched::Dpc dpc{};          // Runs what is on `ready`.

  // Written by the CPU alone, and read by anyone.
  std::atomic<std::uint64_t> completed{0};  // Batches reclaimed, all of them up to this one.
  std::atomic<std::uint64_t> retired{0};
  std::atomic<std::uint64_t> reclaimed{0};
  std::atomic<std::uint64_t> fastpath_batches{0};
  std::atomic<std::uint64_t> hyaline_batches{0};
  std::atomic<std::uint64_t> synchronizes{0};
};
}  // namespace kernel::utils::rcu::detail
