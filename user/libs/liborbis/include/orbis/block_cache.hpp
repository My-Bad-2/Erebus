#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <utility>

#include "containers/allocator.hpp"
#include "containers/hashmap.hpp"
#include "containers/lock_policy.hpp"
#include "math/maths.hpp"
#include "orbis/concepts.hpp"
#include "orbis/format.hpp"

namespace orbis {
inline constexpr std::size_t DEFAULT_BLOCK_CACHE_PAGES = 64;

template <PageCacheBackend Cache>
class AlignedPage {
  Cache* m_cache{nullptr};
  std::byte* m_ptr{nullptr};
  std::size_t m_size{0};

 public:
  AlignedPage() noexcept = default;

  explicit AlignedPage(Cache& cache, std::size_t size = BLOCK_SIZE) noexcept
      : m_cache{&cache}, m_ptr{cache.alloc_aligned(size)}, m_size{m_ptr != nullptr ? size : 0} {}

  AlignedPage(const AlignedPage&) = delete;
  AlignedPage& operator=(const AlignedPage&) = delete;

  AlignedPage(AlignedPage&& other) noexcept
      : m_cache{std::exchange(other.m_cache, nullptr)},
        m_ptr{std::exchange(other.m_ptr, nullptr)},
        m_size{std::exchange(other.m_size, 0)} {}

  AlignedPage& operator=(AlignedPage&& other) noexcept {
    if (this != &other) {
      reset();
      m_cache = std::exchange(other.m_cache, nullptr);
      m_ptr = std::exchange(other.m_ptr, nullptr);
      m_size = std::exchange(other.m_size, 0);
    }

    return *this;
  }

  ~AlignedPage() noexcept { reset(); }

  void reset() noexcept {
    if (m_ptr != nullptr && m_cache != nullptr) {
      m_cache->free_aligned(m_ptr, m_size);
    }

    m_cache = nullptr;
    m_ptr = nullptr;
    m_size = 0;
  }

  [[nodiscard]] bool valid() const noexcept { return m_ptr != nullptr; }
  [[nodiscard]] std::byte* data() noexcept { return m_ptr; }
  [[nodiscard]] const std::byte* data() const noexcept { return m_ptr; }
  [[nodiscard]] std::size_t size() const noexcept { return m_size; }

  [[nodiscard]] std::span<std::byte> span() noexcept { return {m_ptr, m_size}; }
  [[nodiscard]] std::span<const std::byte> span() const noexcept { return {m_ptr, m_size}; }

  [[nodiscard]] std::span<std::byte, BLOCK_SIZE> block_span() noexcept {
    return std::span<std::byte, BLOCK_SIZE>{m_ptr, BLOCK_SIZE};
  }

  [[nodiscard]] std::span<const std::byte, BLOCK_SIZE> block_span() const noexcept {
    return std::span<const std::byte, BLOCK_SIZE>{m_ptr, BLOCK_SIZE};
  }

  void zero() noexcept {
    if (m_ptr != nullptr) {
      std::memset(m_ptr, 0, m_size);
    }
  }
};

template <PageCacheBackend Cache>
class PageCacheAllocator {
  Cache* m_cache{nullptr};

 public:
  constexpr PageCacheAllocator() noexcept = default;
  constexpr explicit PageCacheAllocator(Cache& cache) noexcept : m_cache{&cache} {}

  [[nodiscard]] void* allocate(std::size_t bytes, std::size_t alignment) noexcept {
    const std::size_t max_align =
        (bytes >= BLOCK_SIZE) ? BLOCK_SIZE : std::hardware_destructive_interference_size;
    if (m_cache == nullptr || bytes == 0 || alignment > max_align) [[unlikely]] {
      return nullptr;
    }

    return m_cache->alloc_aligned(bytes);
  }

  void deallocate(void* ptr, std::size_t bytes, std::size_t) noexcept {
    if (ptr != nullptr && m_cache != nullptr) {
      m_cache->free_aligned(static_cast<std::byte*>(ptr), bytes);
    }
  }
};

struct BlockCacheStats {
  std::uint64_t hits{0};
  std::uint64_t misses{0};
  std::uint64_t evictions{0};
  std::uint64_t dirty_flushes{0};
  std::uint64_t invalidations{0};
  std::size_t cached_pages{0};
  std::size_t dirty_pages{0};
  std::size_t capacity{0};
};

// Bounded LRU 4 KiB write-back block cache keyed by physical block LBA.
// Dirty entries carry an optional transaction ID so aborted transactions drop
// their uncommitted blocks without polluting media or subsequent reads.
template <BlockTransport Dev, PageCacheBackend Cache>
class BlockCache {
  struct Slot {
    std::uint64_t lba{0};
    std::uint64_t tx_id{0};
    AlignedPage<Cache> page{};
    std::uint32_t pin_count{0};
    bool occupied{false};
    bool dirty{false};
    std::int32_t lru_prev{-1};
    std::int32_t lru_next{-1};
    std::int32_t free_next{-1};
  };

