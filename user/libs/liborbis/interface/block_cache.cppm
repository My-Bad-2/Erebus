export module erebus.orbis:block_cache;

import std;
import erebus.libc;
export import erebus.base;
export import erebus.containers;
export import :concepts;
export import :format;

export namespace orbis {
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
    std::size_t max_align =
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
  std::uint64_t ghost_hits{0};
  std::uint64_t promotions{0};
  std::uint64_t prefetches{0};
  std::size_t cached_pages{0};
  std::size_t small_pages{0};
  std::size_t main_pages{0};
  std::size_t dirty_pages{0};
  std::size_t capacity{0};
};

// Lightweight fixed-table stride prefetcher (zero heap allocation).
// Detects sequential (+1) and constant-stride (+k / -k) access streams per stream_id
// and ramps the prefetch window exponentially (1 -> 2 -> 4 -> 8) on consecutive matches.
class StridePrefetcher {
 public:
  static constexpr std::size_t MAX_STREAMS = 8;
  static constexpr std::uint8_t MAX_WINDOW = 8;

  struct Plan {
    std::int64_t stride{0};
    std::uint8_t count{0};
  };

 private:
  struct Stream {
    std::uint64_t stream_id{0};
    std::uint64_t last_lba{0};
    std::int64_t stride{0};
    std::uint64_t last_tick{0};
    std::uint8_t confidence{0};
    std::uint8_t window{1};
  };

  std::array<Stream, MAX_STREAMS> m_streams{};
  std::uint64_t m_tick{0};

 public:
  [[nodiscard]] Plan observe(std::uint64_t stream_id, std::uint64_t lba) noexcept {
    if (stream_id == 0) {
      return {};
    }

    ++m_tick;
    Stream* match = nullptr;
    Stream* victim = &m_streams[0];

    for (auto& s : m_streams) {
      if (s.stream_id == stream_id) {
        match = &s;
        break;
      }

      if (s.stream_id == 0 || s.last_tick < victim->last_tick) {
        victim = &s;
      }
    }

    if (match == nullptr) {
      *victim = Stream{
          .stream_id = stream_id,
          .last_lba = lba,
          .stride = 0,
          .last_tick = m_tick,
          .confidence = 0,
          .window = 1,
      };
      return {};
    }

    std::uint64_t prev_lba = match->last_lba;
    match->last_lba = lba;
    match->last_tick = m_tick;

    // Use unsigned deltas to avoid signed overflow on extreme LBAs.
    constexpr std::uint64_t MAX_STRIDE = 64;
    if (lba == prev_lba) {
      return {};
    }

    bool forward = lba > prev_lba;
    std::uint64_t mag = forward ? (lba - prev_lba) : (prev_lba - lba);
    if (mag > MAX_STRIDE) {
      match->stride = 0;
      match->confidence = 0;
      match->window = 1;
      return {};
    }

    std::int64_t delta = forward ? static_cast<std::int64_t>(mag) : -static_cast<std::int64_t>(mag);

    if (delta == match->stride) {
      if (match->confidence < 3) {
        ++match->confidence;
      }

      if (match->confidence >= 2) {
        std::uint8_t count = match->window;
        if (match->window < MAX_WINDOW) {
          match->window =
              static_cast<std::uint8_t>(std::min<unsigned>(match->window * 2u, MAX_WINDOW));
        }

        return Plan{.stride = delta, .count = count};
      }
    } else {
      match->stride = delta;
      match->confidence = 1;
      match->window = 1;
    }

    return {};
  }

  void reset() noexcept {
    m_streams = {};
    m_tick = 0;
  }
};

// Scan-resistant S3-FIFO 4 KiB write-back block cache keyed by physical block LBA.
// - Small FIFO (S, 10%): absorbs one-hit-wonder scans without polluting Main.
// - Main FIFO  (M, 90%): second-chance FIFO with 2-bit saturating freq counters (0..3).
// - Ghost FIFO (G, 90%): tracks LBAs evicted from S so warm re-accesses promote straight to M.
// - Zero list mutation on cache hits (only saturating freq++).
template <BlockTransport Dev, PageCacheBackend Cache>
class BlockCache {
  enum class QueueKind : std::uint8_t {
    None = 0,
    Small = 1,
    Main = 2,
  };

