module;

#include <macros/compiler.h>

module erebus.entropy;

import std;
import erebus.base;
import :bitstream;
import :histogram;
import :fse;

namespace KLIB_NAMESPACE::entropy::fse {
namespace {
constexpr std::array<std::uint32_t, 8> kRtbTable = {
    0, 473195, 504333, 520860, 550000, 700000, 750000, 830000,
};

[[nodiscard]] bool write_ncount_value(std::int32_t val, std::int32_t threshold,
                                      std::int32_t max_val, std::uint8_t nb_bits,
                                      bitstream::ForwardBitWriter& bw) noexcept {
  if (val < max_val) {
    return bw.write_bits(static_cast<std::uint32_t>(val), static_cast<std::uint8_t>(nb_bits - 1));
  }

  if (val < threshold) {
    return bw.write_bits(static_cast<std::uint32_t>(val), nb_bits);
  }

  return bw.write_bits(static_cast<std::uint32_t>(val + max_val), nb_bits);
}

[[nodiscard]] bool write_zero_repeat(std::size_t repeat, bitstream::ForwardBitWriter& bw) noexcept {
  while (repeat >= 3) {
    if (!bw.write_bits(3u, 2)) {
      return false;
    }

    repeat -= 3;
  }

  return bw.write_bits(static_cast<std::uint32_t>(repeat), 2);
}

[[nodiscard]] bool read_zero_repeat(bitstream::ForwardBitReader& br, std::size_t max_sym,
                                    std::size_t& sym) noexcept {
  std::size_t repeat = 0;
  while (true) {
    std::uint32_t flag = 0;
    if (!br.read_bits(2, flag)) {
      return false;
    }

    repeat += flag;
    if (repeat > max_sym + 1) {
      return false;
    }

    if (flag != 3) {
      break;
    }
  }

  if (repeat > (max_sym + 1) - sym) {
    return false;
  }

  sym += repeat;
  return true;
}

[[nodiscard]] bool adjust_residual(std::span<std::int16_t> norm, std::uint8_t max_sym,
                                   std::int32_t& still_to_distribute) noexcept {
  // Deterministic adjustment when the largest bucket cannot absorb the full rounding error
  // without dropping below 1.
  while (still_to_distribute != 0) {
    bool changed = false;
    if (still_to_distribute > 0) {
      std::size_t best = static_cast<std::size_t>(max_sym) + 1;
      for (std::size_t s = 0; s <= max_sym; ++s) {
        if (norm[s] > 0 && (best > max_sym || norm[s] > norm[best])) {
          best = s;
        }
      }

      if (best > max_sym) {
        return false;
      }

      norm[best] = static_cast<std::int16_t>(norm[best] + 1);
      --still_to_distribute;
      changed = true;
    } else {
      std::size_t best = static_cast<std::size_t>(max_sym) + 1;
      for (std::size_t s = 0; s <= max_sym; ++s) {
        if (norm[s] > 1 && (best > max_sym || norm[s] > norm[best])) {
          best = s;
        }
      }

      if (best > max_sym) {
        return false;
      }

      norm[best] = static_cast<std::int16_t>(norm[best] - 1);
      ++still_to_distribute;
      changed = true;
    }

    if (!changed) {
      return false;
    }
  }

  return true;
}
}  // namespace

std::uint8_t optimal_table_log(std::size_t total, std::uint8_t max_sym,
                               std::uint8_t max_log) noexcept {
  std::uint8_t capped_max = std::min<std::uint8_t>(max_log, MAX_TABLE_LOG);
  if (capped_max < MIN_TABLE_LOG) {
    capped_max = MIN_TABLE_LOG;
  }

  if (total <= 1) {
    return MIN_TABLE_LOG;
  }

  // Keep table size roughly proportional to input length and symbol alphabet size.
  std::uint8_t min_bits_src =
      static_cast<std::uint8_t>(std::max<int>(1, static_cast<int>(std::bit_width(total - 1)) - 2));
  std::uint8_t min_bits_sym =
      static_cast<std::uint8_t>(std::bit_width(static_cast<std::uint32_t>(max_sym) + 1u) + 1u);
  std::uint8_t log = std::min(capped_max, min_bits_src);
  log = std::max(log, min_bits_sym);
  log = std::max(log, MIN_TABLE_LOG);
  return std::min(log, capped_max);
}

bool normalize_counts(std::span<const std::uint32_t> counts, std::size_t total,
                      std::uint8_t max_sym, std::uint8_t table_log,
                      std::span<std::int16_t> norm_out) noexcept {
  std::size_t sym_count = static_cast<std::size_t>(max_sym) + 1;
  if (counts.size() < sym_count || norm_out.size() < sym_count || total <= 1 ||
      table_log < MIN_TABLE_LOG || table_log > MAX_TABLE_LOG) {
    return false;
  }

  std::uint32_t table_size = 1u << table_log;
  std::uint64_t scale = 62u - table_log;
  std::uint64_t step = (std::uint64_t{1} << 62) / total;
  std::uint64_t vstep = std::uint64_t{1} << (scale - 20u);
  std::uint32_t low_threshold = static_cast<std::uint32_t>(total >> table_log);

  std::int32_t still_to_distribute = static_cast<std::int32_t>(table_size);
  std::size_t largest = 0;
  std::int16_t largest_p = 0;
  std::size_t unique = 0;

  for (std::size_t s = 0; s < sym_count; ++s) {
    std::uint32_t c = counts[s];
    if (c == total) {
      return false;
    }

    if (c == 0) {
      norm_out[s] = 0;
      continue;
    }

    ++unique;
    if (c <= low_threshold) {
      norm_out[s] = -1;
      --still_to_distribute;
      continue;
    }

    std::uint64_t prod = static_cast<std::uint64_t>(c) * step;
    std::int16_t proba = static_cast<std::int16_t>(prod >> scale);
    if (proba < 8) {
      std::uint64_t rest_to_beat = vstep * kRtbTable[static_cast<std::size_t>(proba)];
      if (prod - (static_cast<std::uint64_t>(proba) << scale) > rest_to_beat) {
        proba = static_cast<std::int16_t>(proba + 1);
      }
    }

    if (proba > largest_p) {
      largest_p = proba;
      largest = s;
    }

    norm_out[s] = proba;
    still_to_distribute -= proba;
  }

  if (unique < 2) {
    return false;
  }

  if (still_to_distribute != 0) {
    if (largest_p > 0 && -still_to_distribute < (largest_p >> 1)) {
      norm_out[largest] = static_cast<std::int16_t>(norm_out[largest] + still_to_distribute);
      still_to_distribute = 0;
    } else if (!adjust_residual(norm_out, max_sym, still_to_distribute)) {
      return false;
    }
  }

  std::uint32_t sum = 0;
  for (std::size_t s = 0; s < sym_count; ++s) {
    if (norm_out[s] == -1) {
      sum += 1;
    } else if (norm_out[s] > 0) {
      sum += static_cast<std::uint32_t>(norm_out[s]);
    } else if (norm_out[s] < -1) {
      return false;
    }
  }

  return sum == table_size;
}

std::optional<std::size_t> write_ncount_header(std::span<const std::int16_t> norm,
                                               std::uint8_t max_sym, std::uint8_t table_log,
                                               std::span<std::byte> dst) noexcept {
  std::size_t sym_count = static_cast<std::size_t>(max_sym) + 1;
  if (norm.size() < sym_count || dst.empty() || table_log < MIN_TABLE_LOG ||
      table_log > MAX_TABLE_LOG) {
    return std::nullopt;
  }

  bitstream::ForwardBitWriter bw{dst};
  if (!bw.write_bits(static_cast<std::uint32_t>(table_log - MIN_TABLE_LOG), 4)) {
    return std::nullopt;
  }

  std::int32_t remaining = (1 << table_log) + 1;
  std::int32_t threshold = 1 << table_log;
  std::uint8_t nb_bits = static_cast<std::uint8_t>(table_log + 1);
  bool prev_zero = false;
  std::size_t s = 0;

  while (remaining > 1 && s < sym_count) {
    if (prev_zero) {
      std::size_t zstart = s;
      while (s < sym_count && norm[s] == 0) {
        ++s;
      }

      if (!write_zero_repeat(s - zstart, bw)) {
        return std::nullopt;
      }

      if (s >= sym_count) {
        break;
      }
    }

    std::int32_t count = norm[s++];
    if (count < -1 || count > remaining - 1) {
      return std::nullopt;
    }

    std::int32_t max_val = (2 * threshold - 1) - remaining;
    if (!write_ncount_value(count + 1, threshold, max_val, nb_bits, bw)) {
      return std::nullopt;
    }

    remaining -= (count == -1) ? 1 : count;
    if (remaining < 1) {
      return std::nullopt;
    }

    prev_zero = (count == 0);
    while (remaining < threshold && nb_bits > 1) {
      --nb_bits;
      threshold >>= 1;
    }
  }

  if (remaining != 1) {
    return std::nullopt;
  }

  return bw.finish_zero_padded();
}

std::optional<std::size_t> read_ncount_header_raw(std::span<const std::byte> src,
                                                  std::uint8_t max_sym, std::uint8_t max_log,
                                                  std::span<std::int16_t> norm_out,
                                                  std::uint16_t& sym_count_out,
                                                  std::uint8_t& log_out) noexcept {
  if (src.empty() || max_log > MAX_TABLE_LOG || norm_out.size() < 256) {
    return std::nullopt;
  }

  bitstream::ForwardBitReader br{src};
  std::uint32_t log_delta = 0;
  if (!br.read_bits(4, log_delta)) {
    return std::nullopt;
  }

  std::uint8_t accuracy_log = static_cast<std::uint8_t>(log_delta + MIN_TABLE_LOG);
  if (accuracy_log > max_log) {
    return std::nullopt;
  }

  std::int32_t remaining = (1 << accuracy_log) + 1;
  std::int32_t threshold = 1 << accuracy_log;
  std::uint8_t nb_bits = static_cast<std::uint8_t>(accuracy_log + 1);
  bool prev_zero = false;
  std::size_t sym = 0;

  std::fill(norm_out.begin(), norm_out.begin() + 256, std::int16_t{0});

  while (remaining > 1 && sym <= max_sym) {
    if (prev_zero) {
      if (!read_zero_repeat(br, max_sym, sym)) {
        return std::nullopt;
      }

      if (sym > max_sym) {
        break;
      }
    }

    if (nb_bits < 1 || br.bits_left() < static_cast<std::size_t>(nb_bits - 1)) {
      return std::nullopt;
    }

    std::int32_t max_val = (2 * threshold - 1) - remaining;
    std::int32_t val =
        static_cast<std::int32_t>(br.peek_bits(static_cast<std::uint8_t>(nb_bits - 1)));
    if (val < max_val) {
      if (!br.consume_bits(static_cast<std::uint8_t>(nb_bits - 1))) {
        return std::nullopt;
      }
    } else {
      std::uint32_t uval = 0;
      if (!br.read_bits(nb_bits, uval)) {
        return std::nullopt;
      }

      val = static_cast<std::int32_t>(uval);
      if (val >= threshold) {
        val -= max_val;
      }
    }

    std::int32_t count = val - 1;
    remaining -= (count == -1) ? 1 : count;
    if (remaining < 1) {
      return std::nullopt;
    }

    norm_out[sym++] = static_cast<std::int16_t>(count);
    prev_zero = (count == 0);

    while (remaining < threshold && nb_bits > 1) {
      --nb_bits;
      threshold >>= 1;
    }
  }

  if (remaining != 1 || sym == 0 || sym > 256) {
    return std::nullopt;
  }

  sym_count_out = static_cast<std::uint16_t>(sym);
  log_out = accuracy_log;
  return br.bytes_consumed();
}

namespace {
// Instantiate exact-size stack tables per log bucket so bare-metal 16 KiB kernel stacks
// never allocate a worst-case MaxLog=12 table for small FSE streams (e.g. Huffman weights).
template <std::uint8_t MaxLog>
[[nodiscard, gnu::noinline]] std::optional<std::size_t> encode_1x_stream(
    std::span<const std::byte> src, std::span<const std::int16_t> norm, std::uint8_t table_log,
    std::span<std::byte> dst) noexcept {
  EncodeTable<MaxLog, 256> enc{};
  if (!enc.build(norm, table_log)) {
    return std::nullopt;
  }

  bitstream::ForwardBitWriter bw{dst};
  std::uint16_t state = enc.init_state(std::to_integer<std::uint8_t>(src.back()));
  for (std::size_t i = src.size() - 1; i > 0; --i) {
    if (!enc.encode_symbol(state, std::to_integer<std::uint8_t>(src[i - 1]), bw)) {
      return std::nullopt;
    }
  }

  if (!enc.flush_state(state, bw)) {
    return std::nullopt;
  }

  return bw.finish_with_sentinel();
}

template <std::uint8_t MaxLog>
[[nodiscard, gnu::noinline]] std::optional<std::size_t> decode_1x_stream(
    std::span<const std::byte> stream, std::span<const std::int16_t> norm, std::uint8_t log,
    std::span<std::byte> dst) noexcept {
  DecodeTable<MaxLog> tbl{};
  if (!tbl.build(norm, log) || stream.empty() || stream.back() == std::byte{0}) {
    return std::nullopt;
  }

  bitstream::ReverseBitReader br{};
  std::uint32_t state = 0;
  std::size_t i = 0;

  if (stream.size() >= 8) {
    const std::byte* base = stream.data();
    const std::byte* ptr = stream.data() + stream.size() - 8;
    std::uint8_t c = static_cast<std::uint8_t>(
        std::countl_zero(std::to_integer<std::uint8_t>(stream.back())) + 1u);
    std::uint64_t b = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr, 8}) << c;
    state = (tbl.accuracy_log > 0) ? static_cast<std::uint32_t>(b >> (64u - tbl.accuracy_log)) : 0u;
    c = static_cast<std::uint8_t>(c + tbl.accuracy_log);

