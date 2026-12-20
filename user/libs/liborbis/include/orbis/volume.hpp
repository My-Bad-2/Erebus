#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "bit/bitmask.hpp"
#include "containers/bplus_tree.hpp"
#include "containers/lock_policy.hpp"
#include "crypto/blake3.hpp"
#include "math/maths.hpp"
#include "orbis/block_cache.hpp"
#include "orbis/bplus_tree.hpp"
#include "orbis/concepts.hpp"
#include "orbis/format.hpp"
#include "text/string_util.hpp"

namespace orbis {
struct FormatOptions {
  std::string_view label{"orbis"};
  std::uint64_t segment_bytes{DEFAULT_SEGMENT_BYTES};
  std::uint32_t reserved_meta_percent{4};
};

struct DirEntryView {
  std::uint64_t ino{0};
  std::uint64_t dir_seq{0};
  FileType file_type{FileType::Unknown};
  std::string_view name{};
};

struct VolumeStats {
  std::uint64_t total_blocks{0};
  std::uint64_t free_blocks{0};
  std::uint64_t user_free_blocks{0};
  std::uint64_t reserved_blocks{0};
  std::uint64_t generation{0};
  bool read_only{false};
};

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
class Volume {
  static constexpr std::size_t FREE_EXTENTS_PER_RECORD = 240;
  static constexpr std::size_t WAL_STAGE_BYTES = BLOCK_SIZE;
  static constexpr std::size_t MAX_TYPED_VAL_BYTES = sizeof(ValHeader) + MAX_INLINE_DATA_BYTES;

  static_assert(FREE_EXTENTS_PER_RECORD * sizeof(FreeExtent) <=
                CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES);

  enum class AllocClass : std::uint8_t {
    User = 0,
    Reclaim = 1,
  };

  using OpenRefMap =
      ulib::BPlusTree<std::uint64_t, std::uint32_t, 256, PageCacheAllocator<Cache>, ulib::NoLock>;

  // Coalescing, unbounded free-extent map backed by ulib::BPlusTree (start_lba -> count).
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

      const auto end = ulib::maths::checked_add(lba, len);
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
        const std::uint64_t prev_end = prev_k + prev_v;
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
        const std::uint64_t scan_from = merged_prev ? (prev_k + 1) : lba;
        m_tree.range(scan_from, std::numeric_limits<std::uint64_t>::max(),
                     [&](const std::uint64_t& k, const std::uint64_t& v) noexcept {
                       if (k > new_end) {
                         return false;
                       }

                       const std::uint64_t s_end = k + v;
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

    // Removes [lba, lba + len) from the map (used for WAL recovery and alloc_root node carving).
    [[nodiscard]] Result<void> carve(std::uint64_t lba, std::uint64_t len) noexcept {
      if (len == 0) {
        return {};
      }

      const auto end = ulib::maths::checked_add(lba, len);
      if (!end) [[unlikely]] {
        return std::unexpected(FsError::OutOfBounds);
      }

      std::uint64_t prev_k = 0;
      std::uint64_t prev_v = 0;
      if (m_tree.get_floor(lba, prev_k, prev_v)) {
        const std::uint64_t prev_end = prev_k + prev_v;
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

      const auto end = ulib::maths::checked_add(lba, len);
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
  };

  struct TreeAllocator {
    Volume& vol;
    AllocClass cls{AllocClass::User};
    bool track_frees{true};

    [[nodiscard]] Result<std::uint64_t> alloc_block() noexcept { return vol.alloc_blocks(1, cls); }

    [[nodiscard]] Result<void> free_block(std::uint64_t lba, std::uint64_t gen) noexcept {
      if (track_frees) {
        return vol.free_blocks(lba, 1, gen);
      }

      return {};
    }
  };

  struct WalStaging {
    AlignedPage<Cache> buf{};
    std::size_t bytes{0};
    std::uint32_t count{0};
    bool overflowed{false};

    [[nodiscard]] bool init(Cache& cache) noexcept {
      if (!buf.valid()) {
        buf = AlignedPage<Cache>{cache, WAL_STAGE_BYTES};
      }

      reset();
      return buf.valid();
    }

    void reset() noexcept {
      bytes = 0;
      count = 0;
      overflowed = false;
    }

    void record_put(const Key& key, std::span<const std::byte> val) noexcept {
      if (overflowed || !buf.valid()) {
        overflowed = true;
        return;
      }

      const std::size_t need = sizeof(WalRecordHeader) + val.size();
      if (val.size() > std::numeric_limits<std::uint16_t>::max() ||
          bytes > WAL_STAGE_BYTES - sizeof(WalFrameHeader) ||
          need > (WAL_STAGE_BYTES - sizeof(WalFrameHeader)) - bytes) {
        overflowed = true;
        return;
      }

      WalRecordHeader rh{};
      rh.key = key;
      rh.op = WalRecordOp::Put;
      rh.val_len = static_cast<std::uint16_t>(val.size());
      std::memcpy(buf.data() + bytes, &rh, sizeof(rh));
      if (!val.empty()) {
        std::memcpy(buf.data() + bytes + sizeof(rh), val.data(), val.size());
      }

      bytes += need;
      ++count;
    }

    void record_erase(const Key& key) noexcept {
      if (overflowed || !buf.valid()) {
        overflowed = true;
        return;
      }

      constexpr std::size_t need = sizeof(WalRecordHeader);
      if (bytes > WAL_STAGE_BYTES - sizeof(WalFrameHeader) ||
          need > (WAL_STAGE_BYTES - sizeof(WalFrameHeader)) - bytes) {
        overflowed = true;
        return;
      }

      WalRecordHeader rh{};
      rh.key = key;
      rh.op = WalRecordOp::Erase;
      std::memcpy(buf.data() + bytes, &rh, sizeof(rh));
      bytes += need;
      ++count;
    }
  };

  struct TxSnapshot {
    SuperBlock sb{};
    bool dirty{false};
    std::uint64_t tx_id{0};
    std::size_t wal_bytes{0};
    std::uint32_t wal_count{0};
    bool wal_overflowed{false};
    ExtentMap reusable_backup;
    ExtentMap deferred_backup;
    AlignedPage<Cache> wal_backup{};
    bool valid{false};

    explicit TxSnapshot(Cache& cache) noexcept : reusable_backup{cache}, deferred_backup{cache} {}
  };

  // Rolls back in-memory superblock, free-extent maps, cache dirty slots, and WAL staging on error.
  class TxGuard {
    Volume& m_vol;
    TxSnapshot m_snap;
    bool m_committed{false};

   public:
    explicit TxGuard(Volume& vol) noexcept : m_vol{vol}, m_snap{vol.m_cache} {}

    [[nodiscard]] Result<void> begin() noexcept {
      m_snap.sb = m_vol.m_sb;
      m_snap.dirty = m_vol.m_dirty;
      m_snap.wal_bytes = m_vol.m_wal_stage.bytes;
      m_snap.wal_count = m_vol.m_wal_stage.count;
      m_snap.wal_overflowed = m_vol.m_wal_stage.overflowed;

      if (auto r = m_snap.reusable_backup.clone_from(m_vol.m_reusable_frees); !r) {
        return r;
      }

      if (auto r = m_snap.deferred_backup.clone_from(m_vol.m_deferred_frees); !r) {
        return r;
      }

      if (m_snap.wal_bytes > 0) {
        m_snap.wal_backup = AlignedPage<Cache>{m_vol.m_cache, WAL_STAGE_BYTES};
        if (!m_snap.wal_backup.valid()) {
          return std::unexpected(FsError::OutOfMemory);
        }

        std::memcpy(m_snap.wal_backup.data(), m_vol.m_wal_stage.buf.data(), m_snap.wal_bytes);
      }

      m_vol.m_tx_allocs.reset();
      m_vol.m_tx_frees.reset();
      m_vol.m_in_tx = true;
      m_snap.tx_id = m_vol.m_block_cache.begin_tx();
      m_snap.valid = true;
      return {};
    }

    [[nodiscard]] Result<void> commit() noexcept {
      if (m_vol.m_tx_frees.total_blocks() > 0) {
        if (auto r = m_vol.m_reusable_frees.merge_from(m_vol.m_tx_frees); !r) {
          return r;
        }

        m_vol.m_tx_frees.for_each(
            [this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
              m_vol.m_block_cache.invalidate(lba, count);
              return true;
            });
        m_vol.m_tx_frees.reset();
      }

      m_vol.m_tx_allocs.reset();
      m_vol.m_block_cache.commit_tx(m_snap.tx_id);
      m_vol.m_in_tx = false;
      m_committed = true;
      return {};
    }

    ~TxGuard() noexcept {
      if (!m_snap.valid || m_committed) {
        return;
      }

      m_vol.m_block_cache.abort_tx(m_snap.tx_id);
      m_vol.m_sb = m_snap.sb;
      m_vol.m_dirty = m_snap.dirty;
      m_vol.m_reusable_frees = std::move(m_snap.reusable_backup);
      m_vol.m_deferred_frees = std::move(m_snap.deferred_backup);
      m_vol.m_tx_allocs.reset();
      m_vol.m_tx_frees.reset();
      m_vol.m_in_tx = false;

      m_vol.m_wal_stage.bytes = m_snap.wal_bytes;
      m_vol.m_wal_stage.count = m_snap.wal_count;
      m_vol.m_wal_stage.overflowed = m_snap.wal_overflowed;
      if (m_snap.wal_bytes > 0) {
        std::memcpy(m_vol.m_wal_stage.buf.data(), m_snap.wal_backup.data(), m_snap.wal_bytes);
      }
    }
  };

  Dev& m_dev;
  Cache& m_cache;
  Rt& m_rt;
  BlockCache<Dev, Cache> m_block_cache;
  CowBTree<Dev, Cache> m_tree;
  SuperBlock m_sb{};
  std::uint64_t m_total_blocks{0};
  std::uint64_t m_reserved_blocks{0};
  std::uint64_t m_next_lsn{0};
  std::uint32_t m_wal_write_cursor{0};
  Checksum128 m_last_wal_hash{};
  ExtentMap m_reusable_frees;
  ExtentMap m_deferred_frees;
  ExtentMap m_tx_frees;
  ExtentMap m_tx_allocs;
  OpenRefMap m_open_refs;
  WalStaging m_wal_stage{};
  bool m_in_tx{false};
  bool m_mounted{false};
  bool m_read_only{false};
  bool m_dirty{false};

  [[nodiscard]] Result<std::uint32_t> sectors_per_block() const noexcept {
    const std::uint32_t sec_sz = m_dev.sector_size();
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    return BLOCK_SIZE / sec_sz;
  }

  [[nodiscard]] Result<void> read_blocks(std::uint64_t block_lba, std::uint32_t block_count,
                                         std::span<std::byte> out) noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    const auto end_blk = ulib::maths::checked_add(block_lba, std::uint64_t{block_count});
    const auto byte_len =
        ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{BLOCK_SIZE});
    const auto sector_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
    const auto sector_count =
        ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{*spb});
    if (!end_blk || *end_blk > m_total_blocks || !byte_len || *byte_len > out.size() ||
        !sector_lba || !sector_count || *sector_count > std::numeric_limits<std::uint32_t>::max())
        [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return m_dev.read_sectors(*sector_lba, static_cast<std::uint32_t>(*sector_count),
                              out.first(static_cast<std::size_t>(*byte_len)));
  }

  [[nodiscard]] Result<void> write_blocks(std::uint64_t block_lba, std::uint32_t block_count,
                                          std::span<const std::byte> in,
                                          bool fua = false) noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    const auto end_blk = ulib::maths::checked_add(block_lba, std::uint64_t{block_count});
    const auto byte_len =
        ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{BLOCK_SIZE});
    const auto sector_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
    const auto sector_count =
        ulib::maths::checked_mul(std::uint64_t{block_count}, std::uint64_t{*spb});
    if (!end_blk || *end_blk > m_total_blocks || !byte_len || *byte_len > in.size() ||
        !sector_lba || !sector_count || *sector_count > std::numeric_limits<std::uint32_t>::max())
        [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    if (block_count == 1) {
      return m_block_cache.write_block(block_lba, in.first(BLOCK_SIZE), fua);
    }

    auto r = m_dev.write_sectors(*sector_lba, static_cast<std::uint32_t>(*sector_count),
                                 in.first(static_cast<std::size_t>(*byte_len)), fua);
    if (!r) {
      return r;
    }

    m_block_cache.invalidate(block_lba, block_count);
    return {};
  }

  [[nodiscard]] Result<void> read_block_direct(std::uint64_t block_lba,
                                               std::span<std::byte> out) noexcept {
    if (block_lba >= m_total_blocks) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return m_block_cache.read_direct(block_lba, out);
  }

