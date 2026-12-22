export module erebus.orbis:extent_map;

import std;
export import erebus.base;
export import erebus.containers;
export import :bplus_tree;
export import :concepts;
export import :format;

export namespace orbis {
// Coalescing, unbounded block-extent map backed by ulib::BPlusTree (start_lba -> count).
template <PageCacheBackend Cache>
class ExtentMap {
  using Tree =
      ulib::BPlusTree<std::uint64_t, std::uint64_t, 512, PageCacheAllocator<Cache>, ulib::NoLock>;

  Tree m_tree;
  std::uint64_t m_total_blocks{0};

 public:
  explicit ExtentMap(Cache& cache) noexcept : m_tree{PageCacheAllocator<Cache>{cache}} {}

  ExtentMap(const ExtentMap&) = delete;
  ExtentMap& operator=(const ExtentMap&) = delete;
  ExtentMap(ExtentMap&&) noexcept = default;
  ExtentMap& operator=(ExtentMap&&) noexcept = default;

  void reset() noexcept {
    m_tree.clear();
    m_total_blocks = 0;
  }

  [[nodiscard]] std::uint64_t total_blocks() const noexcept { return m_total_blocks; }
  [[nodiscard]] std::size_t extent_count() const noexcept { return m_tree.size(); }

  template <typename Fn>
  void for_each(Fn&& fn) const noexcept {
    m_tree.range(0, std::numeric_limits<std::uint64_t>::max(), fn);
  }

  // OOM-atomic insert with full predecessor/successor coalescing.
  [[nodiscard]] Result<void> insert(std::uint64_t lba, std::uint64_t len) noexcept {
    if (len == 0) {
      return {};
    }

    auto end = ulib::maths::checked_add(lba, len);
    if (!end) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    std::uint64_t new_start = lba;
    std::uint64_t new_end = *end;
    std::uint64_t removed_blocks = 0;
    bool merged_prev = false;

    std::uint64_t prev_k = 0;
    std::uint64_t prev_v = 0;
    if (m_tree.get_floor(lba, prev_k, prev_v)) {
      std::uint64_t prev_end = prev_k + prev_v;
      if (prev_end >= lba) {
        new_start = prev_k;
        if (prev_end > new_end) {
          new_end = prev_end;
        }

        removed_blocks += prev_v;
        merged_prev = true;
      }
    }

    if (!(merged_prev && prev_k == std::numeric_limits<std::uint64_t>::max())) {
      std::uint64_t scan_from = merged_prev ? (prev_k + 1) : lba;
      m_tree.range(scan_from, std::numeric_limits<std::uint64_t>::max(),
                   [&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
                     if (k > new_end) {
                       return false;
                     }

                     std::uint64_t s_end = k + v;
                     if (s_end > new_end) {
                       new_end = s_end;
                     }

                     removed_blocks += v;
                     return true;
                   });
    }

    // Insert/update merged range before erasing absorbed successors so OOM leaves map intact.
    if (!m_tree.insert(new_start, new_end - new_start)) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    while (new_start < new_end) {
      std::optional<std::uint64_t> victim{};
      m_tree.range(new_start + 1, new_end,
                   [&](const std::uint64_t& k, const std::uint64_t&) noexcept {
                     victim = k;
                     return false;
                   });
      if (!victim) {
        break;
      }

      (void)m_tree.erase(*victim);
    }

    m_total_blocks = (m_total_blocks - removed_blocks) + (new_end - new_start);
    return {};
  }

  [[nodiscard]] std::optional<std::uint64_t> alloc_first_fit(std::uint64_t blocks) noexcept {
    if (blocks == 0 || m_total_blocks < blocks) {
      return std::nullopt;
    }

    std::uint64_t found_k = 0;
    std::uint64_t found_v = 0;
    bool found = false;
    m_tree.range(0, std::numeric_limits<std::uint64_t>::max(),
                 [&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
                   if (v >= blocks) {
                     found_k = k;
                     found_v = v;
                     found = true;
                     return false;
                   }

                   return true;
                 });
    if (!found) {
      return std::nullopt;
    }

    if (found_v == blocks) {
      (void)m_tree.erase(found_k);
      m_total_blocks -= blocks;
      return found_k;
    }

    if (m_tree.insert(found_k + blocks, found_v - blocks)) {
      (void)m_tree.erase(found_k);
      m_total_blocks -= blocks;
      return found_k;
    }

    if (m_tree.insert(found_k, found_v - blocks)) {
      m_total_blocks -= blocks;
      return found_k + (found_v - blocks);
    }

    return std::nullopt;
  }

  // Finds the lowest contiguous run of `blocks` withing [range_lo, range_hi) without mutating.
  [[nodiscard]] std::optional<std::uint64_t> find_in_range(std::uint64_t range_lo,
                                                           std::uint64_t range_hi,
                                                           std::uint64_t blocks) const noexcept {
    if (blocks == 0 || range_lo >= range_hi || (range_hi - range_lo) < blocks ||
        m_total_blocks < blocks) {
      return std::nullopt;
    }

    // Check if an extent starting below range_lo extends far enough into [range_lo, range_hi).
    std::uint64_t fk = 0;
    std::uint64_t fv = 0;
    if (m_tree.get_floor(range_lo, fk, fv)) {
      std::uint64_t f_end = fk + fv;
      if (fk < range_lo && f_end > range_lo) {
        std::uint64_t avail = std::min(f_end, range_hi) - range_lo;
        if (avail >= blocks) {
          return range_lo;
        }
      }
    }

    std::optional<std::uint64_t> found{};
    m_tree.range(range_lo, range_hi - 1,
                 [&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
                   std::uint64_t avail_end = std::min(k + v, range_hi);
                   if (avail_end > k && (avail_end - k) >= blocks) {
                     found = k;
                     return false;
                   }

                   return true;
                 });
    return found;
  }