  using IndexMap =
      ulib::FastHashMap<std::uint64_t, Slot, 1, PageCacheAllocator<Cache>, ulib::NoLock>;

  Dev& m_dev;
  Cache& m_cache;
  IndexMap m_index;
  Slot* m_slots{nullptr};
  std::size_t m_capacity{DEFAULT_BLOCK_CACHE_PAGES};
  std::size_t m_cached_pages{0};
  std::size_t m_dirty_pages{0};
  std::int32_t m_lru_head{-1};
  std::int32_t m_lru_tail{-1};
  std::int32_t m_free_head{-1};
  std::uint64_t m_active_tx_id{0};
  std::uint64_t m_next_tx_id{1};
  std::uint64_t m_hits{0};
  std::uint64_t m_misses{0};
  std::uint64_t m_evictions{0};
  std::uint64_t m_dirty_flushes{0};
  std::uint64_t m_invalidations{0};

  [[nodiscard]] Result<std::uint32_t> sectors_per_block() const noexcept {
    const std::uint32_t sec_sz = m_dev.sector_size();
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    return BLOCK_SIZE / sec_sz;
  }

  [[nodiscard]] Result<std::uint64_t> block_to_sector(std::uint64_t lba,
                                                      std::uint32_t spb) const noexcept {
    const auto sec_lba = ulib::maths::checked_mul(lba, std::uint64_t{spb});
    const auto sec_end =
        sec_lba ? ulib::maths::checked_add(*sec_lba, std::uint64_t{spb}) : std::nullopt;
    if (!sec_end || *sec_end > m_dev.total_sectors()) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return *sec_lba;
  }

  [[nodiscard]] bool ensure_slots() noexcept {
    if (m_slots != nullptr) [[likely]] {
      return true;
    }

    const std::size_t bytes = m_capacity * sizeof(Slot);
    std::byte* raw = m_cache.alloc_aligned(bytes);
    if (raw == nullptr) [[unlikely]] {
      return false;
    }

    m_slots = reinterpret_cast<Slot*>(raw);
    for (std::size_t i = 0; i < m_capacity; ++i) {
      std::construct_at(&m_slots[i]);
      m_slots[i].free_next = (i + 1 < m_capacity) ? static_cast<std::int32_t>(i + 1) : -1;
    }

    m_free_head = 0;
    return true;
  }

  [[nodiscard]] std::int32_t slot_index(const Slot* slot) const noexcept {
    return static_cast<std::int32_t>(slot - m_slots);
  }

  void lru_remove(std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    if (s.lru_prev != -1) {
      m_slots[s.lru_prev].lru_next = s.lru_next;
    } else if (m_lru_head == idx) {
      m_lru_head = s.lru_next;
    }

    if (s.lru_next != -1) {
      m_slots[s.lru_next].lru_prev = s.lru_prev;
    } else if (m_lru_tail == idx) {
      m_lru_tail = s.lru_prev;
    }

    s.lru_prev = -1;
    s.lru_next = -1;
  }

  void lru_push_front(std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    s.lru_prev = -1;
    s.lru_next = m_lru_head;
    if (m_lru_head != -1) {
      m_slots[m_lru_head].lru_prev = idx;
    } else {
      m_lru_tail = idx;
    }

    m_lru_head = idx;
  }

  void lru_touch(std::int32_t idx) noexcept {
    if (m_lru_head == idx) {
      return;
    }

    lru_remove(idx);
    lru_push_front(idx);
  }

  void push_free(std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    s.occupied = false;
    s.dirty = false;
    s.tx_id = 0;
    s.lba = 0;
    s.pin_count = 0;
    s.free_next = m_free_head;
    m_free_head = idx;
  }

