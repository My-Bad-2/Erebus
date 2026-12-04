#pragma once

#include <concepts>

#include "hal/hal.hpp"
#include "hal/smp/percpu.hpp"

namespace kernel::utils {
template <typename T>
concept BasicLockable = requires(T& a) {
  { a.lock() } noexcept -> std::same_as<void>;
  { a.unlock() } noexcept -> std::same_as<void>;
};

template <typename T>
concept SharedLockable = requires(T& a) {
  { a.read_lock() } noexcept -> std::same_as<void>;
  { a.read_unlock() } noexcept -> std::same_as<void>;
};

template <typename T>
concept ExclusiveLockable = requires(T& a) {
  { a.write_lock() } noexcept -> std::same_as<void>;
  { a.write_unlock() } noexcept -> std::same_as<void>;
};

template <BasicLockable LockType>
class [[nodiscard]] NakedGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit NakedGuard(LockType& lock) noexcept : m_lock(lock) {
    m_lock.lock();
  }

  [[gnu::always_inline]] ~NakedGuard() noexcept { m_lock.unlock(); }

  NakedGuard(const NakedGuard&) = delete ("Lock guards cannot be copied");
  NakedGuard& operator=(const NakedGuard&) = delete ("Lock guards cannot be copied");
  NakedGuard(NakedGuard&&) = delete ("Lock guards cannot be moved");
  NakedGuard& operator=(NakedGuard&&) = delete ("Lock guards cannot be moved");
};

template <BasicLockable LockType>
class [[nodiscard]] PreemptGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit PreemptGuard(LockType& lock) noexcept : m_lock(lock) {
    hw::percpu::preempt_disable();
    m_lock.lock();
  }

  [[gnu::always_inline]] ~PreemptGuard() noexcept {
    m_lock.unlock();
    hw::percpu::preempt_enable();
  }

  PreemptGuard(const PreemptGuard&) = delete ("Lock guards cannot be copied");
  PreemptGuard& operator=(const PreemptGuard&) = delete ("Lock guards cannot be copied");
  PreemptGuard(PreemptGuard&&) = delete ("Lock guards cannot be moved");
  PreemptGuard& operator=(PreemptGuard&&) = delete ("Lock guards cannot be moved");
};

template <BasicLockable LockType>
class [[nodiscard]] IrqSaveGuard {
  LockType& m_lock;
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit IrqSaveGuard(LockType& lock) noexcept
      : m_lock(lock), m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
    m_lock.lock();
  }

  [[gnu::always_inline]] ~IrqSaveGuard() noexcept {
    m_lock.unlock();
    // Restore IRQs before preempt_enable() so any reschedule happens with IRQs restored
    // while preempt_count > 0 keeps us pinned to this CPU.
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  IrqSaveGuard(const IrqSaveGuard&) = delete ("Lock guards cannot be copied");
  IrqSaveGuard& operator=(const IrqSaveGuard&) = delete ("Lock guards cannot be copied");
  IrqSaveGuard(IrqSaveGuard&&) = delete ("Lock guards cannot be moved");
  IrqSaveGuard& operator=(IrqSaveGuard&&) = delete ("Lock guards cannot be moved");
};

template <SharedLockable LockType>
class [[nodiscard]] SharedPreemptGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit SharedPreemptGuard(LockType& lock) noexcept : m_lock(lock) {
    hw::percpu::preempt_disable();
    m_lock.read_lock();
  }

  [[gnu::always_inline]] ~SharedPreemptGuard() noexcept {
    m_lock.read_unlock();
    hw::percpu::preempt_enable();
  }

  SharedPreemptGuard(const SharedPreemptGuard&) = delete ("Lock guards cannot be copied");
  SharedPreemptGuard& operator=(const SharedPreemptGuard&) =
      delete ("Lock guards cannot be copied");
  SharedPreemptGuard(SharedPreemptGuard&&) = delete ("Lock guards cannot be moved");
  SharedPreemptGuard& operator=(SharedPreemptGuard&&) = delete ("Lock guards cannot be moved");
};

template <SharedLockable LockType>
class [[nodiscard]] SharedIrqSaveGuard {
  LockType& m_lock;
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit SharedIrqSaveGuard(LockType& lock) noexcept
      : m_lock(lock), m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
    m_lock.read_lock();
  }

  [[gnu::always_inline]] ~SharedIrqSaveGuard() noexcept {
    m_lock.read_unlock();
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  SharedIrqSaveGuard(const SharedIrqSaveGuard&) = delete ("Lock guards cannot be copied");
  SharedIrqSaveGuard& operator=(const SharedIrqSaveGuard&) =
      delete ("Lock guards cannot be copied");
  SharedIrqSaveGuard(SharedIrqSaveGuard&&) = delete ("Lock guards cannot be moved");
  SharedIrqSaveGuard& operator=(SharedIrqSaveGuard&&) = delete ("Lock guards cannot be moved");
};