  struct Queue {
    std::int32_t head{-1};
    std::int32_t tail{-1};
    std::size_t count{0};
  };

  struct Slot {
    std::uint64_t lba{0};
    std::uint64_t tx_id{0};
    AlignedPage<Cache> page{};
    std::uint32_t pin_count{0};
    std::uint8_t freq{0};
    QueueKind queue{QueueKind::None};
    bool occupied{false};
    bool dirty{false};
    std::int32_t prev{-1};
    std::int32_t next{-1};
    std::int32_t free_next{-1};
  };

  struct GhostEntry {
    std::uint64_t lba{0};
    bool occupied{false};
    std::int32_t prev{-1};
    std::int32_t next{-1};
    std::int32_t free_next{-1};
  };

  using IndexMap =
      ulib::FastHashMap<std::uint64_t, Slot, 1, PageCacheAllocator<Cache>, ulib::NoLock>;
  using GhostMap =
      ulib::FastHashMap<std::uint64_t, GhostEntry, 1, PageCacheAllocator<Cache>, ulib::NoLock>;

  Dev& m_dev;
  Cache& m_cache;
  IndexMap m_index;
  GhostMap m_ghost_index;
  Slot* m_slots{nullptr};
  GhostEntry* m_ghost_slots{nullptr};
  std::size_t m_capacity{DEFAULT_BLOCK_CACHE_PAGES};
  std::size_t m_small_cap{1};
  std::size_t m_main_cap{1};
  std::size_t m_ghost_cap{1};
  std::size_t m_cached_pages{0};
  std::size_t m_dirty_pages{0};
  Queue m_small{};
  Queue m_main{};
  Queue m_ghost{};
  std::int32_t m_free_head{-1};
  std::int32_t m_ghost_free_head{-1};
  std::uint64_t m_active_tx_id{0};
  std::uint64_t m_next_tx_id{1};
  std::uint64_t m_hits{0};
  std::uint64_t m_misses{0};
  std::uint64_t m_evictions{0};
  std::uint64_t m_dirty_flushes{0};
  std::uint64_t m_invalidations{0};
  std::uint64_t m_ghost_hits{0};
  std::uint64_t m_promotions{0};
  std::uint64_t m_prefetches{0};
  StridePrefetcher m_prefetcher{};
  bool m_prefetch_enabled{true};

  [[nodiscard]] Result<std::uint32_t> sectors_per_block() const noexcept {
    std::uint32_t sec_sz = m_dev.sector_size();
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    return BLOCK_SIZE / sec_sz;
  }

  [[nodiscard]] Result<std::uint64_t> block_to_sector(std::uint64_t lba,
                                                      std::uint32_t spb) const noexcept {
    auto sec_lba = ulib::maths::checked_mul(lba, std::uint64_t{spb});
    auto sec_end = sec_lba ? ulib::maths::checked_add(*sec_lba, std::uint64_t{spb}) : std::nullopt;
    if (!sec_end || *sec_end > m_dev.total_sectors()) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return *sec_lba;
  }

  [[nodiscard]] bool ensure_slots() noexcept {
    if (m_slots != nullptr) [[likely]] {
      return true;
    }

    std::size_t slot_bytes = m_capacity * sizeof(Slot);
    std::byte* raw_slots = m_cache.alloc_aligned(slot_bytes);
    if (raw_slots == nullptr) [[unlikely]] {
      return false;
    }

    std::size_t ghost_bytes = m_ghost_cap * sizeof(GhostEntry);
    std::byte* raw_ghost = m_cache.alloc_aligned(ghost_bytes);
    if (raw_ghost == nullptr) [[unlikely]] {
      m_cache.free_aligned(raw_slots, slot_bytes);
      return false;
    }

    m_slots = reinterpret_cast<Slot*>(raw_slots);
    for (std::size_t i = 0; i < m_capacity; ++i) {
      std::construct_at(&m_slots[i]);
      m_slots[i].free_next = (i + 1 < m_capacity) ? static_cast<std::int32_t>(i + 1) : -1;
    }

    m_free_head = 0;

    m_ghost_slots = reinterpret_cast<GhostEntry*>(raw_ghost);
    for (std::size_t i = 0; i < m_ghost_cap; ++i) {
      std::construct_at(&m_ghost_slots[i]);
      m_ghost_slots[i].free_next = (i + 1 < m_ghost_cap) ? static_cast<std::int32_t>(i + 1) : -1;
    }

    m_ghost_free_head = 0;
    return true;
  }