  [[nodiscard]] Result<void> read_block(std::uint64_t block_lba,
                                        std::span<std::byte> out) noexcept {
    if (block_lba >= m_total_blocks || out.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    auto pinned = m_block_cache.get_or_read(block_lba);
    if (!pinned) {
      return std::unexpected(pinned.error());
    }

    std::memcpy(out.data(), pinned->data(), BLOCK_SIZE);
    return {};
  }

  [[nodiscard]] Result<void> write_block(std::uint64_t block_lba, std::span<const std::byte> in,
                                         bool fua = false) noexcept {
    if (block_lba >= m_total_blocks) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    return m_block_cache.write_block(block_lba, in, fua);
  }

  void discard_range_best_effort(std::uint64_t block_lba, std::uint64_t block_count) noexcept {
    auto spb = sectors_per_block();
    if (!spb || block_count == 0) {
      return;
    }

    const auto sec_lba = ulib::maths::checked_mul(block_lba, std::uint64_t{*spb});
    const auto sec_cnt = ulib::maths::checked_mul(block_count, std::uint64_t{*spb});
    if (!sec_lba || !sec_cnt || *sec_cnt > std::numeric_limits<std::uint32_t>::max()) {
      return;
    }

    (void)m_dev.discard(*sec_lba, static_cast<std::uint32_t>(*sec_cnt));
  }

  [[nodiscard]] std::uint64_t compute_reserved_blocks(std::uint64_t total_blocks,
                                                      std::uint32_t percent) const noexcept {
    const auto slots = superblock_slot_lbas(total_blocks);
    const std::uint32_t wal_blocks = default_wal_ring_blocks(total_blocks);
    const std::uint64_t data_start = first_data_lba(SB_SLOT0_LBA + 1, wal_blocks);
    if (slots[2] <= data_start) {
      return 0;
    }

    const std::uint64_t usable = slots[2] - data_start - (slots[1] >= data_start ? 1 : 0);
    const std::uint32_t clamped_pct = std::clamp<std::uint32_t>(percent, 3, 5);
    const std::uint64_t by_pct = (usable * clamped_pct) / 100;
    const std::uint64_t max_reserve = usable / 10;
    return std::min(std::max<std::uint64_t>(8, by_pct), max_reserve);
  }

  [[nodiscard]] std::uint64_t bump_free_blocks() const noexcept {
    const auto slots = superblock_slot_lbas(m_total_blocks);
    if (m_sb.next_alloc_lba >= slots[2]) {
      return 0;
    }

    std::uint64_t avail = slots[2] - m_sb.next_alloc_lba;
    if (m_sb.next_alloc_lba <= slots[1] && slots[1] < slots[2]) {
      --avail;
    }

    return avail;
  }

  [[nodiscard]] std::uint64_t available_alloc_blocks() const noexcept {
    return bump_free_blocks() + m_reusable_frees.total_blocks();
  }

  [[nodiscard]] std::uint64_t total_free_blocks() const noexcept {
    return available_alloc_blocks() + m_deferred_frees.total_blocks() + m_tx_frees.total_blocks();
  }

  [[nodiscard]] Result<std::uint64_t> alloc_blocks(std::uint64_t count,
                                                   AllocClass cls = AllocClass::User) noexcept {
    if (count == 0) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (cls == AllocClass::User) {
      const std::uint64_t avail = available_alloc_blocks();
      if (avail < count || (avail - count) < m_reserved_blocks) {
        return std::unexpected(FsError::NoSpace);
      }
    }

    if (auto reused = m_reusable_frees.alloc_first_fit(count)) {
      if (m_in_tx) {
        (void)m_tx_allocs.insert(*reused, count);
      }

      return *reused;
    }

    const auto slots = superblock_slot_lbas(m_total_blocks);
    const std::uint64_t end_limit = slots[2];
    std::uint64_t cursor = m_sb.next_alloc_lba;

    while (true) {
      const auto end = ulib::maths::checked_add(cursor, count);
      if (!end || *end > end_limit) {
        return std::unexpected(FsError::NoSpace);
      }

      if (cursor <= slots[1] && slots[1] < *end) {
        cursor = slots[1] + 1;
        continue;
      }

      m_sb.next_alloc_lba = *end;
      if (m_in_tx) {
        (void)m_tx_allocs.insert(cursor, count);
      }

      return cursor;
    }
  }

  [[nodiscard]] Result<void> free_blocks(std::uint64_t lba, std::uint64_t count, std::uint64_t gen,
                                         bool committed_data = false) noexcept {
    if (count == 0 || lba == 0) {
      return {};
    }

    // Committed-epoch metadata nodes and data extents stay quarantined until next superblock commit
    // (Spec 4.3).
    if (committed_data || gen <= m_sb.generation) {
      return m_deferred_frees.insert(lba, count);
    }

    // Blocks allocated inside the current transaction are absent from the rollback snapshot and
    // can be recycled immediately (critical for unlink/truncate under the ENOSPC reserve).
    if (m_in_tx) {
      if (m_tx_allocs.contains(lba, count)) {
        if (auto r = m_tx_allocs.carve(lba, count); !r) {
          return m_tx_frees.insert(lba, count);
        }

        if (auto r = m_reusable_frees.insert(lba, count); !r) {
          return r;
        }

        m_block_cache.invalidate(lba, count);
        return {};
      }

      return m_tx_frees.insert(lba, count);
    }

    if (auto r = m_reusable_frees.insert(lba, count); !r) {
      return r;
    }

    m_block_cache.invalidate(lba, count);
    return {};
  }

  [[nodiscard]] Result<void> check_writable() const noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (m_read_only) {
      return std::unexpected(FsError::ReadOnlyVolume);
    }

    return {};
  }

  [[nodiscard]] static constexpr Key inode_key(std::uint64_t ino) noexcept {
    return Key{ino, 0, 0, 0, RecordType::Inode, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key inline_key(std::uint64_t ino) noexcept {
    return Key{ino, 0, 0, 0, RecordType::InlineData, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key extent_key(std::uint64_t ino, std::uint64_t logical_off,
                                                std::uint16_t disambig = 0) noexcept {
    return Key{ino, logical_off, 0, disambig, RecordType::Extent, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key dirent_key(std::uint64_t dir_ino, std::uint64_t name_hash,
                                                std::uint16_t disambig) noexcept {
    return Key{dir_ino, name_hash, 0, disambig, RecordType::DirEnt, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key dirseq_key(std::uint64_t dir_ino, std::uint64_t seq) noexcept {
    return Key{dir_ino, seq, 0, 0, RecordType::DirSeq, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key free_extent_key(std::uint64_t chunk_idx) noexcept {
    return Key{ALLOC_FREE_OBJECT_ID, chunk_idx, 0, 0, RecordType::FreeExtent, KeyFlags::None};
  }

  [[nodiscard]] static constexpr Key orphan_key(std::uint64_t ino) noexcept {
    return Key{ORPHAN_OBJECT_ID, ino, 0, 0, RecordType::Orphan, KeyFlags::None};
  }

  [[nodiscard]] static Result<void> validate_name(std::string_view name) noexcept {
    if (name.size() > MAX_NAME_LEN) {
      return std::unexpected(FsError::NameTooLong);
    }

    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string_view::npos ||
        name.find('\0') != std::string_view::npos) {
      return std::unexpected(FsError::InvalidArgument);
    }

    return {};
  }

  // Typed value wrapper: prepends ValHeader (record_version + val_flags + payload_len).
  [[nodiscard]] Result<void> put_main_record(const Key& key, std::span<const std::byte> payload,
                                             std::uint64_t gen, AllocClass cls,
                                             ValFlags flags = ValFlags::None,
                                             bool stage_wal = true) noexcept {
    if (payload.size() > MAX_INLINE_DATA_BYTES) {
      return std::unexpected(FsError::InvalidArgument);
    }

    std::array<std::byte, MAX_TYPED_VAL_BYTES> framed{};
    ValHeader vh{};
    vh.record_version = RECORD_VERSION;
    vh.val_flags = flags;
    vh.payload_len = static_cast<std::uint32_t>(payload.size());
    std::memcpy(framed.data(), &vh, sizeof(vh));
    if (!payload.empty()) {
      std::memcpy(framed.data() + sizeof(vh), payload.data(), payload.size());
    }

    const auto slice = std::span{framed.data(), sizeof(vh) + payload.size()};
    TreeAllocator alloc{*this, cls, true};
    auto root = m_tree.put(m_sb.main_root, key, slice, gen, alloc);
    if (!root) {
      return std::unexpected(root.error());
    }

    m_sb.main_root = *root;
    if (stage_wal) {
      m_wal_stage.record_put(key, slice);
    }

    m_dirty = true;
    return {};
  }

  [[nodiscard]] Result<void> erase_main_record(const Key& key, std::uint64_t gen, AllocClass cls,
                                               bool stage_wal = true) noexcept {
    TreeAllocator alloc{*this, cls, true};
    auto root = m_tree.erase(m_sb.main_root, key, gen, alloc);
    if (!root) {
      return std::unexpected(root.error());
    }

    m_sb.main_root = *root;
    if (stage_wal) {
      m_wal_stage.record_erase(key);
    }

    m_dirty = true;
    return {};
  }

  [[nodiscard]] static Result<std::pair<ValHeader, std::span<const std::byte>>> decode_val(
      std::span<const std::byte> raw) noexcept {
    if (raw.size() < sizeof(ValHeader)) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    ValHeader vh{};
    std::memcpy(&vh, raw.data(), sizeof(vh));
    if (vh.record_version != RECORD_VERSION || sizeof(ValHeader) + vh.payload_len != raw.size())
        [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    return std::pair{vh, raw.subspan(sizeof(ValHeader), vh.payload_len)};
  }

  [[nodiscard]] Result<std::pair<ValHeader, std::size_t>> get_main_record(
      const Key& key, std::span<std::byte> out_payload) noexcept {
    std::array<std::byte, MAX_TYPED_VAL_BYTES> framed{};
    auto len = m_tree.get(m_sb.main_root, key, framed);
    if (!len) {
      return std::unexpected(len.error());
    }

    auto decoded = decode_val(std::span{framed.data(), *len});
    if (!decoded) {
      return std::unexpected(decoded.error());
    }

    if (decoded->second.size() > out_payload.size()) {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!decoded->second.empty()) {
      std::memcpy(out_payload.data(), decoded->second.data(), decoded->second.size());
    }

    return std::pair{decoded->first, decoded->second.size()};
  }

  [[nodiscard]] Result<InodeVal> read_inode(std::uint64_t ino) noexcept {
    std::array<std::byte, sizeof(InodeVal)> buf{};
    auto res = get_main_record(inode_key(ino), buf);
    if (!res) {
      return std::unexpected(res.error());
    }

    if (res->second != sizeof(InodeVal)) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    InodeVal out{};
    std::memcpy(&out, buf.data(), sizeof(out));
    if (out.object_id != ino) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    return out;
  }

  [[nodiscard]] Result<void> write_inode(const InodeVal& inode, std::uint64_t gen,
                                         AllocClass cls = AllocClass::User) noexcept {
    return put_main_record(inode_key(inode.object_id), std::as_bytes(std::span{&inode, 1}), gen,
                           cls);
  }

  struct ResolvedDirEnt {
    DirEntValHeader hdr{};
    std::uint64_t name_hash{0};
    std::uint16_t disambiguator{0};
  };

  [[nodiscard]] Result<ResolvedDirEnt> find_dirent(std::uint64_t dir_ino,
                                                   std::string_view name) noexcept {
    if (auto v = validate_name(name); !v) {
      return std::unexpected(v.error());
    }

    const std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
    const Key lo = dirent_key(dir_ino, h, 0);
    const Key hi = dirent_key(dir_ino, h, std::numeric_limits<std::uint16_t>::max());

    bool found = false;
    bool corrupt = false;
    ResolvedDirEnt match{};
    auto r = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto decoded = decode_val(raw);
          if (!decoded || decoded->second.size() < sizeof(DirEntValHeader)) {
            corrupt = true;
            return false;
          }

          DirEntValHeader hdr{};
          std::memcpy(&hdr, decoded->second.data(), sizeof(hdr));
          if (decoded->second.size() != sizeof(DirEntValHeader) + hdr.name_len) {
            corrupt = true;
            return false;
          }

          const std::string_view stored{
              reinterpret_cast<const char*>(decoded->second.data() + sizeof(hdr)), hdr.name_len};
          if (stored == name) {
            match.hdr = hdr;
            match.name_hash = k.offset_or_hash;
            match.disambiguator = k.disambiguator;
            found = true;
            return false;
          }

          return true;
        });

    if (!r) {
      return std::unexpected(r.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (!found) {
      return std::unexpected(FsError::NotFound);
    }

    return match;
  }

  [[nodiscard]] Result<std::uint16_t> next_free_disambiguator(std::uint64_t dir_ino,
                                                              std::uint64_t name_hash) noexcept {
    const Key lo = dirent_key(dir_ino, name_hash, 0);
    const Key hi = dirent_key(dir_ino, name_hash, std::numeric_limits<std::uint16_t>::max());
    std::uint32_t candidate = 0;
    auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                               [&](const Key& k, std::span<const std::byte>) noexcept {
                                 if (k.disambiguator == candidate) {
                                   ++candidate;
                                   return true;
                                 }

                                 return false;
                               });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (candidate > std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    return static_cast<std::uint16_t>(candidate);
  }

  [[nodiscard]] Result<void> insert_dirent(InodeVal& parent, std::string_view name,
                                           std::uint64_t target_ino, FileType type,
                                           std::uint64_t gen,
                                           AllocClass cls = AllocClass::User) noexcept {
    const std::uint64_t h = dir_name_hash(m_sb.hash_seed, name);
    auto disambig = next_free_disambiguator(parent.object_id, h);
    if (!disambig) {
      return std::unexpected(disambig.error());
    }

    const std::uint64_t seq = parent.next_dir_seq++;
    DirEntValHeader hdr{};
    hdr.target_ino = target_ino;
    hdr.dir_seq = seq;
    hdr.name_len = static_cast<std::uint16_t>(name.size());
    hdr.file_type = type;

    std::array<std::byte, sizeof(DirEntValHeader) + MAX_NAME_LEN> raw{};
    std::memcpy(raw.data(), &hdr, sizeof(hdr));
    std::memcpy(raw.data() + sizeof(hdr), name.data(), name.size());

    auto r = put_main_record(dirent_key(parent.object_id, h, *disambig),
                             std::span{raw.data(), sizeof(hdr) + name.size()}, gen, cls);
    if (!r) {
      return r;
    }

    DirSeqVal seq_val{h, *disambig, 0, 0};
    r = put_main_record(dirseq_key(parent.object_id, seq), std::as_bytes(std::span{&seq_val, 1}),
                        gen, cls);
    if (!r) {
      return r;
    }

    parent.size += 1;
    parent.mtime_ns = m_rt.now_ns();
    parent.ctime_ns = parent.mtime_ns;
    return write_inode(parent, gen, cls);
  }

  [[nodiscard]] Result<void> remove_dirent(InodeVal& parent, const ResolvedDirEnt& ent,
                                           std::uint64_t gen, AllocClass cls) noexcept {
    auto r =
        erase_main_record(dirent_key(parent.object_id, ent.name_hash, ent.disambiguator), gen, cls);
    if (!r) {
      return r;
    }

    r = erase_main_record(dirseq_key(parent.object_id, ent.hdr.dir_seq), gen, cls);
    if (!r) {
      return r;
    }

    if (parent.size > 0) {
      parent.size -= 1;
    }

    parent.mtime_ns = m_rt.now_ns();
    parent.ctime_ns = parent.mtime_ns;
    return write_inode(parent, gen, cls);
  }

  [[nodiscard]] Result<bool> is_dir_empty(std::uint64_t dir_ino) noexcept {
    bool has_entry = false;
    const Key lo = dirent_key(dir_ino, 0, 0);
    const Key hi = dirent_key(dir_ino, std::numeric_limits<std::uint64_t>::max(),
                              std::numeric_limits<std::uint16_t>::max());

    auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                               [&](const Key&, std::span<const std::byte>) noexcept {
                                 has_entry = true;
                                 return false;
                               });
    if (!r) {
      return std::unexpected(r.error());
    }

    return !has_entry;
  }

  // Rejects moving `moving_dir_ino` into one of its own descendants (prevents directory cycles).
  [[nodiscard]] Result<bool> is_descendant(std::uint64_t candidate_ino,
                                           std::uint64_t ancestor_ino) noexcept {
    if (candidate_ino == ancestor_ino) {
      return true;
    }

    if (candidate_ino == ROOT_INODE_ID) {
      return false;
    }

    constexpr std::size_t MAX_STACK = 64;
    std::array<std::uint64_t, MAX_STACK> stack{};
    std::size_t sp = 0;
    stack[sp++] = ancestor_ino;

    while (sp > 0) {
      const std::uint64_t cur = stack[--sp];
      const Key lo = dirent_key(cur, 0, 0);
      const Key hi = dirent_key(cur, std::numeric_limits<std::uint64_t>::max(),
                                std::numeric_limits<std::uint16_t>::max());
      bool matched = false;
      bool overflow = false;
      bool corrupt = false;
      auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                                 [&](const Key&, std::span<const std::byte> raw) noexcept {
                                   auto dec = decode_val(raw);
                                   if (!dec || dec->second.size() < sizeof(DirEntValHeader)) {
                                     corrupt = true;
                                     return false;
                                   }

                                   DirEntValHeader hdr{};
                                   std::memcpy(&hdr, dec->second.data(), sizeof(hdr));
                                   if (hdr.file_type != FileType::Directory) {
                                     return true;
                                   }

                                   if (hdr.target_ino == candidate_ino) {
                                     matched = true;
                                     return false;
                                   }

                                   if (sp >= MAX_STACK) {
                                     overflow = true;
                                     return false;
                                   }

                                   stack[sp++] = hdr.target_ino;
                                   return true;
                                 });
      if (!r) {
        return std::unexpected(r.error());
      }

      if (corrupt) {
        return std::unexpected(FsError::CorruptNode);
      }

      if (overflow) {
        return std::unexpected(FsError::InvalidArgument);
      }

      if (matched) {
        return true;
      }
    }

    return false;
  }

  struct CoveringExtent {
    Key key{};
    ExtentPtr ptr{};
    ValFlags flags{ValFlags::None};
    std::uint64_t start_off{0};
    std::uint64_t end_off{0};
  };

  // Resolves the highest-generation extent covering `logical_off` (shadow extent slicing,
  // Spec 3.5).
  [[nodiscard]] Result<std::optional<CoveringExtent>> find_covering_extent(
      std::uint64_t ino, std::uint64_t logical_off) noexcept {
    const std::uint64_t scan_lo_off =
        logical_off >= MAX_EXTENT_BYTES ? (logical_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
    const Key lo = extent_key(ino, scan_lo_off, 0);
    const Key hi = extent_key(ino, logical_off, std::numeric_limits<std::uint16_t>::max());

    std::optional<CoveringExtent> best{};
    bool corrupt = false;
    auto r = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
          auto dec = decode_val(raw);
          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
            corrupt = true;
            return false;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
              ext.logical_len > MAX_EXTENT_BYTES) {
            corrupt = true;
            return false;
          }

          const std::uint64_t ext_start = k.offset_or_hash;
          const auto ext_end = ulib::maths::checked_add(ext_start, ext.logical_len);
          if (!ext_end) {
            corrupt = true;
            return false;
          }

          if (ext_start <= logical_off && logical_off < *ext_end) {
            if (!best || ext.generation >= best->ptr.generation) {
              best = CoveringExtent{
                  .key = k,
                  .ptr = ext,
                  .flags = dec->first.val_flags,
                  .start_off = ext_start,
                  .end_off = *ext_end,
              };
            }
          }

          return true;
        });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (corrupt) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    return best;
  }

  [[nodiscard]] Result<std::uint16_t> next_extent_disambiguator(std::uint64_t ino,
                                                                std::uint64_t blk_off) noexcept {
    const Key lo = extent_key(ino, blk_off, 0);
    const Key hi = extent_key(ino, blk_off, std::numeric_limits<std::uint16_t>::max());
    std::uint32_t candidate = 0;
    auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                               [&](const Key& k, std::span<const std::byte>) noexcept {
                                 if (k.disambiguator == candidate) {
                                   ++candidate;
                                   return true;
                                 }

                                 return false;
                               });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (candidate > std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    return static_cast<std::uint16_t>(candidate);
  }

  // Streams BLAKE3-128 verification through the block cache with at most one pinned page at a time.
  [[nodiscard]] Result<void> read_and_verify_extent_slice(const ExtentPtr& ext,
                                                          std::uint64_t rel_blk_idx,
                                                          std::size_t in_blk,
                                                          std::span<std::byte> out) noexcept {
    const std::uint32_t blocks = ext.physical_len / BLOCK_SIZE;
    if (blocks == 0 || blocks > MAX_EXTENT_BLOCKS || (ext.physical_len % BLOCK_SIZE) != 0 ||
        rel_blk_idx >= blocks || in_blk > BLOCK_SIZE || out.size() > BLOCK_SIZE - in_blk)
        [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (blocks == 1) {
      auto pinned = m_block_cache.get_or_read(ext.physical_lba);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      if (ulib::crypto::Blake3::hash<16>(pinned->span()) != ext.checksum) [[unlikely]] {
        return std::unexpected(FsError::ChecksumMismatch);
      }

      std::memcpy(out.data(), pinned->data() + in_blk, out.size());
      return {};
    }

    ulib::crypto::Blake3 hasher{};
    for (std::uint32_t b = 0; b < blocks; ++b) {
      auto pinned = m_block_cache.get_or_read(ext.physical_lba + b);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      hasher.update(pinned->span());
      if (b == rel_blk_idx) {
        std::memcpy(out.data(), pinned->data() + in_blk, out.size());
      }
    }

    Checksum128 digest{};
    hasher.finalize(digest);
    if (digest != ext.checksum) [[unlikely]] {
      std::memset(out.data(), 0, out.size());
      return std::unexpected(FsError::ChecksumMismatch);
    }

    return {};
  }

  [[nodiscard]] Result<void> read_and_verify_extent_block(const ExtentPtr& ext,
                                                          std::uint64_t rel_blk_idx,
                                                          std::span<std::byte> out_block) noexcept {
    if (out_block.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    return read_and_verify_extent_slice(ext, rel_blk_idx, 0, out_block.first(BLOCK_SIZE));
  }

  [[nodiscard]] Result<void> erase_extents_in_range(std::uint64_t ino, std::uint64_t range_start,
                                                    std::uint64_t range_end, std::uint64_t gen,
                                                    AllocClass cls) noexcept {
    while (true) {
      std::optional<Key> to_erase{};
      ExtentPtr found_ext{};
      ValFlags found_flags{ValFlags::None};
      bool corrupt = false;

      const Key lo = extent_key(ino, range_start, 0);
      const Key hi = extent_key(ino, range_end - 1, std::numeric_limits<std::uint16_t>::max());
      auto scan = m_tree.scan_range(
          m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
              corrupt = true;
              return false;
            }

            ExtentPtr ext{};
            std::memcpy(&ext, dec->second.data(), sizeof(ext));
            if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                ext.logical_len > MAX_EXTENT_BYTES) {
              corrupt = true;
              return false;
            }

            const auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
            if (!ext_end) {
              corrupt = true;
              return false;
            }

            if (k.offset_or_hash >= range_start && *ext_end <= range_end) {
              to_erase = k;
              found_flags = dec->first.val_flags;
              found_ext = ext;
              return false;
            }

            return true;
          });
      if (!scan) {
        return std::unexpected(scan.error());
      }

      if (corrupt) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      if (!to_erase) {
        return {};
      }

      if (auto r = erase_main_record(*to_erase, gen, cls); !r) {
        return r;
      }

      if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.physical_len > 0) {
        if (auto r = free_blocks(found_ext.physical_lba, found_ext.physical_len / BLOCK_SIZE,
                                 found_ext.generation, /*committed_data=*/true);
            !r) {
          return r;
        }
      }
    }
  }

  [[nodiscard]] Result<void> erase_all_extents(std::uint64_t ino, std::uint64_t gen,
                                               AllocClass cls) noexcept {
    while (true) {
      std::optional<Key> to_erase{};
      ExtentPtr found_ext{};
      ValFlags found_flags{ValFlags::None};
      bool corrupt = false;

      const Key lo = extent_key(ino, 0, 0);
      const Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                std::numeric_limits<std::uint16_t>::max());
      auto scan = m_tree.scan_range(
          m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
              corrupt = true;
              return false;
            }

            to_erase = k;
            found_flags = dec->first.val_flags;
            std::memcpy(&found_ext, dec->second.data(), sizeof(found_ext));
            return false;
          });
      if (!scan) {
        return std::unexpected(scan.error());
      }

      if (corrupt) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      if (!to_erase) {
        return {};
      }

      if (auto r = erase_main_record(*to_erase, gen, cls); !r) {
        return r;
      }

      if (!erebus::has_flag(found_flags, ValFlags::Unwritten) && found_ext.physical_len > 0) {
        if (auto r = free_blocks(found_ext.physical_lba, found_ext.physical_len / BLOCK_SIZE,
                                 found_ext.generation, /*committed_data=*/true);
            !r) {
          return r;
        }
      }
    }
  }

  // Rewrites [range_start, range_end) into one contiguous ExtentPtr, erasing all superseded
  // extents fully contained in the range and defer-freeing their physical blocks.
  [[nodiscard]] Result<void> compact_range(std::uint64_t ino, InodeVal& inode,
                                           std::uint64_t range_start, std::uint64_t range_end,
                                           std::uint64_t gen, AllocClass cls) noexcept {
    if (range_start >= range_end || (range_start % BLOCK_SIZE) != 0 ||
        (range_end % BLOCK_SIZE) != 0) {
      return std::unexpected(FsError::InvalidArgument);
    }

    const std::uint64_t range_bytes = range_end - range_start;
    const std::uint32_t num_blks = static_cast<std::uint32_t>(range_bytes / BLOCK_SIZE);
    if (num_blks == 0 || num_blks > MAX_EXTENT_BLOCKS) {
      return std::unexpected(FsError::InvalidArgument);
    }

    AlignedPage<Cache> buf{m_cache, static_cast<std::size_t>(range_bytes)};
    if (!buf.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    std::uint64_t newly_mapped = 0;
    for (std::uint32_t b = 0; b < num_blks; ++b) {
      const std::uint64_t blk_off = range_start + static_cast<std::uint64_t>(b) * BLOCK_SIZE;
      const auto dst = buf.span().subspan(static_cast<std::size_t>(b) * BLOCK_SIZE, BLOCK_SIZE);
      auto cov = find_covering_extent(ino, blk_off);
      if (!cov) {
        return std::unexpected(cov.error());
      }

      if (!*cov) {
        std::memset(dst.data(), 0, BLOCK_SIZE);
        ++newly_mapped;
        continue;
      }

      if (erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
        std::memset(dst.data(), 0, BLOCK_SIZE);
        continue;
      }

      const std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
      if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, dst); !r) {
        return r;
      }
    }

    auto new_lba = alloc_blocks(num_blks, cls);
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    if (auto r = write_blocks(*new_lba, num_blks, buf.span()); !r) {
      return r;
    }

    if (auto r = erase_extents_in_range(ino, range_start, range_end, gen, cls); !r) {
      return r;
    }

    auto disambig = next_extent_disambiguator(ino, range_start);
    if (!disambig) {
      return std::unexpected(disambig.error());
    }

    ExtentPtr ext{};
    ext.physical_len = static_cast<std::uint32_t>(range_bytes);
    ext.physical_lba = *new_lba;
    ext.logical_len = range_bytes;
    ext.generation = m_sb.next_extent_gen++;
    ext.checksum = ulib::crypto::Blake3::hash<16>(buf.span());

    if (auto r = put_main_record(extent_key(ino, range_start, *disambig),
                                 std::as_bytes(std::span{&ext, 1}), gen, cls);
        !r) {
      return r;
    }

    inode.blocks += newly_mapped;
    return {};
  }

