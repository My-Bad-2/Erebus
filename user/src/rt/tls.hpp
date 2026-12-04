// Per-thread TLS blocks, x86-64 variant II: the template copy ends exactly at tp = FS base,
// followed by the Tcb. See docs/user-runtime.md.
#pragma once

#include <cstddef>

#include "rt/thread.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::rt::tls {
struct Tcb {
  Tcb* self;    // %%fs:0 base
  void* block;  // The block's base, which goes back to the kernel with destroy().
  std::size_t block_bytes;

  Thread::Entry entry;
  void* context;
  sys::CapId thread;   // The thread's capability.
  sys::CapId done;     // The notification the thread signals when the entry has returned.
  sys::CapId park;     // Lazy per-thread Notification for blocking sync primitives.
  sys::Error failure;  // Why the entry never ran, or Success.
};

[[nodiscard]] sys::CapId park_notification() noexcept;
[[nodiscard]] sys::Result<Tcb*> create() noexcept;

// Requires: no thread uses it anymore, or will.
void destroy(Tcb* tcb) noexcept;

[[nodiscard]] sys::Result<void> install(Tcb* tcb) noexcept;
}  // namespace user::rt::tls