    // 4 FSE steps consume at most 4 * 12 = 48 bits; window reload stays strictly in bounds.
    while (i + 4 <= dst.size() && ptr >= base + 8) {
      ptr -= (c >> 3);
      c &= 7u;
      b = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr, 8}) << c;

      for (std::size_t k = 0; k < 4; ++k) {
        DecodeEntry e = tbl.entries[state];
        dst[i++] = static_cast<std::byte>(e.symbol);
        std::uint8_t nb = e.num_bits;
        std::uint32_t bits = (nb > 0) ? static_cast<std::uint32_t>(b >> (64u - nb)) : 0u;
        b <<= nb;
        c = static_cast<std::uint8_t>(c + nb);
        state = e.baseline + bits;
      }
    }

    br.init_from_window(base, ptr, c);
  } else {
    if (!br.init(stream) || !br.read_bits(tbl.accuracy_log, state)) {
      return std::nullopt;
    }
  }

  for (; i < dst.size(); ++i) {
    DecodeEntry e = tbl.entries[state];
    dst[i] = static_cast<std::byte>(e.symbol);
    if (i + 1 < dst.size()) {
      std::uint32_t bits = 0;
      if (!br.read_bits(e.num_bits, bits)) {
        return std::nullopt;
      }

      state = e.baseline + bits;
    }
  }

  if (br.bits_left() != 0) {
    return std::nullopt;
  }

  return dst.size();
}

