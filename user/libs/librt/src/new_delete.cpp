// Global-module definitions for replaceable operator new/delete and C abort().
// They must live outside `module erebus.rt;` because their declarations come from
// the global module (<new>, <cstdlib>).
#include <cstdlib>

import std;
import erebus.rt;

extern "C" __attribute__((__noreturn__)) void abort() noexcept { user::rt::abort(); }

namespace {
[[nodiscard]] void* alloc_or_abort(std::size_t size) noexcept {
  void* ptr = user::rt::heap::alloc(size);
  if (ptr == nullptr) [[unlikely]] {
    user::rt::abort();
  }

  return ptr;
}

[[nodiscard]] void* alloc_aligned_or_abort(std::size_t alignment, std::size_t size) noexcept {
  void* ptr = user::rt::heap::alloc_aligned(alignment, size);
  if (ptr == nullptr) [[unlikely]] {
    user::rt::abort();
  }

  return ptr;
}
}  // namespace

void* operator new(std::size_t size) { return alloc_or_abort(size); }
void* operator new[](std::size_t size) { return alloc_or_abort(size); }
void* operator new(std::size_t size, std::align_val_t al) {
  return alloc_aligned_or_abort(static_cast<std::size_t>(al), size);
}

void* operator new[](std::size_t size, std::align_val_t al) {
  return alloc_aligned_or_abort(static_cast<std::size_t>(al), size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  return user::rt::heap::alloc(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  return user::rt::heap::alloc(size);
}

void* operator new(std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
  return user::rt::heap::alloc_aligned(static_cast<std::size_t>(al), size);
}

void* operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept {
  return user::rt::heap::alloc_aligned(static_cast<std::size_t>(al), size);
}

void operator delete(void* ptr) noexcept { user::rt::heap::free(ptr); }
void operator delete[](void* ptr) noexcept { user::rt::heap::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { user::rt::heap::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { user::rt::heap::free(ptr); }
void operator delete(void* ptr, std::align_val_t) noexcept { user::rt::heap::free(ptr); }
void operator delete[](void* ptr, std::align_val_t) noexcept { user::rt::heap::free(ptr); }
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept {
  user::rt::heap::free(ptr);
}

void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept {
  user::rt::heap::free(ptr);
}
