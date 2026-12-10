#include "sched/runqueue.hpp"

#include <algorithm>
#include <utility>

#include "sched/numa_domain.hpp"
#include "sched/thread.hpp"
#include "utils/assert.hpp"
#include "utils/lock.hpp"

namespace kernel::sched {
std::uint32_t RunQueue::rt_level(const Thread& thread) noexcept {
  return rt_level(thread.priority_class());
}

void RunQueue::initialize(const std::uint32_t cpu_id, NumaDomain* domain, const std::uint32_t slot,
                          Thread* idle_thread) noexcept {
  m_cpu_id = cpu_id;
  m_domain = domain;
  m_slot = slot;
  m_idle_thread = idle_thread;
  m_current.store(idle_thread, std::memory_order_release);

  // Any odd multiple of the golden ratio will do, as long as CPUs do not all start out the same.
  m_rng_state.store((std::uint64_t{cpu_id} + 1) * 0x9E37'79B9'7F4A'7C15ull,
                    std::memory_order_relaxed);
  m_charged_until_ns = 0;
}

std::uint32_t RunQueue::highest_rt_level(const std::uint32_t limit) const noexcept {
  for (std::uint32_t level = 0; level < limit; ++level) {
    if (!m_realtime[level].list.empty()) {
      return level;
    }
  }

  return RT_LEVELS;
}

std::uint32_t RunQueue::rt_limit_locked() const noexcept {
  return m_rt_used_ns >= RT_RUNTIME_NS && (m_fair.queued() != 0 || m_fair.current() != nullptr)
             ? BUDGETED_RT_LEVEL
             : RT_LEVELS;
}

void RunQueue::account_added(const Thread& thread) noexcept {
  m_waiting.store(m_waiting.load(std::memory_order_relaxed) + 1, std::memory_order_release);

  if (thread.is_pinned()) {
    return;
  }

  const std::uint32_t stealable = m_stealable.load(std::memory_order_relaxed);
  m_stealable.store(stealable + 1, std::memory_order_release);
  if (stealable == 0 && m_domain != nullptr) {
    m_domain->set_overloaded(m_slot, true);
  }
}

void RunQueue::account_removed(const Thread& thread) noexcept {
  m_waiting.store(m_waiting.load(std::memory_order_relaxed) - 1, std::memory_order_release);

  if (thread.is_pinned()) {
    return;
  }

  const std::uint32_t stealable = m_stealable.load(std::memory_order_relaxed);
  m_stealable.store(stealable - 1, std::memory_order_release);
  if (stealable == 1 && m_domain != nullptr) {
    m_domain->set_overloaded(m_slot, false);
  }
}

void RunQueue::push_realtime(Thread& thread, const bool at_front) noexcept {
  RtFifo& fifo = m_realtime[rt_level(thread)];

  if (at_front || fifo.list.empty()) {
    const bool was_empty = fifo.list.empty();
    fifo.list.push_front(thread);
    if (was_empty) {
      fifo.tail = &thread;
    }

    return;
  }

  fifo.list.insert_after(fifo.list.iterator_to(*fifo.tail), thread);
  fifo.tail = &thread;
}

Thread* RunQueue::pop_realtime(const std::uint32_t level) noexcept {
  RtFifo& fifo = m_realtime[level];

  Thread* thread = fifo.list.pop_front();
  if (fifo.list.empty()) {
    fifo.tail = nullptr;
  }

  return thread;
}

bool RunQueue::remove_realtime(Thread& thread) noexcept {
  RtFifo& fifo = m_realtime[rt_level(thread)];

  auto before = fifo.list.before_begin();
  for (auto it = fifo.list.begin(); it != fifo.list.end(); before = it, ++it) {
    if (&*it != &thread) {
      continue;
    }

    fifo.list.erase_after(before);
    if (fifo.tail == &thread) {
      fifo.tail = before == fifo.list.before_begin() ? nullptr : &*before;
    }

    return true;
  }

  return false;
}

void RunQueue::update_clock_locked(const std::uint64_t now_ns) noexcept {
  if (m_charged_until_ns != 0 && now_ns > m_charged_until_ns) {
    const std::uint64_t elapsed = now_ns - m_charged_until_ns;
    (void)m_fair.charge(elapsed);

    const Thread* running = current();
    if (running != nullptr && rt_level(*running) == BUDGETED_RT_LEVEL) {
      if (m_rt_period_end_ns != 0 && now_ns >= m_rt_period_end_ns) {
        const std::uint64_t overshoot = now_ns - m_rt_period_end_ns;
        const std::uint64_t in_period = overshoot % RT_PERIOD_NS;
        m_rt_used_ns = std::min(elapsed, in_period);
        m_rt_period_end_ns = (now_ns - in_period) + RT_PERIOD_NS;
        m_charged_until_ns = now_ns;
        return;
      }

      m_rt_used_ns += elapsed;
    }

    m_charged_until_ns = now_ns;
  } else if (m_charged_until_ns == 0) {
    m_charged_until_ns = now_ns;
  }

  if (now_ns >= m_rt_period_end_ns) {
    m_rt_used_ns = 0;
    m_rt_period_end_ns = now_ns + RT_PERIOD_NS;
  }
}

bool RunQueue::enqueue_locked(Thread& thread) noexcept {
  KASSERT(!thread.is_idle());

  thread.mark_queued();

  const std::uint32_t level = rt_level(thread);
  if (level < RT_LEVELS) {
    push_realtime(thread, false);
  } else {
    m_fair.enqueue(thread);
  }

  account_added(thread);

  const Thread* running = current();
  if (running == m_idle_thread) {
    return true;
  }

  const std::uint32_t running_level = rt_level(*running);
  if (level < RT_LEVELS || running_level < RT_LEVELS) {
    // RealTime held back by its budget ranks below fair threads.
    const std::uint32_t limit = rt_limit_locked();
    const auto rank = [limit](const std::uint32_t l) {
      return l < limit ? l : (l < RT_LEVELS ? RT_LEVELS + 1 : RT_LEVELS);
    };

    return rank(level) < rank(running_level);
  }

  return m_fair.preempts_current(thread);
}

void RunQueue::hint_next_locked(Thread& thread) noexcept {
  if (rt_level(thread) >= RT_LEVELS && thread.is_queued()) {
    m_next_hint = &thread;
  }
}

bool RunQueue::remove_locked(Thread& thread) noexcept {
  if (m_next_hint == &thread) {
    m_next_hint = nullptr;
  }

  if (!thread.on_runqueue()) {
    return false;
  }

  if (rt_level(thread) < RT_LEVELS) {
    if (!remove_realtime(thread)) {
      return false;
    }
  } else {
    if (!thread.is_queued()) {
      return false;
    }

    m_fair.dequeue(thread);
  }

  thread.set_on_runqueue(false);
  account_removed(thread);
  return true;
}

void RunQueue::set_priority_locked(Thread& thread, const Priority priority) noexcept {
  const std::uint32_t level = rt_level(priority.priority_class);

  if (&thread == current()) {
    const bool was_fair = m_fair.current() == &thread;

    if (was_fair && level >= RT_LEVELS) {
      m_fair.reweight(thread, priority.weight);
      thread.adopt_priority_class(priority.priority_class);
      return;
    }

    if (was_fair) {
      m_fair.retire_current();
    }

    thread.adopt_priority(priority);

    if (level >= RT_LEVELS) {
      m_fair.enqueue(thread);
      m_fair.set_current(thread);
    }

    m_running_realtime.store(level < RT_LEVELS, std::memory_order_release);
    return;
  }

  if (!thread.on_runqueue()) {
    thread.adopt_priority(priority);
    return;
  }

  if (level >= RT_LEVELS && rt_level(thread) >= RT_LEVELS) {
    m_fair.reweight(thread, priority.weight);
    thread.adopt_priority_class(priority.priority_class);
    return;
  }

  (void)remove_locked(thread);
  thread.adopt_priority(priority);
  (void)enqueue_locked(thread);
}

void RunQueue::requeue_current_fair() noexcept {
  auto& thread = static_cast<Thread&>(*m_fair.current());

  m_fair.requeue_current();
  thread.mark_queued();
  account_added(thread);
}

void RunQueue::requeue_realtime(Thread& thread, const bool at_front) noexcept {
  push_realtime(thread, at_front);
  thread.mark_queued();
  account_added(thread);
}

Thread* RunQueue::switch_in(Thread& next, const Thread& prev) noexcept {
  next.set_on_runqueue(false);
  m_current.store(&next, std::memory_order_release);
  m_running_realtime.store(rt_level(next) < RT_LEVELS, std::memory_order_release);
  ++m_switches;

  if (prev.is_idle() && m_domain != nullptr) {
    m_domain->mark_busy(m_slot);
  }

  return &next;
}

Thread* RunQueue::pick_next_locked(Thread& prev, const PickMode mode) noexcept {
  Thread* const hint = std::exchange(m_next_hint, nullptr);
  const bool preempted = mode == PickMode::Preempted;
  const bool runnable = !prev.is_idle() && (preempted || prev.state() == ThreadState::Running);
  const bool prev_fair = m_fair.current() == &prev;
  const std::uint32_t prev_level = rt_level(prev);
  const bool prev_rt = runnable && prev_level < RT_LEVELS;

  if (!prev.is_idle() && !runnable) {
    if (prev_fair) {
      m_fair.retire_current();
    }

    if (prev.state() == ThreadState::Dead) {
      m_dead.push_front(prev);
      m_dead_count.fetch_add(1, std::memory_order_release);
    }
  } else if (prev_fair && mode == PickMode::Yield) {
    m_fair.yield_current();
  }

  // RealTime that used up its budget waits behind fair threads, if there are any.
  const std::uint32_t limit = rt_limit_locked();
  const bool prev_keeps_rank = prev_rt && prev_level < limit;

  if (const std::uint32_t top = highest_rt_level(limit); top < RT_LEVELS) {
    const bool outranked = top < prev_level || (top == prev_level && mode == PickMode::Yield);
    if (prev_keeps_rank && !outranked) {
      return &prev;
    }

    if (prev_rt) {
      // A thread that lost the CPU keeps its place in line; one that yielded goes to the end.
      requeue_realtime(prev, preempted);
    } else if (runnable && prev_fair) {
      requeue_current_fair();
    }

    Thread* next = pop_realtime(top);
    account_removed(*next);
    return switch_in(*next, prev);
  }

  if (prev_keeps_rank) {
    return &prev;
  }

  if (prev_rt) {
    // Held back: a fair thread is about to take over.
    requeue_realtime(prev, preempted);
  }

  // The thread its waker blocks on, as long as that is fair to everyone else here.
  Entity* chosen;
  if (hint != nullptr && !runnable && m_fair.current() == nullptr && hint->is_queued() &&
      rt_level(*hint) >= RT_LEVELS && m_fair.is_eligible(*hint)) {
    chosen = hint;
  } else {
    chosen = m_fair.pick();
  }

  if (chosen == nullptr) {
    return &prev == m_idle_thread ? &prev : switch_in(*m_idle_thread, prev);
  }

  if (chosen == m_fair.current()) {
    return &prev;
  }

  if (m_fair.current() != nullptr) {
    requeue_current_fair();
  }

  auto& next = static_cast<Thread&>(*chosen);
  m_fair.set_current(next);
  account_removed(next);
  return switch_in(next, prev);
}

Thread* RunQueue::hand_over_locked(Thread& prev, Thread& next) noexcept {
  KASSERT(!next.is_idle() && prev.state() == ThreadState::Blocked);

  // Only fair to fair, and only when no RealTime thread is due: anything else is the usual
  // wakeup and pick.
  if (m_fair.current() != &prev || rt_level(next) < RT_LEVELS ||
      highest_rt_level(rt_limit_locked()) < RT_LEVELS) {
    (void)enqueue_locked(next);
    return pick_next_locked(prev, PickMode::Voluntary);
  }

  m_next_hint = nullptr;
  m_fair.retire_current();
  if (!m_fair.enqueue_as_current(next)) {
    next.mark_queued();
    account_added(next);  // It waits in line, like anyone woken here.
    return pick_next_locked(prev, PickMode::Voluntary);
  }

  return switch_in(next, prev);
}

bool RunQueue::should_switch_locked() noexcept {
  const Thread* running = current();
  if (running == m_idle_thread) {
    return waiting() != 0;
  }

  const std::uint32_t limit = rt_limit_locked();
  const std::uint32_t running_level = rt_level(*running);
  if (running_level < RT_LEVELS && running_level >= limit) {
    return true;  // its budget is spent, and fair threads wait
  }

  if (const std::uint32_t top = highest_rt_level(limit); top < RT_LEVELS) {
    return top < running_level;
  }

  return running_level >= RT_LEVELS && m_fair.pick() != m_fair.current();
}

std::optional<std::uint64_t> RunQueue::timer_delay_locked() const noexcept {
  std::optional<std::uint64_t> delay;
  const auto consider = [&delay](const std::uint64_t ns) {
    if (!delay || ns < *delay) {
      delay = ns;
    }
  };

  if (m_fair.current() != nullptr && waiting() != 0) {
    consider(m_fair.slice_left_ns());
  }

  const Thread* running = current();
  const bool spent = m_rt_used_ns >= RT_RUNTIME_NS;
  if (!spent && running != nullptr && rt_level(*running) == BUDGETED_RT_LEVEL &&
      (m_fair.queued() != 0 || m_fair.current() != nullptr)) {
    consider(RT_RUNTIME_NS - m_rt_used_ns);
  }

  if (spent && !m_realtime[BUDGETED_RT_LEVEL].list.empty()) {
    consider(m_rt_period_end_ns > m_charged_until_ns ? m_rt_period_end_ns - m_charged_until_ns : 0);
  }

  return delay;
}

// Waiting real-time threads first, as they are the ones who lose the most by waiting. Of the fair
// ones, the latest deadline: it has the longest to wait, and its cache is the coldest.
Thread* RunQueue::find_stealable() noexcept {
  std::uint32_t budget = STEAL_SCAN_LIMIT;

  for (std::uint32_t level = 0; level < RT_LEVELS; ++level) {
    for (Thread& thread : m_realtime[level].list) {
      if (budget-- == 0) {
        return nullptr;
      }

      if (!thread.is_pinned()) {
        return &thread;
      }
    }
  }

  // Not the hinted one: it's about to run here, where its waker's data is.
  const Thread* const hint = m_next_hint;
  return static_cast<Thread*>(m_fair.find_latest(
      [hint](const Entity& entity) {
        return &entity != hint && !static_cast<const Thread&>(entity).is_pinned();
      },
      budget));
}

Thread* RunQueue::try_steal(const std::uint32_t enough, const std::uint32_t thief) noexcept {
  if (spare() < enough || !m_lock.try_lock()) {
    return nullptr;
  }

  Thread* thread = nullptr;
  if (spare() >= enough) {
    thread = find_stealable();
    if (thread != nullptr) {
      (void)remove_locked(*thread);
      thread->mark_migrating();
      thread->set_cpu_id(thief);
    }
  }

  m_lock.unlock();
  return thread;
}

std::size_t RunQueue::drain_dead() noexcept {
  if (!has_dead_threads()) {
    return 0;
  }

  klib::SList<Thread, ReapQueueTag> dead;
  {
    utils::IrqSaveGuard guard{*this};
    dead = take_dead_locked();
  }

  std::size_t reaped = 0;
  while (!dead.empty()) {
    reaped += Thread::destroy(dead.pop_front()).has_value();
  }

  return reaped;
}

void RunQueue::publish_idle() const noexcept {
  if (m_domain != nullptr) {
    m_domain->mark_idle(m_slot);
  }
}

std::uint64_t RunQueue::next_random() noexcept {
  std::uint64_t x = m_rng_state.load(std::memory_order_relaxed);
  if (x == 0) [[unlikely]] {
    x = 0x9E37'79B9'7F4A'7C15ul;
  }

  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  m_rng_state.store(x, std::memory_order_relaxed);
  return x;
}
}  // namespace kernel::sched