  [[nodiscard]] Result<void> flush_slot(std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    if (!s.occupied || !s.dirty) {
      return {};
    }

    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto sec_lba = block_to_sector(s.lba, *spb);
    if (!sec_lba) [[unlikely]] {
      return std::unexpected(sec_lba.error());
    }

    auto r = m_dev.write_sectors(*sec_lba, *spb, s.page.span().first(BLOCK_SIZE), false);
    if (!r) {
      return r;
    }

    s.dirty = false;
    s.tx_id = 0;
    --m_dirty_pages;
    ++m_dirty_flushes;
    return {};
  }

  void detach_slot(std::int32_t idx, bool release_page) noexcept {
    Slot& s = m_slots[idx];
    (void)m_index.erase(s.lba);
    lru_remove(idx);
    if (s.dirty) {
      --m_dirty_pages;
    }

    --m_cached_pages;
    if (release_page) {
      s.page.reset();
    }

    push_free(idx);
  }

  [[nodiscard]] Result<std::int32_t> acquire_slot() noexcept {
    if (m_free_head != -1) {
      const std::int32_t idx = m_free_head;
      m_free_head = m_slots[idx].free_next;
      m_slots[idx].free_next = -1;
      return idx;
    }

    std::int32_t victim = m_lru_tail;
    while (victim != -1 && m_slots[victim].pin_count != 0) {
      victim = m_slots[victim].lru_prev;
    }

    if (victim == -1) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (m_slots[victim].dirty) {
      if (auto r = flush_slot(victim); !r) {
        return std::unexpected(r.error());
      }
    }

    (void)m_index.erase(m_slots[victim].lba);
    lru_remove(victim);
    --m_cached_pages;
    ++m_evictions;
    m_slots[victim].occupied = false;
    m_slots[victim].dirty = false;
    m_slots[victim].tx_id = 0;
    m_slots[victim].lba = 0;
    m_slots[victim].pin_count = 0;
    return victim;
  }

  void unpin(std::int32_t idx) noexcept {
    if (m_slots != nullptr && idx >= 0 && static_cast<std::size_t>(idx) < m_capacity &&
        m_slots[idx].pin_count > 0) {
      --m_slots[idx].pin_count;
    }
  }

 public:
  class PinnedPage {
    BlockCache* m_owner{nullptr};
    std::int32_t m_idx{-1};

    friend class BlockCache;

    PinnedPage(BlockCache& owner, std::int32_t idx) noexcept : m_owner{&owner}, m_idx{idx} {}

   public:
    PinnedPage() noexcept = default;
    PinnedPage(const PinnedPage&) = delete;
    PinnedPage& operator=(const PinnedPage&) = delete;

    PinnedPage(PinnedPage&& other) noexcept
        : m_owner{std::exchange(other.m_owner, nullptr)}, m_idx{std::exchange(other.m_idx, -1)} {}

    PinnedPage& operator=(PinnedPage&& other) noexcept {
      if (this != &other) {
        reset();
        m_owner = std::exchange(other.m_owner, nullptr);
        m_idx = std::exchange(other.m_idx, -1);
      }

      return *this;
    }

    ~PinnedPage() noexcept { reset(); }

    void reset() noexcept {
      if (m_owner != nullptr && m_idx >= 0) {
        m_owner->unpin(m_idx);
      }

      m_owner = nullptr;
      m_idx = -1;
    }

    [[nodiscard]] bool valid() const noexcept { return m_owner != nullptr && m_idx >= 0; }
    [[nodiscard]] const std::byte* data() const noexcept {
      return m_owner->m_slots[m_idx].page.data();
    }

    [[nodiscard]] std::span<const std::byte> span() const noexcept {
      return m_owner->m_slots[m_idx].page.span().first(BLOCK_SIZE);
    }

    [[nodiscard]] std::span<const std::byte, BLOCK_SIZE> block_span() const noexcept {
      return m_owner->m_slots[m_idx].page.block_span();
    }
  };

  BlockCache(Dev& dev, Cache& cache, std::size_t capacity = DEFAULT_BLOCK_CACHE_PAGES) noexcept
      : m_dev{dev},
        m_cache{cache},
        m_index{PageCacheAllocator<Cache>{cache}},
        m_capacity{std::max<std::size_t>(capacity, 2)} {}

  BlockCache(const BlockCache&) = delete;
  BlockCache& operator=(const BlockCache&) = delete;

  ~BlockCache() noexcept {
    if (m_slots != nullptr) {
      std::destroy_n(m_slots, m_capacity);
      m_cache.free_aligned(reinterpret_cast<std::byte*>(m_slots), m_capacity * sizeof(Slot));
      m_slots = nullptr;
    }
  }