  [[nodiscard]] std::int32_t slot_index(const Slot* slot) const noexcept {
    return static_cast<std::int32_t>(slot - m_slots);
  }

  [[nodiscard]] std::int32_t ghost_index(const GhostEntry* g) const noexcept {
    return static_cast<std::int32_t>(g - m_ghost_slots);
  }

  [[nodiscard]] Queue& queue_for(QueueKind kind) noexcept {
    return kind == QueueKind::Small ? m_small : m_main;
  }

  void queue_remove(Queue& q, std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    if (s.prev != -1) {
      m_slots[s.prev].next = s.next;
    } else if (q.head == idx) {
      q.head = s.next;
    }

    if (s.next != -1) {
      m_slots[s.next].prev = s.prev;
    } else if (q.tail == idx) {
      q.tail = s.prev;
    }

    s.prev = -1;
    s.next = -1;
    s.queue = QueueKind::None;
    --q.count;
  }

  void queue_push_head(Queue& q, QueueKind kind, std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    s.prev = -1;
    s.next = q.head;
    s.queue = kind;
    if (q.head != -1) {
      m_slots[q.head].prev = idx;
    } else {
      q.tail = idx;
    }

    q.head = idx;
    ++q.count;
  }

  [[nodiscard]] std::int32_t queue_pop_tail(Queue& q) noexcept {
    std::int32_t idx = q.tail;
    if (idx != -1) {
      queue_remove(q, idx);
    }

    return idx;
  }

  void ghost_remove(std::int32_t idx) noexcept {
    GhostEntry& g = m_ghost_slots[idx];
    if (g.prev != -1) {
      m_ghost_slots[g.prev].next = g.next;
    } else if (m_ghost.head == idx) {
      m_ghost.head = g.next;
    }

    if (g.next != -1) {
      m_ghost_slots[g.next].prev = g.prev;
    } else if (m_ghost.tail == idx) {
      m_ghost.tail = g.prev;
    }

    g.prev = -1;
    g.next = -1;
    g.occupied = false;
    --m_ghost.count;
    g.free_next = m_ghost_free_head;
    m_ghost_free_head = idx;
  }

  void ghost_insert(std::uint64_t lba) noexcept {
    if (m_ghost_slots == nullptr || m_ghost_cap == 0) {
      return;
    }

    if (m_ghost_index.lookup(lba) != nullptr) {
      return;
    }

    std::int32_t idx = -1;
    if (m_ghost_free_head != -1) {
      idx = m_ghost_free_head;
      m_ghost_free_head = m_ghost_slots[idx].free_next;
      m_ghost_slots[idx].free_next = -1;
    } else if (m_ghost.tail != -1) {
      idx = m_ghost.tail;
      (void)m_ghost_index.erase(m_ghost_slots[idx].lba);
      ghost_remove(idx);
      idx = m_ghost_free_head;
      m_ghost_free_head = m_ghost_slots[idx].free_next;
      m_ghost_slots[idx].free_next = -1;
    } else {
      return;
    }

    GhostEntry& g = m_ghost_slots[idx];
    g.lba = lba;
    g.occupied = true;
    if (!m_ghost_index.insert(lba, &g)) {
      g.occupied = false;
      g.free_next = m_ghost_free_head;
      m_ghost_free_head = idx;
      return;
    }

    g.prev = -1;
    g.next = m_ghost.head;
    if (m_ghost.head != -1) {
      m_ghost_slots[m_ghost.head].prev = idx;
    } else {
      m_ghost.tail = idx;
    }

    m_ghost.head = idx;
    ++m_ghost.count;
  }