template <SharedLockable LockType>
class [[nodiscard]] SharedNakedGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit SharedNakedGuard(LockType& lock) noexcept : m_lock(lock) {
    m_lock.read_lock();
  }

  [[gnu::always_inline]] ~SharedNakedGuard() noexcept { m_lock.read_unlock(); }

  SharedNakedGuard(const SharedNakedGuard&) = delete ("Lock guards cannot be copied");
  SharedNakedGuard& operator=(const SharedNakedGuard&) = delete ("Lock guards cannot be copied");
  SharedNakedGuard(SharedNakedGuard&&) = delete ("Lock guards cannot be moved");
  SharedNakedGuard& operator=(SharedNakedGuard&&) = delete ("Lock guards cannot be moved");
};

template <ExclusiveLockable LockType>
class [[nodiscard]] ExclusiveNakedGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit ExclusiveNakedGuard(LockType& lock) noexcept : m_lock(lock) {
    m_lock.write_lock();
  }

  [[gnu::always_inline]] ~ExclusiveNakedGuard() noexcept { m_lock.write_unlock(); }

  ExclusiveNakedGuard(const ExclusiveNakedGuard&) = delete ("Lock guards cannot be copied");
  ExclusiveNakedGuard& operator=(const ExclusiveNakedGuard&) =
      delete ("Lock guards cannot be copied");
  ExclusiveNakedGuard(ExclusiveNakedGuard&&) = delete ("Lock guards cannot be moved");
  ExclusiveNakedGuard& operator=(ExclusiveNakedGuard&&) = delete ("Lock guards cannot be moved");
};

template <ExclusiveLockable LockType>
class [[nodiscard]] ExclusivePreemptGuard {
  LockType& m_lock;

 public:
  [[gnu::always_inline]] explicit ExclusivePreemptGuard(LockType& lock) noexcept : m_lock(lock) {
    hw::percpu::preempt_disable();
    m_lock.write_lock();
  }

  [[gnu::always_inline]] ~ExclusivePreemptGuard() noexcept {
    m_lock.write_unlock();
    hw::percpu::preempt_enable();
  }

  ExclusivePreemptGuard(const ExclusivePreemptGuard&) = delete ("Lock guards cannot be copied");
  ExclusivePreemptGuard& operator=(const ExclusivePreemptGuard&) =
      delete ("Lock guards cannot be copied");
  ExclusivePreemptGuard(ExclusivePreemptGuard&&) = delete ("Lock guards cannot be moved");
  ExclusivePreemptGuard& operator=(ExclusivePreemptGuard&&) =
      delete ("Lock guards cannot be moved");
};

template <ExclusiveLockable LockType>
class [[nodiscard]] ExclusiveIrqSaveGuard {
  LockType& m_lock;
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit ExclusiveIrqSaveGuard(LockType& lock) noexcept
      : m_lock(lock), m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
    m_lock.write_lock();
  }

  [[gnu::always_inline]] ~ExclusiveIrqSaveGuard() noexcept {
    m_lock.write_unlock();
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  ExclusiveIrqSaveGuard(const ExclusiveIrqSaveGuard&) = delete ("Lock guards cannot be copied");
  ExclusiveIrqSaveGuard& operator=(const ExclusiveIrqSaveGuard&) =
      delete ("Lock guards cannot be copied");
  ExclusiveIrqSaveGuard(ExclusiveIrqSaveGuard&&) = delete ("Lock guards cannot be moved");
  ExclusiveIrqSaveGuard& operator=(ExclusiveIrqSaveGuard&&) =
      delete ("Lock guards cannot be moved");
};

class [[nodiscard]] IrqDisableGuard {
  hw::RFlags m_saved_flags;

 public:
  [[gnu::always_inline]] explicit IrqDisableGuard() noexcept : m_saved_flags(hw::irq::save()) {
    hw::percpu::preempt_disable();
  }

  [[gnu::always_inline]] ~IrqDisableGuard() noexcept {
    hw::irq::restore(m_saved_flags);
    hw::percpu::preempt_enable();
  }

  IrqDisableGuard(const IrqDisableGuard&) = delete ("Lock guards cannot be copied");
  IrqDisableGuard& operator=(const IrqDisableGuard&) = delete ("Lock guards cannot be copied");
  IrqDisableGuard(IrqDisableGuard&&) = delete ("Lock guards cannot be moved");
  IrqDisableGuard& operator=(IrqDisableGuard&&) = delete ("Lock guards cannot be moved");
};
}  // namespace kernel::utils