  // Compacts a multi-block base extent once more than 25% of its blocks are shadowed (Spec 3.5).
  [[nodiscard]] Result<void> maybe_compact_base_extent(std::uint64_t ino, InodeVal& inode,
                                                       std::uint64_t base_start,
                                                       std::uint64_t base_end, const Key& base_key,
                                                       std::uint64_t gen, AllocClass cls) noexcept {
    const std::uint64_t base_blocks = (base_end - base_start) / BLOCK_SIZE;
    if (base_blocks <= 1) {
      return {};
    }

    std::uint64_t shadowed = 0;
    for (std::uint64_t blk_off = base_start; blk_off < base_end; blk_off += BLOCK_SIZE) {
      auto cov = find_covering_extent(ino, blk_off);
      if (!cov) {
        return std::unexpected(cov.error());
      }

      if (*cov && !((*cov)->key == base_key)) {
        ++shadowed;
      }
    }

    if (shadowed * 4 > base_blocks) {
      return compact_range(ino, inode, base_start, base_end, gen, cls);
    }

    return {};
  }

  // Persists merged (reusable + deferred + tx) free extents into a fresh bulk-loaded alloc_root.
  [[nodiscard]] Result<TreePtr> build_alloc_tree(const ExtentMap& persisted,
                                                 std::uint64_t next_gen) noexcept {
    TreeAllocator alloc{*this, AllocClass::Reclaim, false};
    return m_tree.bulk_load_sorted(
        [&](auto&& add_item) noexcept -> Result<void> {
          std::array<FreeExtent, FREE_EXTENTS_PER_RECORD> chunk{};
          std::size_t fill = 0;
          std::uint64_t chunk_no = 0;
          Result<void> err{};

          persisted.for_each([&](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
            chunk[fill++] = FreeExtent{lba, count};
            if (fill == FREE_EXTENTS_PER_RECORD) {
              const auto bytes = std::as_bytes(std::span{chunk.data(), fill});
              if (auto r = add_item(free_extent_key(chunk_no++), bytes); !r) {
                err = r;
                return false;
              }

              fill = 0;
            }

            return true;
          });
          if (!err) {
            return err;
          }

          if (fill > 0) {
            const auto bytes = std::as_bytes(std::span{chunk.data(), fill});
            return add_item(free_extent_key(chunk_no++), bytes);
          }

          return {};
        },
        next_gen, alloc);
  }

  [[nodiscard]] Result<void> load_alloc_tree() noexcept {
    m_reusable_frees.reset();
    m_deferred_frees.reset();
    m_tx_frees.reset();
    if (m_sb.alloc_root.empty()) {
      return {};
    }

    FsError load_err = FsError::Ok;
    const Key lo = free_extent_key(0);
    const Key hi = free_extent_key(std::numeric_limits<std::uint64_t>::max());
    auto r = m_tree.scan_range(
        m_sb.alloc_root, lo, hi, [&](const Key&, std::span<const std::byte> raw) noexcept {
          if (raw.empty() || (raw.size() % sizeof(FreeExtent)) != 0) {
            load_err = FsError::CorruptNode;
            return false;
          }

          const std::size_t n = raw.size() / sizeof(FreeExtent);
          for (std::size_t i = 0; i < n; ++i) {
            FreeExtent ext{};
            std::memcpy(&ext, raw.data() + i * sizeof(FreeExtent), sizeof(ext));
            if (ext.lba == 0 || ext.count == 0 || ext.lba >= m_total_blocks ||
                ext.count > m_total_blocks - ext.lba) {
              load_err = FsError::CorruptNode;
              return false;
            }

            if (auto ins = m_reusable_frees.insert(ext.lba, ext.count); !ins) {
              load_err = ins.error();
              return false;
            }
          }

          return true;
        });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (load_err != FsError::Ok) {
      return std::unexpected(load_err);
    }

    return m_tree.for_each_node(m_sb.alloc_root,
                                [this](std::uint64_t lba, std::uint64_t) noexcept -> Result<void> {
                                  return m_reusable_frees.carve(lba, 1);
                                });
  }