template <std::uint8_t MaxLog>
[[nodiscard, gnu::noinline]] std::optional<std::size_t> encode_2x_stream(
    std::span<const std::byte> src, std::span<const std::int16_t> norm, std::uint8_t table_log,
    std::span<std::byte> dst) noexcept {
  EncodeTable<MaxLog, 256> enc{};
  if (!enc.build(norm, table_log)) {
    return std::nullopt;
  }

  bitstream::ForwardBitWriter bw{dst};
  std::uint16_t s1 = 0;
  std::uint16_t s2 = 0;
  std::size_t i = src.size();

  // Reverse encoding order matches RFC 8878 §4.2.1.2 interleaved (s1, s2) decoder termination.
  if ((src.size() & 1u) != 0) {
    s1 = enc.init_state(std::to_integer<std::uint8_t>(src[--i]));
    s2 = enc.init_state(std::to_integer<std::uint8_t>(src[--i]));
    if (!enc.encode_symbol(s1, std::to_integer<std::uint8_t>(src[--i]), bw)) {
      return std::nullopt;
    }
  } else {
    s2 = enc.init_state(std::to_integer<std::uint8_t>(src[--i]));
    s1 = enc.init_state(std::to_integer<std::uint8_t>(src[--i]));
  }

  while (i >= 2) {
    if (!enc.encode_symbol(s2, std::to_integer<std::uint8_t>(src[--i]), bw) ||
        !enc.encode_symbol(s1, std::to_integer<std::uint8_t>(src[--i]), bw)) {
      return std::nullopt;
    }
  }

  if (!enc.flush_state(s2, bw) || !enc.flush_state(s1, bw)) {
    return std::nullopt;
  }

  return bw.finish_with_sentinel();
}

