#pragma once

#include <containers/linked_list.hpp>
#include <cstdint>

#include "sched/thread.hpp"

namespace kernel::sched::reaper {
// Requires: the scheduler runs. Called once.
void initialize() noexcept;

// Requires: every thread on it is `Dead` and has left its CPU for good.
void enqueue_dead(klib::SList<Thread, ReapQueueTag>& dead) noexcept;
void enqueue_dead(Thread* thread) noexcept;
[[nodiscard]] std::uint64_t reaped_count() noexcept;
[[nodiscard]] std::uint32_t pending_count() noexcept;
}  // namespace kernel::sched::reaper
