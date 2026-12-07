#include <atomic>
#include <cstdint>
#include <exception>

#include "rt/runtime.hpp"
#include "rt/sync.hpp"
#include "sys/syscalls.hpp"

namespace {
user::rt::Mutex g_guard_mutex{};
user::rt::CondVar g_guard_cv{};
}  // namespace

extern "C" {
[[noreturn]] void abort() noexcept { user::rt::abort(); }

[[noreturn]] void __assert_fail(const char* const assertion, const char* const file,
                                const unsigned int line, const char* const function) noexcept {
  user::sys::debug::print("Assertion `{}` failed at {}:{} in {}.", assertion, file, line, function);
  user::rt::abort();
}

[[noreturn]] void __cxa_pure_virtual() noexcept {
  user::sys::debug::print("Pure virtual function called.");
  user::rt::abort();
}

[[noreturn]] void __cxa_deleted_virtual() noexcept {
  user::sys::debug::print("Deleted virtual function called.");
  user::rt::abort();
}

int __cxa_guard_acquire(std::uint64_t* guard) noexcept {
  const std::atomic_ref state(*guard);
  if ((state.load(std::memory_order_acquire) & 0xFF) != 0) {
    return 0;
  }

  user::rt::LockGuard lock{g_guard_mutex};
  while (true) {
    std::uint64_t cur = state.load(std::memory_order_acquire);
    if ((cur & 0xFF) != 0) {
      return 0;
    }

    if ((cur & 0x100) == 0) {
      state.store(cur | 0x100, std::memory_order_relaxed);
      return 1;
    }

    g_guard_cv.wait(g_guard_mutex);
  }
}

void __cxa_guard_release(std::uint64_t* const guard) noexcept {
  {
    user::rt::LockGuard lock{g_guard_mutex};
    const std::atomic_ref state(*guard);
    state.store(1, std::memory_order_release);
  }

  g_guard_cv.notify_all();
}

void __cxa_guard_abort(std::uint64_t* const guard) noexcept {
  {
    user::rt::LockGuard lock{g_guard_mutex};
    const std::atomic_ref state(*guard);
    state.store(0, std::memory_order_release);
  }

  g_guard_cv.notify_all();
}
}

void std::terminate() noexcept {
  user::sys::debug::print("std::terminate() called.");
  user::rt::abort();
}