  [[nodiscard]] bool ghost_take(std::uint64_t lba) noexcept {
    if (m_ghost_slots == nullptr) {
      return false;
    }

    GhostEntry* hit = m_ghost_index.lookup(lba);
    if (hit == nullptr) {
      return false;
    }

    std::int32_t idx = ghost_index(hit);
    (void)m_ghost_index.erase(lba);
    ghost_remove(idx);
    ++m_ghost_hits;
    return true;
  }

  void ghost_clear() noexcept {
    if (m_ghost_slots == nullptr) {
      return;
    }

    while (m_ghost.head != -1) {
      std::int32_t idx = m_ghost.head;
      (void)m_ghost_index.erase(m_ghost_slots[idx].lba);
      ghost_remove(idx);
    }
  }

  void push_free(std::int32_t idx) noexcept {
    Slot& s = m_slots[idx];
    s.occupied = false;
    s.dirty = false;
    s.freq = 0;
    s.queue = QueueKind::None;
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
    if (s.queue != QueueKind::None) {
      queue_remove(queue_for(s.queue), idx);
    }

    if (s.dirty) {
      --m_dirty_pages;
    }

    --m_cached_pages;
    if (release_page) {
      s.page.reset();
    }

    push_free(idx);
  }

  [[nodiscard]] Result<std::int32_t> finalize_eviction(std::int32_t idx, QueueKind origin,
                                                       bool record_ghost) noexcept {
    Slot& s = m_slots[idx];
    if (s.dirty) {
      if (auto r = flush_slot(idx); !r) {
        queue_push_head(queue_for(origin), origin, idx);
        return std::unexpected(r.error());
      }
    }

    if (record_ghost) {
      ghost_insert(s.lba);
    }

    (void)m_index.erase(s.lba);
    --m_cached_pages;
    ++m_evictions;
    s.occupied = false;
    s.dirty = false;
    s.freq = 0;
    s.queue = QueueKind::None;
    s.tx_id = 0;
    s.lba = 0;
    s.pin_count = 0;
    return idx;
  }

  [[nodiscard]] Result<std::int32_t> acquire_slot() noexcept {
    if (m_free_head != -1) {
      std::int32_t idx = m_free_head;
      m_free_head = m_slots[idx].free_next;
      m_slots[idx].free_next = -1;
      return idx;
    }

    // S3-FIFO Step 1: Evict or promote from Small FIFO when over its 10% target (or Main is empty).
    std::size_t small_scanned = 0;
    while ((m_small.count > m_small_cap || m_main.count == 0) && small_scanned < m_small.count) {
      std::int32_t idx = queue_pop_tail(m_small);
      Slot& s = m_slots[idx];

      if (s.pin_count != 0) {
        queue_push_head(m_small, QueueKind::Small, idx);
        ++small_scanned;
        continue;
      }

      if (s.freq >= 1) {
        s.freq = 0;
        queue_push_head(m_main, QueueKind::Main, idx);
        ++m_promotions;
        continue;
      }

      return finalize_eviction(idx, QueueKind::Small, /*record_ghost=*/true);
    }

    // S3-FIFO Step 2: Second-chance eviction from Main FIFO (freq decrements toward 0).
    std::size_t main_budget = m_main.count * 4 + 1;
    std::size_t main_pinned_streak = 0;
    while (m_main.count > 0 && main_budget-- > 0) {
      std::int32_t idx = queue_pop_tail(m_main);
      Slot& s = m_slots[idx];

      if (s.pin_count != 0) {
        queue_push_head(m_main, QueueKind::Main, idx);
        if (++main_pinned_streak >= m_main.count) {
          break;
        }

        continue;
      }

      main_pinned_streak = 0;
      if (s.freq > 0) {
        --s.freq;
        queue_push_head(m_main, QueueKind::Main, idx);
        continue;
      }

      return finalize_eviction(idx, QueueKind::Main, /*record_ghost=*/false);
    }

    // Fallback: if all Main slots are pinned, evict any unpinned slot from Small.
    std::size_t fallback = m_small.count;
    while (fallback-- > 0) {
      std::int32_t idx = queue_pop_tail(m_small);
      if (m_slots[idx].pin_count != 0) {
        queue_push_head(m_small, QueueKind::Small, idx);
        continue;
      }

      return finalize_eviction(idx, QueueKind::Small, /*record_ghost=*/true);
    }

    return std::unexpected(FsError::OutOfMemory);
  }

