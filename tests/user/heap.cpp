// Userspace heap allocator: size classes, aligned/large paths, caching, C/C++ operators,
// cross-thread remote frees, abandoned-page adoption, and multi-CPU contention.
#include "rt/heap.hpp"

#include <string.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

#include "ktest.hpp"
#include "rt/sync.hpp"
#include "rt/thread.hpp"
#include "support.hpp"

namespace user::testing {
namespace {
constexpr std::array<std::size_t, 25> SMALL_SIZES = {
    0,   1,   15,  16,  17,  32,  48,  64,  80,  96,  112,  128,  129,
    160, 192, 224, 256, 320, 384, 448, 512, 640, 768, 1024, 1984,
};

[[nodiscard]] bool all_bytes(const void* const ptr, const std::size_t n,
                             const std::uint8_t value) noexcept {
  const auto* const bytes = static_cast<const std::uint8_t*>(ptr);
  for (std::size_t i = 0; i < n; ++i) {
    if (bytes[i] != value) {
      return false;
    }
  }
  return true;
}

void fill_pattern(void* const ptr, const std::size_t n, const std::uint8_t seed) noexcept {
  auto* const bytes = static_cast<std::uint8_t*>(ptr);
  for (std::size_t i = 0; i < n; ++i) {
    bytes[i] = static_cast<std::uint8_t>(seed + i * 7);
  }
}

[[nodiscard]] bool check_pattern(const void* const ptr, const std::size_t n,
                                 const std::uint8_t seed) noexcept {
  const auto* const bytes = static_cast<const std::uint8_t*>(ptr);
  for (std::size_t i = 0; i < n; ++i) {
    if (bytes[i] != static_cast<std::uint8_t>(seed + i * 7)) {
      return false;
    }
  }
  return true;
}
}  // namespace

KTEST(Heap, small_size_classes_align_and_reuse_slots) {
  std::array<void*, SMALL_SIZES.size()> ptrs{};

  for (std::size_t i = 0; i < SMALL_SIZES.size(); ++i) {
    const std::size_t sz = SMALL_SIZES[i];
    ptrs[i] = rt::heap::alloc(sz);
    KREQUIRE(ptrs[i] != nullptr);
    KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(ptrs[i]) % 16, 0u);
    KEXPECT_GE(rt::heap::usable_size(ptrs[i]), sz == 0 ? 1u : sz);
    fill_pattern(ptrs[i], sz, static_cast<std::uint8_t>(i + 1));
  }

  for (std::size_t i = 0; i < SMALL_SIZES.size(); ++i) {
    KEXPECT(check_pattern(ptrs[i], SMALL_SIZES[i], static_cast<std::uint8_t>(i + 1)));
    rt::heap::free(ptrs[i]);
  }

  // Freed slot should be immediately reused from local_free (LIFO).
  void* const a = rt::heap::alloc(64);
  KREQUIRE(a != nullptr);
  rt::heap::free(a);
  void* const b = rt::heap::alloc(64);
  KEXPECT_EQ(a, b);
  rt::heap::free(b);
}

KTEST(Heap, spans_multiple_pages_and_retires_empty_pages) {
  constexpr std::size_t COUNT = 256;  // > 4 pages of 64-byte objects (62/page)
  std::array<void*, COUNT> ptrs{};

  const std::size_t pages_before = rt::heap::stats().active_pages;
  for (std::size_t i = 0; i < COUNT; ++i) {
    ptrs[i] = rt::heap::alloc(64);
    KREQUIRE(ptrs[i] != nullptr);
    fill_pattern(ptrs[i], 64, static_cast<std::uint8_t>(i));
  }

  KEXPECT_GE(rt::heap::stats().active_pages, pages_before + 3);

  for (std::size_t i = 0; i < COUNT; ++i) {
    KEXPECT(check_pattern(ptrs[i], 64, static_cast<std::uint8_t>(i)));
    rt::heap::free(ptrs[i]);
  }

  // Non-active empty pages are retired; at most the single active page remains for this class.
  KEXPECT_LE(rt::heap::stats().active_pages, pages_before + 1);
}

