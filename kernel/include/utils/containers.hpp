#pragma once

#include <atomic>
#include <containers/bplus_tree.hpp>
#include <containers/hashmap.hpp>
#include <cstddef>
#include <new>
#include <type_traits>

#include "memory/heap.hpp"
#include "utils/lock.hpp"

namespace kernel::utils {
struct KmallocAllocator {
  [[nodiscard, gnu::always_inline]] void* allocate(std::size_t bytes,
                                                   std::size_t alignment) noexcept {
    return memory::heap::kmalloc(bytes, alignment);
  }

  [[gnu::always_inline]] void deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept {
    if (ptr != nullptr) {
      ::operator delete(ptr, bytes, std::align_val_t{alignment});
    }
  }
};

struct SlabAllocator {
  template <std::size_t Bytes, std::size_t Align>
  [[nodiscard]] static memory::heap::KmemCache* cache_for() noexcept {
    static constinit std::atomic<memory::heap::KmemCache*> s_cache{nullptr};

    if (auto* cache = s_cache.load(std::memory_order_acquire)) [[likely]] {
      return cache;
    }

    const auto created = memory::heap::KmemCache::create(static_cast<std::uint32_t>(Bytes),
                                                         static_cast<std::uint32_t>(Align));
    if (!created) {
      return nullptr;
    }

    memory::heap::KmemCache* expected = nullptr;
    if (!s_cache.compare_exchange_strong(expected, *created, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
      (*created)->destroy();
      return expected;
    }

    return *created;
  }

  [[nodiscard, gnu::always_inline]] void* allocate(std::size_t bytes,
                                                   std::size_t alignment) noexcept {
    return KmallocAllocator{}.allocate(bytes, alignment);
  }

  [[gnu::always_inline]] void deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept {
    KmallocAllocator{}.deallocate(ptr, bytes, alignment);
  }

  template <std::size_t Bytes, std::size_t Align>
  [[nodiscard, gnu::always_inline]] bool prepare_fixed() noexcept {
    return cache_for<Bytes, Align>() != nullptr;
  }

  template <std::size_t Bytes, std::size_t Align>
  [[nodiscard, gnu::always_inline]] void* allocate_fixed() noexcept {
    auto* cache = cache_for<Bytes, Align>();
    if (!cache) [[unlikely]] {
      return nullptr;
    }

    const auto mem = cache->alloc();
    return mem ? *mem : nullptr;
  }

  template <std::size_t Bytes, std::size_t Align>
  [[gnu::always_inline]] void deallocate_fixed(void* ptr) noexcept {
    cache_for<Bytes, Align>()->free(ptr);
  }
};

template <typename Lock>
struct PreemptRwLock {
  Lock lock{};

  struct ReadGuard : SharedPreemptGuard<Lock> {
    [[gnu::always_inline]] explicit ReadGuard(PreemptRwLock& p) noexcept
        : SharedPreemptGuard<Lock>(p.lock) {}
  };

  struct WriteGuard : ExclusivePreemptGuard<Lock> {
    [[gnu::always_inline]] explicit WriteGuard(PreemptRwLock& p) noexcept
        : ExclusivePreemptGuard<Lock>(p.lock) {}
  };
};

template <typename Lock>
using LockPolicy =
    std::conditional_t<std::is_same_v<Lock, NullLock>, klib::NoLock, PreemptRwLock<Lock>>;

template <klib::BTreeKey K, klib::BTreeValue V,
          std::size_t NodeBytes = std::hardware_destructive_interference_size,
          typename Lock = RWLock, klib::Allocator Alloc = SlabAllocator>
using BPlusTree = klib::BPlusTree<K, V, NodeBytes, Alloc, LockPolicy<Lock>>;

template <klib::HashMapKey K, typename V, std::size_t NumShards = 64,
          klib::Allocator Alloc = KmallocAllocator, typename Lock = RWLock>
using FastHashMap = klib::FastHashMap<K, V, NumShards, Alloc, LockPolicy<Lock>>;

static_assert(klib::Allocator<KmallocAllocator>);
static_assert(klib::Allocator<SlabAllocator>);
static_assert(klib::FixedSizeAllocator<SlabAllocator, 64, 64>);
static_assert(klib::RwLockPolicy<PreemptRwLock<RWLock>>);
}  // namespace kernel::utils