  // Atomic First-fit allocation strictly inside [range_lo, range_hi]
  [[nodiscard]] std::optional<std::uint64_t> alloc_in_range(std::uint64_t range_lo,
                                                            std::uint64_t range_hi,
                                                            std::uint64_t blocks) noexcept {
    auto cand = find_in_range(range_lo, range_hi, blocks);
    if (!cand) {
      return std::nullopt;
    }

    if (!carve(*cand, blocks)) {
      return std::nullopt;
    }

    return cand;
  }

  // Removes [lba, lba + len) from the map (used for WAL recovery, alloc_root carving, and
  // snapshot live-set subtraction).
  [[nodiscard]] Result<void> carve(std::uint64_t lba, std::uint64_t len) noexcept {
    if (len == 0) {
      return {};
    }

    auto end = ulib::maths::checked_add(lba, len);
    if (!end) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    std::uint64_t prev_k = 0;
    std::uint64_t prev_v = 0;
    if (m_tree.get_floor(lba, prev_k, prev_v)) {
      std::uint64_t prev_end = prev_k + prev_v;
      if (prev_k < lba && prev_end > *end) {
        // Insert right remainder first; roll it back if shrinking left head hits OOM.
        if (!m_tree.insert(*end, prev_end - *end)) [[unlikely]] {
          return std::unexpected(FsError::OutOfMemory);
        }

        if (!m_tree.insert(prev_k, lba - prev_k)) [[unlikely]] {
          (void)m_tree.erase(*end);
          return std::unexpected(FsError::OutOfMemory);
        }

        m_total_blocks -= len;
        return {};
      }

      if (prev_k < lba && prev_end > lba) {
        if (!m_tree.insert(prev_k, lba - prev_k)) [[unlikely]] {
          return std::unexpected(FsError::OutOfMemory);
        }

        m_total_blocks -= (prev_end - lba);
      }
    }

    // Handle any right-straddling extent before erasing fully covered interior extents so OOM
    // cannot leave a partial carve.
    std::optional<std::pair<std::uint64_t, std::uint64_t>> straddle{};
    m_tree.range(lba, *end - 1, [&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
      if (k + v > *end) {
        straddle = std::pair{k, v};
        return false;
      }

      return true;
    });

    if (straddle) {
      if (!m_tree.insert(*end, (straddle->first + straddle->second) - *end)) [[unlikely]] {
        return std::unexpected(FsError::OutOfMemory);
      }

      (void)m_tree.erase(straddle->first);
      m_total_blocks -= (*end - straddle->first);
    }

    while (true) {
      std::optional<std::pair<std::uint64_t, std::uint64_t>> victim{};
      m_tree.range(lba, *end - 1, [&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
        victim = std::pair{k, v};
        return false;
      });
      if (!victim) {
        break;
      }

      (void)m_tree.erase(victim->first);
      m_total_blocks -= victim->second;
    }

    return {};
  }

  [[nodiscard]] bool contains(std::uint64_t lba, std::uint64_t len) const noexcept {
    if (len == 0) {
      return false;
    }

    auto end = ulib::maths::checked_add(lba, len);
    if (!end) {
      return false;
    }

    std::uint64_t prev_k = 0;
    std::uint64_t prev_v = 0;
    if (!m_tree.get_floor(lba, prev_k, prev_v)) {
      return false;
    }

    return prev_k <= lba && prev_k + prev_v >= *end;
  }

  [[nodiscard]] bool overlaps(std::uint64_t lba, std::uint64_t len) const noexcept {
    if (len == 0 || m_total_blocks == 0) {
      return false;
    }

    auto end = ulib::maths::checked_add(lba, len);
    if (!end) {
      return false;
    }

    std::uint64_t prev_k = 0;
    std::uint64_t prev_v = 0;
    if (m_tree.get_floor(lba, prev_k, prev_v) && prev_k + prev_v > lba) {
      return true;
    }

    bool hit = false;
    m_tree.range(lba, *end - 1, [&](const std::uint64_t&, const std::uint64_t&) noexcept {
      hit = true;
      return false;
    });

    return hit;
  }

  [[nodiscard]] Result<void> clone_from(const ExtentMap& other) noexcept {
    reset();
    Result<void> err{};
    other.for_each([&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
      if (!m_tree.insert(k, v)) {
        err = std::unexpected(FsError::OutOfMemory);
        return false;
      }

      m_total_blocks += v;
      return true;
    });
    if (!err) {
      reset();
    }

    return err;
  }

  [[nodiscard]] Result<void> merge_from(const ExtentMap& other) noexcept {
    Result<void> err{};
    other.for_each([&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
      if (auto r = insert(k, v); !r) {
        err = r;
        return false;
      }

      return true;
    });
    return err;
  }

  [[nodiscard]] Result<void> subtract_from(const ExtentMap& excluded) noexcept {
    Result<void> err{};
    excluded.for_each([&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
      if (auto r = carve(k, v); !r) {
        err = r;
        return false;
      }

      return true;
    });
    return err;
  }
};
}  // namespace orbis
