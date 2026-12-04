#pragma once

#include <compare>
#include <cstdint>

namespace kernel::sched {
enum class PriorityClass : std::uint8_t {
  Idle = 0,        // Per-CPU idle thread
  Background = 1,  // Low-Priority background maintenance / compaction daemons
  Normal = 2,      // Standard Kernel and User Threads (EEVDF baseline weight = 1024)
  High = 3,        // Latency-sensitive kernel worker / bottom-half threads
  RealTime = 4,    // Fixed-priority / immediate preemption threads
  TestRunner = 5,  // Pinned in-kernel ktest runner threads
};

[[nodiscard]] constexpr std::uint32_t priority_to_weight(const PriorityClass prio) noexcept {
  switch (prio) {
    case PriorityClass::Idle:
      return 1;
    case PriorityClass::Background:
      return 256;
    case PriorityClass::Normal:
      return 1024;
    case PriorityClass::High:
      return 4096;
    case PriorityClass::RealTime:
      return 32768;
    case PriorityClass::TestRunner:
      return 65536;
  }

  return 1024;
}

struct Priority {
  PriorityClass priority_class{PriorityClass::Normal};
  std::uint32_t weight{priority_to_weight(PriorityClass::Normal)};

  [[nodiscard]] static constexpr Priority of(const PriorityClass prio) noexcept {
    return {.priority_class = prio, .weight = priority_to_weight(prio)};
  }

  [[nodiscard]] constexpr auto operator<=>(const Priority&) const noexcept = default;
};
}  // namespace kernel::sched
