export module erebus.orbis:bplus_tree;

import std;
import erebus.libc;
export import erebus.base;
export import erebus.containers;
export import erebus.crypto;
export import :block_cache;
export import :concepts;
export import :format;

export namespace orbis {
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

  struct OldValueCapture {
    std::span<std::byte> buf{};
    std::size_t len{0};
    bool found{false};
  };

 private:
  Dev& m_dev;
  Cache& m_cache;
  BlockCache<Dev, Cache>* m_block_cache{nullptr};
  bool m_dup_meta{false};
  std::uint64_t m_self_heal_count{0};

  [[nodiscard]] Result<std::uint32_t> sectors_per_block() const noexcept {
    std::uint32_t sec_sz = m_dev.sector_size();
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
    std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(LeafSlot);
    std::memcpy(&slot, page.data() + off, sizeof(slot));
    return slot;
  }

  static void store_leaf_slot(std::span<std::byte> page, std::uint16_t idx,
                              const LeafSlot& slot) noexcept {
    std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(LeafSlot);
    std::memcpy(page.data() + off, &slot, sizeof(slot));
  }

  [[nodiscard]] static InternalSlot load_internal_slot(std::span<const std::byte> page,
                                                       std::uint16_t idx) noexcept {
    InternalSlot slot{};
    std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(InternalSlot);
    std::memcpy(&slot, page.data() + off, sizeof(slot));
    return slot;
  }

  static void store_internal_slot(std::span<std::byte> page, std::uint16_t idx,
                                  const InternalSlot& slot) noexcept {
    std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(InternalSlot);
    std::memcpy(page.data() + off, &slot, sizeof(slot));
  }

