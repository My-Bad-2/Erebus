#pragma once

#include <cstddef>
#include <cstdint>

namespace user::rt::heap {
struct Stats {
  std::size_t active_pages;
  std::size_t abandoned_pages;
  std::size_t active_segments;
  std::size_t active_large;
  std::size_t cached_large;
  std::size_t mapped_bytes;
};

[[nodiscard]] void* alloc(std::size_t size) noexcept;
[[nodiscard]] void* alloc_aligned(std::size_t alignment, std::size_t size) noexcept;
[[nodiscard]] void* calloc(std::size_t count, std::size_t size) noexcept;
[[nodiscard]] void* realloc(void* ptr, std::size_t new_size) noexcept;
void free(void* ptr) noexcept;
[[nodiscard]] std::size_t usable_size(const void* ptr) noexcept;

// Called automatically when a rt::Thread exits: returns empty pages and abandons live ones.
void on_thread_exit() noexcept;

// Release cached empty segments and cached medium VMAs back to the kernel.
void purge() noexcept;

[[nodiscard]] Stats stats() noexcept;
}  // namespace user::rt::heap

extern "C" {
void* malloc(std::size_t size) noexcept;
void* calloc(std::size_t count, std::size_t size) noexcept;
void* realloc(void* ptr, std::size_t new_size) noexcept;
void* aligned_alloc(std::size_t alignment, std::size_t size) noexcept;
void free(void* ptr) noexcept;
}