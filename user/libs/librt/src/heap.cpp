#include "rt/heap.hpp"

#include <string.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <linked_list.hpp>
#include <maths.hpp>
#include <new>

#include "rt/runtime.hpp"
#include "rt/sync.hpp"
#include "sys/syscalls.hpp"

namespace user::rt::heap {
namespace {
constexpr std::size_t PAGE_SIZE = 4096;

constexpr std::size_t SEGMENT_SIZE = 2 * 1024 * 1024;  // 2 MiB huge-page segment
constexpr std::size_t SEGMENT_PAGES = SEGMENT_SIZE / PAGE_SIZE;
constexpr std::size_t SEGMENT_USABLE_PAGES = SEGMENT_PAGES - 1;  // slice 0 is SegmentHeader
constexpr std::size_t BITMAP_WORDS = SEGMENT_PAGES / 64;

constexpr std::uint64_t PAGE_MAGIC = 0x4552454255535047ULL;   // "EREBUSPG"
constexpr std::uint64_t LARGE_MAGIC = 0x4552454255534C47ULL;  // "EREBUSLG"

// 22 size classes covering 16 B...1984 B (all 16-byte aligned; 2 * 1984 = 3968 = 4096 - 128).
constexpr std::array<std::uint16_t, 22> CLASS_SIZES = {
    16,  32,  48,  64,  80,  96,  112, 128, 160,  192,  224,
    256, 320, 384, 448, 512, 640, 768, 896, 1024, 1312, 1984,
};
constexpr std::size_t CLASS_COUNT = CLASS_SIZES.size();
constexpr std::size_t MAX_SLAB_SIZE = CLASS_SIZES.back();
constexpr std::size_t MAX_SLAB_ALIGN = 128;

// Cache recently freed power-of-two large mappings from 4 KiB to 64 KiB (5 buckets).
constexpr std::size_t LARGE_CACHE_BUCKETS = 5;
constexpr std::size_t LARGE_CACHE_MAX_BYTES = PAGE_SIZE << (LARGE_CACHE_BUCKETS - 1);  // 64 KiB
constexpr std::size_t LARGE_CACHE_PER_BUCKET = 4;

struct FreeNode {
  FreeNode* next;
};

struct SegmentHeader : ulib::SListNode<SegmentHeader> {
  std::uint16_t free_count{SEGMENT_USABLE_PAGES};
  std::array<std::uint64_t, BITMAP_WORDS> free_bitmap{};
};
static_assert(sizeof(SegmentHeader) <= PAGE_SIZE);

struct ThreadHeap;

struct alignas(64) PageHeader : ulib::SListNode<PageHeader> {
  std::uint64_t magic;
  FreeNode* local_free;
  // Kept on cache line 0 alongside local_free so local free() never touches remote_free's line.
  std::atomic<ThreadHeap*> owner;
  SegmentHeader* segment;  // null if backed by a standalone 4 KiB VMA
  std::uint16_t size_class;
  std::uint16_t slot_size;
  std::uint16_t capacity;
  std::uint16_t bumped;
  std::uint16_t used;
  std::uint16_t slice_index;

  alignas(64) std::atomic<FreeNode*> remote_free;