  void unpin(std::int32_t idx) noexcept {
    if (m_slots != nullptr && idx >= 0 && static_cast<std::size_t>(idx) < m_capacity &&
        m_slots[idx].pin_count > 0) {
      --m_slots[idx].pin_count;
    }
  }

  void prefetch_one(std::uint64_t lba, std::uint32_t spb) noexcept {
    if (!m_prefetch_enabled || m_slots == nullptr || m_index.lookup(lba) != nullptr) {
      return;
    }

    // Never force dirty writeback or evict Main pages for speculative prefetching.
    if (m_dirty_pages * 2 >= m_capacity) {
      return;
    }

    auto sec_lba = block_to_sector(lba, spb);
    if (!sec_lba) {
      return;
    }

    bool from_ghost = ghost_take(lba);
    std::int32_t idx = -1;
    if (m_free_head != -1) {
      idx = m_free_head;
      m_free_head = m_slots[idx].free_next;
      m_slots[idx].free_next = -1;
    } else if (m_small.count > 0) {
      // Only recycle a clean, unpinned, cold (freq == 0) Small slot for prefetching.
      std::int32_t tail = m_small.tail;
      if (tail == -1 || m_slots[tail].pin_count != 0 || m_slots[tail].dirty ||
          m_slots[tail].freq != 0) {
        return;
      }

      idx = queue_pop_tail(m_small);
      ghost_insert(m_slots[idx].lba);
      (void)m_index.erase(m_slots[idx].lba);
      --m_cached_pages;
      ++m_evictions;
    } else {
      return;
    }

    Slot& s = m_slots[idx];
    if (!s.page.valid()) {
      s.page = AlignedPage<Cache>{m_cache, BLOCK_SIZE};
      if (!s.page.valid()) {
        push_free(idx);
        return;
      }
    }

    if (!m_dev.read_sectors(*sec_lba, spb, s.page.span().first(BLOCK_SIZE))) {
      push_free(idx);
      return;
    }

    if (!m_index.insert(lba, &s)) {
      push_free(idx);
      return;
    }

    s.lba = lba;
    s.tx_id = 0;
    s.freq = 0;
    s.occupied = true;
    s.dirty = false;
    s.pin_count = 0;
    ++m_cached_pages;
    ++m_prefetches;
    if (from_ghost) {
      queue_push_head(m_main, QueueKind::Main, idx);
    } else {
      queue_push_head(m_small, QueueKind::Small, idx);
    }
  }

  void run_prefetch(std::uint64_t lba, const StridePrefetcher::Plan& plan,
                    std::uint32_t spb) noexcept {
    if (!m_prefetch_enabled || plan.count == 0 || plan.stride == 0) {
      return;
    }

    std::size_t cap = std::min<std::size_t>(plan.count, m_small_cap);
    bool forward = plan.stride > 0;
    std::uint64_t mag = static_cast<std::uint64_t>(forward ? plan.stride : -plan.stride);
    std::uint64_t cur = lba;

    for (std::size_t step = 0; step < cap; ++step) {
      if (forward) {
        auto next = ulib::maths::checked_add(cur, mag);
        if (!next) {
          break;
        }

        cur = *next;
      } else {
        if (cur < mag) {
          break;
        }

        cur -= mag;
      }

      prefetch_one(cur, spb);
    }
  }

