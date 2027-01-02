module erebus.orbis;

import std;
import erebus.crypto;
import erebus.libc;
import :concepts;
import :format;
import :tree_node_page;

namespace orbis::tree_page {
NodeHeader load_header(std::span<const std::byte> page) noexcept {
  NodeHeader hdr{};
  std::memcpy(&hdr, page.data(), sizeof(hdr));
  return hdr;
}

void store_header(std::span<std::byte> page, const NodeHeader& hdr) noexcept {
  std::memcpy(page.data(), &hdr, sizeof(hdr));
}

LeafSlot load_leaf_slot(std::span<const std::byte> page, std::uint16_t idx) noexcept {
  LeafSlot slot{};
  std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(LeafSlot);
  std::memcpy(&slot, page.data() + off, sizeof(slot));
  return slot;
}

void store_leaf_slot(std::span<std::byte> page, std::uint16_t idx, const LeafSlot& slot) noexcept {
  std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(LeafSlot);
  std::memcpy(page.data() + off, &slot, sizeof(slot));
}

InternalSlot load_internal_slot(std::span<const std::byte> page, std::uint16_t idx) noexcept {
  InternalSlot slot{};
  std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(InternalSlot);
  std::memcpy(&slot, page.data() + off, sizeof(slot));
  return slot;
}

void store_internal_slot(std::span<std::byte> page, std::uint16_t idx,
                         const InternalSlot& slot) noexcept {
  std::size_t off = sizeof(NodeHeader) + static_cast<std::size_t>(idx) * sizeof(InternalSlot);
  std::memcpy(page.data() + off, &slot, sizeof(slot));
}

Result<NodeHeader> validate_node_page(const TreePtr& ptr, std::span<const std::byte> node_span,
                                      std::optional<std::uint8_t> expected_level,
                                      bool allow_multi_device) noexcept {
  if (ptr.empty() || (!allow_multi_device && ptr.device_id != 0) || ptr.byte_len != BLOCK_SIZE ||
      ptr.level >= MAX_DEPTH || (expected_level && ptr.level != *expected_level) ||
      node_span.size() < BLOCK_SIZE) [[unlikely]] {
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
  if (sizeof(NodeHeader) + static_cast<std::size_t>(hdr.item_count) * slot_size != hdr.free_offset)
      [[unlikely]] {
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

    return hdr;
  }

  if (hdr.item_count == 0) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  Key prev{};
  for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
    InternalSlot s = load_internal_slot(blk, i);
    if (s.child.empty() || (!allow_multi_device && s.child.device_id != 0) ||
        s.child.byte_len != BLOCK_SIZE || s.child.level != hdr.level - 1) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    if (i > 0 && !(prev < s.min_key)) [[unlikely]] {
      return std::unexpected(FsError::CorruptNode);
    }

    prev = s.min_key;
  }

  return hdr;
}

std::uint16_t leaf_lower_bound(std::span<const std::byte> page, std::uint16_t count,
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

std::uint16_t internal_find_child(std::span<const std::byte> page, std::uint16_t count,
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

void init_empty_node(std::span<std::byte> page, std::uint16_t level) noexcept {
  std::memset(page.data(), 0, BLOCK_SIZE);
  NodeHeader hdr{};
  hdr.magic = NODE_MAGIC;
  hdr.level = level;
  hdr.item_count = 0;
  hdr.free_offset = sizeof(NodeHeader);
  hdr.data_offset = BLOCK_SIZE;
  store_header(page, hdr);
}

bool append_leaf_entry(std::span<std::byte> page, NodeHeader& hdr, const Key& k,
                       std::span<const std::byte> v) noexcept {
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

bool rebuild_leaf(std::span<const std::byte> src, std::span<std::byte> dst, const Key& target_key,
                  std::optional<std::span<const std::byte>> new_val, bool& changed) noexcept {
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
      if (new_val.has_value() && !append_leaf_entry(dst, dst_hdr, target_key, *new_val)) {
        return false;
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
}  // namespace orbis::tree_page