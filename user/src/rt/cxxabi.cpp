#include <atomic>
#include <cstdint>
#include <exception>

#include "rt/runtime.hpp"
#include "sys/syscalls.hpp"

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

int __cxa_guard_acquire(std::uint64_t* const guard) noexcept {
  const std::atomic_ref state(*guard);
  for (;;) {
    std::uint64_t cur = state.load(std::memory_order_acquire);
    if ((cur & 0xFF) != 0) {
      return 0;
    }

    if ((cur & 0x100) == 0) {
      if (state.compare_exchange_weak(cur, cur | 0x100, std::memory_order_acq_rel,
                                      std::memory_order_acquire)) {
        return 1;
      }
      continue;
    }

    user::sys::thread::yield();
  }
}

void __cxa_guard_release(std::uint64_t* const guard) noexcept {
  const std::atomic_ref state(*guard);
  state.store(1u, std::memory_order_release);
}

void __cxa_guard_abort(std::uint64_t* const guard) noexcept {
  const std::atomic_ref state(*guard);
  state.store(0u, std::memory_order_release);
}
}

void std::terminate() noexcept {
  user::sys::debug::print("std::terminate() called.");
  user::rt::abort();
}