  template <typename Fn>
  void for_each_queue_slot(Fn&& fn) noexcept {
    auto walk = [&](Queue& q) noexcept {
      std::int32_t idx = q.head;
      while (idx != -1) {
        std::int32_t next = m_slots[idx].next;
        fn(idx);
        idx = next;
      }
    };
    walk(m_small);
    walk(m_main);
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
        m_ghost_index{PageCacheAllocator<Cache>{cache}},
        m_capacity{std::max<std::size_t>(capacity, 2)},
        m_small_cap{std::max<std::size_t>(1, m_capacity / 10)},
        m_main_cap{m_capacity - m_small_cap},
        m_ghost_cap{std::max<std::size_t>(1, m_main_cap)} {}

  BlockCache(const BlockCache&) = delete;
  BlockCache& operator=(const BlockCache&) = delete;

  ~BlockCache() noexcept {
    if (m_slots != nullptr) {
      std::destroy_n(m_slots, m_capacity);
      m_cache.free_aligned(reinterpret_cast<std::byte*>(m_slots), m_capacity * sizeof(Slot));
      m_slots = nullptr;
    }

    if (m_ghost_slots != nullptr) {
      std::destroy_n(m_ghost_slots, m_ghost_cap);
      m_cache.free_aligned(reinterpret_cast<std::byte*>(m_ghost_slots),
                           m_ghost_cap * sizeof(GhostEntry));
      m_ghost_slots = nullptr;
    }
  }

  [[nodiscard]] Result<PinnedPage> get_or_read(std::uint64_t lba,
                                               std::uint64_t prefetch_stream = 0) noexcept {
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

    StridePrefetcher::Plan plan =
        m_prefetch_enabled ? m_prefetcher.observe(prefetch_stream, lba) : StridePrefetcher::Plan{};

    if (Slot* hit = m_index.lookup(lba); hit != nullptr) {
      std::int32_t idx = slot_index(hit);
      ++m_hits;
      if (hit->freq < 3) {
        ++hit->freq;
      }

      ++hit->pin_count;
      PinnedPage pinned{*this, idx};
      run_prefetch(lba, plan, *spb);
      return pinned;
    }

    ++m_misses;
    bool from_ghost = ghost_take(lba);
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
    s.freq = 0;
    s.occupied = true;
    s.dirty = false;
    s.pin_count = 1;
    ++m_cached_pages;
    if (from_ghost) {
      queue_push_head(m_main, QueueKind::Main, *idx);
    } else {
      queue_push_head(m_small, QueueKind::Small, *idx);
    }

    PinnedPage pinned{*this, *idx};
    run_prefetch(lba, plan, *spb);
    return pinned;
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

          if (hit->freq < 3) {
            ++hit->freq;
          }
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
      } else if (m_active_tx_id != 0) {
        hit->tx_id = m_active_tx_id;
      }

      if (hit->freq < 3) {
        ++hit->freq;
      }

      return {};
    }

    bool from_ghost = ghost_take(lba);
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
    s.freq = 0;
    s.occupied = true;
    s.dirty = true;
    s.pin_count = 0;
    ++m_cached_pages;
    ++m_dirty_pages;
    if (from_ghost) {
      queue_push_head(m_main, QueueKind::Main, *idx);
    } else {
      queue_push_head(m_small, QueueKind::Small, *idx);
    }