  // Validates checksum before parsing header, then checks header invariants, slot bounds, and
  // order.
  [[nodiscard]] static Result<NodeHeader> validate_node_page(
      const TreePtr& ptr, std::span<const std::byte> node_span,
      std::optional<std::uint8_t> expected_level) noexcept {
    if (ptr.empty() || (!MultiDeviceTransport<Dev> && ptr.device_id != 0) ||
        ptr.byte_len != BLOCK_SIZE || ptr.level >= MAX_DEPTH ||
        (expected_level && ptr.level != *expected_level) || node_span.size() < BLOCK_SIZE)
        [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    auto blk = node_span.first(BLOCK_SIZE);
    if (ulib::crypto::Blake3::hash<16>(blk) != ptr.checksum) [[unlikely]] {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    NodeHeader hdr = load_header(blk);
    if (hdr.magic != NODE_MAGIC || hdr.self_lba != ptr.lba || hdr.generation != ptr.generation ||
        hdr.level != ptr.level || hdr.free_offset < sizeof(NodeHeader) ||
        hdr.data_offset > BLOCK_SIZE || hdr.free_offset > hdr.data_offset) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    std::size_t slot_size = (hdr.level == 0) ? sizeof(LeafSlot) : sizeof(InternalSlot);
    if (sizeof(NodeHeader) + static_cast<std::size_t>(hdr.item_count) * slot_size !=
        hdr.free_offset) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (hdr.level == 0) {
      Key prev{};
      for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
        LeafSlot s = load_leaf_slot(blk, i);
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
        InternalSlot s = load_internal_slot(blk, i);
        if (s.child.empty() || (!MultiDeviceTransport<Dev> && s.child.device_id != 0) ||
            s.child.byte_len != BLOCK_SIZE || s.child.level != hdr.level - 1) [[unlikely]] {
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

  [[nodiscard]] Result<NodeHeader> try_heal_dup_node(const TreePtr& ptr, std::span<std::byte> out,
                                                     std::optional<std::uint8_t> expected_level,
                                                     bool bypass_cache = false) noexcept {
    if ((ptr.flags & TREE_PTR_FLAG_DUP_META) == 0 || out.size() < BLOCK_SIZE) {
      return std::unexpected(FsError::ChecksumMismatch);
    }

    auto mirror_lba = ulib::maths::checked_add(ptr.lba, std::uint64_t{1});
    if (!mirror_lba) [[unlikely]] {
      return std::unexpected(FsError::OutOfBounds);
    }

    auto node_span = out.first(BLOCK_SIZE);
    std::optional<NodeHeader> valid_hdr{};
    FsError mirror_err = FsError::ChecksumMismatch;

    if constexpr (MultiDeviceTransport<Dev>) {
      if (ptr.device_id != 0) {
        std::uint32_t sec_sz = m_dev.device_sector_size(ptr.device_id);
        if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
          return std::unexpected(FsError::InvalidArgument);
        }

        std::uint32_t spb = BLOCK_SIZE / sec_sz;
        auto mirror_sec = ulib::maths::checked_mul(*mirror_lba, std::uint64_t{spb});
        auto mirror_end =
            mirror_sec ? ulib::maths::checked_add(*mirror_sec, std::uint64_t{spb}) : std::nullopt;
        if (!mirror_end || *mirror_end > m_dev.device_total_sectors(ptr.device_id)) [[unlikely]] {
          return std::unexpected(FsError::OutOfBounds);
        }

        auto r = m_dev.read_device_sectors(ptr.device_id, *mirror_sec, spb, node_span);
        if (!r) {
          return std::unexpected(r.error());
        }

        auto hdr = validate_node_page(ptr, node_span, expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }

        if (auto prim_sec = ulib::maths::checked_mul(ptr.lba, std::uint64_t{spb}); prim_sec) {
          (void)m_dev.write_device_sectors(ptr.device_id, *prim_sec, spb, node_span, /*fua=*/true);
        }

        ++m_self_heal_count;
        return *hdr;
      }
    }

    if (!bypass_cache && m_block_cache != nullptr) {
      if (auto pinned = m_block_cache->get_or_read(*mirror_lba); pinned) {
        if (auto hdr = validate_node_page(ptr, pinned->span(), expected_level); hdr) {
          std::memcpy(node_span.data(), pinned->data(), BLOCK_SIZE);
          valid_hdr = *hdr;
        } else {
          mirror_err = hdr.error();
        }
      } else {
        mirror_err = pinned.error();
      }
    }

    if (!valid_hdr) {
      if (m_block_cache != nullptr) {
        if (auto r = m_block_cache->read_direct(*mirror_lba, node_span); r) {
          if (auto hdr = validate_node_page(ptr, node_span, expected_level); hdr) {
            valid_hdr = *hdr;
          } else {
            mirror_err = hdr.error();
          }
        } else {
          mirror_err = r.error();
        }
      } else {
        auto spb = sectors_per_block();
        if (!spb) [[unlikely]] {
          return std::unexpected(spb.error());
        }

        auto sector_lba = ulib::maths::checked_mul(*mirror_lba, std::uint64_t{*spb});
        auto sector_end =
            sector_lba ? ulib::maths::checked_add(*sector_lba, std::uint64_t{*spb}) : std::nullopt;
        if (!sector_end || *sector_end > m_dev.total_sectors()) [[unlikely]] {
          return std::unexpected(FsError::OutOfBounds);
        }

        if (auto r = m_dev.read_sectors(*sector_lba, *spb, node_span); r) {
          if (auto hdr = validate_node_page(ptr, node_span, expected_level); hdr) {
            valid_hdr = *hdr;
          } else {
            mirror_err = hdr.error();
          }
        } else {
          mirror_err = r.error();
        }
      }
    }

    if (!valid_hdr) {
      return std::unexpected(mirror_err);
    }

    // Best-effort durable self-heal of primary block (and cache slot).
    if (m_block_cache != nullptr) {
      (void)m_block_cache->write_block(ptr.lba, node_span, /*fua=*/true);
    } else if (auto spb = sectors_per_block(); spb) {
      if (auto sector_lba = ulib::maths::checked_mul(ptr.lba, std::uint64_t{*spb}); sector_lba) {
        (void)m_dev.write_sectors(*sector_lba, *spb, node_span, /*fua=*/true);
      }
    }

    ++m_self_heal_count;
    return *valid_hdr;
  }

  [[nodiscard]] Result<NodeHeader> read_node(const TreePtr& ptr, std::span<std::byte> out,
                                             std::optional<std::uint8_t> expected_level,
                                             bool bypass_cache = false) noexcept {
    if constexpr (!MultiDeviceTransport<Dev>) {
      if (ptr.device_id != 0) [[unlikely]] {
        return std::unexpected(FsError::CorruptNode);
      }
    }

    if (ptr.empty() || ptr.byte_len != BLOCK_SIZE || ptr.level >= MAX_DEPTH ||
        (expected_level && ptr.level != *expected_level) || out.size() < BLOCK_SIZE) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    auto node_span = out.first(BLOCK_SIZE);
    FsError primary_err = FsError::Ok;

    if (ptr.device_id != 0) {
      if constexpr (MultiDeviceTransport<Dev>) {
        std::uint32_t sec_sz = m_dev.device_sector_size(ptr.device_id);
        if (sec_sz == 0 || sec_sz > BLOCK_SIZE || !ulib::maths::is_pow2(sec_sz)) [[unlikely]] {
          return std::unexpected(FsError::InvalidArgument);
        }

        std::uint32_t spb = BLOCK_SIZE / sec_sz;
        auto sector_lba = ulib::maths::checked_mul(ptr.lba, std::uint64_t{spb});
        auto sector_end =
            sector_lba ? ulib::maths::checked_add(*sector_lba, std::uint64_t{spb}) : std::nullopt;
        if (!sector_end || *sector_end > m_dev.device_total_sectors(ptr.device_id)) [[unlikely]] {
          return std::unexpected(FsError::OutOfBounds);
        }

        if (auto r = m_dev.read_device_sectors(ptr.device_id, *sector_lba, spb, node_span); r) {
          if (auto hdr = validate_node_page(ptr, node_span, expected_level); hdr) {
            return *hdr;
          } else {
            primary_err = hdr.error();
          }
        } else {
          primary_err = r.error();
        }
      }
    } else if (!bypass_cache && m_block_cache != nullptr) {
      auto pinned = m_block_cache->get_or_read(ptr.lba);
      if (pinned) {
        auto hdr = validate_node_page(ptr, pinned->span(), expected_level);
        if (hdr) {
          std::memcpy(node_span.data(), pinned->data(), BLOCK_SIZE);
          return *hdr;
        }

        primary_err = hdr.error();
      } else {
        primary_err = pinned.error();
      }
    } else if (m_block_cache != nullptr) {
      auto r = m_block_cache->read_direct(ptr.lba, node_span);
      if (r) {
        auto hdr = validate_node_page(ptr, node_span, expected_level);
        if (hdr) {
          return *hdr;
        }

        primary_err = hdr.error();
      } else {
        primary_err = r.error();
      }
    } else {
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

      auto r = m_dev.read_sectors(*sector_lba, *spb, node_span);
      if (r) {
        auto hdr = validate_node_page(ptr, node_span, expected_level);
        if (hdr) {
          return *hdr;
        }

        primary_err = hdr.error();
      } else {
        primary_err = r.error();
      }
    }

    if ((ptr.flags & TREE_PTR_FLAG_DUP_META) != 0) {
      if (auto healed = try_heal_dup_node(ptr, node_span, expected_level, bypass_cache); healed) {
        return *healed;
      }
    }

    return std::unexpected(primary_err);
  }

  [[nodiscard]] Result<TreePtr> write_node(std::uint64_t lba, std::uint64_t generation,
                                           std::span<std::byte> buf) noexcept {
    auto node_span = buf.first(BLOCK_SIZE);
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

      auto sector_lba = ulib::maths::checked_mul(lba, std::uint64_t{*spb});
      auto sector_end =
          sector_lba ? ulib::maths::checked_add(*sector_lba, std::uint64_t{*spb}) : std::nullopt;
      if (!sector_end || *sector_end > m_dev.total_sectors()) [[unlikely]] {
        return std::unexpected(FsError::OutOfBounds);
      }

      if (auto r = m_dev.write_sectors(*sector_lba, *spb, node_span, false); !r) {
        return std::unexpected(r.error());
      }
    }

    if (m_dup_meta) {
      auto mirror_lba = ulib::maths::checked_add(lba, std::uint64_t{1});
      if (!mirror_lba) [[unlikely]] {
        return std::unexpected(FsError::OutOfBounds);
      }

      if (m_block_cache != nullptr) {
        if (auto r = m_block_cache->write_block(*mirror_lba, node_span, false); !r) {
          return std::unexpected(r.error());
        }
      } else {
        auto spb = sectors_per_block();
        if (!spb) [[unlikely]] {
          return std::unexpected(spb.error());
        }

        auto sector_lba = ulib::maths::checked_mul(*mirror_lba, std::uint64_t{*spb});
        auto sector_end =
            sector_lba ? ulib::maths::checked_add(*sector_lba, std::uint64_t{*spb}) : std::nullopt;
        if (!sector_end || *sector_end > m_dev.total_sectors()) [[unlikely]] {
          return std::unexpected(FsError::OutOfBounds);
        }

        if (auto r = m_dev.write_sectors(*sector_lba, *spb, node_span, false); !r) {
          return std::unexpected(r.error());
        }
      }
    }

    TreePtr ptr{};
    ptr.device_id = 0;
    ptr.level = static_cast<std::uint8_t>(hdr.level);
    ptr.flags = m_dup_meta ? TREE_PTR_FLAG_DUP_META : 0;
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
      std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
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
      std::uint16_t mid = static_cast<std::uint16_t>(lo + (hi - lo) / 2);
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
    std::size_t need_slots = hdr.free_offset + sizeof(LeafSlot);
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
    NodeHeader src_hdr = load_header(src);
    init_empty_node(dst, 0);
    NodeHeader dst_hdr = load_header(dst);

    bool inserted = false;
    changed = false;

    for (std::uint16_t i = 0; i < src_hdr.item_count; ++i) {
      LeafSlot s = load_leaf_slot(src, i);
      auto existing = src.subspan(s.val_offset, s.val_len);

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
      std::size_t cur_used = (hdrs[cur_part].free_offset - sizeof(NodeHeader)) +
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
      LeafSlot s = load_leaf_slot(cur_page, i);
      auto existing = cur_page.subspan(s.val_offset, s.val_len);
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
                                             std::uint64_t generation, Alloc& alloc,
                                             OldValueCapture* old_out = nullptr) noexcept {
    if (old_out != nullptr) {
      std::uint16_t idx = leaf_lower_bound(cur_span, hdr.item_count, key);
      if (idx < hdr.item_count) {
        LeafSlot s = load_leaf_slot(cur_span, idx);
        if (s.key == key) {
          std::size_t n = std::min<std::size_t>(s.val_len, old_out->buf.size());
          if (n > 0) {
            std::memcpy(old_out->buf.data(), cur_span.data() + s.val_offset, n);
          }

          old_out->len = s.val_len;
          old_out->found = true;
        }
      }
    }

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
                                                  std::uint64_t generation, Alloc& alloc,
                                                  OldValueCapture* old_out = nullptr) noexcept {
    if (expected_level == 0 && m_block_cache != nullptr &&
        (node_ptr.flags & TREE_PTR_FLAG_DUP_META) == 0) {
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

        auto r = put_leaf(node_ptr, pinned->span(), *hdr, key, val, generation, alloc, old_out);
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
      auto res = put_leaf(node_ptr, cur_page.span(), *hdr, key, val, generation, alloc, old_out);
      if (!res) {
        return res;
      }

      if (auto r = alloc.free_block(node_ptr.lba, node_ptr.generation); !r) {
        return std::unexpected(r.error());
      }

      return res;
    }

    std::uint16_t child_idx = internal_find_child(cur_page.span(), hdr->item_count, key);
    InternalSlot child_slot = load_internal_slot(cur_page.span(), child_idx);
    auto child_res = put_recursive(child_slot.child, static_cast<std::uint8_t>(hdr->level - 1), key,
                                   val, generation, alloc, old_out);
    if (!child_res) {
      return std::unexpected(child_res.error());
    }

    std::size_t total = static_cast<std::size_t>(hdr->item_count) - 1 + child_res->count;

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
        InternalSlot s = stream_slot(i);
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

    std::size_t mid = total / 2;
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
      const Key& key, std::uint64_t generation, Alloc& alloc, bool& erased,
      OldValueCapture* old_out = nullptr) noexcept {
    // Skip allocating or copying a leaf when the key is absent.
    std::uint16_t idx = leaf_lower_bound(cur_span, hdr.item_count, key);
    if (idx >= hdr.item_count || load_leaf_slot(cur_span, idx).key != key) {
      erased = false;
      InternalSlot unchanged{};
      unchanged.child = node_ptr;
      if (hdr.item_count > 0) {
        unchanged.min_key = load_leaf_slot(cur_span, 0).key;
      }

      return unchanged;
    }

    if (old_out != nullptr) {
      LeafSlot s = load_leaf_slot(cur_span, idx);
      std::size_t n = std::min<std::size_t>(s.val_len, old_out->buf.size());
      if (n > 0) {
        std::memcpy(old_out->buf.data(), cur_span.data() + s.val_offset, n);
      }

      old_out->len = s.val_len;
      old_out->found = true;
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
    NodeHeader nh = load_header(out_page.span());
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
      std::uint64_t generation, Alloc& alloc, bool& erased,
      OldValueCapture* old_out = nullptr) noexcept {
    if (expected_level == 0 && m_block_cache != nullptr &&
        (node_ptr.flags & TREE_PTR_FLAG_DUP_META) == 0) {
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

        auto r =
            erase_leaf(node_ptr, pinned->span(), *hdr, key, generation, alloc, erased, old_out);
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
      auto res =
          erase_leaf(node_ptr, cur_page.span(), *hdr, key, generation, alloc, erased, old_out);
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

    std::uint16_t child_idx = internal_find_child(cur_page.span(), hdr->item_count, key);
    InternalSlot child_slot = load_internal_slot(cur_page.span(), child_idx);
    auto child_res = erase_recursive(child_slot.child, static_cast<std::uint8_t>(hdr->level - 1),
                                     key, generation, alloc, erased, old_out);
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
    if (expected_level == 0 && m_block_cache != nullptr &&
        (node_ptr.flags & TREE_PTR_FLAG_DUP_META) == 0) {
      auto pinned = m_block_cache->get_or_read(node_ptr.lba);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      std::uint16_t start = leaf_lower_bound(pinned->span(), hdr->item_count, min_key);
      for (std::uint16_t i = start; i < hdr->item_count; ++i) {
        LeafSlot s = load_leaf_slot(pinned->span(), i);
        if (max_key < s.key) {
          return false;
        }

        auto val = pinned->span().subspan(s.val_offset, s.val_len);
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
      std::uint16_t start = leaf_lower_bound(page.span(), hdr->item_count, min_key);
      for (std::uint16_t i = start; i < hdr->item_count; ++i) {
        LeafSlot s = load_leaf_slot(page.span(), i);
        if (max_key < s.key) {
          return false;
        }

        auto val = page.span().subspan(s.val_offset, s.val_len);
        if (!visitor(s.key, val)) {
          return false;
        }
      }

      return true;
    }

    std::uint16_t start = internal_find_child(page.span(), hdr->item_count, min_key);
    for (std::uint16_t i = start; i < hdr->item_count; ++i) {
      InternalSlot s = load_internal_slot(page.span(), i);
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
    if (expected_level == 0 && m_block_cache != nullptr &&
        (node_ptr.flags & TREE_PTR_FLAG_DUP_META) == 0) {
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
        InternalSlot s = load_internal_slot(page.span(), i);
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
      if (m_block_cache != nullptr && (node_ptr.flags & TREE_PTR_FLAG_DUP_META) == 0) {
        auto pinned = m_block_cache->get_or_read(node_ptr.lba);
        if (!pinned) {
          return std::unexpected(pinned.error());
        }

        auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
        if (!hdr) {
          return std::unexpected(hdr.error());
        }

        for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
          LeafSlot s = load_leaf_slot(pinned->span(), i);
          auto val = pinned->span().subspan(s.val_offset, s.val_len);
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
        LeafSlot s = load_leaf_slot(page.span(), i);
        auto val = page.span().subspan(s.val_offset, s.val_len);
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
      InternalSlot s = load_internal_slot(page.span(), i);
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
                                              bool bypass_cache,
                                              std::uint64_t* nodes_checked = nullptr) noexcept {
    if (expected_level == 0 && !bypass_cache && m_block_cache != nullptr &&
        (node_ptr.flags & TREE_PTR_FLAG_DUP_META) == 0) {
      auto pinned = m_block_cache->get_or_read(node_ptr.lba);
      if (!pinned) {
        return std::unexpected(pinned.error());
      }

      auto hdr = validate_node_page(node_ptr, pinned->span(), expected_level);
      if (!hdr) {
        return std::unexpected(hdr.error());
      }

      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        LeafSlot s = load_leaf_slot(pinned->span(), i);
        if (lower_bound != nullptr && s.key < *lower_bound) {
          return std::unexpected(FsError::CorruptNode);
        }

        if (upper_bound != nullptr && !(s.key < *upper_bound)) {
          return std::unexpected(FsError::CorruptNode);
        }
      }

      if (nodes_checked != nullptr) {
        ++(*nodes_checked);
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

    if (nodes_checked != nullptr) {
      ++(*nodes_checked);
    }

    // On full bypass_cache verification (fsck), also scrub and heal DUP_META mirrors.
    if (bypass_cache && (node_ptr.flags & TREE_PTR_FLAG_DUP_META) != 0) {
      if (auto mirror_lba = ulib::maths::checked_add(node_ptr.lba, std::uint64_t{1}); mirror_lba) {
        AlignedPage<Cache> mirror_page{m_cache};
        if (!mirror_page.valid()) {
          return std::unexpected(FsError::OutOfMemory);
        }

        bool mirror_ok = false;
        if (m_block_cache != nullptr) {
          if (auto r = m_block_cache->read_direct(*mirror_lba, mirror_page.span()); r) {
            mirror_ok =
                validate_node_page(node_ptr, mirror_page.span(), expected_level).has_value();
          }
        } else if (auto spb = sectors_per_block(); spb) {
          if (auto sector_lba = ulib::maths::checked_mul(*mirror_lba, std::uint64_t{*spb});
              sector_lba) {
            if (auto r = m_dev.read_sectors(*sector_lba, *spb, mirror_page.span()); r) {
              mirror_ok =
                  validate_node_page(node_ptr, mirror_page.span(), expected_level).has_value();
            }
          }
        }

        if (!mirror_ok) {
          if (m_block_cache != nullptr) {
            (void)m_block_cache->write_block(*mirror_lba, page.span(), /*fua=*/true);
          } else if (auto spb = sectors_per_block(); spb) {
            if (auto sector_lba = ulib::maths::checked_mul(*mirror_lba, std::uint64_t{*spb});
                sector_lba) {
              (void)m_dev.write_sectors(*sector_lba, *spb, page.span(), /*fua=*/true);
            }
          }

          ++m_self_heal_count;
        }
      }
    }

    if (hdr->level == 0) {
      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        LeafSlot s = load_leaf_slot(page.span(), i);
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
      InternalSlot s = load_internal_slot(page.span(), i);
      if (lower_bound != nullptr && s.min_key < *lower_bound) {
        return std::unexpected(FsError::CorruptNode);
      }

      if (upper_bound != nullptr && !(s.min_key < *upper_bound)) {
        return std::unexpected(FsError::CorruptNode);
      }

      Key next_key =
          (i + 1 < hdr->item_count)
              ? load_internal_slot(page.span(), static_cast<std::uint16_t>(i + 1)).min_key
              : Key{};
      const Key* child_upper = (i + 1 < hdr->item_count) ? &next_key : upper_bound;
      auto r = verify_recursive(s.child, static_cast<std::uint8_t>(hdr->level - 1), &s.min_key,
                                child_upper, bypass_cache, nodes_checked);
      if (!r) {
        return r;
      }
    }

    return {};
  }

  [[nodiscard]] Result<bool> has_node_in_range_impl(const TreePtr& ptr, std::uint8_t expected_level,
                                                    std::uint64_t range_lo,
                                                    std::uint64_t range_hi) noexcept {
    std::uint64_t nblks = (ptr.flags & TREE_PTR_FLAG_DUP_META) != 0 ? 2 : 1;
    if (ptr.lba < range_hi && ptr.lba + nblks > range_lo) {
      return true;
    }

    // Never read leaf blocks; their LBAs are already checked via parent InternalSlots.
    if (ptr.level == 0) {
      return false;
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(ptr, page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    // Check every child LBA before descending so leaf hits return immediately.
    for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
      InternalSlot s = load_internal_slot(page.span(), i);
      std::uint64_t cblks = (s.child.flags & TREE_PTR_FLAG_DUP_META) != 0 ? 2 : 1;
      if (s.child.lba < range_hi && s.child.lba + cblks > range_lo) {
        return true;
      }
    }

    for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
      InternalSlot s = load_internal_slot(page.span(), i);
      if (s.child.level == 0) {
        continue;
      }

      auto hit = has_node_in_range_impl(s.child, static_cast<std::uint8_t>(hdr->level - 1),
                                        range_lo, range_hi);
      if (!hit || *hit) {
        return hit;
      }
    }

    return false;
  }

  template <BlockAllocator Alloc>
  [[nodiscard]] Result<std::pair<TreePtr, bool>> relocate_range_impl(
      const TreePtr& ptr, std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t new_gen,
      Alloc& alloc, std::uint64_t& relocated_count, std::uint64_t max_nodes,
      std::uint8_t expected_level) noexcept {
    std::uint64_t node_blocks = (ptr.flags & TREE_PTR_FLAG_DUP_META) != 0 ? 2 : 1;
    bool self_in_range = (ptr.lba < range_hi && (ptr.lba + node_blocks) > range_lo);

    // Fast path: leaf outside [range_lo, range_hi) needs zero I/O.
    if (ptr.level == 0 && !self_in_range) {
      return std::pair{ptr, false};
    }

    if (ptr.level == 0 && relocated_count >= max_nodes) {
      return std::pair{ptr, false};
    }

    AlignedPage<Cache> page{m_cache};
    if (!page.valid()) [[unlikely]] {
      return std::unexpected(FsError::OutOfMemory);
    }

    auto hdr = read_node(ptr, page.span(), expected_level);
    if (!hdr) {
      return std::unexpected(hdr.error());
    }

    bool child_changed = false;
    if (hdr->level > 0) {
      for (std::uint16_t i = 0; i < hdr->item_count; ++i) {
        InternalSlot slot = load_internal_slot(page.span(), i);
        std::uint64_t cblks = (slot.child.flags & TREE_PTR_FLAG_DUP_META) != 0 ? 2 : 1;
        if (slot.child.level == 0 &&
            (slot.child.lba >= range_hi || slot.child.lba + cblks <= range_lo)) {
          continue;
        }

        auto child_res =
            relocate_range_impl(slot.child, range_lo, range_hi, new_gen, alloc, relocated_count,
                                max_nodes, static_cast<std::uint8_t>(hdr->level - 1));
        if (!child_res) {
          return std::unexpected(child_res.error());
        }

        if (child_res->second) {
          slot.child = child_res->first;
          store_internal_slot(page.span(), i, slot);
          child_changed = true;
        }
      }
    }

    // Must rewrite parent whenever a child moved so updated pointers are never dropped.
    if (!child_changed && (!self_in_range || relocated_count >= max_nodes)) {
      return std::pair{ptr, false};
    }

    auto new_lba = alloc.alloc_block();
    if (!new_lba) {
      return std::unexpected(new_lba.error());
    }

    auto new_ptr = write_node(*new_lba, new_gen, page.span());
    if (!new_ptr) {
      return std::unexpected(new_ptr.error());
    }

    if (auto fr = alloc.free_block(ptr.lba, ptr.generation); !fr) {
      return std::unexpected(fr.error());
    }

    ++relocated_count;
    return std::pair{*new_ptr, true};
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

      InternalSlot slot{load_leaf_slot(leaf.span(), 0).key, *ptr};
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

  [[nodiscard]] Result<void> verify_tree(const TreePtr& root, bool bypass_cache = false,
                                         std::uint64_t* nodes_checked = nullptr) noexcept {
    if (root.empty()) {
      return std::unexpected(FsError::CorruptNode);
    }

    return verify_recursive(root, root.level, nullptr, nullptr, bypass_cache, nodes_checked);
  }

  [[nodiscard]] Result<bool> has_node_in_range(const TreePtr& root, std::uint64_t range_lo,
                                               std::uint64_t range_hi) noexcept {
    if (root.empty() || range_lo >= range_hi) {
      return false;
    }

    return has_node_in_range_impl(root, root.level, range_lo, range_hi);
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

  // Relocates CoW B+tree nodes whose LBA falls in [range_lo, range_hi) using `alloc`.
  template <BlockAllocator Alloc>
  [[nodiscard]] Result<TreePtr> relocate_range(
      const TreePtr& root, std::uint64_t range_lo, std::uint64_t range_hi, std::uint64_t new_gen,
      Alloc& alloc, std::uint64_t& relocated_count,
      std::uint64_t max_nodes = std::numeric_limits<std::uint64_t>::max()) noexcept {
    if (root.empty() || range_lo >= range_hi) {
      return root;
    }

    auto res = relocate_range_impl(root, range_lo, range_hi, new_gen, alloc, relocated_count,
                                   max_nodes, root.level);
    if (!res) {
      return std::unexpected(res.error());
    }

    return res->first;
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
        bool need_heal = false;
        FsError primary_err = FsError::Ok;
        bool has_next = false;
        TreePtr next_cur{};
        std::uint8_t next_level = 0;

        {
          auto pinned = m_block_cache->get_or_read(cur.lba);
          if (!pinned) {
            primary_err = pinned.error();
            need_heal = (cur.flags & TREE_PTR_FLAG_DUP_META) != 0;
          } else {
            auto hdr = validate_node_page(cur, pinned->span(), expected_level);
            if (!hdr) {
              primary_err = hdr.error();
              need_heal = (cur.flags & TREE_PTR_FLAG_DUP_META) != 0;
            } else {
              if (hdr->level == 0) {
                std::uint16_t idx = leaf_lower_bound(pinned->span(), hdr->item_count, key);
                if (idx >= hdr->item_count) {
                  return std::unexpected(FsError::NotFound);
                }

                LeafSlot s = load_leaf_slot(pinned->span(), idx);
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

              std::uint16_t child_idx = internal_find_child(pinned->span(), hdr->item_count, key);
              next_cur = load_internal_slot(pinned->span(), child_idx).child;
              next_level = static_cast<std::uint8_t>(hdr->level - 1);
              has_next = true;
            }
          }
        }

        if (has_next) {
          cur = next_cur;
          expected_level = next_level;
          continue;
        }

        if (!need_heal) {
          return std::unexpected(primary_err);
        }

        // PinnedPage is released above; attempt DUP_META mirror healing on a scratch page.
        AlignedPage<Cache> heal_page{m_cache};
        if (!heal_page.valid()) {
          return std::unexpected(FsError::OutOfMemory);
        }

        auto healed = try_heal_dup_node(cur, heal_page.span(), expected_level);
        if (!healed) {
          return std::unexpected(primary_err);
        }

        if (healed->level == 0) {
          std::uint16_t idx = leaf_lower_bound(heal_page.span(), healed->item_count, key);
          if (idx >= healed->item_count) {
            return std::unexpected(FsError::NotFound);
          }

          LeafSlot s = load_leaf_slot(heal_page.span(), idx);
          if (s.key != key) {
            return std::unexpected(FsError::NotFound);
          }

          if (s.val_len > out_val.size()) {
            return std::unexpected(FsError::InvalidArgument);
          }

          if (s.val_len > 0) {
            std::memcpy(out_val.data(), heal_page.data() + s.val_offset, s.val_len);
          }

          return s.val_len;
        }

        std::uint16_t child_idx = internal_find_child(heal_page.span(), healed->item_count, key);
        cur = load_internal_slot(heal_page.span(), child_idx).child;
        expected_level = static_cast<std::uint8_t>(healed->level - 1);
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
        std::uint16_t idx = leaf_lower_bound(page.span(), hdr->item_count, key);
        if (idx >= hdr->item_count) {
          return std::unexpected(FsError::NotFound);
        }

        LeafSlot s = load_leaf_slot(page.span(), idx);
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

      std::uint16_t child_idx = internal_find_child(page.span(), hdr->item_count, key);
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
                                    Alloc& alloc, OldValueCapture* old_out = nullptr) noexcept {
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

    auto res = put_recursive(active_root, active_root.level, key, val, generation, alloc, old_out);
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

    std::uint16_t new_level = static_cast<std::uint16_t>(res->level + 1);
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
                                      Alloc& alloc, OldValueCapture* old_out = nullptr) noexcept {
    if (root.empty()) {
      return std::unexpected(FsError::NotFound);
    }

    bool erased = false;
    auto res = erase_recursive(root, root.level, key, generation, alloc, erased, old_out);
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

      TreePtr sole_child = load_internal_slot(page.span(), 0).child;
      if (auto r = alloc.free_block(cur_root.lba, cur_root.generation); !r) {
        return std::unexpected(r.error());
      }

      cur_root = sole_child;
    }

    return cur_root;
  }

  void set_dup_meta(bool enabled) noexcept { m_dup_meta = enabled; }
  [[nodiscard]] bool dup_meta() const noexcept { return m_dup_meta; }
  [[nodiscard]] std::uint64_t self_heal_count() const noexcept { return m_self_heal_count; }
};
}  // namespace orbis