template <std::uint8_t MaxLog>
[[nodiscard, gnu::noinline]] std::optional<std::size_t> decode_2x_stream(
    std::span<const std::byte> stream, std::span<const std::int16_t> norm, std::uint8_t log,
    std::span<std::byte> dst) noexcept {
  DecodeTable<MaxLog> tbl{};
  if (!tbl.build(norm, log) || tbl.accuracy_log == 0 || stream.empty() ||
      stream.back() == std::byte{0}) {
    return std::nullopt;
  }

  bitstream::ReverseBitReader br{};
  std::uint32_t s1 = 0;
  std::uint32_t s2 = 0;
  std::size_t nw = 0;

  if (stream.size() >= 8) {
    const std::byte* base = stream.data();
    const std::byte* ptr = stream.data() + stream.size() - 8;
    std::uint8_t c = static_cast<std::uint8_t>(
        std::countl_zero(std::to_integer<std::uint8_t>(stream.back())) + 1u);
    std::uint64_t b = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr, 8}) << c;

    s1 = static_cast<std::uint32_t>(b >> (64u - tbl.accuracy_log));
    b <<= tbl.accuracy_log;
    c = static_cast<std::uint8_t>(c + tbl.accuracy_log);

    s2 = static_cast<std::uint32_t>(b >> (64u - tbl.accuracy_log));
    c = static_cast<std::uint8_t>(c + tbl.accuracy_log);

    // 4 interleaved steps consume <= 48 bits while >= 73 bits remain, so termination cannot occur
    // inside this fast window loop.
    while (nw + 4 <= dst.size() && ptr >= base + 8) {
      ptr -= (c >> 3);
      c &= 7u;
      b = KLIB_NAMESPACE::endian::load_le64(std::span<const std::byte, 8>{ptr, 8}) << c;

      for (std::size_t k = 0; k < 2; ++k) {
        const DecodeEntry& e1 = tbl.entries[s1];
        dst[nw++] = static_cast<std::byte>(e1.symbol);
        std::uint8_t nb1 = e1.num_bits;
        std::uint32_t bits1 = (nb1 > 0) ? static_cast<std::uint32_t>(b >> (64u - nb1)) : 0u;
        b <<= nb1;
        c = static_cast<std::uint8_t>(c + nb1);
        s1 = e1.baseline + bits1;

        const DecodeEntry& e2 = tbl.entries[s2];
        dst[nw++] = static_cast<std::byte>(e2.symbol);
        std::uint8_t nb2 = e2.num_bits;
        std::uint32_t bits2 = (nb2 > 0) ? static_cast<std::uint32_t>(b >> (64u - nb2)) : 0u;
        b <<= nb2;
        c = static_cast<std::uint8_t>(c + nb2);
        s2 = e2.baseline + bits2;
      }
    }

    br.init_from_window(base, ptr, c);
  } else {
    if (!br.init(stream) || !br.read_bits(tbl.accuracy_log, s1) ||
        !br.read_bits(tbl.accuracy_log, s2)) {
      return std::nullopt;
    }
  }
  while (true) {
    if (nw >= dst.size()) {
      return std::nullopt;
    }

    const DecodeEntry& e1 = tbl.entries[s1];
    dst[nw++] = static_cast<std::byte>(e1.symbol);
    if (br.bits_left() < e1.num_bits) {
      if (nw >= dst.size()) {
        return std::nullopt;
      }

      dst[nw++] = static_cast<std::byte>(tbl.entries[s2].symbol);
      break;
    }

    std::uint32_t bits1 = 0;
    if (!br.read_bits(e1.num_bits, bits1)) {
      return std::nullopt;
    }

    s1 = e1.baseline + bits1;

    if (nw >= dst.size()) {
      return std::nullopt;
    }

    const DecodeEntry& e2 = tbl.entries[s2];
    dst[nw++] = static_cast<std::byte>(e2.symbol);
    if (br.bits_left() < e2.num_bits) {
      if (nw >= dst.size()) {
        return std::nullopt;
      }

      dst[nw++] = static_cast<std::byte>(tbl.entries[s1].symbol);
      break;
    }

    std::uint32_t bits2 = 0;
    if (!br.read_bits(e2.num_bits, bits2)) {
      return std::nullopt;
    }

    s2 = e2.baseline + bits2;
  }

  return nw;
}

