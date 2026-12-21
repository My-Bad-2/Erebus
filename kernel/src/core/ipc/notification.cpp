module;

#include <macros/assert.hpp>

module erebus.kernel;

import :base;
import std;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::ipc {
namespace {
using Guard = utils::IrqSaveGuard<utils::QSpinlock>;
}  // namespace

Notification::~Notification() noexcept {
  KASSERT(m_bound.load(std::memory_order_relaxed) == nullptr);
}

void Notification::signal(std::uint64_t bits) noexcept {
  if (bits == 0) [[unlikely]] {
    return;
  }

  // A waiter evaluates its condition after it is on the queue, so either it sees the bits or the
  // wake finds it there. The seq_cst fetch_or also orders the subsequent m_bound check with bind().
  m_word.fetch_or(bits, std::memory_order_seq_cst);
  (void)m_waiters.wake_one_ordered();

  if (m_bound.load(std::memory_order_acquire) == nullptr) [[likely]] {
    return;
  }

  // The bound thread, if it waits on an endpoint. It is kept until woken, so the binding may go
  // as soon as the lock does.
  hw::percpu::preempt_disable();
  sched::Thread* target = nullptr;
  {
    Guard guard{m_lock};
    ThreadIpcContext* bound = m_bound.load(std::memory_order_relaxed);
    if (bound != nullptr && bound->m_wait.load(std::memory_order_seq_cst) == IpcWait::Receiving) {
      target = bound->m_thread;
      target->retain();
    }
  }

  if (target != nullptr) {
    (void)sched::Scheduler::wake(target);
    target->release();
  }

  hw::percpu::preempt_enable();
}

std::expected<std::uint64_t, Error> Notification::wait() noexcept {
  sched::KillableWait exit_ends;
  std::uint64_t bits = 0;
  m_waiters.wait([&] {
    // One on its way out leaves the bits to whoever stays.
    if (exit_ends.killed()) {
      return true;
    }

    bits = m_word.exchange(0, std::memory_order_acq_rel);
    return bits != 0 || m_closed.load(std::memory_order_acquire);
  });

  if (bits != 0) {
    return bits;
  }

  pass_on_if_killed(exit_ends.killed());
  return std::unexpected(Error::InvalidState);
}

std::expected<std::uint64_t, Error> Notification::wait_for(klib::Duration timeout) noexcept {
  sched::KillableWait exit_ends;
  std::uint64_t bits = 0;
  bool done = m_waiters.wait_for(timeout, [&] {
    if (exit_ends.killed()) {
      return true;
    }

    bits = m_word.exchange(0, std::memory_order_acq_rel);
    return bits != 0 || m_closed.load(std::memory_order_acquire);
  });

  if (bits != 0) {
    return bits;
  }

  pass_on_if_killed(exit_ends.killed());
  return std::unexpected(done ? Error::InvalidState : Error::Timeout);
}

void Notification::pass_on_if_killed(bool killed) noexcept {
  // signal() wakes one waiter. If that was this one, leaving without the bits, the next one
  // has to hear about them.
  if (killed && m_word.load(std::memory_order_acquire) != 0) {
    (void)m_waiters.wake_one();
  }
}

std::expected<void, Error> Notification::bind(ThreadIpcContext& ctx) noexcept {
  bool wake_receiver;
  {
    Guard guard{m_lock};
    const ThreadIpcContext* cur_bound = m_bound.load(std::memory_order_relaxed);
    if (cur_bound != nullptr && cur_bound != &ctx) [[unlikely]] {
      return std::unexpected(Error::InvalidState);
    }

    if (cur_bound == &ctx) {
      if (ctx.m_bound.load(std::memory_order_acquire) != this) [[unlikely]] {
        return std::unexpected(Error::InvalidState);
      }

      return {};
    }

    Notification* expected = nullptr;
    if (!ctx.m_bound.compare_exchange_strong(expected, this, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) [[unlikely]] {
      return std::unexpected(Error::InvalidState);
    }

    add_ref();
    // seq_cst pairs with signal()'s fetch_or(seq_cst) -> m_bound.load(acquire) so a concurrent
    // signal never misses a newly bound thread.
    m_bound.store(&ctx, std::memory_order_seq_cst);
    wake_receiver = m_word.load(std::memory_order_seq_cst) != 0 &&
                    ctx.m_wait.load(std::memory_order_seq_cst) == IpcWait::Receiving;
  }

  if (wake_receiver) {
    (void)sched::Scheduler::wake(ctx.m_thread);
  }

  return {};
}

void Notification::unbind(ThreadIpcContext& ctx) noexcept {
  {
    Guard guard{m_lock};
    if (m_bound.load(std::memory_order_relaxed) != &ctx) {
      return;
    }

    m_bound.store(nullptr, std::memory_order_release);
    auto* expected = this;
    (void)ctx.m_bound.compare_exchange_strong(expected, nullptr, std::memory_order_release,
                                              std::memory_order_relaxed);
  }

  // Readers of ctx.m_bound look in a read section, so the memory waits for them.
  release_ref();
}

void Notification::on_unreachable() noexcept {
  m_closed.store(true, std::memory_order_release);
  (void)m_waiters.wake_all();
}
}  // namespace kernel::core::ipc
