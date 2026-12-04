#pragma once

#include "sched/thread.hpp"
#include "utils/locks/guards.hpp"

namespace kernel::utils {
template <BasicLockable LockType>
class [[nodiscard]] FpuGuard {
  // In this order: the first FPU use of a thread allocates its save area, which takes its time
  // and must not happen with the lock held.
  sched::Thread* m_thread{sched::current()};
  bool m_context_ready;
  PreemptGuard<LockType> m_preempt_guard;
  sched::KernelFpuSection m_section{sched::KernelFpuSection::Nested};

  [[nodiscard]] bool prepare_context(const bool amx) const noexcept {
    // Before the CPU has a thread there is nobody whose registers these could be.
    if (m_thread == nullptr) {
      return !amx;
    }

    if (m_thread->in_kernel_fpu()) {
      return !amx || m_thread->uses_amx();
    }

    return (amx ? m_thread->request_amx_context() : m_thread->enable_fpu_context()).has_value();
  }

 public:
  explicit FpuGuard(LockType& lock, const bool require_amx = false) noexcept
      : m_context_ready(prepare_context(require_amx)), m_preempt_guard{lock} {
    if (m_thread != nullptr && m_context_ready) {
      m_section = m_thread->begin_kernel_fpu();
    }
  }

  ~FpuGuard() noexcept {
    if (m_thread != nullptr && m_context_ready) {
      m_thread->end_kernel_fpu(m_section);
    }
  }

  [[nodiscard]] bool context_ready() const noexcept { return m_context_ready; }

  FpuGuard(const FpuGuard&) = delete;
  FpuGuard& operator=(const FpuGuard&) = delete;
};
}  // namespace kernel::utils
