// Global-module definitions for kernel replaceable operator new/delete.
// Kept outside `module erebus.kernel;` because their declarations live in <new> (global module).
import std;
import erebus.kernel;

using namespace kernel::memory::heap;

[[nodiscard]] void* operator new(std::size_t size) {
  void* ptr = kmalloc(size);
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in operator new");
  }

  return ptr;
}

[[nodiscard]] void* operator new[](std::size_t size) {
  void* ptr = kmalloc(size);
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in operator new[]");
  }

  return ptr;
}

[[nodiscard]] void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
  return kmalloc(size);
}

[[nodiscard]] void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
  return kmalloc(size);
}

[[nodiscard]] void* operator new(std::size_t size, std::align_val_t alignment) {
  void* ptr = kmalloc(size, static_cast<std::size_t>(alignment));
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in aligned operator new");
  }

  return ptr;
}

[[nodiscard]] void* operator new[](std::size_t size, std::align_val_t alignment) {
  void* ptr = kmalloc(size, static_cast<std::size_t>(alignment));
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in aligned operator new[]");
  }

  return ptr;
}

[[nodiscard]] void* operator new(std::size_t size, std::align_val_t alignment,
                                 const std::nothrow_t&) noexcept {
  return kmalloc(size, static_cast<std::size_t>(alignment));
}

[[nodiscard]] void* operator new[](std::size_t size, std::align_val_t alignment,
                                   const std::nothrow_t&) noexcept {
  return kmalloc(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* ptr) noexcept { kfree(ptr); }
void operator delete[](void* ptr) noexcept { kfree(ptr); }
void operator delete(void* ptr, std::size_t size) noexcept { kfree_sized(ptr, size); }
void operator delete[](void* ptr, std::size_t size) noexcept { kfree_sized(ptr, size); }
void operator delete(void* ptr, std::align_val_t /* alignment */) noexcept { kfree(ptr); }
void operator delete[](void* ptr, std::align_val_t /* alignment */) noexcept { kfree(ptr); }
void operator delete(void* ptr, std::size_t size, std::align_val_t alignment) noexcept {
  kfree_sized_aligned(ptr, size, static_cast<std::size_t>(alignment));
}

void operator delete[](void* ptr, std::size_t size, std::align_val_t alignment) noexcept {
  kfree_sized_aligned(ptr, size, static_cast<std::size_t>(alignment));
}