  [[nodiscard]] Result<bool> replay_wal_ring() noexcept {
    if (m_sb.wal_ring_blocks == 0) {
      return false;
    }

    AlignedPage<Cache> frame_page{m_cache, BLOCK_SIZE};
    if (!frame_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    const auto slots = superblock_slot_lbas(m_total_blocks);
    Checksum128 expected_prev = compute_wal_epoch_seed(m_sb.uuid, m_sb.generation);
    std::uint64_t last_lsn = m_sb.last_global_lsn;
    std::uint32_t valid_slots = 0;

    // Pass 1: validate the hash-chained prefix of committed frames and reserve all referenced
    // extent blocks before allocating any B-tree nodes in Pass 2.
    for (std::uint32_t slot = 0; slot < m_sb.wal_ring_blocks; ++slot) {
      if (!read_block_direct(m_sb.wal_ring_start_lba + slot, frame_page.span())) {
        break;
      }

      WalFrameHeader hdr{};
      std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
      if (hdr.magic != WAL_MAGIC || hdr.epoch_gen != m_sb.generation ||
          hdr.payload_bytes > BLOCK_SIZE - sizeof(WalFrameHeader) || hdr.global_lsn <= last_lsn ||
          hdr.prev_frame_hash != expected_prev ||
          !erebus::has_flag(hdr.tx_flags(), WalFlags::Commit)) {
        break;
      }

      const auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);
      if (compute_wal_frame_checksum(hdr, payload) != hdr.frame_checksum) {
        break;
      }

      std::size_t off = 0;
      std::uint32_t count = 0;
      bool frame_ok = true;
      while (off < payload.size()) {
        if (payload.size() - off < sizeof(WalRecordHeader)) {
          frame_ok = false;
          break;
        }

        WalRecordHeader rh{};
        std::memcpy(&rh, payload.data() + off, sizeof(rh));
        off += sizeof(rh);
        if (rh.op == WalRecordOp::Put) {
          if (rh.val_len > payload.size() - off ||
              rh.val_len > CowBTree<Dev, Cache>::MAX_LEAF_VALUE_BYTES) {
            frame_ok = false;
            break;
          }

          off += rh.val_len;
        } else if (rh.op != WalRecordOp::Erase || rh.val_len != 0) {
          frame_ok = false;
          break;
        }

        ++count;
      }

      if (!frame_ok || count != hdr.record_count()) {
        break;
      }

      if (m_read_only) {
        return std::unexpected(FsError::ReadOnlyVolume);
      }

      // Reserve extent blocks, extent generations, and inode IDs from this validated frame.
      off = 0;
      while (off < payload.size()) {
        WalRecordHeader rh{};
        std::memcpy(&rh, payload.data() + off, sizeof(rh));
        off += sizeof(rh);
        if (rh.op != WalRecordOp::Put) {
          continue;
        }

        const auto val = payload.subspan(off, rh.val_len);
        off += rh.val_len;

        if (rh.key.record_type == RecordType::Extent) {
          if (auto dec = decode_val(val); dec && dec->second.size() == sizeof(ExtentPtr)) {
            ExtentPtr ext{};
            std::memcpy(&ext, dec->second.data(), sizeof(ext));
            if (!erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) &&
                ext.physical_len > 0) {
              const std::uint64_t ext_blocks = ext.physical_len / BLOCK_SIZE;
              if (auto cr = m_reusable_frees.carve(ext.physical_lba, ext_blocks); !cr) {
                return std::unexpected(cr.error());
              }

              std::uint64_t end = ext.physical_lba + ext_blocks;
              if (end == slots[1]) {
                end = slots[1] + 1;
              }

              if (end > m_sb.next_alloc_lba) {
                m_sb.next_alloc_lba = end;
              }
            }

            if (ext.generation >= m_sb.next_extent_gen) {
              m_sb.next_extent_gen = ext.generation + 1;
            }
          }
        } else if (rh.key.record_type == RecordType::Inode &&
                   rh.key.object_id >= m_sb.next_object_id) {
          m_sb.next_object_id = rh.key.object_id + 1;
        }
      }

      last_lsn = hdr.global_lsn;
      expected_prev = hdr.frame_checksum;
      valid_slots = slot + 1;
    }

    if (valid_slots == 0) {
      m_next_lsn = m_sb.last_global_lsn;
      m_last_wal_hash = expected_prev;
      return false;
    }

    // Pass 2: apply all validated frames onto main_root now that every referenced extent is
    // reserved.
    TreeAllocator alloc{*this, AllocClass::Reclaim, true};
    for (std::uint32_t slot = 0; slot < valid_slots; ++slot) {
      if (auto r = read_block_direct(m_sb.wal_ring_start_lba + slot, frame_page.span()); !r) {
        return std::unexpected(r.error());
      }

      WalFrameHeader hdr{};
      std::memcpy(&hdr, frame_page.data(), sizeof(hdr));
      const auto payload = frame_page.span().subspan(sizeof(WalFrameHeader), hdr.payload_bytes);

      std::size_t off = 0;
      while (off < payload.size()) {
        WalRecordHeader rh{};
        std::memcpy(&rh, payload.data() + off, sizeof(rh));
        off += sizeof(rh);
        if (rh.op == WalRecordOp::Put) {
          const auto val = payload.subspan(off, rh.val_len);
          off += rh.val_len;
          auto root = m_tree.put(m_sb.main_root, rh.key, val, m_sb.generation + 1, alloc);
          if (!root) {
            return std::unexpected(root.error());
          }

          m_sb.main_root = *root;
        } else {
          auto root = m_tree.erase(m_sb.main_root, rh.key, m_sb.generation + 1, alloc);
          if (root) {
            m_sb.main_root = *root;
          } else if (root.error() != FsError::NotFound) {
            return std::unexpected(root.error());
          }
        }
      }
    }

    m_next_lsn = last_lsn;
    m_last_wal_hash = expected_prev;
    m_dirty = true;
    return true;
  }

  [[nodiscard]] Result<void> reclaim_inode_data_and_record(const InodeVal& inode, std::uint64_t gen,
                                                           AllocClass cls) noexcept {
    if (inode.blocks == 0) {
      if (auto er = erase_main_record(inline_key(inode.object_id), gen, cls);
          !er && er.error() != FsError::NotFound) {
        return er;
      }
    } else if (auto r = erase_all_extents(inode.object_id, gen, cls); !r) {
      return r;
    }

    return erase_main_record(inode_key(inode.object_id), gen, cls);
  }

  [[nodiscard]] Result<void> release_unlinked_inode(InodeVal& target, std::uint64_t gen,
                                                    AllocClass cls) noexcept {
    if (target.nlink > 1) {
      target.nlink -= 1;
      target.ctime_ns = m_rt.now_ns();
      return write_inode(target, gen, cls);
    }

    if (open_refcount(target.object_id) > 0) {
      target.nlink = 0;
      target.ctime_ns = m_rt.now_ns();
      if (auto r = write_inode(target, gen, cls); !r) {
        return r;
      }

      const OrphanVal ov{target.object_id};
      return put_main_record(orphan_key(target.object_id), std::as_bytes(std::span{&ov, 1}), gen,
                             cls);
    }

    return reclaim_inode_data_and_record(target, gen, cls);
  }

  [[nodiscard]] Result<void> release_unlinked_dir(InodeVal& target, std::uint64_t gen,
                                                  AllocClass cls) noexcept {
    if (open_refcount(target.object_id) > 0) {
      target.nlink = 0;
      target.ctime_ns = m_rt.now_ns();
      if (auto r = write_inode(target, gen, cls); !r) {
        return r;
      }

      const OrphanVal ov{target.object_id};
      return put_main_record(orphan_key(target.object_id), std::as_bytes(std::span{&ov, 1}), gen,
                             cls);
    }

    return erase_main_record(inode_key(target.object_id), gen, cls);
  }

  [[nodiscard]] Result<std::size_t> reclaim_orphans() noexcept {
    std::size_t reclaimed = 0;
    const Key lo = orphan_key(0);
    const Key hi = orphan_key(std::numeric_limits<std::uint64_t>::max());

    while (true) {
      std::optional<std::uint64_t> orphan_ino{};
      bool corrupt = false;
      auto scan = m_tree.scan_range(m_sb.main_root, lo, hi,
                                    [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                      auto dec = decode_val(raw);
                                      if (!dec || dec->second.size() != sizeof(OrphanVal)) {
                                        corrupt = true;
                                        return false;
                                      }

                                      OrphanVal ov{};
                                      std::memcpy(&ov, dec->second.data(), sizeof(ov));
                                      if (ov.inode_id != k.offset_or_hash) {
                                        corrupt = true;
                                        return false;
                                      }

                                      orphan_ino = ov.inode_id;
                                      return false;
                                    });
      if (!scan) {
        return std::unexpected(scan.error());
      }

      if (corrupt) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      if (!orphan_ino) {
        return reclaimed;
      }

      TxGuard tx{*this};
      if (auto r = tx.begin(); !r) {
        return std::unexpected(r.error());
      }

      const std::uint64_t gen = m_sb.generation + 1;
      auto inode = read_inode(*orphan_ino);
      if (inode) {
        if (auto r = reclaim_inode_data_and_record(*inode, gen, AllocClass::Reclaim); !r) {
          return std::unexpected(r.error());
        }
      } else if (inode.error() != FsError::NotFound) {
        return std::unexpected(inode.error());
      }

      if (auto r = erase_main_record(orphan_key(*orphan_ino), gen, AllocClass::Reclaim); !r) {
        return std::unexpected(r.error());
      }

      if (auto r = tx.commit(); !r) {
        return std::unexpected(r.error());
      }

      ++reclaimed;
    }
  }

  [[nodiscard]] Result<bool> validate_superblock_geometry(const SuperBlock& sb) const noexcept {
    if (sb.generation == 0 || sb.total_sectors != m_total_blocks ||
        sb.next_object_id < FIRST_USER_INODE_ID || sb.wal_ring_blocks == 0) {
      return false;
    }

    const auto slots = superblock_slot_lbas(m_total_blocks);
    const auto wal_end =
        ulib::maths::checked_add(sb.wal_ring_start_lba, std::uint64_t{sb.wal_ring_blocks});
    if (sb.wal_ring_start_lba != SB_SLOT0_LBA + 1 || !wal_end || *wal_end >= slots[1] ||
        sb.next_alloc_lba < *wal_end || sb.next_alloc_lba > slots[2]) {
      return false;
    }

    return true;
  }

 public:
  Volume(Dev& dev, Cache& cache, Rt& rt,
         std::size_t cache_pages = DEFAULT_BLOCK_CACHE_PAGES) noexcept
      : m_dev{dev},
        m_cache{cache},
        m_rt{rt},
        m_block_cache{dev, cache, cache_pages},
        m_tree{dev, cache, m_block_cache},
        m_reusable_frees{cache},
        m_deferred_frees{cache},
        m_tx_frees{cache},
        m_tx_allocs{cache},
        m_open_refs{PageCacheAllocator<Cache>{cache}} {}

  [[nodiscard]] bool is_mounted() const noexcept { return m_mounted; }
  [[nodiscard]] bool is_read_only() const noexcept { return m_read_only; }
  [[nodiscard]] const SuperBlock& superblock() const noexcept { return m_sb; }
  [[nodiscard]] std::string_view label() const noexcept { return ulib::bounded_cstr(m_sb.label); }

  [[nodiscard]] BlockCacheStats cache_stats() const noexcept { return m_block_cache.stats(); }
  void drop_caches() noexcept { m_block_cache.drop_caches(); }

  [[nodiscard]] std::uint32_t open_refcount(std::uint64_t ino) const noexcept {
    std::uint32_t refs = 0;
    (void)m_open_refs.get(ino, refs);
    return refs;
  }

  [[nodiscard]] Result<void> open_inode(std::uint64_t ino) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    const std::uint32_t refs = open_refcount(ino);
    if (refs == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    if (!m_open_refs.insert(ino, refs + 1)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    return {};
  }

  [[nodiscard]] Result<void> close_inode(std::uint64_t ino) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    const std::uint32_t refs = open_refcount(ino);
    if (refs == 0) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (refs > 1) {
      if (!m_open_refs.insert(ino, refs - 1)) {
        return std::unexpected(FsError::OutOfMemory);
      }

      return {};
    }

    if (!m_read_only) {
      auto inode = read_inode(ino);
      if (inode && inode->nlink == 0) {
        TxGuard tx{*this};
        if (auto r = tx.begin(); !r) {
          return r;
        }

        const std::uint64_t gen = m_sb.generation + 1;
        if (auto r = reclaim_inode_data_and_record(*inode, gen, AllocClass::Reclaim); !r) {
          return r;
        }

        if (auto r = erase_main_record(orphan_key(ino), gen, AllocClass::Reclaim);
            !r && r.error() != FsError::NotFound) {
          return r;
        }

        if (auto r = tx.commit(); !r) {
          return r;
        }
      } else if (!inode && inode.error() != FsError::NotFound) {
        return std::unexpected(inode.error());
      }
    }

    (void)m_open_refs.erase(ino);
    return {};
  }