    return {};
  }

  [[nodiscard]] Result<void> flush_dirty() noexcept {
    if (m_slots == nullptr || m_dirty_pages == 0) {
      return {};
    }

    auto flush_queue = [&](Queue& q) noexcept -> Result<void> {
      std::int32_t idx = q.tail;
      while (idx != -1) {
        std::int32_t prev = m_slots[idx].prev;
        if (m_slots[idx].occupied && m_slots[idx].dirty) {
          if (auto r = flush_slot(idx); !r) {
            return r;
          }
        }

        idx = prev;
      }

      return {};
    };

    if (auto r = flush_queue(m_small); !r) {
      return r;
    }

    return flush_queue(m_main);
  }

  [[nodiscard]] std::uint64_t begin_tx() noexcept {
    std::uint64_t id = m_next_tx_id++;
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
      for_each_queue_slot([&](std::int32_t idx) noexcept {
        Slot& s = m_slots[idx];
        if (s.occupied && s.dirty && s.tx_id == tx_id) {
          s.tx_id = 0;
        }
      });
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
      for_each_queue_slot([&](std::int32_t idx) noexcept {
        Slot& s = m_slots[idx];
        if (s.occupied && s.dirty && s.tx_id == tx_id && s.pin_count == 0) {
          detach_slot(idx, false);
        }
      });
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
      for_each_queue_slot([&](std::int32_t idx) noexcept {
        Slot& s = m_slots[idx];
        if (s.occupied && s.pin_count == 0 && s.lba >= lba && (s.lba - lba) < count) {
          detach_slot(idx, false);
          ++m_invalidations;
        }
      });
      return;
    }

    for (std::uint64_t i = 0; i < count; ++i) {
      std::uint64_t target = lba + i;
      if (target < lba) {
        break;
      }

      if (Slot* hit = m_index.lookup(target); hit != nullptr && hit->pin_count == 0) {
        detach_slot(slot_index(hit), false);
        ++m_invalidations;
      }
    }
  }

  // Reclaims up to `target_pages` clean, unpinned pages (preferring Small FIFO first),
  // freeing their 4 KiB page buffers back to PageCacheBackend.
  std::size_t reclaim_clean_pages(std::size_t target_pages) noexcept {
    if (m_slots == nullptr || target_pages == 0) {
      return 0;
    }

    std::size_t reclaimed = 0;
    auto drain = [&](Queue& q, bool record_ghost) noexcept {
      std::int32_t idx = q.tail;
      while (idx != -1 && reclaimed < target_pages) {
        std::int32_t prev = m_slots[idx].prev;
        if (m_slots[idx].occupied && !m_slots[idx].dirty && m_slots[idx].pin_count == 0) {
          if (record_ghost) {
            ghost_insert(m_slots[idx].lba);
          }

          detach_slot(idx, /*release_page=*/true);
          ++m_evictions;
          ++reclaimed;
        }

        idx = prev;
      }
    };

    drain(m_small, /*record_ghost=*/true);
    if (reclaimed < target_pages) {
      drain(m_main, /*record_ghost=*/false);
    }

    // Also release any idle page buffers sitting on the free list.
    std::int32_t f = m_free_head;
    while (f != -1) {
      m_slots[f].page.reset();
      f = m_slots[f].free_next;
    }

    return reclaimed;
  }

  void drop_caches() noexcept {
    if (m_slots == nullptr) {
      return;
    }

    for_each_queue_slot([&](std::int32_t idx) noexcept {
      if (m_slots[idx].occupied && !m_slots[idx].dirty && m_slots[idx].pin_count == 0) {
        detach_slot(idx, true);
      }
    });

    std::int32_t f = m_free_head;
    while (f != -1) {
      m_slots[f].page.reset();
      f = m_slots[f].free_next;
    }
  }

  void reset() noexcept {
    if (m_slots != nullptr) {
      for_each_queue_slot([&](std::int32_t idx) noexcept {
        if (m_slots[idx].pin_count == 0) {
          detach_slot(idx, true);
        }
      });

      std::int32_t f = m_free_head;
      while (f != -1) {
        m_slots[f].page.reset();
        f = m_slots[f].free_next;
      }
    }

    ghost_clear();
    m_prefetcher.reset();
    m_hits = 0;
    m_misses = 0;
    m_evictions = 0;
    m_dirty_flushes = 0;
    m_invalidations = 0;
    m_ghost_hits = 0;
    m_promotions = 0;
    m_prefetches = 0;
    m_active_tx_id = 0;
    m_next_tx_id = 1;
  }

  void set_prefetch_enabled(bool enabled) noexcept { m_prefetch_enabled = enabled; }
  [[nodiscard]] bool prefetch_enabled() const noexcept { return m_prefetch_enabled; }

  [[nodiscard]] BlockCacheStats stats() const noexcept {
    return BlockCacheStats{
        .hits = m_hits,
        .misses = m_misses,
        .evictions = m_evictions,
        .dirty_flushes = m_dirty_flushes,
        .invalidations = m_invalidations,
        .ghost_hits = m_ghost_hits,
        .promotions = m_promotions,
        .prefetches = m_prefetches,
        .cached_pages = m_cached_pages,
        .small_pages = m_small.count,
        .main_pages = m_main.count,
        .dirty_pages = m_dirty_pages,
        .capacity = m_capacity,
    };
  }
};
}  // namespace orbis