  PageHeader(std::uint64_t magic_val, std::uint16_t cls, std::uint16_t slot, std::uint16_t cap,
             std::uint16_t slice, ThreadHeap* owner_heap, SegmentHeader* seg) noexcept
      : magic(magic_val),
        local_free(nullptr),
        owner(owner_heap),
        segment(seg),
        size_class(cls),
        slot_size(slot),
        capacity(cap),
        bumped(0),
        used(0),
        slice_index(slice),
        remote_free(nullptr) {}
};
static_assert(sizeof(PageHeader) == 128);

struct alignas(64) LargeHeader {
  std::uint64_t magic;
  void* mapping_base;
  std::size_t mapping_bytes;
  std::size_t usable_bytes;
};
static_assert(sizeof(LargeHeader) == 64);

struct CachedMapping : ulib::SListNode<CachedMapping> {};

constexpr auto CLASS_LUT = []() consteval {
  std::array<std::uint8_t, (MAX_SLAB_SIZE >> 4)> lut{};
  std::size_t cls = 0;
  for (std::size_t i = 0; i < lut.size(); ++i) {
    const std::size_t sz = (i + 1) << 4;
    while (cls + 1 < CLASS_COUNT && CLASS_SIZES[cls] < sz) {
      ++cls;
    }
    lut[i] = static_cast<std::uint8_t>(cls);
  }
  return lut;
}();

struct ClassMeta {
  std::uint16_t slot_size;
  std::uint16_t max_offset;
  std::uint32_t inv_div16;
};

constexpr auto CLASS_META = []() consteval {
  std::array<ClassMeta, CLASS_COUNT> meta{};
  for (std::size_t i = 0; i < CLASS_COUNT; ++i) {
    const std::uint64_t slot = CLASS_SIZES[i];
    const std::uint16_t cap = static_cast<std::uint16_t>((PAGE_SIZE - sizeof(PageHeader)) / slot);
    const std::uint64_t d = slot >> 4;
    const std::uint32_t inv =
        d == 1 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(((std::uint64_t{1} << 32) + d - 1) / d);
    meta[i] = ClassMeta{
        .slot_size = static_cast<std::uint16_t>(slot),
        .max_offset = static_cast<std::uint16_t>(cap * slot),
        .inv_div16 = inv,
    };
  }
  return meta;
}();

constexpr auto CLASS_CAPACITIES = []() consteval {
  std::array<std::uint16_t, CLASS_COUNT> caps{};
  for (std::size_t i = 0; i < CLASS_COUNT; ++i) {
    caps[i] = static_cast<std::uint16_t>((PAGE_SIZE - sizeof(PageHeader)) / CLASS_SIZES[i]);
  }
  return caps;
}();

consteval bool verify_div_table() noexcept {
  for (std::size_t cls = 0; cls < CLASS_COUNT; ++cls) {
    const std::uint32_t d = CLASS_SIZES[cls] >> 4;
    const std::uint32_t c = CLASS_META[cls].inv_div16;
    const std::uint32_t max_q = (PAGE_SIZE - sizeof(PageHeader)) >> 4;
    for (std::uint32_t q = 0; q <= max_q; ++q) {
      const bool fast = d == 1 ? true : (static_cast<std::uint32_t>(q * c) < c);
      if (fast != ((q % d) == 0)) {
        return false;
      }
    }
  }
  return true;
}
static_assert(verify_div_table());

[[nodiscard, gnu::always_inline]] constexpr std::size_t class_index(std::size_t size) noexcept {
  return CLASS_LUT[(size - 1) >> 4];
}

std::atomic<std::size_t> g_active_pages{0};
std::atomic<std::size_t> g_abandoned_pages{0};
std::atomic<std::size_t> g_active_segments{0};
std::atomic<std::size_t> g_active_large{0};
std::atomic<std::size_t> g_cached_large{0};
std::atomic<std::size_t> g_mapped_bytes{0};

// 2MB Huge-Page Segment Pool
struct SegmentPool {
  Mutex lock{};
  ulib::SList<SegmentHeader> partial{};
  SegmentHeader* warm_empty{nullptr};

  struct RawPage {
    void* addr{nullptr};
    SegmentHeader* segment{nullptr};
    std::uint16_t slice_index{0};
  };

  [[nodiscard]] RawPage alloc_page() noexcept {
    {
      LockGuard guard{lock};
      if (partial.empty() && warm_empty != nullptr) {
        partial.push_front(*warm_empty);
        warm_empty = nullptr;
      }

      if (!partial.empty()) {
        return take_slice_locked(partial.front());
      }
    }

    // Try a 2MiB huge-page segment first for minimal overhead.
    auto seg_mem =
        sys::mem::allocate(SEGMENT_SIZE, sys::AccessFlags::ReadWrite, sys::PageSize::Size2M);
    if (seg_mem) {
      g_mapped_bytes.fetch_add(SEGMENT_SIZE, std::memory_order_relaxed);
      g_active_segments.fetch_add(1, std::memory_order_relaxed);

      auto* seg = new (*seg_mem) SegmentHeader{};
      seg->free_bitmap.fill(~0ul);
      seg->free_bitmap[0] &= ~1ul;  // Slice 0 holds SegmentHeader.

      LockGuard guard{lock};
      partial.push_front(*seg);
      return take_slice_locked(*seg);
    }

    // Fallback for tight memory quotas: standalone 4 KiB VMA.
    auto page = sys::mem::allocate(PAGE_SIZE, sys::AccessFlags::ReadWrite);
    if (page) {
      g_mapped_bytes.fetch_add(PAGE_SIZE, std::memory_order_relaxed);
      return RawPage{
          .addr = *page,
          .segment = nullptr,
          .slice_index = 0,
      };
    }

    return {};
  }