  [[nodiscard]] Result<std::size_t> extent_count(std::uint64_t ino) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    std::size_t count = 0;
    const Key lo = extent_key(ino, 0, 0);
    const Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                              std::numeric_limits<std::uint16_t>::max());
    auto r = m_tree.scan_range(m_sb.main_root, lo, hi,
                               [&](const Key&, std::span<const std::byte>) noexcept {
                                 ++count;
                                 return true;
                               });
    if (!r) {
      return std::unexpected(r.error());
    }

    return count;
  }

  // Compacts shadowed multi-block extents and coalesces adjacent extents up to MAX_EXTENT_BLOCKS.
  [[nodiscard]] Result<std::size_t> compact_file(std::uint64_t ino) noexcept {
    if (auto w = check_writable(); !w) {
      return std::unexpected(w.error());
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    if (inode->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (!inode->is_reg()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (inode->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (inode->blocks == 0) {
      return 0;
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    const std::uint64_t gen = m_sb.generation + 1;
    std::size_t compacted = 0;

    // Pass 1: rewrite any multi-block extent that has at least one overlapping shadow record.
    std::uint64_t cursor = 0;
    while (true) {
      std::optional<CoveringExtent> candidate{};
      bool corrupt = false;
      const Key lo = extent_key(ino, cursor, 0);
      const Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                std::numeric_limits<std::uint16_t>::max());
      auto scan = m_tree.scan_range(
          m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
              corrupt = true;
              return false;
            }

            ExtentPtr ext{};
            std::memcpy(&ext, dec->second.data(), sizeof(ext));
            if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                ext.logical_len > MAX_EXTENT_BYTES) {
              corrupt = true;
              return false;
            }

            const auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
            if (!ext_end) {
              corrupt = true;
              return false;
            }

            candidate = CoveringExtent{k, ext, dec->first.val_flags, k.offset_or_hash, *ext_end};
            return false;
          });
      if (!scan) {
        return std::unexpected(scan.error());
      }

      if (corrupt) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      if (!candidate) {
        break;
      }

      bool has_overlap = false;
      const Key ov_lo = extent_key(ino, candidate->start_off, 0);
      const Key ov_hi =
          extent_key(ino, candidate->end_off - 1, std::numeric_limits<std::uint16_t>::max());
      scan = m_tree.scan_range(m_sb.main_root, ov_lo, ov_hi,
                               [&](const Key& k, std::span<const std::byte>) noexcept {
                                 if (!(k == candidate->key)) {
                                   has_overlap = true;
                                   return false;
                                 }

                                 return true;
                               });
      if (!scan) {
        return std::unexpected(scan.error());
      }

      if (has_overlap) {
        if (auto r = compact_range(ino, *inode, candidate->start_off, candidate->end_off, gen,
                                   AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }

        ++compacted;
      }

      cursor = candidate->end_off;
    }

    // Pass 2: merge adjacent written extents into contiguous extents up to MAX_EXTENT_BLOCKS.
    cursor = 0;
    while (true) {
      std::optional<std::uint64_t> run_start{};
      std::uint64_t run_end = 0;
      std::size_t run_count = 0;
      bool corrupt = false;

      const Key lo = extent_key(ino, cursor, 0);
      const Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                std::numeric_limits<std::uint16_t>::max());
      auto scan = m_tree.scan_range(
          m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
            auto dec = decode_val(raw);
            if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
              corrupt = true;
              return false;
            }

            ExtentPtr ext{};
            std::memcpy(&ext, dec->second.data(), sizeof(ext));
            if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                ext.logical_len > MAX_EXTENT_BYTES) {
              corrupt = true;
              return false;
            }

            const auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
            if (!ext_end) {
              corrupt = true;
              return false;
            }

            if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
              if (!run_start) {
                cursor = *ext_end;
                return true;
              }

              return false;
            }

            if (!run_start) {
              run_start = k.offset_or_hash;
              run_end = *ext_end;
              run_count = 1;
              return true;
            }

            if (k.offset_or_hash == run_end && (*ext_end - *run_start) <= MAX_EXTENT_BYTES) {
              run_end = *ext_end;
              ++run_count;
              return true;
            }

            return false;
          });
      if (!scan) {
        return std::unexpected(scan.error());
      }

      if (corrupt) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      if (!run_start) {
        break;
      }

      if (run_count >= 2) {
        if (auto r = compact_range(ino, *inode, *run_start, run_end, gen, AllocClass::User); !r) {
          return std::unexpected(r.error());
        }

        ++compacted;
      }

      cursor = run_end;
    }

    if (compacted > 0) {
      inode->mtime_ns = m_rt.now_ns();
      inode->ctime_ns = inode->mtime_ns;
      if (auto r = write_inode(*inode, gen); !r) {
        return std::unexpected(r.error());
      }
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return compacted;
  }

  [[nodiscard]] Result<VolumeStats> statfs() const noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    const std::uint64_t free_blks = total_free_blocks();
    const std::uint64_t user_free =
        free_blks > m_reserved_blocks ? (free_blks - m_reserved_blocks) : 0;
    return VolumeStats{
        .total_blocks = m_total_blocks,
        .free_blocks = free_blks,
        .user_free_blocks = user_free,
        .reserved_blocks = m_reserved_blocks,
        .generation = m_sb.generation,
        .read_only = m_read_only,
    };
  }

  [[nodiscard]] Result<void> format(const FormatOptions& opts = {}) noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    m_total_blocks = m_dev.total_sectors() / *spb;
    if (m_total_blocks < MIN_VOLUME_BLOCKS) {
      return std::unexpected(FsError::NoSpace);
    }

    m_block_cache.reset();
    m_reusable_frees.reset();
    m_deferred_frees.reset();
    m_tx_frees.reset();
    m_tx_allocs.reset();
    m_open_refs.clear();
    m_in_tx = false;

    if (!m_wal_stage.init(m_cache)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    const std::uint64_t seg_bytes =
        std::clamp(opts.segment_bytes, MIN_SEGMENT_BYTES, MAX_SEGMENT_BYTES);
    const std::uint64_t seg_blocks = seg_bytes / BLOCK_SIZE;
    const std::uint32_t wal_blocks = default_wal_ring_blocks(m_total_blocks);

    m_sb = SuperBlock{};
    m_sb.magic = SUPERBLOCK_MAGIC;
    m_sb.version = FORMAT_VERSION;
    m_sb.sector_size = BLOCK_SIZE;
    m_sb.segment_size_mib = static_cast<std::uint32_t>(seg_bytes / (1024 * 1024));
    m_sb.node_size_bytes = BLOCK_SIZE;
    m_rt.fill_random(m_sb.uuid);
    m_rt.fill_random(std::as_writable_bytes(std::span{m_sb.hash_seed}));
    m_sb.generation = 1;
    m_sb.last_global_lsn = 0;
    m_sb.total_sectors = m_total_blocks;
    m_sb.segment_sectors = seg_blocks;
    m_sb.total_segments = std::max<std::uint64_t>(1, m_total_blocks / seg_blocks);
    m_sb.reserved_meta_segs = std::max<std::uint64_t>(
        1, (m_sb.total_segments * std::clamp(opts.reserved_meta_percent, 3u, 5u)) / 100);
    m_sb.next_object_id = FIRST_USER_INODE_ID;
    m_sb.wal_ring_start_lba = SB_SLOT0_LBA + 1;
    m_sb.wal_ring_blocks = wal_blocks;
    m_sb.next_alloc_lba = first_data_lba(m_sb.wal_ring_start_lba, wal_blocks);
    m_sb.next_extent_gen = 1;
    m_sb.compat_flags = static_cast<std::uint64_t>(CompatFlags::DirSeqIndex | CompatFlags::WalV1);
    m_sb.ro_compat_flags = static_cast<std::uint64_t>(RoCompatFlags::None);
    m_sb.incompat_flags = static_cast<std::uint64_t>(
        IncompatFlags::Blake3Checksums | IncompatFlags::InlineData | IncompatFlags::ShadowExtents);
    m_sb.default_csum_algo = CsumAlgo::Blake3;
    m_sb.default_enc_algo = EncAlgo::None;

    const std::size_t lbl_len = std::min(opts.label.size(), m_sb.label.size() - 1);
    std::memcpy(m_sb.label.data(), opts.label.data(), lbl_len);
    m_sb.label[lbl_len] = '\0';

    m_reserved_blocks = compute_reserved_blocks(m_total_blocks, opts.reserved_meta_percent);

    TreeAllocator alloc{*this, AllocClass::Reclaim, true};
    auto empty_root = m_tree.create_empty_root(m_sb.generation, alloc);
    if (!empty_root) {
      return std::unexpected(empty_root.error());
    }

    m_sb.main_root = *empty_root;

    auto empty_alloc = m_tree.create_empty_root(m_sb.generation, alloc);
    if (!empty_alloc) {
      return std::unexpected(empty_alloc.error());
    }

    m_sb.alloc_root = *empty_alloc;

    const std::uint64_t now = m_rt.now_ns();
    InodeVal root_ino{};
    root_ino.object_id = ROOT_INODE_ID;
    root_ino.mode = MODE_IFDIR | 0755u;
    root_ino.nlink = 2;
    root_ino.atime_ns = now;
    root_ino.mtime_ns = now;
    root_ino.ctime_ns = now;
    root_ino.crtime_ns = now;
    root_ino.next_dir_seq = 1;

    auto r = put_main_record(inode_key(ROOT_INODE_ID), std::as_bytes(std::span{&root_ino, 1}),
                             m_sb.generation, AllocClass::Reclaim, ValFlags::None, false);
    if (!r) {
      return r;
    }

    // Zero the WAL ring header block so mount recovery sees an empty ring.
    AlignedPage<Cache> zero_page{m_cache};
    if (!zero_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    zero_page.zero();
    r = write_block(m_sb.wal_ring_start_lba, zero_page.span(), false);
    if (!r) {
      return r;
    }

    r = m_block_cache.flush_dirty();
    if (!r) {
      return r;
    }

    r = m_dev.flush();
    if (!r) {
      return r;
    }

    m_sb.free_block_count = total_free_blocks();
    m_sb.sb_checksum = compute_superblock_checksum(m_sb);
    AlignedPage<Cache> sb_page{m_cache};
    if (!sb_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    std::memcpy(sb_page.data(), &m_sb, sizeof(m_sb));

    for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
      if (auto wr = write_block(slot_lba, sb_page.span(), true); !wr) {
        return wr;
      }
    }

    m_next_lsn = 0;
    m_wal_write_cursor = 0;
    m_last_wal_hash = compute_wal_epoch_seed(m_sb.uuid, m_sb.generation);
    m_wal_stage.reset();
    m_mounted = true;
    m_read_only = false;
    m_dirty = false;
    return m_dev.flush();
  }

  [[nodiscard]] Result<void> mount() noexcept {
    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    m_total_blocks = m_dev.total_sectors() / *spb;
    if (m_total_blocks < MIN_VOLUME_BLOCKS) {
      return std::unexpected(FsError::CorruptSuperblock);
    }

    m_block_cache.reset();
    m_reusable_frees.reset();
    m_deferred_frees.reset();
    m_tx_frees.reset();
    m_tx_allocs.reset();
    m_open_refs.clear();
    m_in_tx = false;

    if (!m_wal_stage.init(m_cache)) {
      return std::unexpected(FsError::OutOfMemory);
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    std::array<SuperBlock, 3> candidates{};
    std::size_t cand_count = 0;
    for (std::uint64_t slot_lba : superblock_slot_lbas(m_total_blocks)) {
      if (!read_block_direct(slot_lba, page.span())) {
        continue;
      }

      SuperBlock cand{};
      std::memcpy(&cand, page.data(), sizeof(cand));
      if (!verify_superblock_checksum(cand)) {
        continue;
      }

      auto geom_ok = validate_superblock_geometry(cand);
      if (!geom_ok || !*geom_ok) {
        continue;
      }

      candidates[cand_count++] = cand;
    }

    if (cand_count == 0) {
      return std::unexpected(FsError::CorruptSuperblock);
    }

    std::sort(candidates.begin(), candidates.begin() + cand_count,
              [](const SuperBlock& a, const SuperBlock& b) noexcept {
                return a.generation > b.generation;
              });

    bool mounted_ok = false;
    FsError last_err = FsError::CorruptSuperblock;

    for (std::size_t i = 0; i < cand_count; ++i) {
      const SuperBlock& cand = candidates[i];
      const auto incompat = static_cast<IncompatFlags>(cand.incompat_flags);
      if ((incompat & ~SUPPORTED_INCOMPAT_FLAGS) != IncompatFlags::None) {
        return std::unexpected(FsError::IncompatibleFeature);
      }

      m_block_cache.reset();
      m_sb = cand;
      m_read_only = (static_cast<RoCompatFlags>(cand.ro_compat_flags) &
                     ~SUPPORTED_RO_COMPAT_FLAGS) != RoCompatFlags::None;
      m_reserved_blocks = compute_reserved_blocks(m_total_blocks, 4);

      auto root_ino = read_inode(ROOT_INODE_ID);
      if (!root_ino || !root_ino->is_dir()) {
        last_err = root_ino ? FsError::CorruptNode : root_ino.error();
        continue;
      }

      auto al = load_alloc_tree();
      if (!al) {
        last_err = al.error();
        continue;
      }

      mounted_ok = true;
      break;
    }

    if (!mounted_ok) {
      return std::unexpected(last_err);
    }

    m_mounted = true;
    m_dirty = false;
    m_wal_write_cursor = 0;

    auto replayed = replay_wal_ring();
    if (!replayed) {
      m_mounted = false;
      return std::unexpected(replayed.error());
    }

    std::size_t reclaimed = 0;
    if (!m_read_only) {
      auto rec = reclaim_orphans();
      if (!rec) {
        m_mounted = false;
        return std::unexpected(rec.error());
      }

      reclaimed = *rec;
    }

    if (*replayed || reclaimed > 0) {
      if (auto s = sync(); !s) {
        m_mounted = false;
        return s;
      }
    }

    return {};
  }

  // Fast durability barrier for staged metadata deltas via the causal WAL (Spec 4.1, 4.3).
  [[nodiscard]] Result<void> fsync() noexcept {
    auto w = check_writable();
    if (!w) {
      return w;
    }

    if (!m_dirty) {
      return {};
    }

    if (m_wal_stage.overflowed || m_wal_stage.count == 0 ||
        m_wal_write_cursor >= m_sb.wal_ring_blocks) {
      return sync();
    }

    if (auto r = m_block_cache.flush_dirty(); !r) {
      return r;
    }

    if (auto r = m_dev.flush(); !r) {
      return r;
    }

    AlignedPage<Cache> frame{m_cache, BLOCK_SIZE};
    if (!frame.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    frame.zero();

    WalFrameHeader hdr{};
    hdr.magic = WAL_MAGIC;
    hdr.payload_bytes = static_cast<std::uint32_t>(m_wal_stage.bytes);
    hdr.global_lsn = m_next_lsn + 1;
    hdr.epoch_gen = m_sb.generation;
    hdr.shard_id = 0;
    hdr.tx_flags_and_count =
        WalFrameHeader::pack_flags_and_count(WalFlags::Commit, m_wal_stage.count);
    hdr.prev_frame_hash = m_last_wal_hash;

    const auto payload_src = m_wal_stage.buf.span().first(m_wal_stage.bytes);
    hdr.frame_checksum = compute_wal_frame_checksum(hdr, payload_src);
    std::memcpy(frame.data(), &hdr, sizeof(hdr));
    if (m_wal_stage.bytes > 0) {
      std::memcpy(frame.data() + sizeof(hdr), payload_src.data(), m_wal_stage.bytes);
    }

    if (auto r = write_block(m_sb.wal_ring_start_lba + m_wal_write_cursor, frame.span(), true);
        !r) {
      return r;
    }

    m_next_lsn = hdr.global_lsn;
    m_last_wal_hash = hdr.frame_checksum;
    ++m_wal_write_cursor;
    m_wal_stage.reset();
    return {};
  }

  [[nodiscard]] Result<void> promote_inline_to_extent(std::uint64_t ino, InodeVal& inode,
                                                      std::uint64_t gen, AllocClass cls) noexcept {
    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    page.zero();
    auto existing = get_main_record(inline_key(ino), page.span().first(MAX_INLINE_DATA_BYTES));
    if (!existing) {
      if (existing.error() == FsError::NotFound) {
        return {};
      }

      return std::unexpected(existing.error());
    }

    if (existing->second > inode.size) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    auto blk_lba = alloc_blocks(1, cls);
    if (!blk_lba) {
      return std::unexpected(blk_lba.error());
    }

    auto r = write_block(*blk_lba, page.span());
    if (!r) {
      return r;
    }

    ExtentPtr ext{};
    ext.physical_len = BLOCK_SIZE;
    ext.physical_lba = *blk_lba;
    ext.logical_len = BLOCK_SIZE;
    ext.generation = m_sb.next_extent_gen++;
    ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

    r = put_main_record(extent_key(ino, 0, 0), std::as_bytes(std::span{&ext, 1}), gen, cls);
    if (!r) {
      return r;
    }

    r = erase_main_record(inline_key(ino), gen, cls);
    if (!r) {
      return r;
    }

    inode.blocks = 1;
    return {};
  }

  // Full CoW epoch checkpoint: flush cache -> build alloc_root -> Flush -> SB FUA -> release
  // deferred.
  [[nodiscard]] Result<void> sync() noexcept {
    if (auto w = check_writable(); !w) {
      return w;
    }

    if (!m_dirty) {
      return {};
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return r;
    }

    // Quarantine old alloc_root nodes so they are recorded as free inside the new alloc_root
    // and recycled only after superblock G+1 becomes durable.
    if (!m_sb.alloc_root.empty()) {
      auto walked = m_tree.for_each_node(
          m_sb.alloc_root, [this](std::uint64_t lba, std::uint64_t gen) noexcept -> Result<void> {
            return free_blocks(lba, 1, gen, /*committed_data=*/true);
          });
      if (!walked) {
        return walked;
      }
    }

    ExtentMap persisted_frees{m_cache};
    if (auto r = persisted_frees.clone_from(m_reusable_frees); !r) {
      return r;
    }

    if (auto r = persisted_frees.merge_from(m_deferred_frees); !r) {
      return r;
    }

    if (auto r = persisted_frees.merge_from(m_tx_frees); !r) {
      return r;
    }

    const std::uint64_t next_gen = m_sb.generation + 1;
    auto new_alloc_root = build_alloc_tree(persisted_frees, next_gen);
    if (!new_alloc_root) {
      return std::unexpected(new_alloc_root.error());
    }

    // Build post-commit reusable set BEFORE committing SB G+1 so nothing after FUA can fail.
    ExtentMap post_sync_reusable{m_cache};
    if (auto r = post_sync_reusable.clone_from(m_reusable_frees); !r) {
      return r;
    }

    if (auto r = post_sync_reusable.merge_from(m_deferred_frees); !r) {
      return r;
    }

    if (auto r = post_sync_reusable.merge_from(m_tx_frees); !r) {
      return r;
    }

    if (auto r = m_block_cache.flush_dirty(); !r) {
      return r;
    }

    if (auto r = m_dev.flush(); !r) {
      return r;
    }

    SuperBlock next_sb = m_sb;
    next_sb.generation = next_gen;
    next_sb.alloc_root = *new_alloc_root;
    next_sb.last_global_lsn = m_next_lsn;
    next_sb.wal_head_lsn = m_next_lsn;
    next_sb.free_block_count = bump_free_blocks() + post_sync_reusable.total_blocks();
    next_sb.sb_checksum = compute_superblock_checksum(next_sb);

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    std::memcpy(page.data(), &next_sb, sizeof(next_sb));

    const auto slots = superblock_slot_lbas(m_total_blocks);
    const std::uint64_t target_slot = slots[next_sb.generation % 3];
    if (auto r = write_block(target_slot, page.span(), true); !r) {
      return r;
    }

    if (auto r = m_dev.flush(); !r) {
      return r;
    }

    // Superblock G+1 is durable: safe to invalidate, discard, and recycle deferred epoch-G blocks.
    m_sb = next_sb;
    m_deferred_frees.for_each(
        [this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
          m_block_cache.invalidate(lba, count);
          discard_range_best_effort(lba, count);
          return true;
        });
    m_tx_frees.for_each([this](const std::uint64_t& lba, const std::uint64_t& count) noexcept {
      m_block_cache.invalidate(lba, count);
      return true;
    });

    m_reusable_frees = std::move(post_sync_reusable);
    m_deferred_frees.reset();
    m_tx_frees.reset();

    m_wal_write_cursor = 0;
    m_last_wal_hash = compute_wal_epoch_seed(m_sb.uuid, m_sb.generation);
    m_wal_stage.reset();
    m_dirty = false;
    return tx.commit();
  }

  [[nodiscard]] Result<void> fsck() noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (!m_read_only) {
      if (auto r = m_block_cache.flush_dirty(); !r) {
        return r;
      }
    }

    auto r = m_tree.verify_tree(m_sb.main_root, /*bypass_cache=*/true);
    if (!r) {
      return r;
    }

    if (!m_sb.alloc_root.empty()) {
      r = m_tree.verify_tree(m_sb.alloc_root, /*bypass_cache=*/true);
      if (!r) {
        return r;
      }
    }

    auto root_ino = read_inode(ROOT_INODE_ID);
    if (!root_ino) {
      return std::unexpected(root_ino.error());
    }

    if (!root_ino->is_dir()) {
      return std::unexpected(FsError::CorruptNode);
    }

    FsError orphan_err = FsError::Ok;
    const Key lo = orphan_key(0);
    const Key hi = orphan_key(std::numeric_limits<std::uint64_t>::max());
    r = m_tree.scan_range(m_sb.main_root, lo, hi,
                          [&](const Key& k, std::span<const std::byte> raw) noexcept {
                            auto dec = decode_val(raw);
                            if (!dec || dec->second.size() != sizeof(OrphanVal)) {
                              orphan_err = FsError::CorruptNode;
                              return false;
                            }

                            OrphanVal ov{};
                            std::memcpy(&ov, dec->second.data(), sizeof(ov));
                            if (ov.inode_id != k.offset_or_hash) {
                              orphan_err = FsError::CorruptNode;
                              return false;
                            }

                            auto ino = read_inode(ov.inode_id);
                            if (!ino || ino->nlink != 0) {
                              orphan_err = ino ? FsError::CorruptNode : ino.error();
                              return false;
                            }

                            return true;
                          });
    if (!r) {
      return r;
    }

    if (orphan_err != FsError::Ok) {
      return std::unexpected(orphan_err);
    }

    return {};
  }

  [[nodiscard]] Result<InodeVal> stat(std::uint64_t ino) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    return read_inode(ino);
  }

  [[nodiscard]] Result<std::uint64_t> lookup(std::uint64_t dir_ino,
                                             std::string_view name) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    auto ent = find_dirent(dir_ino, name);
    if (!ent) {
      return std::unexpected(ent.error());
    }

    return ent->hdr.target_ino;
  }

  [[nodiscard]] Result<std::uint64_t> create_file(std::uint64_t dir_ino, std::string_view name,
                                                  std::uint32_t perms = 0644u) noexcept {
    if (auto w = check_writable(); !w) {
      return std::unexpected(w.error());
    }

    if (auto v = validate_name(name); !v) {
      return std::unexpected(v.error());
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (dir->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (dir->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (auto existing = find_dirent(dir_ino, name); existing) {
      return std::unexpected(FsError::AlreadyExists);
    } else if (existing.error() != FsError::NotFound) {
      return std::unexpected(existing.error());
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    const std::uint64_t gen = m_sb.generation + 1;
    const std::uint64_t now = m_rt.now_ns();
    const std::uint64_t new_ino = m_sb.next_object_id++;

    InodeVal inode{};
    inode.object_id = new_ino;
    inode.mode = MODE_IFREG | (perms & MODE_PERM_MASK);
    inode.nlink = 1;
    inode.atime_ns = now;
    inode.mtime_ns = now;
    inode.ctime_ns = now;
    inode.crtime_ns = now;

    if (auto r = write_inode(inode, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = insert_dirent(*dir, name, new_ino, FileType::Regular, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return new_ino;
  }

  [[nodiscard]] Result<std::uint64_t> mkdir(std::uint64_t dir_ino, std::string_view name,
                                            std::uint32_t perms = 0755u) noexcept {
    if (auto w = check_writable(); !w) {
      return std::unexpected(w.error());
    }

    if (auto v = validate_name(name); !v) {
      return std::unexpected(v.error());
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (dir->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (dir->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (dir->nlink == std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(FsError::NoSpace);
    }

    if (auto existing = find_dirent(dir_ino, name); existing) {
      return std::unexpected(FsError::AlreadyExists);
    } else if (existing.error() != FsError::NotFound) {
      return std::unexpected(existing.error());
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    const std::uint64_t gen = m_sb.generation + 1;
    const std::uint64_t now = m_rt.now_ns();
    const std::uint64_t new_ino = m_sb.next_object_id++;

    InodeVal inode{};
    inode.object_id = new_ino;
    inode.mode = MODE_IFDIR | (perms & MODE_PERM_MASK);
    inode.nlink = 2;
    inode.atime_ns = now;
    inode.mtime_ns = now;
    inode.ctime_ns = now;
    inode.crtime_ns = now;
    inode.next_dir_seq = 1;

    if (auto r = write_inode(inode, gen); !r) {
      return std::unexpected(r.error());
    }

    dir->nlink += 1;
    if (auto r = insert_dirent(*dir, name, new_ino, FileType::Directory, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return new_ino;
  }

  [[nodiscard]] Result<std::uint64_t> symlink(std::uint64_t dir_ino, std::string_view name,
                                              std::string_view target) noexcept {
    if (auto w = check_writable(); !w) {
      return std::unexpected(w.error());
    }

    if (auto v = validate_name(name); !v) {
      return std::unexpected(v.error());
    }

    if (target.empty() || target.size() > MAX_INLINE_DATA_BYTES) {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (dir->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (dir->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (auto existing = find_dirent(dir_ino, name); existing) {
      return std::unexpected(FsError::AlreadyExists);
    } else if (existing.error() != FsError::NotFound) {
      return std::unexpected(existing.error());
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    const std::uint64_t gen = m_sb.generation + 1;
    const std::uint64_t now = m_rt.now_ns();
    const std::uint64_t new_ino = m_sb.next_object_id++;

    InodeVal inode{};
    inode.object_id = new_ino;
    inode.mode = MODE_IFLNK | 0777;
    inode.size = target.size();
    inode.nlink = 1;
    inode.atime_ns = now;
    inode.mtime_ns = now;
    inode.ctime_ns = now;
    inode.crtime_ns = now;

    if (auto r = write_inode(inode, gen); !r) {
      return std::unexpected(r.error());
    }

    const auto target_bytes = std::as_bytes(std::span{target.data(), target.size()});
    if (auto r = put_main_record(inline_key(new_ino), target_bytes, gen, AllocClass::User); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = insert_dirent(*dir, name, new_ino, FileType::Symlink, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return new_ino;
  }

  [[nodiscard]] Result<std::size_t> readlink(std::uint64_t ino, std::span<char> out) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    if (!inode->is_symlink()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (inode->size > MAX_INLINE_DATA_BYTES || inode->size > out.size()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
    auto res = get_main_record(inline_key(ino), buf);
    if (!res) {
      return std::unexpected(res.error());
    }

    if (res->second != inode->size) {
      return std::unexpected(FsError::CorruptNode);
    }

    std::memcpy(out.data(), buf.data(), res->second);
    return res->second;
  }

  template <typename Fn>
  [[nodiscard]] Result<void> readdir(std::uint64_t dir_ino, std::uint64_t start_seq,
                                     Fn&& visitor) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    const Key lo = dirseq_key(dir_ino, start_seq);
    const Key hi = dirseq_key(dir_ino, std::numeric_limits<std::uint64_t>::max());
    FsError scan_err = FsError::Ok;

    auto r = m_tree.scan_range(
        m_sb.main_root, lo, hi, [&](const Key& seq_k, std::span<const std::byte> seq_raw) noexcept {
          auto seq_dec = decode_val(seq_raw);
          if (!seq_dec || seq_dec->second.size() != sizeof(DirSeqVal)) {
            scan_err = FsError::CorruptNode;
            return false;
          }

          DirSeqVal sv{};
          std::memcpy(&sv, seq_dec->second.data(), sizeof(sv));

          std::array<std::byte, sizeof(DirEntValHeader) + MAX_NAME_LEN> raw{};
          auto ent = get_main_record(dirent_key(dir_ino, sv.name_hash, sv.disambiguator), raw);
          if (!ent) {
            scan_err = ent.error() == FsError::NotFound ? FsError::CorruptNode : ent.error();
            return false;
          }

          if (ent->second < sizeof(DirEntValHeader)) {
            scan_err = FsError::CorruptNode;
            return false;
          }

          DirEntValHeader hdr{};
          std::memcpy(&hdr, raw.data(), sizeof(hdr));
          if (ent->second != sizeof(DirEntValHeader) + hdr.name_len) {
            scan_err = FsError::CorruptNode;
            return false;
          }

          DirEntryView view{};
          view.ino = hdr.target_ino;
          view.dir_seq = seq_k.offset_or_hash;
          view.file_type = hdr.file_type;
          view.name = std::string_view{reinterpret_cast<const char*>(raw.data() + sizeof(hdr)),
                                       hdr.name_len};
          return visitor(view);
        });
    if (!r) {
      return std::unexpected(r.error());
    }

    if (scan_err != FsError::Ok) [[unlikely]] {
      return std::unexpected(scan_err);
    }

    return {};
  }

  [[nodiscard]] Result<std::size_t> read(std::uint64_t ino, std::uint64_t offset,
                                         std::span<std::byte> out) noexcept {
    if (!m_mounted) {
      return std::unexpected(FsError::InvalidArgument);
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    if (inode->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (!inode->is_reg()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (offset >= inode->size || out.empty()) {
      return 0;
    }

    const std::size_t to_read = std::min<std::uint64_t>(out.size(), inode->size - offset);

    if (inode->blocks == 0) {
      std::array<std::byte, MAX_INLINE_DATA_BYTES> inline_buf{};
      auto res = get_main_record(inline_key(ino), inline_buf);
      if (!res) {
        if (res.error() == FsError::NotFound) {
          std::memset(out.data(), 0, to_read);
          return to_read;
        }

        return std::unexpected(res.error());
      }

      if (res->second > inode->size) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      if (offset < res->second) {
        const std::size_t copy_len =
            std::min(to_read, res->second - static_cast<std::size_t>(offset));
        std::memcpy(out.data(), inline_buf.data() + offset, copy_len);
        if (copy_len < to_read) {
          std::memset(out.data() + copy_len, 0, to_read - copy_len);
        }
      } else {
        std::memset(out.data(), 0, to_read);
      }

      return to_read;
    }

    std::size_t done = 0;
    while (done < to_read) {
      const std::uint64_t cur_off = offset + done;
      const std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
      const std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
      const std::size_t chunk = std::min<std::size_t>(to_read - done, BLOCK_SIZE - in_blk);

      auto cov = find_covering_extent(ino, blk_off);
      if (!cov) {
        return std::unexpected(cov.error());
      }

      if (!*cov || erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
        std::memset(out.data() + done, 0, chunk);
        done += chunk;
        continue;
      }

      const std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
      if (auto r =
              read_and_verify_extent_slice((*cov)->ptr, rel_blk, in_blk, out.subspan(done, chunk));
          !r) {
        return std::unexpected(r.error());
      }

      done += chunk;
    }

    return to_read;
  }

  [[nodiscard]] Result<std::size_t> write(std::uint64_t ino, std::uint64_t offset,
                                          std::span<const std::byte> data) noexcept {
    if (auto w = check_writable(); !w) {
      return std::unexpected(w.error());
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    if (inode->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (!inode->is_reg()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (inode->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (data.empty()) {
      return 0;
    }

    const auto end_off = ulib::maths::checked_add(offset, std::uint64_t{data.size()});
    if (!end_off) {
      return std::unexpected(FsError::OutOfBounds);
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return std::unexpected(r.error());
    }

    const std::uint64_t gen = m_sb.generation + 1;
    const std::uint64_t new_size = std::max(inode->size, *end_off);

    // Inline fast path for files <= 2 KiB (Spec 5.1).
    if (inode->blocks == 0 && new_size <= MAX_INLINE_DATA_BYTES) {
      std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
      auto existing = get_main_record(inline_key(ino), buf);
      if (!existing && existing.error() != FsError::NotFound) {
        return std::unexpected(existing.error());
      }

      if (existing && existing->second > inode->size) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      std::memcpy(buf.data() + offset, data.data(), data.size());

      if (auto r = put_main_record(inline_key(ino),
                                   std::span{buf.data(), static_cast<std::size_t>(new_size)}, gen,
                                   AllocClass::User);
          !r) {
        return std::unexpected(r.error());
      }

      inode->size = new_size;
      inode->mtime_ns = m_rt.now_ns();
      inode->ctime_ns = inode->mtime_ns;
      if (auto r = write_inode(*inode, gen); !r) {
        return std::unexpected(r.error());
      }

      if (auto r = tx.commit(); !r) {
        return std::unexpected(r.error());
      }

      return data.size();
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    // Promote inline data to block 0 unless the caller is replacing all of block 0 directly.
    const bool overwriting_all_blk0 = (offset == 0 && data.size() >= BLOCK_SIZE);
    if (inode->blocks == 0 && inode->size > 0) {
      if (overwriting_all_blk0) {
        if (auto r = erase_main_record(inline_key(ino), gen, AllocClass::User);
            !r && r.error() != FsError::NotFound) {
          return std::unexpected(r.error());
        }
      } else {
        if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
          return std::unexpected(r.error());
        }
      }
    }

    std::size_t done = 0;
    while (done < data.size()) {
      const std::uint64_t cur_off = offset + done;
      const std::uint64_t blk_off = ulib::maths::align_down(cur_off, BLOCK_SIZE);
      const std::size_t in_blk = static_cast<std::size_t>(cur_off - blk_off);
      const std::size_t remaining = data.size() - done;

      // Batch aligned full-block runs up to MAX_EXTENT_BLOCKS (64 KiB) into one ExtentPtr.
      if (in_blk == 0 && remaining >= BLOCK_SIZE) {
        const std::uint32_t run_blocks =
            std::min<std::size_t>(remaining / BLOCK_SIZE, MAX_EXTENT_BLOCKS);
        const std::uint64_t run_bytes_total = static_cast<std::uint64_t>(run_blocks) * BLOCK_SIZE;
        const std::uint64_t run_end = blk_off + run_bytes_total;

        bool can_batch = (run_blocks > 1);
        bool any_overlap = false;
        bool all_contained = true;
        if (can_batch) {
          const std::uint64_t scan_lo =
              blk_off >= MAX_EXTENT_BYTES ? (blk_off - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
          const Key lo = extent_key(ino, scan_lo, 0);
          const Key hi = extent_key(ino, run_end - 1, std::numeric_limits<std::uint16_t>::max());
          bool corrupt = false;
          auto scan = m_tree.scan_range(
              m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
                auto dec = decode_val(raw);
                if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                  corrupt = true;
                  return false;
                }

                ExtentPtr ext{};
                std::memcpy(&ext, dec->second.data(), sizeof(ext));
                if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                    ext.logical_len > MAX_EXTENT_BYTES) {
                  corrupt = true;
                  return false;
                }

                const auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
                if (!ext_end) {
                  corrupt = true;
                  return false;
                }

                if (k.offset_or_hash < run_end && *ext_end > blk_off) {
                  any_overlap = true;
                  if (k.offset_or_hash < blk_off || *ext_end > run_end) {
                    all_contained = false;
                    return false;
                  }
                }

                return true;
              });
          if (!scan) {
            return std::unexpected(scan.error());
          }

          if (corrupt) [[unlikely]] {
            return std::unexpected(FsError::CorruptNode);
          }

          can_batch = (!any_overlap || all_contained);
        }

        const std::uint32_t write_blks = can_batch ? run_blocks : 1;
        const std::size_t write_bytes = static_cast<std::size_t>(write_blks) * BLOCK_SIZE;
        const auto chunk_span = data.subspan(done, write_bytes);

        auto new_lba = alloc_blocks(write_blks, AllocClass::User);
        if (!new_lba) {
          return std::unexpected(new_lba.error());
        }

        if (auto r = write_blocks(*new_lba, write_blks, chunk_span); !r) {
          return std::unexpected(r.error());
        }

        ExtentPtr ext{};
        ext.physical_len = static_cast<std::uint32_t>(write_bytes);
        ext.physical_lba = *new_lba;
        ext.logical_len = write_bytes;
        ext.generation = m_sb.next_extent_gen++;
        ext.checksum = ulib::crypto::Blake3::hash<16>(chunk_span);

        if (write_blks > 1) {
          std::uint64_t newly_mapped = write_blks;
          if (any_overlap) {
            newly_mapped = 0;
            for (std::uint32_t b = 0; b < write_blks; ++b) {
              auto cov =
                  find_covering_extent(ino, blk_off + static_cast<std::uint64_t>(b) * BLOCK_SIZE);
              if (!cov) {
                return std::unexpected(cov.error());
              }

              if (!*cov) {
                ++newly_mapped;
              }
            }

            if (auto r = erase_extents_in_range(ino, blk_off, run_end, gen, AllocClass::User); !r) {
              return std::unexpected(r.error());
            }
          }

          if (auto r = put_main_record(extent_key(ino, blk_off, 0),
                                       std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
              !r) {
            return std::unexpected(r.error());
          }

          inode->blocks += newly_mapped;
        } else {
          auto cov = find_covering_extent(ino, blk_off);
          if (!cov) {
            return std::unexpected(cov.error());
          }

          if (*cov && (*cov)->start_off == blk_off && (*cov)->ptr.logical_len == BLOCK_SIZE) {
            if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                         AllocClass::User);
                !r) {
              return std::unexpected(r.error());
            }

            if (!erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
              if (auto r = free_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation,
                                       /*committed_data=*/true);
                  !r) {
                return std::unexpected(r.error());
              }
            }
          } else {
            auto disambig = next_extent_disambiguator(ino, blk_off);
            if (!disambig) {
              return std::unexpected(disambig.error());
            }

            if (auto r = put_main_record(extent_key(ino, blk_off, *disambig),
                                         std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
                !r) {
              return std::unexpected(r.error());
            }

            if (!*cov) {
              inode->blocks += 1;
            } else if ((*cov)->ptr.logical_len > BLOCK_SIZE) {
              if (auto r =
                      maybe_compact_base_extent(ino, *inode, (*cov)->start_off, (*cov)->end_off,
                                                (*cov)->key, gen, AllocClass::User);
                  !r) {
                return std::unexpected(r.error());
              }
            }
          }
        }

        done += write_bytes;
        continue;
      }

      // Partial 4 KiB write: read-modify-write via covering extent (preserving shadow semantics).
      const std::size_t chunk = std::min<std::size_t>(remaining, BLOCK_SIZE - in_blk);
      auto cov = find_covering_extent(ino, blk_off);
      if (!cov) {
        return std::unexpected(cov.error());
      }

      page.zero();
      if (*cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
        const std::uint64_t rel_blk = (blk_off - (*cov)->start_off) / BLOCK_SIZE;
        if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, page.span()); !r) {
          return std::unexpected(r.error());
        }
      }

      std::memcpy(page.data() + in_blk, data.data() + done, chunk);
      auto new_lba = alloc_blocks(1, AllocClass::User);
      if (!new_lba) {
        return std::unexpected(new_lba.error());
      }

      if (auto r = write_block(*new_lba, page.span()); !r) {
        return std::unexpected(r.error());
      }

      ExtentPtr ext{};
      ext.physical_len = BLOCK_SIZE;
      ext.physical_lba = *new_lba;
      ext.logical_len = BLOCK_SIZE;
      ext.generation = m_sb.next_extent_gen++;
      ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

      if (*cov && (*cov)->start_off == blk_off && (*cov)->ptr.logical_len == BLOCK_SIZE) {
        if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                     AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }

        if (!erebus::has_flag((*cov)->flags, ValFlags::Unwritten)) {
          if (auto r = free_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation,
                                   /*committed_data=*/true);
              !r) {
            return std::unexpected(r.error());
          }
        }
      } else {
        auto disambig = next_extent_disambiguator(ino, blk_off);
        if (!disambig) {
          return std::unexpected(disambig.error());
        }

        if (auto r = put_main_record(extent_key(ino, blk_off, *disambig),
                                     std::as_bytes(std::span{&ext, 1}), gen, AllocClass::User);
            !r) {
          return std::unexpected(r.error());
        }

        if (!*cov) {
          inode->blocks += 1;
        } else if ((*cov)->ptr.logical_len > BLOCK_SIZE) {
          if (auto r = maybe_compact_base_extent(ino, *inode, (*cov)->start_off, (*cov)->end_off,
                                                 (*cov)->key, gen, AllocClass::User);
              !r) {
            return std::unexpected(r.error());
          }
        }
      }

      done += chunk;
    }

    inode->size = new_size;
    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen); !r) {
      return std::unexpected(r.error());
    }

    if (auto r = tx.commit(); !r) {
      return std::unexpected(r.error());
    }

    return data.size();
  }

  // Zero-I/O preallocation using ValFlags::Unwritten extents (Spec 6.3).
  [[nodiscard]] Result<void> fallocate(std::uint64_t ino, std::uint64_t offset,
                                       std::uint64_t len) noexcept {
    if (auto w = check_writable(); !w) {
      return w;
    }

    if (len == 0) {
      return {};
    }

    const auto end_off = ulib::maths::checked_add(offset, len);
    if (!end_off) {
      return std::unexpected(FsError::OutOfBounds);
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    if (inode->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (!inode->is_reg()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (inode->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    const auto aligned_end = ulib::maths::align_up_checked(*end_off, BLOCK_SIZE);
    if (!aligned_end) {
      return std::unexpected(FsError::OutOfBounds);
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return r;
    }

    const std::uint64_t gen = m_sb.generation + 1;
    if (inode->blocks == 0 && inode->size > 0) {
      if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
        return r;
      }
    }

    std::uint64_t cur = ulib::maths::align_down(offset, BLOCK_SIZE);
    while (cur < *aligned_end) {
      auto cov = find_covering_extent(ino, cur);
      if (!cov) {
        return std::unexpected(cov.error());
      }

      if (*cov) {
        cur = (*cov)->end_off;
        continue;
      }

      const std::uint64_t rem_blks = (*aligned_end - cur) / BLOCK_SIZE;
      const std::uint32_t run_blks =
          static_cast<std::uint32_t>(std::min<std::uint64_t>(rem_blks, MAX_EXTENT_BLOCKS));

      ExtentPtr ext{};
      ext.physical_len = 0;
      ext.physical_lba = 0;
      ext.logical_len = static_cast<std::uint64_t>(run_blks) * BLOCK_SIZE;
      ext.generation = m_sb.next_extent_gen++;

      if (auto r = put_main_record(extent_key(ino, cur, 0), std::as_bytes(std::span{&ext, 1}), gen,
                                   AllocClass::User, ValFlags::Unwritten);
          !r) {
        return r;
      }

      inode->blocks += run_blks;
      cur += ext.logical_len;
    }

    if (*end_off > inode->size) {
      inode->size = *end_off;
    }

    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen); !r) {
      return r;
    }

    return tx.commit();
  }

  [[nodiscard]] Result<void> truncate(std::uint64_t ino, std::uint64_t new_size) noexcept {
    if (auto w = check_writable(); !w) {
      return w;
    }

    auto inode = read_inode(ino);
    if (!inode) {
      return std::unexpected(inode.error());
    }

    if (inode->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (!inode->is_reg()) {
      return std::unexpected(FsError::InvalidArgument);
    }

    if (inode->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (new_size == inode->size) {
      return {};
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return r;
    }

    const std::uint64_t gen = m_sb.generation + 1;

    if (new_size == 0) {
      if (inode->blocks == 0) {
        if (auto r = erase_main_record(inline_key(ino), gen, AllocClass::Reclaim);
            !r && r.error() != FsError::NotFound) {
          return r;
        }
      } else {
        if (auto r = erase_all_extents(ino, gen, AllocClass::Reclaim); !r) {
          return r;
        }

        inode->blocks = 0;
      }
    } else if (new_size < inode->size) {
      if (inode->blocks == 0) {
        std::array<std::byte, MAX_INLINE_DATA_BYTES> buf{};
        auto res = get_main_record(inline_key(ino), buf);
        if (!res && res.error() != FsError::NotFound) {
          return std::unexpected(res.error());
        }

        if (res && res->second > new_size) {
          if (auto r = put_main_record(inline_key(ino),
                                       std::span{buf.data(), static_cast<std::size_t>(new_size)},
                                       gen, AllocClass::Reclaim);
              !r) {
            return r;
          }
        }
      } else {
        const auto keep_end = ulib::maths::align_up_checked(new_size, BLOCK_SIZE);
        if (!keep_end) {
          return std::unexpected(FsError::OutOfBounds);
        }

        const std::size_t tail_off = static_cast<std::size_t>(new_size % BLOCK_SIZE);
        bool tail_zeroed_via_straddle = false;

        if (*keep_end > 0) {
          while (true) {
            std::uint64_t scan_lo =
                *keep_end >= MAX_EXTENT_BYTES ? (*keep_end - MAX_EXTENT_BYTES + BLOCK_SIZE) : 0;
            Key lo = extent_key(ino, scan_lo, 0);
            Key hi = extent_key(ino, *keep_end - 1, std::numeric_limits<std::uint16_t>::max());

            std::optional<Key> straddle_key{};
            ExtentPtr straddle_ext{};
            ValFlags straddle_flags{ValFlags::None};
            bool corrupt = false;
            auto scan = m_tree.scan_range(
                m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
                  auto dec = decode_val(raw);
                  if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                    corrupt = true;
                    return false;
                  }

                  ExtentPtr ext{};
                  std::memcpy(&ext, dec->second.data(), sizeof(ext));
                  if (ext.logical_len == 0 || (ext.logical_len % BLOCK_SIZE) != 0 ||
                      ext.logical_len > MAX_EXTENT_BYTES) {
                    corrupt = true;
                    return false;
                  }

                  const auto ext_end = ulib::maths::checked_add(k.offset_or_hash, ext.logical_len);
                  if (!ext_end) {
                    corrupt = true;
                    return false;
                  }

                  if (k.offset_or_hash < *keep_end && *ext_end > *keep_end) {
                    straddle_key = k;
                    straddle_ext = ext;
                    straddle_flags = dec->first.val_flags;
                    return false;
                  }

                  return true;
                });
            if (!scan) {
              return std::unexpected(scan.error());
            }

            if (corrupt) [[unlikely]] {
              return std::unexpected(FsError::CorruptNode);
            }

            if (!straddle_key) {
              break;
            }

            const std::uint64_t kept_bytes = *keep_end - straddle_key->offset_or_hash;
            const std::uint32_t kept_blks = static_cast<std::uint32_t>(kept_bytes / BLOCK_SIZE);
            const std::uint64_t old_blks = straddle_ext.logical_len / BLOCK_SIZE;

            if (erebus::has_flag(straddle_flags, ValFlags::Unwritten)) {
              straddle_ext.logical_len = kept_bytes;
              straddle_ext.generation = m_sb.next_extent_gen++;
              if (auto r =
                      put_main_record(*straddle_key, std::as_bytes(std::span{&straddle_ext, 1}),
                                      gen, AllocClass::Reclaim, straddle_flags);
                  !r) {
                return r;
              }
            } else {
              const std::uint32_t phys_blks = straddle_ext.physical_len / BLOCK_SIZE;
              if (phys_blks == 0 || phys_blks > MAX_EXTENT_BLOCKS ||
                  (straddle_ext.physical_len % BLOCK_SIZE) != 0 || kept_blks > phys_blks) {
                return std::unexpected(FsError::CorruptNode);
              }

              AlignedPage<Cache> ext_buf{m_cache, straddle_ext.physical_len};
              if (!ext_buf.valid()) {
                return std::unexpected(FsError::OutOfMemory);
              }

              if (auto r = read_blocks(straddle_ext.physical_lba, phys_blks, ext_buf.span()); !r) {
                return r;
              }

              if (ulib::crypto::Blake3::hash<16>(ext_buf.span()) != straddle_ext.checksum)
                  [[unlikely]] {
                return std::unexpected(FsError::ChecksumMismatch);
              }

              if (tail_off != 0) {
                const std::size_t zero_from = new_size - straddle_key->offset_or_hash;
                if (zero_from < kept_bytes) {
                  std::memset(ext_buf.data() + zero_from, 0,
                              static_cast<std::size_t>(kept_bytes) - zero_from);
                  tail_zeroed_via_straddle = true;
                }
              }

              auto new_lba = alloc_blocks(kept_blks, AllocClass::Reclaim);
              if (!new_lba) {
                return std::unexpected(new_lba.error());
              }

              const auto kept_span = ext_buf.span().first(static_cast<std::size_t>(kept_bytes));
              if (auto r = write_blocks(*new_lba, kept_blks, kept_span); !r) {
                return r;
              }

              ExtentPtr trimmed{};
              trimmed.physical_len = static_cast<std::uint32_t>(kept_bytes);
              trimmed.physical_lba = *new_lba;
              trimmed.logical_len = kept_bytes;
              trimmed.generation = m_sb.next_extent_gen++;
              trimmed.checksum = ulib::crypto::Blake3::hash<16>(kept_span);

              if (auto r = put_main_record(*straddle_key, std::as_bytes(std::span{&trimmed, 1}),
                                           gen, AllocClass::Reclaim);
                  !r) {
                return r;
              }

              if (auto r = free_blocks(straddle_ext.physical_lba, phys_blks,
                                       straddle_ext.generation, /*committed_data=*/true);
                  !r) {
                return r;
              }
            }

            const std::uint64_t dropped_blks = old_blks > kept_blks ? (old_blks - kept_blks) : 0;
            inode->blocks = inode->blocks > dropped_blks ? (inode->blocks - dropped_blks) : 0;
          }
        }

        if (tail_off != 0) {
          const std::uint64_t tail_blk = ulib::maths::align_down(new_size, BLOCK_SIZE);
          auto cov = find_covering_extent(ino, tail_blk);
          if (!cov) {
            return std::unexpected(cov.error());
          }

          const bool need_zero =
              *cov && !erebus::has_flag((*cov)->flags, ValFlags::Unwritten) &&
              (!tail_zeroed_via_straddle || (*cov)->ptr.logical_len == BLOCK_SIZE);
          if (need_zero) {
            AlignedPage<Cache> page{m_cache};
            if (!page.valid()) {
              return std::unexpected(FsError::OutOfMemory);
            }

            const std::uint64_t rel_blk = (tail_blk - (*cov)->start_off) / BLOCK_SIZE;
            if (auto r = read_and_verify_extent_block((*cov)->ptr, rel_blk, page.span()); !r) {
              return r;
            }

            std::memset(page.data() + tail_off, 0, BLOCK_SIZE - tail_off);
            auto new_lba = alloc_blocks(1, AllocClass::Reclaim);
            if (!new_lba) {
              return std::unexpected(new_lba.error());
            }

            if (auto r = write_block(*new_lba, page.span()); !r) {
              return r;
            }

            ExtentPtr ext{};
            ext.physical_len = BLOCK_SIZE;
            ext.physical_lba = *new_lba;
            ext.logical_len = BLOCK_SIZE;
            ext.generation = m_sb.next_extent_gen++;
            ext.checksum = ulib::crypto::Blake3::hash<16>(page.span());

            if ((*cov)->start_off == tail_blk && (*cov)->ptr.logical_len == BLOCK_SIZE) {
              if (auto r = put_main_record((*cov)->key, std::as_bytes(std::span{&ext, 1}), gen,
                                           AllocClass::Reclaim);
                  !r) {
                return r;
              }

              if (auto r = free_blocks((*cov)->ptr.physical_lba, 1, (*cov)->ptr.generation,
                                       /*committed_data=*/true);
                  !r) {
                return r;
              }
            } else {
              auto disambig = next_extent_disambiguator(ino, tail_blk);
              if (!disambig) {
                return std::unexpected(disambig.error());
              }

              auto r = put_main_record(extent_key(ino, tail_blk, *disambig),
                                       std::as_bytes(std::span{&ext, 1}), gen, AllocClass::Reclaim);
              if (!r) {
                return r;
              }
            }
          }
        }

        while (true) {
          std::optional<Key> to_erase{};
          ExtentPtr ext{};
          ValFlags flags{ValFlags::None};
          bool corrupt = false;
          auto scan = m_tree.scan_range(m_sb.main_root, extent_key(ino, *keep_end, 0),
                                        extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                                                   std::numeric_limits<std::uint16_t>::max()),
                                        [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                          auto dec = decode_val(raw);
                                          if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                            corrupt = true;
                                            return false;
                                          }

                                          to_erase = k;
                                          flags = dec->first.val_flags;
                                          std::memcpy(&ext, dec->second.data(), sizeof(ext));
                                          return false;
                                        });
          if (!scan) {
            return std::unexpected(scan.error());
          }

          if (corrupt) [[unlikely]] {
            return std::unexpected(FsError::CorruptNode);
          }

          if (!to_erase) {
            break;
          }

          if (auto r = erase_main_record(*to_erase, gen, AllocClass::Reclaim); !r) {
            return r;
          }

          if (!erebus::has_flag(flags, ValFlags::Unwritten) && ext.physical_len > 0) {
            const std::uint64_t blks = ext.physical_len / BLOCK_SIZE;
            if (auto r = free_blocks(ext.physical_lba, blks, ext.generation,
                                     /*committed_data=*/true);
                !r) {
              return r;
            }

            inode->blocks = inode->blocks > blks ? (inode->blocks - blks) : 0;
          } else {
            const std::uint64_t blks = ext.logical_len / BLOCK_SIZE;
            inode->blocks = inode->blocks > blks ? (inode->blocks - blks) : 0;
          }
        }
      }
    } else if (inode->blocks == 0 && new_size > MAX_INLINE_DATA_BYTES && inode->size > 0) {
      if (auto r = promote_inline_to_extent(ino, *inode, gen, AllocClass::User); !r) {
        return r;
      }
    }

    const bool is_shrink = new_size < inode->size;
    inode->size = new_size;
    inode->mtime_ns = m_rt.now_ns();
    inode->ctime_ns = inode->mtime_ns;
    if (auto r = write_inode(*inode, gen, is_shrink ? AllocClass::Reclaim : AllocClass::User); !r) {
      return r;
    }

    return tx.commit();
  }

  [[nodiscard]] Result<void> unlink(std::uint64_t dir_ino, std::string_view name) noexcept {
    if (auto w = check_writable(); !w) {
      return w;
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (dir->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (dir->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    auto ent = find_dirent(dir_ino, name);
    if (!ent) {
      return std::unexpected(ent.error());
    }

    auto target = read_inode(ent->hdr.target_ino);
    if (!target) {
      return std::unexpected(target.error());
    }

    if (target->is_dir()) {
      return std::unexpected(FsError::IsDirectory);
    }

    if (target->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return r;
    }

    const std::uint64_t gen = m_sb.generation + 1;
    if (auto r = remove_dirent(*dir, *ent, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    if (auto r = release_unlinked_inode(*target, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    return tx.commit();
  }

  [[nodiscard]] Result<void> rmdir(std::uint64_t dir_ino, std::string_view name) noexcept {
    if (auto w = check_writable(); !w) {
      return w;
    }

    auto dir = read_inode(dir_ino);
    if (!dir) {
      return std::unexpected(dir.error());
    }

    if (!dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (dir->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (dir->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    auto ent = find_dirent(dir_ino, name);
    if (!ent) {
      return std::unexpected(ent.error());
    }

    auto target = read_inode(ent->hdr.target_ino);
    if (!target) {
      return std::unexpected(target.error());
    }

    if (!target->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (target->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (target->size != 0) {
      return std::unexpected(FsError::DirectoryNotEmpty);
    }

    auto empty = is_dir_empty(target->object_id);
    if (!empty) {
      return std::unexpected(empty.error());
    }

    if (!*empty) {
      return std::unexpected(FsError::DirectoryNotEmpty);
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return r;
    }

    const std::uint64_t gen = m_sb.generation + 1;
    if (dir->nlink > 2) {
      dir->nlink -= 1;
    }

    if (auto r = remove_dirent(*dir, *ent, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    if (auto r = release_unlinked_dir(*target, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    return tx.commit();
  }

  [[nodiscard]] Result<void> rename(std::uint64_t old_dir_ino, std::string_view old_name,
                                    std::uint64_t new_dir_ino, std::string_view new_name) noexcept {
    if (auto w = check_writable(); !w) {
      return w;
    }

    if (auto v = validate_name(old_name); !v) {
      return v;
    }

    if (auto v = validate_name(new_name); !v) {
      return v;
    }

    auto old_dir = read_inode(old_dir_ino);
    if (!old_dir) {
      return std::unexpected(old_dir.error());
    }

    if (!old_dir->is_dir()) {
      return std::unexpected(FsError::NotDirectory);
    }

    if (old_dir->nlink == 0) {
      return std::unexpected(FsError::NotFound);
    }

    if (old_dir->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    const bool same_dir = (old_dir_ino == new_dir_ino);
    InodeVal new_dir = *old_dir;
    if (!same_dir) {
      auto nd = read_inode(new_dir_ino);
      if (!nd) {
        return std::unexpected(nd.error());
      }

      if (!nd->is_dir()) {
        return std::unexpected(FsError::NotDirectory);
      }

      if (nd->nlink == 0) {
        return std::unexpected(FsError::NotFound);
      }

      if (nd->is_immutable()) {
        return std::unexpected(FsError::Immutable);
      }

      new_dir = *nd;
    }

    auto src_ent = find_dirent(old_dir_ino, old_name);
    if (!src_ent) {
      return std::unexpected(src_ent.error());
    }

    if (same_dir && old_name == new_name) {
      return {};
    }

    auto src_ino = read_inode(src_ent->hdr.target_ino);
    if (!src_ino) {
      return std::unexpected(src_ino.error());
    }

    if (src_ino->is_immutable()) {
      return std::unexpected(FsError::Immutable);
    }

    if (src_ino->is_dir() && !same_dir) {
      auto cycle = is_descendant(new_dir_ino, src_ino->object_id);
      if (!cycle) {
        return std::unexpected(cycle.error());
      }

      if (*cycle) {
        return std::unexpected(FsError::InvalidArgument);
      }
    }

    std::optional<ResolvedDirEnt> dst_ent{};
    std::optional<InodeVal> dst_ino{};
    if (auto found = find_dirent(new_dir_ino, new_name); found) {
      dst_ent = *found;
      auto di = read_inode(found->hdr.target_ino);
      if (!di) {
        return std::unexpected(di.error());
      }

      if (di->is_immutable()) {
        return std::unexpected(FsError::Immutable);
      }

      if (src_ino->is_dir() && !di->is_dir()) {
        return std::unexpected(FsError::NotDirectory);
      }

      if (!src_ino->is_dir() && di->is_dir()) {
        return std::unexpected(FsError::IsDirectory);
      }

      if (di->is_dir()) {
        if (di->size != 0) {
          return std::unexpected(FsError::DirectoryNotEmpty);
        }

        auto empty = is_dir_empty(di->object_id);
        if (!empty) {
          return std::unexpected(empty.error());
        }

        if (!*empty) {
          return std::unexpected(FsError::DirectoryNotEmpty);
        }
      }

      dst_ino = *di;
    } else if (found.error() != FsError::NotFound) {
      return std::unexpected(found.error());
    }

    TxGuard tx{*this};
    if (auto r = tx.begin(); !r) {
      return r;
    }

    const std::uint64_t gen = m_sb.generation + 1;
    InodeVal& dst_parent = same_dir ? *old_dir : new_dir;

    if (dst_ent) {
      if (dst_ino->is_dir() && dst_parent.nlink > 2) {
        dst_parent.nlink -= 1;
      }

      if (auto r = remove_dirent(dst_parent, *dst_ent, gen, AllocClass::Reclaim); !r) {
        return r;
      }

      if (dst_ino->object_id != src_ino->object_id) {
        if (dst_ino->is_dir()) {
          if (auto r = release_unlinked_dir(*dst_ino, gen, AllocClass::Reclaim); !r) {
            return r;
          }
        } else if (auto r = release_unlinked_inode(*dst_ino, gen, AllocClass::Reclaim); !r) {
          return r;
        }
      }
    }

    if (src_ino->is_dir() && !same_dir) {
      if (old_dir->nlink > 2) {
        old_dir->nlink -= 1;
      }

      dst_parent.nlink += 1;
    }

    if (auto r = remove_dirent(*old_dir, *src_ent, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    if (auto r = insert_dirent(dst_parent, new_name, src_ino->object_id, src_ent->hdr.file_type,
                               gen, AllocClass::Reclaim);
        !r) {
      return r;
    }

    src_ino->ctime_ns = m_rt.now_ns();
    if (auto r = write_inode(*src_ino, gen, AllocClass::Reclaim); !r) {
      return r;
    }

    return tx.commit();
  }
};
}  // namespace orbis