KTEST(Heap, large_allocations_use_cache_and_purge) {
  rt::heap::purge();
  const auto before = rt::heap::stats();

  constexpr std::array<std::size_t, 5> SIZES = {1985, 4096, 8192, 32768, 131072};
  std::array<void*, SIZES.size()> ptrs{};

  for (std::size_t i = 0; i < SIZES.size(); ++i) {
    ptrs[i] = rt::heap::alloc(SIZES[i]);
    KREQUIRE(ptrs[i] != nullptr);
    KEXPECT_GE(rt::heap::usable_size(ptrs[i]), SIZES[i]);
    fill_pattern(ptrs[i], SIZES[i], static_cast<std::uint8_t>(i + 10));
  }

  KEXPECT_EQ(rt::heap::stats().active_large, before.active_large + SIZES.size());

  for (std::size_t i = 0; i < SIZES.size(); ++i) {
    KEXPECT(check_pattern(ptrs[i], SIZES[i], static_cast<std::uint8_t>(i + 10)));
    rt::heap::free(ptrs[i]);
  }

  KEXPECT_EQ(rt::heap::stats().active_large, before.active_large);
  KEXPECT_GT(rt::heap::stats().cached_large, 0u);

  rt::heap::purge();
  KEXPECT_EQ(rt::heap::stats().cached_large, 0u);
}

KTEST(Heap, aligned_alloc_honors_power_of_two_and_rejects_invalid) {
  constexpr std::array<std::size_t, 12> ALIGNMENTS = {
      1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 4096, 8192,
  };

  for (const std::size_t al : ALIGNMENTS) {
    for (const std::size_t sz : {1uz, 37uz, 128uz, 3000uz}) {
      void* const p = rt::heap::alloc_aligned(al, sz);
      KREQUIRE(p != nullptr);
      KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % al, 0u);
      KEXPECT_GE(rt::heap::usable_size(p), sz);
      fill_pattern(p, sz, static_cast<std::uint8_t>(al));
      KEXPECT(check_pattern(p, sz, static_cast<std::uint8_t>(al)));
      rt::heap::free(p);
    }
  }

  for (const std::size_t bad : {0uz, 3uz, 24uz, 48uz, 4097uz}) {
    KEXPECT_EQ(rt::heap::alloc_aligned(bad, 64), nullptr);
  }
}

KTEST(Heap, calloc_zeroes_reused_slab_cached_large_and_fresh_large) {
  // Dirty a slab slot, free it, then calloc it back.
  void* const dirty_small = rt::heap::alloc(128);
  KREQUIRE(dirty_small != nullptr);
  ulib::memset(dirty_small, 0xA5, 128);
  rt::heap::free(dirty_small);

  void* const zero_small = rt::heap::calloc(16, 8);
  KREQUIRE(zero_small != nullptr);
  KEXPECT(all_bytes(zero_small, 128, 0));
  rt::heap::free(zero_small);

  // Dirty a cacheable large VMA (4 KiB), free it into LargeCache, then calloc it back.
  void* const dirty_med = rt::heap::alloc(4096);
  KREQUIRE(dirty_med != nullptr);
  ulib::memset(dirty_med, 0x5A, 4096);
  rt::heap::free(dirty_med);

  void* const zero_med = rt::heap::calloc(512, 8);
  KREQUIRE(zero_med != nullptr);
  KEXPECT(all_bytes(zero_med, 4096, 0));
  rt::heap::free(zero_med);

  // Fresh uncached large VMA (> 64 KiB).
  void* const zero_big = rt::heap::calloc(1024, 128);
  KREQUIRE(zero_big != nullptr);
  KEXPECT(all_bytes(zero_big, 131072, 0));
  rt::heap::free(zero_big);

  // Overflow returns nullptr.
  KEXPECT_EQ(rt::heap::calloc(std::size_t{1} << 40, std::size_t{1} << 40), nullptr);
}

