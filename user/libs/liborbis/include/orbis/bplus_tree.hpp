#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <utility>

#include "containers/bplus_tree.hpp"
#include "containers/lock_policy.hpp"
#include "crypto/blake3.hpp"
#include "math/maths.hpp"
#include "orbis/block_cache.hpp"
#include "orbis/concepts.hpp"
#include "orbis/format.hpp"

namespace orbis {
template <typename T>
concept BlockAllocator = requires(T& alloc, std::uint64_t lba, std::uint64_t gen) {
  { alloc.alloc_block() } noexcept -> std::same_as<Result<std::uint64_t>>;
  { alloc.free_block(lba, gen) } noexcept -> std::same_as<Result<void>>;
};

template <BlockTransport Dev, PageCacheBackend Cache>
class CowBTree {
 public:
  static constexpr std::size_t MAX_DEPTH = 16;
  static constexpr std::size_t MAX_LEAF_VALUE_BYTES =
      BLOCK_SIZE - sizeof(NodeHeader) - sizeof(LeafSlot) - 64;
  static constexpr std::size_t MAX_INTERNAL_SLOTS =
      (BLOCK_SIZE - sizeof(NodeHeader)) / sizeof(InternalSlot);

 private:
  Dev& m_dev;
  Cache& m_cache;
  BlockCache<Dev, Cache>* m_block_cache{nullptr};

  [[nodiscard]] Result<std::uint32_t> sectors_per_block() const noexcept {
    const std::uint32_t sec_sz = m_dev.sector_size();
    if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
      return std::unexpected(FsError::InvalidArgument);
    }

    return BLOCK_SIZE / sec_sz;
  }

  [[nodiscard]] static NodeHeader load_header(std::span<const std::byte> page) noexcept {
    NodeHeader hdr{};
    std::memcpy(&hdr, page.data(), sizeof(hdr));
    return hdr;
  }

  static void store_header(std::span<std::byte> page, const NodeHeader& hdr) noexcept {
    std::memcpy(page.data(), &hdr, sizeof(hdr));
  }

  [[nodiscard]] static LeafSlot load_leaf_slot(std::span<const std::byte> page,
                                               std::uint16_t idx) noexcept {
    LeafSlot slot{};
    const std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(LeafSlot);
    std::memcpy(&slot, page.data() + off, sizeof(slot));
    return slot;
  }

  static void store_leaf_slot(std::span<std::byte> page, std::uint16_t idx,
                              const LeafSlot& slot) noexcept {
    const std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(LeafSlot);
    std::memcpy(page.data() + off, &slot, sizeof(slot));
  }

  [[nodiscard]] static InternalSlot load_internal_slot(std::span<const std::byte> page,
                                                       std::uint16_t idx) noexcept {
    InternalSlot slot{};
    const std::size_t off =
        sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(InternalSlot);
    std::memcpy(&slot, page.data() + off, sizeof(slot));
    return slot;
  }

  static void store_internal_slot(std::span<std::byte> page, std::uint16_t idx,
                                  const InternalSlot& slot) noexcept {
    const std::size_t off =
        sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(InternalSlot);
    std::memcpy(page.data() + off, &slot, sizeof(slot));
  }

  // Validates checksum before parsing header, then checks header invariants, slot bounds, and
  // order.
  [[nodiscard]] static Result<NodeHeader> validate_node_page(
      const TreePtr& ptr, std::span<const std::byte> node_span,
      std::optional<std::uint8_t> expected_level) noexcept {
    if (ptr.empty() || ptr.device_id != 0 || ptr.byte_len != BLOCK_SIZE || ptr.level >= MAX_DEPTH ||
        (expected_level && ptr.level != *expected_level) || node_span.size() < BLOCK_SIZE)
        [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    const auto blk = node_span.first(BLOCK_SIZE);
    if (ulib::crypto::Blake3::hash<16>(blk) != ptr.checksum) [[unlikely]] {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    const NodeHeader hdr = load_header(blk);
    if (hdr.magic != NODE_MAGIC || hdr.self_lba != ptr.lba || hdr.generation != ptr.generation ||
        hdr.level != ptr.level || hdr.free_offset < sizeof(NodeHeader) ||
        hdr.data_offset > BLOCK_SIZE || hdr.free_offset > hdr.data_offset) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    const std::size_t slot_size = (hdr.level == 0) ? sizeof(LeafSlot) : sizeof(InternalSlot);
    if (sizeof(NodeHeader) + static_cast<std::size_t>(hdr.item_count) * slot_size !=
        hdr.free_offset) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (hdr.level == 0) {
      Key prev{};
      for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
        const LeafSlot s = load_leaf_slot(blk, i);
        if (s.val_offset < hdr.data_offset || s.val_offset > BLOCK_SIZE ||
            s.val_len > BLOCK_SIZE - s.val_offset) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        if (i > 0 && !(prev < s.key)) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        prev = s.key;
      }
    } else {
      if (hdr.item_count == 0) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }

      Key prev{};
      for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
        const InternalSlot s = load_internal_slot(blk, i);
        if (s.child.empty() || s.child.device_id != 0 || s.child.byte_len != BLOCK_SIZE ||
            s.child.level != hdr.level - 1) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        if (i > 0 && !(prev < s.min_key)) [[unlikely]] {
          return std::unexpected(FsError::CorruptNode);
        }

        prev = s.min_key;
      }
    }