  [[nodiscard]] Result<PinnedPage> get_or_read(std::uint64_t lba) noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto sec_lba = block_to_sector(lba, *spb);
    if (!sec_lba) [[unlikely]] {
      return std::unexpected(sec_lba.error());
    }

    if (!ensure_slots()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (Slot* hit = m_index.lookup(lba); hit != nullptr) {
      const std::int32_t idx = slot_index(hit);
      ++m_hits;
      lru_touch(idx);
      ++hit->pin_count;
      return PinnedPage{*this, idx};
    }

    ++m_misses;
    auto idx = acquire_slot();
    if (!idx) {
      return std::unexpected(idx.error());
    }

    Slot& s = m_slots[*idx];
    if (!s.page.valid()) {
      s.page = AlignedPage<Cache>{m_cache, BLOCK_SIZE};
      if (!s.page.valid()) {
        push_free(*idx);
        return std::unexpected(FsError::OutOfMemory);
      }
    }

    if (auto r = m_dev.read_sectors(*sec_lba, *spb, s.page.span().first(BLOCK_SIZE)); !r) {
      push_free(*idx);
      return std::unexpected(r.error());
    }

    if (!m_index.insert(lba, &s)) {
      push_free(*idx);
      return std::unexpected(FsError::OutOfMemory);
    }

    s.lba = lba;
    s.tx_id = 0;
    s.occupied = true;
    s.dirty = false;
    s.pin_count = 1;
    ++m_cached_pages;
    lru_push_front(*idx);
    return PinnedPage{*this, *idx};
  }

