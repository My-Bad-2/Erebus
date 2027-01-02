module;

#include <macros/compiler.h>

module erebus.entropy;

import std;
import erebus.base;
import erebus.libc;
import :bitstream;
import :histogram;
import :fse;
import :huffman;
import :internal_simd;

namespace KLIB_NAMESPACE::entropy::huffman {
namespace {
struct Leaf {
  std::uint32_t count = 0;
  std::uint8_t sym = 0;
};

struct TreeNode {
  std::uint64_t count = 0;
  std::int16_t parent = -1;
  std::uint8_t depth = 0;
};

void sort_leaves_asc(std::span<Leaf> leaves) noexcept {
  constexpr std::array<std::size_t, 5> kGaps = {121, 40, 13, 4, 1};
  for (std::size_t gap : kGaps) {
    for (std::size_t i = gap; i < leaves.size(); ++i) {
      Leaf cur = leaves[i];
      std::size_t j = i;
      while (j >= gap && (leaves[j - gap].count > cur.count ||
                          (leaves[j - gap].count == cur.count && leaves[j - gap].sym > cur.sym))) {
        leaves[j] = leaves[j - gap];
        j -= gap;
      }

      leaves[j] = cur;
    }
  }
}

[[nodiscard]] bool limit_depths_kraft(std::span<TreeNode> nodes, std::size_t num_leaves,
                                      std::uint8_t max_bits_limit) noexcept {
  std::uint32_t target = std::uint32_t{1} << max_bits_limit;
  std::uint32_t kraft = 0;

  for (std::size_t i = 0; i < num_leaves; ++i) {
    if (nodes[i].depth > max_bits_limit) {
      nodes[i].depth = max_bits_limit;
    }

    kraft += std::uint32_t{1} << (max_bits_limit - nodes[i].depth);
  }

  // Deepen the longest leaf below the cap until the Kraft sum fits within target.
  while (kraft > target) {
    std::size_t best = num_leaves;
    for (std::size_t i = 0; i < num_leaves; ++i) {
      if (nodes[i].depth < max_bits_limit &&
          (best == num_leaves || nodes[i].depth > nodes[best].depth)) {
        best = i;
      }
    }

    if (best == num_leaves) {
      return false;
    }

    kraft -= std::uint32_t{1} << (max_bits_limit - nodes[best].depth - 1u);
    ++nodes[best].depth;
  }

  // Reclaim slack greedily from highest-frequency leaves (leaves[] is sorted ascending, so walk
  // backwards for best compression).
  while (kraft < target) {
    bool changed = false;
    for (std::size_t i = num_leaves; i > 0; --i) {
      std::size_t idx = i - 1;
      if (nodes[idx].depth <= 1) {
        continue;
      }

      std::uint32_t add = std::uint32_t{1} << (max_bits_limit - nodes[idx].depth);
      if (kraft + add <= target) {
        kraft += add;
        --nodes[idx].depth;
        changed = true;
        if (kraft == target) {
          break;
        }
      }
    }

    if (!changed) {
      return false;
    }
  }

  return true;
}
}  // namespace

bool DecodeTable::build_from_weights(std::span<const std::uint8_t> weights) noexcept {
  valid = false;
  if (weights.empty() || weights.size() >= 256) {
    return false;
  }

  std::uint32_t weight_sum = 0;
  std::array<std::uint16_t, MAX_BITS + 2> rank_count{};
  for (std::uint8_t w : weights) {
    if (w > MAX_BITS) {
      return false;
    }

    if (w > 0) {
      weight_sum += std::uint32_t{1} << (w - 1u);
      ++rank_count[w];
    }
  }

  if (weight_sum == 0) {
    return false;
  }

  std::uint8_t table_log = static_cast<std::uint8_t>(32u - std::countl_zero(weight_sum));
  if (table_log > MAX_BITS) {
    return false;
  }

  std::uint32_t total = std::uint32_t{1} << table_log;
  std::uint32_t left = total - weight_sum;
  if (left == 0 || (left & (left - 1u)) != 0) {
    return false;
  }

  std::uint8_t last_w = static_cast<std::uint8_t>(std::countr_zero(left) + 1u);
  if (last_w > MAX_BITS) {
    return false;
  }

  ++rank_count[last_w];

  std::array<std::uint32_t, MAX_BITS + 2> rank_idx{};
  std::uint32_t next_idx = 0;
  for (std::uint8_t w = 1; w <= table_log; ++w) {
    rank_idx[w] = next_idx;
    next_idx += static_cast<std::uint32_t>(rank_count[w]) << (w - 1u);
  }

  if (next_idx != total) {
    return false;
  }

  auto fill_sym = [&](std::uint8_t sym, std::uint8_t w) noexcept {
    if (w == 0) {
      return;
    }

    std::uint32_t len = std::uint32_t{1} << (w - 1u);
    std::uint8_t nb = static_cast<std::uint8_t>(table_log + 1u - w);
    detail::simd_ops::fill_huff_entries(entries.data() + rank_idx[w], len, DecodeEntry{sym, nb});
    rank_idx[w] += len;
  };

  for (std::size_t s = 0; s < weights.size(); ++s) {
    fill_sym(static_cast<std::uint8_t>(s), weights[s]);
  }

  fill_sym(static_cast<std::uint8_t>(weights.size()), last_w);

  max_bits = table_log;
  valid = true;
  return true;
}

std::optional<std::size_t> DecodeTable::read_header(std::span<const std::byte> src) noexcept {
  valid = false;
  if (src.empty()) {
    return std::nullopt;
  }

  std::uint8_t hb = std::to_integer<std::uint8_t>(src[0]);
  std::array<std::uint8_t, 255> weights{};

  if (hb >= 128) {
    std::size_t num_weights = static_cast<std::size_t>(hb) - 127u;
    std::size_t data_bytes = (num_weights + 1u) / 2u;
    if (1u + data_bytes > src.size()) {
      return std::nullopt;
    }

    detail::simd_ops::unpack_nibbles(src.data() + 1, weights.data(), num_weights);
    if (!build_from_weights(std::span<const std::uint8_t>(weights.data(), num_weights))) {
      return std::nullopt;
    }

    return 1u + data_bytes;
  }

  std::size_t comp_size = hb;
  if (comp_size == 0 || 1u + comp_size > src.size()) {
    return std::nullopt;
  }

  std::array<std::byte, 255> weight_bytes{};
  auto nw = fse::decompress_2x(src.subspan(1, comp_size), weight_bytes, WEIGHT_FSE_MAX_LOG,
                               MAX_WEIGHT_SYM);
  if (!nw || *nw == 0) {
    return std::nullopt;
  }

  for (std::size_t i = 0; i < *nw; ++i) {
    weights[i] = std::to_integer<std::uint8_t>(weight_bytes[i]);
  }

  if (!build_from_weights(std::span<const std::uint8_t>(weights.data(), *nw))) {
    return std::nullopt;
  }

  return 1u + comp_size;
}

bool DecodeTable::decode_1x(std::span<const std::byte> src,
                            std::span<std::byte> dst) const noexcept {
  if (!valid) {
    return false;
  }

  return detail::simd_ops::decode_huff_1x(entries.data(), max_bits, src, dst);
}

bool DecodeTable::decode_4x(std::span<const std::byte> streams_with_jump_table,
                            std::span<std::byte> dst) const noexcept {
  if (!valid || streams_with_jump_table.size() < 6 || dst.size() < 4) {
    return false;
  }

  std::size_t s1 = KLIB_NAMESPACE::endian::load_le16(streams_with_jump_table.first<2>());
  std::size_t s2 = KLIB_NAMESPACE::endian::load_le16(streams_with_jump_table.subspan(2).first<2>());
  std::size_t s3 = KLIB_NAMESPACE::endian::load_le16(streams_with_jump_table.subspan(4).first<2>());
  if (6u + s1 + s2 + s3 > streams_with_jump_table.size()) {
    return false;
  }

  std::size_t s4 = streams_with_jump_table.size() - 6u - s1 - s2 - s3;
  std::size_t q = (dst.size() + 3u) / 4u;
  if (q * 3u > dst.size()) {
    return false;
  }

  std::size_t q4 = dst.size() - q * 3u;
  std::array<std::span<const std::byte>, 4> srcs = {
      streams_with_jump_table.subspan(6u, s1),
      streams_with_jump_table.subspan(6u + s1, s2),
      streams_with_jump_table.subspan(6u + s1 + s2, s3),
      streams_with_jump_table.subspan(6u + s1 + s2 + s3, s4),
  };
  std::array<std::span<std::byte>, 4> dsts = {
      dst.subspan(0, q),
      dst.subspan(q, q),
      dst.subspan(2u * q, q),
      dst.subspan(3u * q, q4),
  };

  return detail::simd_ops::decode_huff_4x(entries.data(), max_bits, srcs, dsts);
}

bool EncodeTable::build_from_counts(std::span<const std::uint32_t, 256> counts,
                                    std::uint8_t max_bits_limit) noexcept {
  *this = EncodeTable{};
  if (max_bits_limit == 0 || max_bits_limit > MAX_BITS) {
    return false;
  }

  std::array<Leaf, 256> leaves{};
  std::size_t num_leaves = 0;
  std::uint8_t hi_sym = 0;

  for (std::size_t s = 0; s < 256; ++s) {
    if (counts[s] == 0) {
      continue;
    }

    leaves[num_leaves++] = Leaf{counts[s], static_cast<std::uint8_t>(s)};
    hi_sym = static_cast<std::uint8_t>(s);
  }

  if (num_leaves < 2) {
    return false;
  }

  sort_leaves_asc(std::span<Leaf>{leaves.data(), num_leaves});

  // Two-queue Huffman tree construction runs in O(K) after sorting leaves.
  std::array<TreeNode, 512> nodes{};
  for (std::size_t i = 0; i < num_leaves; ++i) {
    nodes[i].count = leaves[i].count;
  }

  std::size_t q1 = 0;
  std::size_t q2 = num_leaves;
  std::size_t node_n = num_leaves;

  auto pop_min = [&]() noexcept -> std::int16_t {
    if (q1 < num_leaves && (q2 >= node_n || nodes[q1].count <= nodes[q2].count)) {
      return static_cast<std::int16_t>(q1++);
    }

    return static_cast<std::int16_t>(q2++);
  };

  while ((num_leaves - q1) + (node_n - q2) > 1) {
    std::int16_t n1 = pop_min();
    std::int16_t n2 = pop_min();
    std::int16_t parent = static_cast<std::int16_t>(node_n++);
    nodes[parent].count = nodes[n1].count + nodes[n2].count;
    nodes[n1].parent = parent;
    nodes[n2].parent = parent;
  }

  // Reverse pass computes exact depths in O(K) since parents always follow children.
  std::uint8_t max_d = 0;
  for (std::size_t i = node_n - 1; i > 0; --i) {
    std::size_t idx = i - 1;
    nodes[idx].depth = static_cast<std::uint8_t>(nodes[nodes[idx].parent].depth + 1u);
    if (idx < num_leaves && nodes[idx].depth > max_d) {
      max_d = nodes[idx].depth;
    }
  }

  if (max_d > max_bits_limit) {
    if (!limit_depths_kraft(nodes, num_leaves, max_bits_limit)) {
      return false;
    }

    max_d = max_bits_limit;
  }

  std::array<std::uint16_t, MAX_BITS + 2> rank_count{};
  for (std::size_t i = 0; i < num_leaves; ++i) {
    std::uint8_t s = leaves[i].sym;
    std::uint8_t w = static_cast<std::uint8_t>(max_d + 1u - nodes[i].depth);
    weight[s] = w;
    bits[s] = nodes[i].depth;
    ++rank_count[w];
  }

  std::array<std::uint32_t, MAX_BITS + 2> rank_idx{};
  std::uint32_t next_idx = 0;
  for (std::uint8_t w = 1; w <= max_d; ++w) {
    rank_idx[w] = next_idx;
    next_idx += static_cast<std::uint32_t>(rank_count[w]) << (w - 1u);
  }

  if (next_idx != (std::uint32_t{1} << max_d)) {
    return false;
  }

  for (std::size_t s = 0; s <= hi_sym; ++s) {
    std::uint8_t w = weight[s];
    if (w == 0) {
      continue;
    }

    code[s] = static_cast<std::uint16_t>(rank_idx[w] >> (w - 1u));
    rank_idx[w] += std::uint32_t{1} << (w - 1u);
  }

  max_bits = max_d;
  max_sym = hi_sym;
  valid = true;
  return true;
}

bool EncodeTable::build_from_data(std::span<const std::byte> data,
                                  std::uint8_t max_bits_limit) noexcept {
  auto stats = histogram::count_bytes(data);
  if (stats.unique_symbols < 2) {
    *this = EncodeTable{};
    return false;
  }

  return build_from_counts(stats.counts, max_bits_limit);
}

std::optional<std::size_t> EncodeTable::write_header(std::span<std::byte> dst) const noexcept {
  if (!valid || max_sym == 0 || dst.empty()) {
    return std::nullopt;
  }

  std::size_t num_weights = static_cast<std::size_t>(max_sym);
  std::size_t direct_bytes = 1u + (num_weights + 1u) / 2u;
  bool can_direct = (num_weights <= 127u && direct_bytes <= dst.size());

  // Attempt FSE-compressed weights (mandatory for max_sym > 127, optional size win otherwise).
  std::array<std::byte, 255> weight_bytes{};
  for (std::size_t i = 0; i < num_weights; ++i) {
    weight_bytes[i] = static_cast<std::byte>(weight[i]);
  }

  std::array<std::byte, 128> fse_buf{};
  auto fse_len = fse::compress_2x(std::span<const std::byte>{weight_bytes.data(), num_weights},
                                  fse_buf, WEIGHT_FSE_MAX_LOG, MAX_WEIGHT_SYM);
  bool can_fse = (fse_len && *fse_len >= 1u && *fse_len <= 127u && (1u + *fse_len) <= dst.size());

  if (can_fse && (!can_direct || (1u + *fse_len) < direct_bytes)) {
    dst[0] = static_cast<std::byte>(*fse_len);
    std::memcpy(dst.data() + 1, fse_buf.data(), *fse_len);
    return 1u + *fse_len;
  }

  if (can_direct) {
    dst[0] = static_cast<std::byte>(127u + num_weights);
    detail::simd_ops::pack_nibbles(weight.data(), dst.data() + 1, num_weights);
    return direct_bytes;
  }

  return std::nullopt;
}

std::optional<std::size_t> EncodeTable::encode_1x(std::span<const std::byte> src,
                                                  std::span<std::byte> dst) const noexcept {
  if (!valid) {
    return std::nullopt;
  }

  return detail::simd_ops::encode_huff_1x(*this, src, dst);
}

std::optional<std::size_t> EncodeTable::encode_4x(std::span<const std::byte> src,
                                                  std::span<std::byte> dst) const noexcept {
  if (!valid || src.size() < 4 || dst.size() < 6) {
    return std::nullopt;
  }

  std::size_t q = (src.size() + 3u) / 4u;
  if (q * 3u > src.size()) {
    return std::nullopt;
  }

  std::size_t q4 = src.size() - 3u * q;
  auto s1 = encode_1x(src.subspan(0, q), dst.subspan(6u));
  auto s2 = s1 ? encode_1x(src.subspan(q, q), dst.subspan(6u + *s1)) : std::nullopt;
  auto s3 = s2 ? encode_1x(src.subspan(2u * q, q), dst.subspan(6u + *s1 + *s2)) : std::nullopt;
  auto s4 =
      s3 ? encode_1x(src.subspan(3u * q, q4), dst.subspan(6u + *s1 + *s2 + *s3)) : std::nullopt;
  if (!s4 || *s1 > 65535u || *s2 > 65535u || *s3 > 65535u) {
    return std::nullopt;
  }

  KLIB_NAMESPACE::endian::store_le16(dst.first<2>(), static_cast<std::uint16_t>(*s1));
  KLIB_NAMESPACE::endian::store_le16(dst.subspan(2).first<2>(), static_cast<std::uint16_t>(*s2));
  KLIB_NAMESPACE::endian::store_le16(dst.subspan(4).first<2>(), static_cast<std::uint16_t>(*s3));
  return 6u + *s1 + *s2 + *s3 + *s4;
}
}  // namespace KLIB_NAMESPACE::entropy::huffman