KTEST(Heap, realloc_preserves_data_across_in_place_grow_and_shrink) {
  // nullptr behaves like alloc.
  void* p = rt::heap::realloc(nullptr, 40);
  KREQUIRE(p != nullptr);
  fill_pattern(p, 40, 0x11);

  // In-place within the same 48-byte class.
  void* const same = rt::heap::realloc(p, 48);
  KEXPECT_EQ(same, p);
  KEXPECT(check_pattern(same, 40, 0x11));

  // Grow slab -> larger slab.
  p = rt::heap::realloc(same, 512);
  KREQUIRE(p != nullptr);
  KEXPECT(check_pattern(p, 40, 0x11));
  fill_pattern(p, 512, 0x22);

  // Grow slab -> large.
  p = rt::heap::realloc(p, 16384);
  KREQUIRE(p != nullptr);
  KEXPECT(check_pattern(p, 512, 0x22));
  fill_pattern(p, 16384, 0x33);

  // Shrink large -> small slab.
  p = rt::heap::realloc(p, 64);
  KREQUIRE(p != nullptr);
  KEXPECT(check_pattern(p, 64, 0x33));

  // Size 0 frees and returns nullptr.
  KEXPECT_EQ(rt::heap::realloc(p, 0), nullptr);
}

KTEST(Heap, c_api_and_cpp_operators_work) {
  free(nullptr);
  KEXPECT_EQ(rt::heap::usable_size(nullptr), 0u);

  void* c_ptr = malloc(96);
  KREQUIRE(c_ptr != nullptr);
  c_ptr = realloc(c_ptr, 256);
  KREQUIRE(c_ptr != nullptr);
  free(c_ptr);

  void* a_ptr = aligned_alloc(256, 256);
  KREQUIRE(a_ptr != nullptr);
  KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(a_ptr) % 256, 0u);
  free(a_ptr);

  struct alignas(256) OverAligned {
    std::uint64_t a;
    std::uint64_t b;
  };

  auto* const obj = new OverAligned{0x1234, 0x5678};
  KREQUIRE(obj != nullptr);
  KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(obj) % 256, 0u);
  KEXPECT_EQ(obj->a, 0x1234u);
  KEXPECT_EQ(obj->b, 0x5678u);
  delete obj;

  auto* const arr = new (std::nothrow) std::uint32_t[64]{};
  KREQUIRE(arr != nullptr);
  for (std::size_t i = 0; i < 64; ++i) {
    KEXPECT_EQ(arr[i], 0u);
  }

  delete[] arr;
}

KTEST(Heap, abandoned_pages_are_remotely_freed_and_adopted) {
  constexpr std::size_t COUNT = 160;  // > 2 pages of 64-byte objects
  std::array<void*, COUNT> handed_off{};

  auto producer = rt::Thread::spawn(
      "heap-abandon",
      [](void* raw) noexcept {
        auto& out = *static_cast<std::array<void*, COUNT>*>(raw);
        for (std::size_t i = 0; i < out.size(); ++i) {
          out[i] = rt::heap::alloc(64);
          if (out[i] != nullptr) {
            fill_pattern(out[i], 64, static_cast<std::uint8_t>(i));
          }
        }
      },
      &handed_off);
  KREQUIRE_OK(producer);
  KEXPECT_OK(producer->join());

  // Producer exited with live objects, so its pages must be abandoned.
  KEXPECT_GT(rt::heap::stats().abandoned_pages, 0u);

  // Free all of them remotely from this thread.
  for (std::size_t i = 0; i < COUNT; ++i) {
    KREQUIRE(handed_off[i] != nullptr);
    KEXPECT(check_pattern(handed_off[i], 64, static_cast<std::uint8_t>(i)));
    rt::heap::free(handed_off[i]);
  }

  // Force adoption of abandoned 64-byte pages from a fresh thread.
  auto adopter = rt::Thread::spawn(
      "heap-adopt",
      [](void*) noexcept {
        std::array<void*, 64> tmp{};
        for (void*& p : tmp) {
          p = rt::heap::alloc(64);
        }
        for (void* p : tmp) {
          rt::heap::free(p);
        }
      },
      nullptr);

  KREQUIRE_OK(adopter);
  KEXPECT_OK(adopter->join());

  KEXPECT_EQ(rt::heap::stats().abandoned_pages, 0u);
  rt::heap::purge();
}