  void free_page(void* addr, SegmentHeader* seg, std::uint16_t slice_index) noexcept {
    if (seg == nullptr) {
      (void)sys::mem::unmap(addr);
      g_mapped_bytes.fetch_sub(PAGE_SIZE, std::memory_order_relaxed);
      return;
    }

    SegmentHeader* to_unmap = nullptr;
    {
      LockGuard guard{lock};
      const bool was_full = (seg->free_count == 0);
      seg->free_bitmap[slice_index / 64] |= (1ul << (slice_index % 64));
      ++seg->free_count;

      if (was_full) {
        partial.push_front(*seg);
      } else if (seg->free_count == SEGMENT_USABLE_PAGES) {
        (void)partial.remove(*seg);
        if (warm_empty == nullptr) {
          warm_empty = seg;
        } else {
          to_unmap = seg;
        }
      }
    }

    if (to_unmap != nullptr) {
      (void)sys::mem::unmap(to_unmap);
      g_mapped_bytes.fetch_sub(SEGMENT_SIZE, std::memory_order_relaxed);
      g_active_segments.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  void purge() noexcept {
    SegmentHeader* to_unmap;
    {
      LockGuard guard{lock};
      to_unmap = warm_empty;
      warm_empty = nullptr;
    }

    if (to_unmap != nullptr) {
      (void)sys::mem::unmap(to_unmap);
      g_mapped_bytes.fetch_sub(SEGMENT_SIZE, std::memory_order_relaxed);
      g_active_segments.fetch_sub(1, std::memory_order_relaxed);
    }
  }

 private:
  [[nodiscard]] RawPage take_slice_locked(SegmentHeader& seg) noexcept {
    for (std::size_t w = 0; w < BITMAP_WORDS; ++w) {
      std::uint64_t word = seg.free_bitmap[w];
      if (word != 0) {
        auto bit = static_cast<unsigned>(std::countr_zero(word));
        seg.free_bitmap[w] &= ~(1ul << bit);
        --seg.free_count;

        if (seg.free_count == 0) {
          partial.remove(seg);
        }

        const auto idx = static_cast<std::uint16_t>(w * 64 + bit);
        auto* base = reinterpret_cast<std::byte*>(&seg);
        return RawPage{
            .addr = base + idx * PAGE_SIZE,
            .segment = &seg,
            .slice_index = idx,
        };
      }
    }

    abort();
  }
};

SegmentPool g_segments{};

// Abandoned Page Bins (per size class)
struct AbandonedBin {
  Mutex lock{};
  ulib::SList<PageHeader> list{};

  void push(PageHeader* page) noexcept {
    LockGuard guard{lock};
    list.push_front(*page);
    g_abandoned_pages.fetch_add(1, std::memory_order_relaxed);
  }

  [[nodiscard]] PageHeader* try_pop() noexcept {
    LockGuard guard{lock};
    if (list.empty()) {
      return nullptr;
    }

    g_abandoned_pages.fetch_sub(1, std::memory_order_relaxed);
    return list.pop_front();
  }
};

std::array<AbandonedBin, CLASS_COUNT> g_abandoned{};

// Medium / Large VMA Cache (4 KiB ... 64 KiB)
struct LargeCache {
  Mutex lock{};
  std::array<ulib::SList<CachedMapping>, LARGE_CACHE_BUCKETS> buckets{};
  std::array<std::size_t, LARGE_CACHE_BUCKETS> counts{};

  [[nodiscard]] static std::size_t bucket_for(std::size_t bytes) noexcept {
    return ulib::maths::log2(bytes / PAGE_SIZE);
  }

  [[nodiscard]] void* try_pop(std::size_t bytes) noexcept {
    if (!ulib::maths::is_pow2(bytes) || bytes > LARGE_CACHE_MAX_BYTES) {
      return nullptr;
    }

    const std::size_t b = bucket_for(bytes);
    LockGuard guard{lock};
    if (buckets[b].empty()) {
      return nullptr;
    }

    --counts[b];
    g_cached_large.fetch_sub(1, std::memory_order_relaxed);
    return buckets[b].pop_front();
  }

  [[nodiscard]] bool try_push(void* base, std::size_t bytes) noexcept {
    if (!ulib::maths::is_pow2(bytes) || bytes > LARGE_CACHE_MAX_BYTES) {
      return false;
    }

    const std::size_t b = bucket_for(bytes);
    LockGuard guard{lock};
    if (counts[b] >= LARGE_CACHE_PER_BUCKET) {
      return false;
    }

    auto* node = new (base) CachedMapping{};
    buckets[b].push_front(*node);
    ++counts[b];
    g_cached_large.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  void purge() noexcept {
    std::array<ulib::SList<CachedMapping>, LARGE_CACHE_BUCKETS> detached{};
    {
      LockGuard guard{lock};
      for (std::size_t b = 0; b < LARGE_CACHE_BUCKETS; ++b) {
        buckets[b].swap(detached[b]);
        g_cached_large.fetch_sub(counts[b], std::memory_order_relaxed);
        counts[b] = 0;
      }
    }

    for (std::size_t b = 0; b < LARGE_CACHE_BUCKETS; ++b) {
      const std::size_t bytes = PAGE_SIZE << b;
      while (!detached[b].empty()) {
        CachedMapping* node = detached[b].pop_front();
        (void)sys::mem::unmap(node);
        g_mapped_bytes.fetch_sub(bytes, std::memory_order_relaxed);
      }
    }
  }
};

LargeCache g_large_cache{};

// Thread-Local Heap
struct ThreadHeap {
  std::array<PageHeader*, CLASS_COUNT> active{};
  std::array<ulib::SList<PageHeader>, CLASS_COUNT> pages{};

  static void collect_remote(PageHeader* page) noexcept {
    if (page->remote_free.load(std::memory_order_relaxed) == nullptr) [[likely]] {
      return;
    }

    FreeNode* list = page->remote_free.exchange(nullptr, std::memory_order_acquire);
    while (list != nullptr) {
      FreeNode* next = list->next;
      list->next = page->local_free;
      page->local_free = list;
      --page->used;
      list = next;
    }
  }

  [[nodiscard]] static void* pop_from_page(PageHeader* page) noexcept {
    FreeNode* node = page->local_free;
    if (node != nullptr) [[likely]] {
      page->local_free = node->next;
      ++page->used;
      return node;
    }

    if (page->bumped < page->capacity) [[likely]] {
      auto* base = reinterpret_cast<std::byte*>(page);
      void* slot = base + sizeof(PageHeader) + std::size_t{page->bumped} * page->slot_size;
      ++page->bumped;
      ++page->used;
      return slot;
    }

    return nullptr;
  }

  [[gnu::noinline]] void retire_page(PageHeader* page) noexcept {
    const std::size_t cls = page->size_class;
    if (page->is_linked()) {
      (void)pages[cls].remove(*page);
    }

    if (active[cls] == page) {
      active[cls] = pages[cls].empty() ? nullptr : &pages[cls].front();
    }

    SegmentHeader* seg = page->segment;
    const std::uint16_t slice = page->slice_index;
    page->magic = 0;
    page->owner.store(nullptr, std::memory_order_relaxed);
    g_active_pages.fetch_sub(1, std::memory_order_relaxed);
    g_segments.free_page(page, seg, slice);
  }

  void reclaim_empty() noexcept {
    for (std::size_t cls = 0; cls < CLASS_COUNT; ++cls) {
      auto it = pages[cls].begin();
      while (it != pages[cls].end()) {
        PageHeader* cur = &*it++;
        collect_remote(cur);
        if (cur->used == 0) {
          retire_page(cur);
        }
      }
    }
  }

  [[nodiscard, gnu::cold, gnu::noinline]] void* alloc_slow(std::size_t cls) noexcept {
    // Reclaim remote frees across existing pages of this class.
    auto it = pages[cls].begin();
    while (it != pages[cls].end()) {
      PageHeader* cur = &*it++;
      collect_remote(cur);

      if (cur->used == 0 && &pages[cls].front() != cur) {
        retire_page(cur);
      } else if (void* ptr = pop_from_page(cur); ptr != nullptr) {
        active[cls] = cur;
        return ptr;
      }
    }

    // Adopt an abandoned page from an exited thread if one exists.
    while (PageHeader* adopted = g_abandoned[cls].try_pop()) {
      adopted->owner.store(this, std::memory_order_release);
      pages[cls].push_front(*adopted);
      collect_remote(adopted);

      if (adopted->used == 0) {
        retire_page(adopted);
        continue;
      }

      void* ptr = pop_from_page(adopted);
      if (ptr != nullptr) {
        active[cls] = adopted;
        return ptr;
      }
    }

    // Allocate a fresh 4KiB page from the 2MiB segment pool
    const auto raw = g_segments.alloc_page();
    if (raw.addr == nullptr) [[unlikely]] {
      return nullptr;
    }

    const std::uint16_t slot_size = CLASS_SIZES[cls];
    const std::uint16_t cap = CLASS_CAPACITIES[cls];

    auto* page = new (raw.addr)
        PageHeader(PAGE_MAGIC, cls, slot_size, cap, raw.slice_index, this, raw.segment);

    g_active_pages.fetch_add(1, std::memory_order_relaxed);
    pages[cls].push_front(*page);
    active[cls] = page;
    return pop_from_page(page);
  }

  void abandon_all() noexcept {
    for (std::size_t cls = 0; cls < CLASS_COUNT; ++cls) {
      active[cls] = nullptr;

      while (!pages[cls].empty()) {
        PageHeader* page = pages[cls].pop_front();
        collect_remote(page);
        if (page->used == 0) {
          retire_page(page);
          continue;
        }

        page->owner.store(nullptr, std::memory_order_release);
        g_abandoned[cls].push(page);
      }
    }
  }
};

thread_local ThreadHeap t_heap{};

[[nodiscard, gnu::cold, gnu::noinline]] void* alloc_large(std::size_t size, std::size_t alignment,
                                                          bool zeroed) noexcept {
  std::size_t eff_align = std::max(alignment, alignof(LargeHeader));
  std::size_t overhead = sizeof(LargeHeader) + (eff_align - 1);

  const auto needed = ulib::maths::checked_add(size, overhead);
  if (!needed) [[unlikely]] {
    return nullptr;
  }

  auto raw_bytes = ulib::maths::align_up_checked(*needed, PAGE_SIZE);
  if (!raw_bytes) [[unlikely]] {
    return nullptr;
  }

  std::size_t mapping_bytes =
      *raw_bytes <= LARGE_CACHE_MAX_BYTES ? ulib::maths::next_pow2(*raw_bytes) : *raw_bytes;

  void* base_ptr = g_large_cache.try_pop(mapping_bytes);
  bool from_cache = (base_ptr != nullptr);
  if (!from_cache) {
    auto mapped = sys::mem::allocate(mapping_bytes, sys::AccessFlags::ReadWrite);
    if (!mapped) [[unlikely]] {
      return nullptr;
    }

    base_ptr = *mapped;
    g_mapped_bytes.fetch_add(mapping_bytes, std::memory_order_relaxed);
  }

  g_active_large.fetch_add(1, std::memory_order_relaxed);

  const auto base = reinterpret_cast<std::uintptr_t>(base_ptr);
  const std::uintptr_t payload = ulib::maths::align_up(base + sizeof(LargeHeader), eff_align);

  // Clear offset 0 when alignment >= sizeof(PageHeader) places LargeHeader away from the page start
  // so stale data there can never match PAGE_MAGIC.
  if (payload - base >= sizeof(PageHeader)) {
    *reinterpret_cast<std::uint64_t*>(base) = 0;
  }

  const std::size_t usable = (base + mapping_bytes) - payload;

  auto* hdr = reinterpret_cast<LargeHeader*>(payload - sizeof(LargeHeader));
  new (hdr) LargeHeader{
      .magic = LARGE_MAGIC,
      .mapping_base = base_ptr,
      .mapping_bytes = mapping_bytes,
      .usable_bytes = usable,
  };

  auto* result = reinterpret_cast<void*>(payload);
  if (zeroed && from_cache) {
    ulib::memset(result, 0, size);
  }

  return result;
}

[[nodiscard, gnu::always_inline]] PageHeader* find_page_header(const void* ptr) noexcept {
  const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
  const std::size_t page_off = addr & (PAGE_SIZE - 1);
  if (page_off < sizeof(PageHeader) || (addr & 15u) != 0) [[unlikely]] {
    return nullptr;
  }

  auto* page = reinterpret_cast<PageHeader*>(addr & ~(PAGE_SIZE - 1));
  const std::uint16_t cls = page->size_class;
  if (page->magic != PAGE_MAGIC || cls >= CLASS_COUNT) [[unlikely]] {
    return nullptr;
  }

  const ClassMeta meta = CLASS_META[cls];
  const std::size_t slot_off = page_off - sizeof(PageHeader);
  if (page->slot_size != meta.slot_size || slot_off >= meta.max_offset) [[unlikely]] {
    return nullptr;
  }

  if (cls != 0) {
    const auto q = static_cast<std::uint32_t>(slot_off >> 4);
    if (static_cast<std::uint32_t>(q * meta.inv_div16) >= meta.inv_div16) [[unlikely]] {
      return nullptr;
    }
  }

  return page;
}

[[nodiscard]] LargeHeader* find_large_header(const void* ptr) noexcept {
  const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
  if (addr < sizeof(LargeHeader)) {
    return nullptr;
  }

  auto* hdr = reinterpret_cast<LargeHeader*>(addr - sizeof(LargeHeader));
  if (hdr->magic != LARGE_MAGIC) {
    return nullptr;
  }

  const auto base = reinterpret_cast<std::uintptr_t>(hdr->mapping_base);
  if (hdr->mapping_base == nullptr || hdr->mapping_bytes < PAGE_SIZE ||
      addr < base + sizeof(LargeHeader) || addr >= base + hdr->mapping_bytes) {
    return nullptr;
  }

  return hdr;
}
[[gnu::noinline]] void free_remote(PageHeader* page, FreeNode* node) noexcept {
  FreeNode* head = page->remote_free.load(std::memory_order_relaxed);
  do {
    node->next = head;
  } while (!page->remote_free.compare_exchange_weak(head, node, std::memory_order_release,
                                                    std::memory_order_relaxed));
}

[[gnu::cold, gnu::noinline]] void free_large(void* ptr) noexcept {
  LargeHeader* hdr = find_large_header(ptr);
  if (hdr == nullptr) [[unlikely]] {
    abort();
  }

  void* base = hdr->mapping_base;
  const std::size_t bytes = hdr->mapping_bytes;
  hdr->magic = 0;
  g_active_large.fetch_sub(1, std::memory_order_relaxed);

  if (!g_large_cache.try_push(base, bytes)) {
    (void)sys::mem::unmap(base);
    g_mapped_bytes.fetch_sub(bytes, std::memory_order_relaxed);
  }
}
}  // namespace

void* alloc(std::size_t raw_size) noexcept {
  const std::size_t size = raw_size == 0 ? 1 : raw_size;
  if (size > MAX_SLAB_SIZE) [[unlikely]] {
    return alloc_large(size, alignof(std::max_align_t), false);
  }

  const std::size_t cls = class_index(size);
  PageHeader* page = t_heap.active[cls];
  if (page != nullptr) [[likely]] {
    void* ptr = ThreadHeap::pop_from_page(page);
    if (ptr != nullptr) [[likely]] {
      return ptr;
    }
  }

  return t_heap.alloc_slow(cls);
}

void* alloc_aligned(std::size_t alignment, std::size_t raw_size) noexcept {
  if (!ulib::maths::is_pow2(alignment)) [[unlikely]] {
    return nullptr;
  }

  std::size_t size = raw_size == 0 ? 1 : raw_size;
  if (alignment <= MAX_SLAB_ALIGN && size <= MAX_SLAB_SIZE) {
    std::size_t aligned_size = alignment <= 16 ? size : ulib::maths::align_up(size, alignment);
    if (aligned_size <= MAX_SLAB_SIZE &&
        (CLASS_SIZES[class_index(aligned_size)] & (alignment - 1)) == 0) {
      return alloc(aligned_size);
    }
  }

  return alloc_large(size, alignment, false);
}

void* calloc(std::size_t count, std::size_t size) noexcept {
  const auto total = ulib::maths::checked_mul(count, size);
  if (!total) [[unlikely]] {
    return nullptr;
  }

  if (*total > MAX_SLAB_SIZE) {
    return alloc_large(*total, alignof(std::max_align_t), true);
  }

  void* ptr = alloc(*total);
  if (ptr != nullptr) [[likely]] {
    ulib::memset(ptr, 0, *total);
  }

  return ptr;
}

void free(void* ptr) noexcept {
  if (ptr == nullptr) [[unlikely]] {
    return;
  }

  if (PageHeader* page = find_page_header(ptr); page != nullptr) [[likely]] {
    auto* node = static_cast<FreeNode*>(ptr);

    // Fast path: local thread owns this page.
    if (page->owner.load(std::memory_order_relaxed) == &t_heap) [[likely]] {
      if (page->used == 0) [[unlikely]] {
        abort();
      }

      node->next = page->local_free;
      page->local_free = node;
      --page->used;

      if (page->used == 0 && t_heap.active[page->size_class] != page) [[unlikely]] {
        t_heap.retire_page(page);
      }

      return;
    }

    free_remote(page, node);
    return;
  }

  free_large(ptr);
}

std::size_t usable_size(const void* ptr) noexcept {
  if (ptr == nullptr) {
    return 0;
  }

  const PageHeader* page = find_page_header(ptr);
  if (page != nullptr) {
    return page->slot_size;
  }

  const LargeHeader* hdr = find_large_header(ptr);
  if (hdr != nullptr) {
    return hdr->usable_bytes;
  }

  return 0;
}

void* realloc(void* ptr, std::size_t new_size) noexcept {
  if (ptr == nullptr) {
    return alloc(new_size);
  }

  if (new_size == 0) {
    free(ptr);
    return nullptr;
  }

  const std::size_t old_usable = usable_size(ptr);
  if (old_usable == 0) [[unlikely]] {
    abort();
  }

  if (new_size <= old_usable && (old_usable <= MAX_SLAB_SIZE || new_size >= old_usable / 2)) {
    return ptr;
  }

  void* next = alloc(new_size);
  if (next == nullptr) [[unlikely]] {
    return nullptr;
  }

  ulib::memcpy(next, ptr, std::min(old_usable, new_size));
  free(ptr);
  return next;
}

void on_thread_exit() noexcept { t_heap.abandon_all(); }

void purge() noexcept {
  t_heap.reclaim_empty();

  // Drain abandoned pages whose objects were all freed remotely without starving other threads
  // by only stealing the currently queued snapshot.
  for (std::size_t cls = 0; cls < CLASS_COUNT; ++cls) {
    ulib::SList<PageHeader> keep{};
    while (PageHeader* page = g_abandoned[cls].try_pop()) {
      ThreadHeap::collect_remote(page);
      if (page->used == 0) {
        SegmentHeader* seg = page->segment;
        const std::uint16_t slice = page->slice_index;
        page->magic = 0;
        g_active_pages.fetch_sub(1, std::memory_order_relaxed);
        g_segments.free_page(page, seg, slice);
      } else {
        keep.push_front(*page);
      }
    }

    while (!keep.empty()) {
      g_abandoned[cls].push(keep.pop_front());
    }
  }

  g_large_cache.purge();
  g_segments.purge();
}

Stats stats() noexcept {
  return Stats{
      .active_pages = g_active_pages.load(std::memory_order_relaxed),
      .abandoned_pages = g_abandoned_pages.load(std::memory_order_relaxed),
      .active_segments = g_active_segments.load(std::memory_order_relaxed),
      .active_large = g_active_large.load(std::memory_order_relaxed),
      .cached_large = g_cached_large.load(std::memory_order_relaxed),
      .mapped_bytes = g_mapped_bytes.load(std::memory_order_relaxed),
  };
}
}  // namespace user::rt::heap

extern "C" {
void* malloc(std::size_t size) noexcept { return user::rt::heap::alloc(size); }
void* calloc(std::size_t count, std::size_t size) noexcept {
  return user::rt::heap::calloc(count, size);
}

void* realloc(void* ptr, const std::size_t new_size) noexcept {
  return user::rt::heap::realloc(ptr, new_size);
}

void* aligned_alloc(const std::size_t alignment, const std::size_t size) noexcept {
  return user::rt::heap::alloc_aligned(alignment, size);
}

void free(void* ptr) noexcept { user::rt::heap::free(ptr); }
}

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