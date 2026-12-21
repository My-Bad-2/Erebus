module;

#include <macros/compiler.h>

export module erebus.containers:allocator;

import std;

export namespace KLIB_NAMESPACE {
template <typename A>
concept Allocator = requires(A& alloc, void* ptr, std::size_t bytes, std::size_t alignment) {
  { alloc.allocate(bytes, alignment) } noexcept -> std::same_as<void*>;
  { alloc.deallocate(ptr, bytes, alignment) } noexcept -> std::same_as<void>;
};

template <typename A, std::size_t Bytes, std::size_t Align>
concept FixedSizeAllocator = Allocator<A> && requires(A& alloc, void* ptr) {
  { alloc.template allocate_fixed<Bytes, Align>() } noexcept -> std::same_as<void*>;
  { alloc.template deallocate_fixed<Bytes, Align>(ptr) } noexcept -> std::same_as<void>;
};

template <std::size_t Bytes, std::size_t Align, Allocator A>
[[nodiscard, gnu::always_inline]] bool prepare_fixed(A& alloc) noexcept {
  if constexpr (requires {
                  { alloc.template prepare_fixed<Bytes, Align>() } noexcept -> std::same_as<bool>;
                }) {
    return alloc.template prepare_fixed<Bytes, Align>();
  } else {
    return true;
  }
}

template <std::size_t Bytes, std::size_t Align, Allocator A>
[[nodiscard, gnu::always_inline]] void* allocate_fixed(A& alloc) noexcept {
  if constexpr (FixedSizeAllocator<A, Bytes, Align>) {
    return alloc.template allocate_fixed<Bytes, Align>();
  } else {
    return alloc.allocate(Bytes, Align);
  }
}

template <std::size_t Bytes, std::size_t Align, Allocator A>
[[gnu::always_inline]] void deallocate_fixed(A& alloc, void* ptr) noexcept {
  if (ptr == nullptr) {
    return;
  }

  if constexpr (FixedSizeAllocator<A, Bytes, Align>) {
    alloc.template deallocate_fixed<Bytes, Align>(ptr);
  } else {
    alloc.deallocate(ptr, Bytes, Align);
  }
}

struct GlobalAllocator {
  [[nodiscard, gnu::always_inline]] void* allocate(std::size_t bytes,
                                                   std::size_t alignment) noexcept {
    if (bytes == 0) {
      return nullptr;
    }

    return ::operator new(bytes, std::align_val_t{alignment}, std::nothrow_t{});
  }

  [[gnu::always_inline]] void deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept {
    if (ptr != nullptr) {
      ::operator delete(ptr, bytes, std::align_val_t{alignment});
    }
  }
};

static_assert(Allocator<GlobalAllocator>);
}  // namespace KLIB_NAMESPACE