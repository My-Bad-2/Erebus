export module erebus.rt:heap;

import std;
export import erebus.containers;
export import erebus.sys;

// Host shim forwarding rt::heap to glibc/ASan allocator (avoids conflicting extern "C" malloc).
export namespace user::rt::heap {
struct Stats {
  std::size_t active_pages{0};
  std::size_t abandoned_pages{0};
  std::size_t active_segments{0};
  std::size_t active_large{0};
  std::size_t cached_large{0};
  std::size_t mapped_bytes{0};
};

[[nodiscard]] void* alloc(std::size_t size) noexcept;
[[nodiscard]] void* alloc_aligned(std::size_t alignment, std::size_t size) noexcept;
[[nodiscard]] void* calloc(std::size_t count, std::size_t size) noexcept;
[[nodiscard]] void* realloc(void* ptr, std::size_t new_size) noexcept;
void free(void* ptr) noexcept;
[[nodiscard]] std::size_t usable_size(const void* ptr) noexcept;
void on_thread_exit() noexcept;
void purge() noexcept;
[[nodiscard]] Stats stats() noexcept;

struct Allocator {
  [[nodiscard, gnu::always_inline]] void* allocate(std::size_t bytes,
                                                   std::size_t alignment) noexcept {
    if (bytes == 0) {
      return nullptr;
    }

    return alloc_aligned(alignment, bytes);
  }

  [[gnu::always_inline]] void deallocate(void* ptr, std::size_t, std::size_t) noexcept {
    free(ptr);
  }
};

static_assert(ulib::Allocator<Allocator>);
}  // namespace user::rt::heap