    return hdr;
  }

  [[nodiscard]] Result<NodeHeader> read_node(const TreePtr& ptr, std::span<std::byte> out,
                                             std::optional<std::uint8_t> expected_level,
                                             bool bypass_cache = false) noexcept {
    if (ptr.empty() || ptr.device_id != 0 || ptr.byte_len != BLOCK_SIZE || ptr.level >= MAX_DEPTH ||
        (expected_level && ptr.level != *expected_level) || out.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    const auto node_span = out.first(BLOCK_SIZE);
    if (!bypass_cache && m_block_cache != nullptr) {
      auto pinned = m_block_cache->get_or_read(ptr.lba);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      auto hdr = validate_node_page(ptr, pinned->span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      std::memcpy(node_span.data(), pinned->data(), BLOCK_SIZE);
      return *hdr;
    }

    if (m_block_cache != nullptr) {
      if (auto r = m_block_cache->read_direct(ptr.lba, node_span); !r) {
        return std::unexpected(r.error());
      }

      return validate_node_page(ptr, node_span, expected_level);
    }

    auto spb = sectors_per_block();
    if (!spb) [[unlikely]] {
      return std::unexpected(spb.error());
    }

    auto sector_lba = ulib::maths::checked_mul(ptr.lba, std::uint64_t{*spb});
    auto sector_end =
        sector_lba ? ulib::maths::checked_add(*sector_lba, std::uint64_t{*spb}) : std::nullopt;
    if (!sector_end || *sector_end > m_dev.total_sectors()) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    if (auto r = m_dev.read_sectors(*sector_lba, *spb, node_span); !r) {
      return std::unexpected(r.error());
    }

    return validate_node_page(ptr, node_span, expected_level);
  }

  [[nodiscard]] Result<TreePtr> write_node(std::uint64_t lba, std::uint64_t generation,
                                           std::span<std::byte> buf) noexcept {
    const auto node_span = buf.first(BLOCK_SIZE);
    NodeHeader hdr = load_header(node_span);
    hdr.magic = NODE_MAGIC;
    hdr.self_lba = lba;
    hdr.generation = generation;
    store_header(node_span, hdr);

    if (m_block_cache != nullptr) {
      if (auto r = m_block_cache->write_block(lba, node_span, false); !r) {
        return std::unexpected(r.error());
      }
    } else {
      auto spb = sectors_per_block();
      if (!spb) [[unlikely]] {
        return std::unexpected(spb.error());
      }

      const auto sector_lba = ulib::maths::checked_mul(lba, std::uint64_t{*spb});
      auto sector_end =
          sector_lba ? ulib::maths::checked_add(*sector_lba, std::uint64_t{*spb}) : std::nullopt;
      if (!sector_end || *sector_end > m_dev.total_sectors()) [[unlikely]] {
        return std::unexpected(FsError::OutOfBounds);
      }

      if (auto r = m_dev.write_sectors(*sector_lba, *spb, node_span, false); !r) {
        return std::unexpected(r.error());
      }
    }

    TreePtr ptr{};
    ptr.device_id = 0;
    ptr.level = static_cast<std::uint8_t>(hdr.level);
    ptr.flags = 0;
    ptr.byte_len = BLOCK_SIZE;
    ptr.lba = lba;
    ptr.generation = generation;
    ptr.checksum = ulib::crypto::Blake3::hash<16>(node_span);
    return ptr;
  }

  [[nodiscard]] static std::uint16_t leaf_lower_bound(std::span<const std::byte> page,
                                                      std::uint16_t count,
                                                      const Key& key) noexcept {
    std::uint16_t lo = 0;
    std::uint16_t hi = count;
    while (lo < hi) {
      const std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
      if (load_leaf_slot(page, mid).key < key) {
        lo = static_cast<std::uint16_t>(mid + 1);
      } else {
        hi = mid;
      }
    }

    return lo;
  }

  [[nodiscard]] static std::uint16_t internal_find_child(std::span<const std::byte> page,
                                                         std::uint16_t count,
                                                         const Key& key) noexcept {
    std::uint16_t lo = 0;
    std::uint16_t hi = count;
    while (lo < hi) {
      const std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
      if (key < load_internal_slot(page, mid).min_key) {
        hi = mid;
      } else {
        lo = static_cast<std::uint16_t>(mid + 1);
      }
    }

    return (lo == 0) ? 0 : static_cast<std::uint16_t>(lo - 1);
  }

  static void init_empty_node(std::span<std::byte> page, std::uint16_t level) noexcept {
    std::memset(page.data(), 0, BLOCK_SIZE);
    NodeHeader hdr{};
    hdr.magic = NODE_MAGIC;
    hdr.level = level;
    hdr.item_count = 0;
    hdr.free_offset = sizeof(NodeHeader);
    hdr.data_offset = BLOCK_SIZE;
    store_header(page, hdr);
  }

  [[nodiscard]] static bool append_leaf_entry(std::span<std::byte> page, NodeHeader& hdr,
                                              const Key& k, std::span<const std::byte> v) noexcept {
    const std::size_t need_slots = hdr.free_offset + sizeof(LeafSlot);
    if (v.size() > hdr.data_offset || need_slots > hdr.data_offset - v.size()) {
      return false;
    }

    hdr.data_offset = static_cast<std::uint16_t>(hdr.data_offset - v.size());
    if (!v.empty()) {
      std::memcpy(page.data() + hdr.data_offset, v.data(), v.size());
    }

    LeafSlot slot{};
    slot.key = k;
    slot.val_offset = hdr.data_offset;
    slot.val_len = static_cast<std::uint16_t>(v.size());
    store_leaf_slot(page, hdr.item_count, slot);
    ++hdr.item_count;
    hdr.free_offset = static_cast<std::uint16_t>(hdr.free_offset + sizeof(LeafSlot));
    return true;
  }

  [[nodiscard]] static bool rebuild_leaf(std::span<const std::byte> src, std::span<std::byte> dst,
                                         const Key& target_key,
                                         std::optional<std::span<const std::byte>> new_val,
                                         bool& changed) noexcept {
    const NodeHeader src_hdr = load_header(src);
    init_empty_node(dst, 0);
    NodeHeader dst_hdr = load_header(dst);

    bool inserted = false;
    changed = false;

    for (std::uint16_t i = 0; i < src_hdr.item_count; ++i) {
      const LeafSlot s = load_leaf_slot(src, i);
      const auto existing = src.subspan(s.val_offset, s.val_len);

      if (!inserted && target_key < s.key) {
        if (new_val.has_value()) {
          if (!append_leaf_entry(dst, dst_hdr, target_key, *new_val)) {
            return false;
          }

          changed = true;
        }

        inserted = true;
      }

      if (s.key == target_key) {
        inserted = true;
        changed = true;
        if (new_val.has_value()) {
          if (!append_leaf_entry(dst, dst_hdr, target_key, *new_val)) {
            return false;
          }
        }

        continue;
      }

      if (!append_leaf_entry(dst, dst_hdr, s.key, existing)) {
        return false;
      }
    }

    if (!inserted && new_val.has_value()) {
      if (!append_leaf_entry(dst, dst_hdr, target_key, *new_val)) {
        return false;
      }

      changed = true;
    }

    store_header(dst, dst_hdr);
    return true;
  }

  // Up to 3 output children handle a leaf split where a max-size value sits between two halves.
  struct SplitResult {
    std::array<InternalSlot, 3> items{};
    std::uint8_t count{0};
    std::uint8_t level{0};
  };

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<TreePtr> flush_new_node(std::span<std::byte> page, const NodeHeader& hdr,
                                               std::uint64_t generation, Alloc& alloc) noexcept {
    store_header(page, hdr);
    auto lba = alloc.alloc_block();
    if (!lba) {
      return std::unexpected(lba.error());
    }

    return write_node(*lba, generation, page);
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<SplitResult> split_leaf(std::span<const std::byte> cur_page,
                                               const NodeHeader& src_hdr, const Key& key,
                                               std::span<const std::byte> val,
                                               std::uint64_t generation, Alloc& alloc) noexcept {
    std::array<AlignedPage<Cache>, 3> parts;
    parts[0] = AlignedPage<Cache>{m_cache};
    parts[1] = AlignedPage<Cache>{m_cache};
    parts[2] = AlignedPage<Cache>{m_cache};
    if (!parts[0].valid() || !parts[1].valid() || !parts[2].valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    std::array<NodeHeader, 3> hdrs{};
    for (std::size_t i = 0; i < 3; ++i) {
      init_empty_node(parts[i].span(), 0);
      hdrs[i] = load_header(parts[i].span());
    }

    constexpr std::size_t HALF_BYTES = (BLOCK_SIZE - sizeof(NodeHeader)) / 2;
    std::size_t cur_part = 0;
    bool inserted = false;

    auto emit = [&](const Key& k, std::span<const std::byte> v) noexcept -> bool {
      const std::size_t cur_used = (hdrs[cur_part].free_offset - sizeof(NodeHeader)) +
                                   (BLOCK_SIZE - hdrs[cur_part].data_offset);
      if (cur_part == 0 && hdrs[0].item_count > 0 && cur_used >= HALF_BYTES) {
        cur_part = 1;
      }

      if (append_leaf_entry(parts[cur_part].span(), hdrs[cur_part], k, v)) {
        return true;
      }

      if (cur_part + 1 >= parts.size()) {
        return false;
      }

      ++cur_part;
      return append_leaf_entry(parts[cur_part].span(), hdrs[cur_part], k, v);
    };

    for (std::uint16_t i = 0; i < src_hdr.item_count; ++i) {
      const LeafSlot s = load_leaf_slot(cur_page, i);
      const auto existing = cur_page.subspan(s.val_offset, s.val_len);
      if (!inserted && key < s.key) {
        if (!emit(key, val)) {
          return std::unexpected(FsError::NoSpace);
        }

        inserted = true;
      }
      if (s.key == key) {
        inserted = true;
        if (!emit(key, val)) {
          return std::unexpected(FsError::NoSpace);
        }

        continue;
      }

      if (!emit(s.key, existing)) {
        return std::unexpected(FsError::NoSpace);
      }
    }

    if (!inserted && !emit(key, val)) {
      return std::unexpected(FsError::NoSpace);
    }

    SplitResult res{};
    res.level = 0;
    for (std::size_t i = 0; i <= cur_part; ++i) {
      if (hdrs[i].item_count == 0) {
        continue;
      }

      auto ptr = flush_new_node(parts[i].span(), hdrs[i], generation, alloc);
      if (!ptr) {
        return std::unexpected(ptr.error());
      }

      res.items[res.count++] = InternalSlot{load_leaf_slot(parts[i].span(), 0).key, *ptr};
    }

    return res;
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<SplitResult> put_leaf(const TreePtr& node_ptr,
                                             std::span<const std::byte> cur_span,
                                             const NodeHeader& hdr, const Key& key,
                                             std::span<const std::byte> val,
                                             std::uint64_t generation, Alloc& alloc) noexcept {
    AlignedPage<Cache> out_page{m_cache};
    if (!out_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    bool changed = false;
    if (rebuild_leaf(cur_span, out_page.span(), key, val, changed)) {
      auto new_lba = alloc.alloc_block();
      if (!new_lba) {
        return std::unexpected(new_lba.error());
      }

      auto written = write_node(*new_lba, generation, out_page.span());
      if (!written) {
        return std::unexpected(written.error());
      }

      SplitResult res{};
      res.level = 0;
      res.count = 1;
      res.items[0] = InternalSlot{load_leaf_slot(out_page.span(), 0).key, *written};
      return res;
    }

    return split_leaf(cur_span, hdr, key, val, generation, alloc);
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<SplitResult> put_recursive(const TreePtr& node_ptr,
                                                  std::uint8_t expected_level, const Key& key,
                                                  std::span<const std::byte> val,
                                                  std::uint64_t generation, Alloc& alloc) noexcept {
    if (expected_level == 0 && m_block_cache != nullptr) {
      SplitResult res{};
      {
        auto pinned = m_block_cache->get_or_read(node_ptr.lba);
        if (!pinned) {
          return std::unexpected(pinned.error());
        }

        auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }

        auto r = put_leaf(node_ptr, pinned->span(), *hdr, key, val, generation, alloc);
        if (!r) {
          return r;
        }

        res = *r;
      }

      if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
        return std::unexpected(r.error());
      }

      return res;
    }

    AlignedPage<Cache> cur_page{m_cache};
    if (!cur_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(node_ptr, cur_page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    if (hdr->level == 0) {
      auto res = put_leaf(node_ptr, cur_page.span(), *hdr, key, val, generation, alloc);
      if (!res) {
        return res;
      }

      if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
        return std::unexpected(r.error());
      }

      return res;
    }

    const std::uint16_t child_idx = internal_find_child(cur_page.span(), hdr->item_count, key);
    const InternalSlot child_slot = load_internal_slot(cur_page.span(), child_idx);
    auto child_res = put_recursive(child_slot.child, static_cast<std::uint8_t>(hdr->level - 1), key,
                                   val, generation, alloc);
    if (!child_res) {
      return std::unexpected(child_res.error());
    }

    const std::size_t total = static_cast<std::size_t>(hdr->item_count) - 1 + child_res->count;

    auto stream_slot = [&](std::size_t logical_idx) noexcept -> InternalSlot {
      if (logical_idx < child_idx) {
        return load_internal_slot(cur_page.span(), static_cast<std::uint16_t>(logical_idx));
      }

      if (logical_idx < child_idx + child_res->count) {
        return child_res->items[logical_idx - child_idx];
      }

      return load_internal_slot(cur_page.span(),
                                static_cast<std::uint16_t>(logical_idx - child_res->count + 1));
    };

    auto write_internal_slice = [&](std::size_t begin,
                                    std::size_t end) noexcept -> Result<InternalSlot> {
      AlignedPage<Cache> page{m_cache};
      if (!page.valid()) {
        return std::unexpected(FsError::OutOfMemory);
      }

      init_empty_node(page.span(), hdr->level);
      NodeHeader nh = load_header(page.span());
      Key first_key{};
      for (std::size_t i = begin; i < end; ++i) {
        const InternalSlot s = stream_slot(i);
        if (i == begin) {
          first_key = s.min_key;
        }

        store_internal_slot(page.span(), nh.item_count++, s);
      }

      nh.free_offset = sizeof(NodeHeader) + nh.item_count * sizeof(InternalSlot);

      auto ptr = flush_new_node(page.span(), nh, generation, alloc);
      if (!ptr) {
        return std::unexpected(ptr.error());
      }

      return InternalSlot{first_key, *ptr};
    };

    if (total <= MAX_INTERNAL_SLOTS) {
      auto updated = write_internal_slice(0, total);
      if (!updated) {
        return std::unexpected(updated.error());
      }

      if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
        return std::unexpected(r.error());
      }

      SplitResult res{};
      res.level = static_cast<std::uint8_t>(hdr->level);
      res.count = 1;
      res.items[0] = *updated;
      return res;
    }

    const std::size_t mid = total / 2;
    auto left = write_internal_slice(0, mid);
    if (!left) {
      return std::unexpected(left.error());
    }

    auto right = write_internal_slice(mid, total);
    if (!right) {
      return std::unexpected(right.error());
    }

    if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
      return std::unexpected(r.error());
    }

    SplitResult res{};
    res.level = static_cast<std::uint8_t>(hdr->level);
    res.count = 2;
    res.items[0] = *left;
    res.items[1] = *right;
    return res;
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<std::optional<InternalSlot>> erase_leaf(
      const TreePtr& node_ptr, std::span<const std::byte> cur_span, const NodeHeader& hdr,
      const Key& key, std::uint64_t generation, Alloc& alloc, bool& erased) noexcept {
    // Skip allocating or copying a leaf when the key is absent.
    const std::uint16_t idx = leaf_lower_bound(cur_span, hdr.item_count, key);
    if (idx >= hdr.item_count || load_leaf_slot(cur_span, idx).key != key) {
      erased = false;
      InternalSlot unchanged{};
      unchanged.child = node_ptr;
      if (hdr.item_count > 0) {
        unchanged.min_key = load_leaf_slot(cur_span, 0).key;
      }

      return unchanged;
    }

    AlignedPage<Cache> out_page{m_cache};
    if (!out_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    bool changed = false;
    if (!rebuild_leaf(cur_span, out_page.span(), key, std::nullopt, changed) || !changed) {
      return std::unexpected(FsError::CorruptNode);
    }

    erased = true;
    const NodeHeader nh = load_header(out_page.span());
    if (nh.item_count == 0) {
      return std::nullopt;
    }

    auto ptr = flush_new_node(out_page.span(), nh, generation, alloc);
    if (!ptr) {
      return std::unexpected(ptr.error());
    }

    return InternalSlot{load_leaf_slot(out_page.span(), 0).key, *ptr};
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<std::optional<InternalSlot>> erase_recursive(
      const TreePtr& node_ptr, std::uint8_t expected_level, const Key& key,
      std::uint64_t generation, Alloc& alloc, bool& erased) noexcept {
    if (expected_level == 0 && m_block_cache != nullptr) {
      std::optional<InternalSlot> res{};
      {
        auto pinned = m_block_cache->get_or_read(node_ptr.lba);
        if (!pinned) {
          return std::unexpected(pinned.error());
        }

        auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }

        auto r = erase_leaf(node_ptr, pinned->span(), *hdr, key, generation, alloc, erased);
        if (!r) {
          return r;
        }

        res = *r;
      }

      if (erased) {
        if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
          return std::unexpected(r.error());
        }
      }

      return res;
    }

    AlignedPage<Cache> cur_page{m_cache};
    if (!cur_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(node_ptr, cur_page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    if (hdr->level == 0) {
      auto res = erase_leaf(node_ptr, cur_page.span(), *hdr, key, generation, alloc, erased);
      if (!res) {
        return res;
      }

      if (erased) {
        if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
          return std::unexpected(r.error());
        }
      }

      return res;
    }

    const std::uint16_t child_idx = internal_find_child(cur_page.span(), hdr->item_count, key);
    const InternalSlot child_slot = load_internal_slot(cur_page.span(), child_idx);
    auto child_res = erase_recursive(child_slot.child, static_cast<std::uint8_t>(hdr->level - 1),
                                     key, generation, alloc, erased);
    if (!child_res) {
      return std::unexpected(child_res.error());
    }

    if (!erased) {
      return InternalSlot{load_internal_slot(cur_page.span(), 0).min_key, node_ptr};
    }

    AlignedPage<Cache> out_page{m_cache};
    if (!out_page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    init_empty_node(out_page.span(), hdr->level);
    NodeHeader nh = load_header(out_page.span());

    for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
      if (i == child_idx) {
        if (child_res->has_value()) {
          store_internal_slot(out_page.span(), nh.item_count++, **child_res);
        }
      } else {
        store_internal_slot(out_page.span(), nh.item_count++,
                            load_internal_slot(cur_page.span(), i));
      }
    }

    if (nh.item_count == 0) {
      if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
        return std::unexpected(r.error());
      }

      return std::nullopt;
    }

    nh.free_offset = sizeof(NodeHeader) + nh.item_count * sizeof(InternalSlot);
    auto ptr = flush_new_node(out_page.span(), nh, generation, alloc);
    if (!ptr) {
      return std::unexpected(ptr.error());
    }

    if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
      return std::unexpected(r.error());
    }

    return InternalSlot{load_internal_slot(out_page.span(), 0).min_key, *ptr};
  }

  template <typename Fn>
  [[nodiscard]] Result<bool> scan_recursive(const TreePtr& node_ptr, std::uint8_t expected_level,
                                            const Key& min_key, const Key& max_key,
                                            Fn&& visitor) noexcept {
    if (expected_level == 0 && m_block_cache != nullptr) {
      auto pinned = m_block_cache->get_or_read(node_ptr.lba);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      const std::uint16_t start = leaf_lower_bound(pinned->span(), hdr->item_count, min_key);
      for (std::uint16_t i = start; i < hdr->item_count; ++i) {
        const LeafSlot s = load_leaf_slot(pinned->span(), i);
        if (max_key < s.key) {
          return false;
        }

        const auto val = pinned->span().subspan(s.val_offset, s.val_len);
        if (!visitor(s.key, val)) {
          return false;
        }
      }

      return true;
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(node_ptr, page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    if (hdr->level == 0) {
      const std::uint16_t start = leaf_lower_bound(page.span(), hdr->item_count, min_key);
      for (std::uint16_t i = start; i < hdr->item_count; ++i) {
        const LeafSlot s = load_leaf_slot(page.span(), i);
        if (max_key < s.key) {
          return false;
        }

        const auto val = page.span().subspan(s.val_offset, s.val_len);
        if (!visitor(s.key, val)) {
          return false;
        }
      }

      return true;
    }

    const std::uint16_t start = internal_find_child(page.span(), hdr->item_count, min_key);
    for (std::uint16_t i = start; i < hdr->item_count; ++i) {
      const InternalSlot s = load_internal_slot(page.span(), i);
      if (max_key < s.min_key) {
        return false;
      }

      auto cont = scan_recursive(s.child, static_cast<std::uint8_t>(hdr->level - 1), min_key,
                                 max_key, visitor);
      if (!cont) {
        return std::unexpected(cont.error());
      }

      if (!*cont) {
        return false;
      }
    }

    return true;
  }

  template <typename Fn>
  [[nodiscard]] Result<void> for_each_node_recursive(const TreePtr& node_ptr,
                                                     std::uint8_t expected_level,
                                                     Fn&& visitor) noexcept {
    if (expected_level == 0 && m_block_cache != nullptr) {
      {
        auto pinned = m_block_cache->get_or_read(node_ptr.lba);
        if (!pinned) {
          return std::unexpected(pinned.error());
        }

        auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }
      }

      return visitor(node_ptr.lba, node_ptr.generation);
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(node_ptr, page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    if (hdr->level > 0) {
      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        const InternalSlot s = load_internal_slot(page.span(), i);
        auto r =
            for_each_node_recursive(s.child, static_cast<std::uint8_t>(hdr->level - 1), visitor);
        if (!r) {
          return r;
        }
      }
    }

    return visitor(node_ptr.lba, node_ptr.generation);
  }

  template <typename OnNode, typename OnLeafItem>
  [[nodiscard]] Result<bool> walk_tree_recursive(const TreePtr& node_ptr,
                                                 std::uint8_t expected_level, OnNode&& on_node,
                                                 OnLeafItem&& on_leaf_item) noexcept {
    auto visit = on_node(node_ptr);
    if (!visit) {
      return std::unexpected(visit.error());
    }

    if (!*visit) {
      return true;
    }

    if (expected_level == 0) {
      if (m_block_cache != nullptr) {
        auto pinned = m_block_cache->get_or_read(node_ptr.lba);
        if (!pinned) {
          return std::unexpected(pinned.error());
        }

        auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }

        for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
          const LeafSlot s = load_leaf_slot(pinned->span(), i);
          const auto val = pinned->span().subspan(s.val_offset, s.val_len);
          auto cont = on_leaf_item(s.key, val);
          if (!cont) {
            return std::unexpected(cont.error());
          }

          if (!*cont) {
            return false;
          }
        }

        return true;
      }

      AlignedPage<Cache> page{m_cache};
      if (!page.valid()) {
        return std::unexpected(FsError::OutOfMemory);
      }

      auto hdr = read_node(node_ptr, page.span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        const LeafSlot s = load_leaf_slot(page.span(), i);
        const auto val = page.span().subspan(s.val_offset, s.val_len);
        auto cont = on_leaf_item(s.key, val);
        if (!cont) {
          return std::unexpected(cont.error());
        }

        if (!*cont) {
          return false;
        }
      }

      return true;
    }

    // Copy internal node out of cache so no PinnedPage stays held across recursion.
    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(node_ptr, page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
      const InternalSlot s = load_internal_slot(page.span(), i);
      auto cont = walk_tree_recursive(s.child, static_cast<std::uint8_t>(hdr->level - 1), on_node,
                                      on_leaf_item);
      if (!cont) {
        return cont;
      }

      if (!*cont) {
        return false;
      }
    }

    return true;
  }

  [[nodiscard]] Result<void> verify_recursive(const TreePtr& node_ptr, std::uint8_t expected_level,
                                              const Key* lower_bound, const Key* upper_bound,
                                              bool bypass_cache) noexcept {
    if (expected_level == 0 && !bypass_cache && m_block_cache != nullptr) {
      auto pinned = m_block_cache->get_or_read(node_ptr.lba);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        const LeafSlot s = load_leaf_slot(pinned->span(), i);
        if (lower_bound != nullptr && s.key < *lower_bound) {
          return std::unexpected(FsError::CorruptNode);
        }

        if (upper_bound != nullptr && !(s.key < *upper_bound)) {
          return std::unexpected(FsError::CorruptNode);
        }
      }

      return {};
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(node_ptr, page.span(), expected_level, bypass_cache);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    if (hdr->level == 0) {
      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        const LeafSlot s = load_leaf_slot(page.span(), i);
        if (lower_bound != nullptr && s.key < *lower_bound) {
          return std::unexpected(FsError::CorruptNode);
        }

        if (upper_bound != nullptr && !(s.key < *upper_bound)) {
          return std::unexpected(FsError::CorruptNode);
        }
      }

      return {};
    }

    for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
      const InternalSlot s = load_internal_slot(page.span(), i);
      if (lower_bound != nullptr && s.min_key < *lower_bound) {
        return std::unexpected(FsError::CorruptNode);
      }

      if (upper_bound != nullptr && !(s.min_key < *upper_bound)) {
        return std::unexpected(FsError::CorruptNode);
      }

      const Key next_key =
          (i + 1 < hdr->item_count)
              ? load_internal_slot(page.span(), static_cast<std::uint16_t>(i + 1)).min_key
              : Key{};
      const Key* child_upper = (i + 1 < hdr->item_count) ? &next_key : upper_bound;
      auto r = verify_recursive(s.child, static_cast<std::uint8_t>(hdr->level - 1), &s.min_key,
                                child_upper, bypass_cache);
      if (!r) {
        return r;
      }
    }

    return {};
  }

 public:
  CowBTree(Dev& dev, Cache& cache) noexcept : m_dev{dev}, m_cache{cache} {}

  CowBTree(Dev& dev, Cache& cache, BlockCache<Dev, Cache>& block_cache) noexcept
      : m_dev{dev}, m_cache{cache}, m_block_cache{&block_cache} {}

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<TreePtr> create_empty_root(std::uint64_t generation, Alloc& alloc) noexcept {
    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    init_empty_node(page.span(), 0);
    auto lba = alloc.alloc_block();
    if (!lba) {
      return std::unexpected(lba.error());
    }

    return write_node(*lba, generation, page.span());
  }

  // Packs a strictly ascending stream of (Key, value) entries directly into leaves and builds
  // internal levels bottom-up, avoiding intermediate CoW node churn.
  template <BlockAllocator Alloc, typename EmitFn>
  [[nodiscard]] Result<TreePtr> bulk_load_sorted(EmitFn&& emit, std::uint64_t generation,
                                                 Alloc& alloc) noexcept {
    using SlotMap =
        ulib::BPlusTree<std::uint64_t, InternalSlot, 1024, PageCacheAllocator<Cache>, ulib::NoLock>;

    AlignedPage<Cache> leaf{m_cache};
    if (!leaf.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    init_empty_node(leaf.span(), 0);
    NodeHeader leaf_hdr = load_header(leaf.span());

    SlotMap cur_level{PageCacheAllocator<Cache>{m_cache}};
    std::uint64_t cur_count = 0;

    auto flush_leaf = [&]() noexcept -> Result<void> {
      if (leaf_hdr.item_count == 0) {
        return {};
      }

      auto ptr = flush_new_node(leaf.span(), leaf_hdr, generation, alloc);
      if (!ptr) {
        return std::unexpected(ptr.error());
      }

      const InternalSlot slot{load_leaf_slot(leaf.span(), 0).key, *ptr};
      if (!cur_level.insert(cur_count++, slot)) {
        return std::unexpected(FsError::OutOfMemory);
      }

      init_empty_node(leaf.span(), 0);
      leaf_hdr = load_header(leaf.span());
      return {};
    };

    auto add_item = [&](const Key& k, std::span<const std::byte> v) noexcept -> Result<void> {
      if (v.size() > MAX_LEAF_VALUE_BYTES) {
        return std::unexpected(FsError::InvalidArgument);
      }

      if (!append_leaf_entry(leaf.span(), leaf_hdr, k, v)) {
        if (auto r = flush_leaf(); !r) {
          return r;
        }

        if (!append_leaf_entry(leaf.span(), leaf_hdr, k, v)) {
          return std::unexpected(FsError::NoSpace);
        }
      }

      return {};
    };

    if (auto r = emit(add_item); !r) {
      return std::unexpected(r.error());
    }

    if (cur_count == 0 && leaf_hdr.item_count == 0) {
      return create_empty_root(generation, alloc);
    }

    if (auto r = flush_leaf(); !r) {
      return std::unexpected(r.error());
    }

    std::uint16_t level = 0;
    while (cur_count > 1) {
      if (static_cast<std::size_t>(level) + 1 >= MAX_DEPTH) {
        return std::unexpected(FsError::NoSpace);
      }

      ++level;
      SlotMap next_level{PageCacheAllocator<Cache>{m_cache}};
      std::uint64_t next_count = 0;
      init_empty_node(leaf.span(), level);
      NodeHeader nh = load_header(leaf.span());
      Key first_key{};
      Result<void> build_err{};

      auto flush_internal = [&]() noexcept -> Result<void> {
        if (nh.item_count == 0) {
          return {};
        }

        nh.free_offset =
            static_cast<std::uint16_t>(sizeof(NodeHeader) + nh.item_count * sizeof(InternalSlot));
        auto ptr = flush_new_node(leaf.span(), nh, generation, alloc);
        if (!ptr) {
          return std::unexpected(ptr.error());
        }

        if (!next_level.insert(next_count++, InternalSlot{first_key, *ptr})) {
          return std::unexpected(FsError::OutOfMemory);
        }

        init_empty_node(leaf.span(), level);
        nh = load_header(leaf.span());
        return {};
      };

      cur_level.range(0, std::numeric_limits<std::uint64_t>::max(),
                      [&](const std::uint64_t&, const InternalSlot& s) noexcept {
                        if (nh.item_count == MAX_INTERNAL_SLOTS) {
                          if (auto r = flush_internal(); !r) {
                            build_err = r;
                            return false;
                          }
                        }

                        if (nh.item_count == 0) {
                          first_key = s.min_key;
                        }

                        store_internal_slot(leaf.span(), nh.item_count++, s);
                        return true;
                      });
      if (!build_err) {
        return std::unexpected(build_err.error());
      }

      if (auto r = flush_internal(); !r) {
        return std::unexpected(r.error());
      }

      cur_level = std::move(next_level);
      cur_count = next_count;
    }

    InternalSlot root_slot{};
    if (!cur_level.get(0, root_slot)) {
      return std::unexpected(FsError::CorruptNode);
    }

    return root_slot.child;
  }

  [[nodiscard]] Result<void> verify_tree(const TreePtr& root, bool bypass_cache = false) noexcept {
    if (root.empty()) {
      return std::unexpected(FsError::CorruptNode);
    }

    return verify_recursive(root, root.level, nullptr, nullptr, bypass_cache);
  }

  template <typename Fn>
  [[nodiscard]] Result<void> for_each_node(const TreePtr& root, Fn&& visitor) noexcept {
    if (root.empty()) {
      return {};
    }

    return for_each_node_recursive(root, root.level, visitor);
  }

  // Subtree-pruning tree walk: `on_node(ptr)` runs before reading each node; returning false skips
  // reading and descending into that subtree.
  template <typename OnNode, typename OnLeafItem>
  [[nodiscard]] Result<void> walk_tree(const TreePtr& root, OnNode&& on_node,
                                       OnLeafItem&& on_leaf_item) noexcept {
    if (root.empty()) {
      return {};
    }

    auto r = walk_tree_recursive(root, root.level, on_node, on_leaf_item);
    if (!r) {
      return std::unexpected(r.error());
    }

    return {};
  }

  [[nodiscard]] Result<std::size_t> get(const TreePtr& root, const Key& key,
                                        std::span<std::byte> out_val) noexcept {
    if (root.empty() || root.level >= MAX_DEPTH) {
      return std::unexpected(FsError::NotFound);
    }

    TreePtr cur = root;
    std::uint8_t expected_level = root.level;

    if (m_block_cache != nullptr) {
      while (true) {
        auto pinned = m_block_cache->get_or_read(cur.lba);
        if (!pinned) {
          return std::unexpected(pinned.error());
        }

        auto hdr = validate_node_page(cur, pinned->span(), expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }

        if (hdr->level == 0) {
          const std::uint16_t idx = leaf_lower_bound(pinned->span(), hdr->item_count, key);
          if (idx >= hdr->item_count) {
            return std::unexpected(FsError::NotFound);
          }

          const LeafSlot s = load_leaf_slot(pinned->span(), idx);
          if (s.key != key) {
            return std::unexpected(FsError::NotFound);
          }

          if (s.val_len > out_val.size()) {
            return std::unexpected(FsError::InvalidArgument);
          }

          if (s.val_len > 0) {
            std::memcpy(out_val.data(), pinned->data() + s.val_offset, s.val_len);
          }

          return s.val_len;
        }

        const std::uint16_t child_idx = internal_find_child(pinned->span(), hdr->item_count, key);
        cur = load_internal_slot(pinned->span(), child_idx).child;
        expected_level = static_cast<std::uint8_t>(hdr->level - 1);
      }
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    while (true) {
      auto hdr = read_node(cur, page.span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      if (hdr->level == 0) {
        const std::uint16_t idx = leaf_lower_bound(page.span(), hdr->item_count, key);
        if (idx >= hdr->item_count) {
          return std::unexpected(FsError::NotFound);
        }

        const LeafSlot s = load_leaf_slot(page.span(), idx);
        if (s.key != key) {
          return std::unexpected(FsError::NotFound);
        }

        if (s.val_len > out_val.size()) {
          return std::unexpected(FsError::InvalidArgument);
        }

        if (s.val_len > 0) {
          std::memcpy(out_val.data(), page.data() + s.val_offset, s.val_len);
        }

        return s.val_len;
      }

      const std::uint16_t child_idx = internal_find_child(page.span(), hdr->item_count, key);
      cur = load_internal_slot(page.span(), child_idx).child;
      expected_level = static_cast<std::uint8_t>(hdr->level - 1);
    }
  }

  template <typename Fn>
  [[nodiscard]] Result<void> scan_range(const TreePtr& root, const Key& min_key, const Key& max_key,
                                        Fn&& visitor) noexcept {
    if (root.empty() || max_key < min_key) {
      return {};
    }

    auto r = scan_recursive(root, root.level, min_key, max_key, visitor);
    if (!r) {
      return std::unexpected(r.error());
    }

    return {};
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<TreePtr> put(const TreePtr& root, const Key& key,
                                    std::span<const std::byte> val, std::uint64_t generation,
                                    Alloc& alloc) noexcept {
    if (val.size() > MAX_LEAF_VALUE_BYTES) {
      return std::unexpected(FsError::InvalidArgument);
    }

    TreePtr active_root = root;
    if (active_root.empty()) {
      auto created = create_empty_root(generation, alloc);
      if (!created) {
        return std::unexpected(created.error());
      }

      active_root = *created;
    }

    auto res = put_recursive(active_root, active_root.level, key, val, generation, alloc);
    if (!res) {
      return std::unexpected(res.error());
    }

    if (res->count == 1) {
      return res->items[0].child;
    }

    if (static_cast<std::size_t>(res->level) + 1 >= MAX_DEPTH) {
      return std::unexpected(FsError::NoSpace);
    }

    AlignedPage<Cache> new_root{m_cache};
    if (!new_root.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    const std::uint16_t new_level = static_cast<std::uint16_t>(res->level + 1);
    init_empty_node(new_root.span(), new_level);
    NodeHeader nh = load_header(new_root.span());
    for (std::uint8_t i = 0; i < res->count; ++i) {
      store_internal_slot(new_root.span(), i, res->items[i]);
    }

    nh.item_count = res->count;
    nh.free_offset = sizeof(NodeHeader) + res->count * sizeof(InternalSlot);
    return flush_new_node(new_root.span(), nh, generation, alloc);
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<TreePtr> erase(const TreePtr& root, const Key& key, std::uint64_t generation,
                                      Alloc& alloc) noexcept {
    if (root.empty()) {
      return std::unexpected(FsError::NotFound);
    }

    bool erased = false;
    auto res = erase_recursive(root, root.level, key, generation, alloc, erased);
    if (!res) {
      return std::unexpected(res.error());
    }

    if (!erased) {
      return std::unexpected(FsError::NotFound);
    }

    if (!res->has_value()) {
      return create_empty_root(generation, alloc);
    }

    // Collapse single-child internal roots to keep tree height minimal.
    TreePtr cur_root = (*res)->child;
    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) {
      return std::unexpected(FsError::OutOfMemory);
    }

    while (cur_root.level > 0) {
      auto hdr = read_node(cur_root, page.span(), cur_root.level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      if (hdr->item_count != 1) {
        break;
      }

      const TreePtr sole_child = load_internal_slot(page.span(), 0).child;
      if (auto r = alloc.free_block(cur_root.lba, cur_root.generation); !r) {
        return std::unexpected(r.error());
      }

      cur_root = sole_child;
    }

    return cur_root;
  }
};
}  // namespace orbis