KTEST(Heap, live_producer_consumer_remote_frees) {
  constexpr std::size_t ROUNDS = 32;
  constexpr std::size_t BATCH = 64;

  struct Pipe {
    rt::Mutex mutex{};
    rt::CondVar cv{};
    std::array<void*, BATCH> batch{};
    bool full{false};
    bool done{false};
  } pipe{};

  auto consumer = rt::Thread::spawn(
      "heap-cons",
      [](void* raw) noexcept {
        auto& p = *static_cast<Pipe*>(raw);
        while (true) {
          std::array<void*, BATCH> local{};
          {
            rt::LockGuard guard{p.mutex};
            p.cv.wait(p.mutex, [&] { return p.full || p.done; });
            if (!p.full && p.done) {
              return;
            }

            local = p.batch;
            p.full = false;
            p.cv.notify_one();
          }

          for (std::size_t i = 0; i < BATCH; ++i) {
            KEXPECT(check_pattern(local[i], 96, static_cast<std::uint8_t>(i)));
            rt::heap::free(local[i]);
          }
        }
      },
      &pipe);
  KREQUIRE_OK(consumer);

  for (std::size_t r = 0; r < ROUNDS; ++r) {
    std::array<void*, BATCH> local{};
    for (std::size_t i = 0; i < BATCH; ++i) {
      local[i] = rt::heap::alloc(96);
      KREQUIRE(local[i] != nullptr);
      fill_pattern(local[i], 96, static_cast<std::uint8_t>(i));
    }

    rt::LockGuard guard{pipe.mutex};
    pipe.cv.wait(pipe.mutex, [&] { return !pipe.full; });
    pipe.batch = local;
    pipe.full = true;
    pipe.cv.notify_one();
  }

  {
    rt::LockGuard guard{pipe.mutex};
    pipe.cv.wait(pipe.mutex, [&] { return !pipe.full; });
    pipe.done = true;
    pipe.cv.notify_one();
  }

  KEXPECT_OK(consumer->join());
}

KTEST_ALL_CPUS(Heap, concurrent_mixed_allocations_across_cpus, cpu) {
  constexpr std::size_t SLOTS = 32;
  std::array<void*, SLOTS> ptrs{};
  std::array<std::size_t, SLOTS> sizes{};

  for (std::uint32_t round = 0; round < 24; ++round) {
    for (std::size_t i = 0; i < SLOTS; ++i) {
      const std::size_t sz = (i % 8 == 0) ? (4096 + (i * 64)) : ((i + 1) * 48);
      sizes[i] = sz;
      ptrs[i] = (i % 5 == 0) ? rt::heap::calloc(1, sz) : rt::heap::alloc(sz);
      KREQUIRE(ptrs[i] != nullptr);
      if (i % 5 == 0) {
        KEXPECT(all_bytes(ptrs[i], sz, 0));
      }

      const auto seed = static_cast<std::uint8_t>(round + i + cpu);
      fill_pattern(ptrs[i], sz, seed);
    }

    for (std::size_t i = 0; i < SLOTS; ++i) {
      const auto seed = static_cast<std::uint8_t>(round + i + cpu);

      KEXPECT(check_pattern(ptrs[i], sizes[i], seed));
      if (i % 4 == 0) {
        const std::size_t grown = sizes[i] + 256;
        ptrs[i] = rt::heap::realloc(ptrs[i], grown);
        KREQUIRE(ptrs[i] != nullptr);

        KEXPECT(check_pattern(ptrs[i], sizes[i], seed));
      }

      rt::heap::free(ptrs[i]);
    }
  }
}
}  // namespace user::testing