template <typename Fn>
[[nodiscard]] std::optional<std::size_t> dispatch_log(std::uint8_t log, Fn&& fn) noexcept {
  if (log <= 6) return fn(std::integral_constant<std::uint8_t, 6>{});
  if (log <= 9) return fn(std::integral_constant<std::uint8_t, 9>{});
  if (log <= 10) return fn(std::integral_constant<std::uint8_t, 10>{});
  if (log <= 11) return fn(std::integral_constant<std::uint8_t, 11>{});
  return fn(std::integral_constant<std::uint8_t, 12>{});
}
}  // namespace

std::optional<std::size_t> compress_1x(std::span<const std::byte> src, std::span<std::byte> dst,
                                       std::uint8_t max_log) noexcept {
  if (src.size() < 2 || dst.empty() || max_log < MIN_TABLE_LOG || max_log > MAX_TABLE_LOG) {
    return std::nullopt;
  }

  std::array<std::int16_t, 256> norm{};
  std::uint8_t table_log = 0;
  std::uint8_t max_sym = 0;
  {
    auto stats = histogram::count_bytes(src);
    if (stats.unique_symbols < 2) {
      return std::nullopt;
    }

    max_sym = stats.max_symbol;
    table_log = optimal_table_log(src.size(), max_sym, max_log);
    if (!normalize_counts(stats.counts, src.size(), max_sym, table_log, norm)) {
      return std::nullopt;
    }
  }

  auto hdr_bytes = write_ncount_header(norm, max_sym, table_log, dst);
  if (!hdr_bytes || *hdr_bytes >= dst.size()) {
    return std::nullopt;
  }

  std::span<const std::int16_t> norm_slice{norm.data(), static_cast<std::size_t>(max_sym) + 1};
  auto stream_dst = dst.subspan(*hdr_bytes);
  auto stream_bytes = dispatch_log(table_log, [&](auto tag) noexcept {
    return encode_1x_stream<decltype(tag)::value>(src, norm_slice, table_log, stream_dst);
  });
  if (!stream_bytes) {
    return std::nullopt;
  }

  return *hdr_bytes + *stream_bytes;
}