  [[nodiscard]] Result<void> read_direct(std::uint64_t lba, std::span<std::byte> out) noexcept {
    if (out.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto sec_lba = block_to_sector(lba, *spb);
    if (!sec_lba) [[unlikely]] {
      return std::unexpected(sec_lba.error());
    }

    return m_dev.read_sectors(*sec_lba, *spb, out.first(BLOCK_SIZE));
  }

  [[nodiscard]] Result<void> write_block(std::uint64_t lba, std::span<const std::byte> in,
                                         bool fua = false) noexcept {
    if (in.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto sec_lba = block_to_sector(lba, *spb);
    if (!sec_lba) [[unlikely]] {
      return std::unexpected(sec_lba.error());
    }

    if (fua) {
      if (auto r = m_dev.write_sectors(*sec_lba, *spb, in.first(BLOCK_SIZE), true); !r) {
        return r;
      }

      if (m_slots != nullptr) {
        if (Slot* hit = m_index.lookup(lba); hit != nullptr) {
          std::memcpy(hit->page.data(), in.data(), BLOCK_SIZE);
          if (hit->dirty) {
            hit->dirty = false;
            hit->tx_id = 0;
            --m_dirty_pages;
          }

          lru_touch(slot_index(hit));
        }
      }

      return {};
    }

    if (!ensure_slots()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    if (Slot* hit = m_index.lookup(lba); hit != nullptr) {
      std::memcpy(hit->page.data(), in.data(), BLOCK_SIZE);
      if (!hit->dirty) {
        hit->dirty = true;
        hit->tx_id = m_active_tx_id;
        ++m_dirty_pages;
      }

      lru_touch(slot_index(hit));
      return {};
    }

    auto idx = acquire_slot();
    if (!idx) {
      return std::unexpected(idx.error());
    }

    Slot& s = m_slots[*idx];
    if (!s.page.valid()) {
      s.page = AlignedPage<Cache>{m_cache, BLOCK_SIZE};
      if (!s.page.valid()) {
        push_free(*idx);
        return std::unexpected(FsError::OutOfMemory);
      }
    }

    std::memcpy(s.page.data(), in.data(), BLOCK_SIZE);
    if (!m_index.insert(lba, &s)) {
      push_free(*idx);
      return std::unexpected(FsError::OutOfMemory);
    }

    s.lba = lba;
    s.tx_id = m_active_tx_id;
    s.occupied = true;
    s.dirty = true;
    s.pin_count = 0;
    ++m_cached_pages;
    ++m_dirty_pages;
    lru_push_front(*idx);
    return {};
  }

  [[nodiscard]] Result<void> flush_dirty() noexcept {
    if (m_slots == nullptr || m_dirty_pages == 0) {
      return {};
    }

    std::int32_t idx = m_lru_tail;
    while (idx != -1) {
      const std::int32_t prev = m_slots[idx].lru_prev;
      if (m_slots[idx].occupied && m_slots[idx].dirty) {
        if (auto r = flush_slot(idx); !r) {
          return r;
        }
      }

      idx = prev;
    }

    return {};
  }

  [[nodiscard]] std::uint64_t begin_tx() noexcept {
    const std::uint64_t id = m_next_tx_id++;
    if (m_next_tx_id == 0) {
      m_next_tx_id = 1;
    }

    m_active_tx_id = id;
    return id;
  }

  void commit_tx(std::uint64_t tx_id) noexcept {
    if (tx_id == 0) {
      return;
    }

    if (m_slots != nullptr && m_dirty_pages > 0) {
      std::int32_t idx = m_lru_head;
      while (idx != -1) {
        Slot& s = m_slots[idx];
        if (s.occupied && s.dirty && s.tx_id == tx_id) {
          s.tx_id = 0;
        }

        idx = s.lru_next;
      }
    }

    if (m_active_tx_id == tx_id) {
      m_active_tx_id = 0;
    }
  }

  void abort_tx(std::uint64_t tx_id) noexcept {
    if (tx_id == 0) {
      return;
    }

    if (m_slots != nullptr && m_dirty_pages > 0) {
      std::int32_t idx = m_lru_head;
      while (idx != -1) {
        const std::int32_t next = m_slots[idx].lru_next;
        Slot& s = m_slots[idx];
        if (s.occupied && s.dirty && s.tx_id == tx_id && s.pin_count == 0) {
          detach_slot(idx, false);
        }

        idx = next;
      }
    }

    if (m_active_tx_id == tx_id) {
      m_active_tx_id = 0;
    }
  }

  void invalidate(std::uint64_t lba, std::uint64_t count = 1) noexcept {
    if (m_slots == nullptr || count == 0 || m_cached_pages == 0) {
      return;
    }

    if (count > m_cached_pages * 2) {
      std::int32_t idx = m_lru_head;
      while (idx != -1) {
        const std::int32_t next = m_slots[idx].lru_next;
        Slot& s = m_slots[idx];
        if (s.occupied && s.pin_count == 0 && s.lba >= lba && (s.lba - lba) < count) {
          detach_slot(idx, false);
          ++m_invalidations;
        }

        idx = next;
      }

      return;
    }

    for (std::uint64_t i = 0; i < count; ++i) {
      const std::uint64_t target = lba + i;
      if (target < lba) {
        break;
      }

      if (Slot* hit = m_index.lookup(target); hit != nullptr && hit->pin_count == 0) {
        detach_slot(slot_index(hit), false);
        ++m_invalidations;
      }
    }
  }

  void drop_caches() noexcept {
    if (m_slots == nullptr) {
      return;
    }

    std::int32_t idx = m_lru_head;
    while (idx != -1) {
      const std::int32_t next = m_slots[idx].lru_next;
      if (m_slots[idx].occupied && !m_slots[idx].dirty && m_slots[idx].pin_count == 0) {
        detach_slot(idx, true);
      }

      idx = next;
    }

    std::int32_t f = m_free_head;
    while (f != -1) {
      m_slots[f].page.reset();
      f = m_slots[f].free_next;
    }
  }

  void reset() noexcept {
    if (m_slots != nullptr) {
      std::int32_t idx = m_lru_head;
      while (idx != -1) {
        const std::int32_t next = m_slots[idx].lru_next;
        if (m_slots[idx].pin_count == 0) {
          detach_slot(idx, true);
        }

        idx = next;
      }

      std::int32_t f = m_free_head;
      while (f != -1) {
        m_slots[f].page.reset();
        f = m_slots[f].free_next;
      }
    }

    m_hits = 0;
    m_misses = 0;
    m_evictions = 0;
    m_dirty_flushes = 0;
    m_invalidations = 0;
    m_active_tx_id = 0;
    m_next_tx_id = 1;
  }

  [[nodiscard]] BlockCacheStats stats() const noexcept {
    return BlockCacheStats{
        .hits = m_hits,
        .misses = m_misses,
        .evictions = m_evictions,
        .dirty_flushes = m_dirty_flushes,
        .invalidations = m_invalidations,
        .cached_pages = m_cached_pages,
        .dirty_pages = m_dirty_pages,
        .capacity = m_capacity,
    };
  }
};
}  // namespace orbis