std::optional<std::size_t> decompress_1x(std::span<const std::byte> src, std::span<std::byte> dst,
                                         std::uint8_t max_log) noexcept {
  if (src.empty() || dst.size() < 2 || max_log > MAX_TABLE_LOG) {
    return std::nullopt;
  }

  std::array<std::int16_t, 256> norm{};
  std::uint16_t sym_count = 0;
  std::uint8_t log = 0;
  auto hdr_bytes = read_ncount_header_raw(src, MAX_SYMBOL, max_log, norm, sym_count, log);
  if (!hdr_bytes || *hdr_bytes >= src.size()) {
    return std::nullopt;
  }

  std::span<const std::int16_t> norm_slice{norm.data(), sym_count};
  auto stream = src.subspan(*hdr_bytes);
  return dispatch_log(log, [&](auto tag) noexcept {
    return decode_1x_stream<decltype(tag)::value>(stream, norm_slice, log, dst);
  });
}

std::optional<std::size_t> compress_2x(std::span<const std::byte> src, std::span<std::byte> dst,
                                       std::uint8_t max_log, std::uint8_t max_sym_hint) noexcept {
  if (src.size() < 2 || dst.empty() || max_log < MIN_TABLE_LOG || max_log > MAX_TABLE_LOG) {
    return std::nullopt;
  }

  std::array<std::int16_t, 256> norm{};
  std::uint8_t table_log = 0;
  std::uint8_t max_sym = 0;
  {
    auto stats = histogram::count_bytes(src);
    if (stats.unique_symbols < 2 || stats.max_symbol > max_sym_hint) {
      return std::nullopt;
    }

    max_sym = stats.max_symbol;
    table_log = optimal_table_log(src.size(), max_sym, max_log);
    if (!normalize_counts(stats.counts, src.size(), max_sym, table_log, norm)) {
      return std::nullopt;
    }
  }

  auto hdr_bytes = write_ncount_header(norm, max_sym, table_log, dst);
  if (!hdr_bytes || *hdr_bytes >= dst.size()) {
    return std::nullopt;
  }

  std::span<const std::int16_t> norm_slice{norm.data(), static_cast<std::size_t>(max_sym) + 1};
  auto stream_dst = dst.subspan(*hdr_bytes);
  auto stream_bytes = dispatch_log(table_log, [&](auto tag) noexcept {
    return encode_2x_stream<decltype(tag)::value>(src, norm_slice, table_log, stream_dst);
  });
  if (!stream_bytes) {
    return std::nullopt;
  }

  return *hdr_bytes + *stream_bytes;
}

std::optional<std::size_t> decompress_2x(std::span<const std::byte> src, std::span<std::byte> dst,
                                         std::uint8_t max_log,
                                         std::uint8_t max_sym_limit) noexcept {
  if (src.empty() || dst.size() < 2 || max_log > MAX_TABLE_LOG) {
    return std::nullopt;
  }

  std::array<std::int16_t, 256> norm{};
  std::uint16_t sym_count = 0;
  std::uint8_t log = 0;
  auto hdr_bytes = read_ncount_header_raw(src, max_sym_limit, max_log, norm, sym_count, log);
  if (!hdr_bytes || *hdr_bytes >= src.size()) {
    return std::nullopt;
  }

  std::span<const std::int16_t> norm_slice{norm.data(), sym_count};
  auto stream = src.subspan(*hdr_bytes);
  return dispatch_log(log, [&](auto tag) noexcept {
    return decode_2x_stream<decltype(tag)::value>(stream, norm_slice, log, dst);
  });
}
}  // namespace KLIB_NAMESPACE::entropy::fse
