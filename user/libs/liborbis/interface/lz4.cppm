export module erebus.orbis:lz4;

import std;
import erebus.crypto;
import erebus.libc;
export import erebus.base;
export import :format;

export namespace orbis::lz4 {
inline constexpr std::uint32_t COMP_MAGIC = make_magic4("OLZ4");
inline constexpr std::size_t CHUNK_BYTES = 64 * 1024;
inline constexpr std::size_t SAMPLE_BYTES = BLOCK_SIZE;  // 4 KiB incompressibility gate
inline constexpr std::size_t MIN_MATCH = 4;
inline constexpr std::size_t LAST_LITERALS = 5;
inline constexpr std::size_t MFLIMIT = 12;
inline constexpr std::size_t HASH_LOG = 11;  // 2048 entries * 2 B = 4 KiB stack
inline constexpr std::size_t HASH_SIZE = 1ul << HASH_LOG;
inline constexpr std::size_t MAX_DISTANCE = 65535;

// Packed at the start of a compressed extent's physical payload, followed by
// `uint32_t chunk_offsets[chunk_count + 1]` (byte offsets relative to extent start),
// followed by each chunk's LZ4-compressed (or raw if stored uncompressed) bytes.
struct CompressedExtentHeader {
  std::uint32_t magic{COMP_MAGIC};
  std::uint32_t chunk_size{CHUNK_BYTES};
  std::uint32_t chunk_count{0};
  std::uint32_t flags{0};
};
static_assert(sizeof(CompressedExtentHeader) == 16);

// Bit 31 in a chunk length entry marks a raw (uncompressed) chunk.
inline constexpr std::uint32_t CHUNK_RAW_FLAG = 1u << 31;

namespace detail {
[[nodiscard]] inline std::uint32_t hash4(std::uint32_t v) noexcept {
  return (v * 2654435761u) >> (32 - HASH_LOG);
}

[[nodiscard]] inline std::uint32_t read_u32(const std::byte* p) noexcept {
  std::uint32_t v = 0;
  std::memcpy(&v, p, sizeof(std::uint32_t));
  return v;
}

[[nodiscard]] inline bool write_len(std::byte*& op, const std::byte* oend,
                                    std::size_t extra) noexcept {
  while (extra >= 255) {
    if (op >= oend) {
      return false;
    }

    *op++ = std::byte{255};
    extra -= 255;
  }

  if (op >= oend) {
    return false;
  }

  *op++ = static_cast<std::byte>(extra);
  return true;
}
}  // namespace detail

namespace detail {
inline bool find_lz4_match(std::array<std::uint16_t, HASH_SIZE>& table, const std::byte* ibase,
                           const std::byte* mflimit, const std::byte*& ip,
                           const std::byte*& ref) noexcept {
  std::size_t step = 1;
  std::size_t search_steps = 1u << 6;
  while (ip < mflimit) {
    std::uint32_t h = hash4(read_u32(ip));
    ref = ibase + table[h];
    table[h] = static_cast<std::uint16_t>(ip - ibase);

    std::size_t dist = static_cast<std::size_t>(ip - ref);
    if (dist > 0 && dist <= MAX_DISTANCE && read_u32(ref) == read_u32(ip)) {
      return true;
    }

    ip += step;
    step = (++search_steps) >> 6;
  }

  return false;
}

inline bool read_ext_len(const std::byte*& ip, const std::byte* iend, std::size_t& len,
                         std::size_t max_len) noexcept {
  std::uint8_t s = 0;
  do {
    if (ip >= iend) [[unlikely]] {
      return false;
    }

    s = static_cast<std::uint8_t>(*ip++);
    len += s;
    if (len > max_len) [[unlikely]] {
      return false;
    }
  } while (s == 255);

  return true;
}

inline std::optional<std::size_t> emit_last_literals(const std::byte* anchor, const std::byte* iend,
                                                     std::byte* op, const std::byte* oend,
                                                     std::byte* dst_base) noexcept {
  std::size_t last_lit = static_cast<std::size_t>(iend - anchor);
  if (op >= oend) {
    return std::nullopt;
  }

  std::byte* token = op++;
  std::uint8_t lit_code = last_lit >= 15 ? 15u : static_cast<std::uint8_t>(last_lit);
  *token = static_cast<std::byte>(lit_code << 4);
  if (last_lit >= 15 && !write_len(op, oend, last_lit - 15)) {
    return std::nullopt;
  }

  if (static_cast<std::size_t>(oend - op) < last_lit) {
    return std::nullopt;
  }

  if (last_lit > 0) {
    std::memcpy(op, anchor, last_lit);
    op += last_lit;
  }

  return static_cast<std::size_t>(op - dst_base);
}
}  // namespace detail

// Compresses a single block (<= 64 KiB) in standard LZ4 block format.
// Returns compressed byte count, or std::nullopt if it does not fit in `dst`.
[[nodiscard]] inline std::optional<std::size_t> compress_block(std::span<const std::byte> src,
                                                               std::span<std::byte> dst) noexcept {
  if (src.size() > CHUNK_BYTES || dst.empty()) [[unlikely]] {
    return std::nullopt;
  }

  const std::byte* ip = src.data();
  const std::byte* ibase = src.data();
  const std::byte* iend = src.data() + src.size();
  const std::byte* mflimit = src.size() > MFLIMIT ? (iend - MFLIMIT) : ibase;
  const std::byte* matchlimit = src.size() > LAST_LITERALS ? (iend - LAST_LITERALS) : ibase;
  const std::byte* anchor = ip;

  std::byte* op = dst.data();
  const std::byte* oend = dst.data() + dst.size();

  if (src.size() < MFLIMIT) {
    return detail::emit_last_literals(anchor, iend, op, oend, dst.data());
  }

  std::array<std::uint16_t, HASH_SIZE> table{};
  table[detail::hash4(detail::read_u32(ip))] = 0;
  ++ip;

  while (ip < mflimit) {
    const std::byte* ref = nullptr;
    if (!detail::find_lz4_match(table, ibase, mflimit, ip, ref)) {
      break;
    }

    std::size_t lit_len = static_cast<std::size_t>(ip - anchor);
    if (op >= oend) {
      return std::nullopt;
    }

    std::byte* token = op++;
    std::uint8_t lit_code = lit_len >= 15 ? 15u : static_cast<std::uint8_t>(lit_len);
    if (lit_len >= 15 && !detail::write_len(op, oend, lit_len - 15)) {
      return std::nullopt;
    }

    if (static_cast<std::size_t>(oend - op) < lit_len + 2) {
      return std::nullopt;
    }

    if (lit_len > 0) {
      std::memcpy(op, anchor, lit_len);
      op += lit_len;
    }

    std::uint16_t offset = static_cast<std::uint16_t>(ip - ref);
    op[0] = static_cast<std::byte>(offset & 0xFFu);
    op[1] = static_cast<std::byte>(offset >> 8);
    op += 2;

    ip += MIN_MATCH;
    ref += MIN_MATCH;
    const std::byte* match_start = ip;
    while (ip < matchlimit && *ip == *ref) {
      ++ip;
      ++ref;
    }

    std::size_t match_extra = static_cast<std::size_t>(ip - match_start);
    std::uint8_t match_code = match_extra >= 15 ? 15u : static_cast<std::uint8_t>(match_extra);
    *token = static_cast<std::byte>((lit_code << 4) | match_code);
    if (match_extra >= 15 && !detail::write_len(op, oend, match_extra - 15)) {
      return std::nullopt;
    }

    anchor = ip;
    if (ip >= mflimit) {
      break;
    }

    table[detail::hash4(detail::read_u32(ip - 2))] = static_cast<std::uint16_t>((ip - 2) - ibase);
  }

  return detail::emit_last_literals(anchor, iend, op, oend, dst.data());
}

// Strictly bounds-checked LZ4 block decompressor (safe on untrusted/fuzzed input).
// Returns decompressed byte count, or std::nullopt on any malformed/OOB stream.
[[nodiscard]] inline std::optional<std::size_t> decompress_block(
    std::span<const std::byte> src, std::span<std::byte> dst) noexcept {
  const std::byte* ip = src.data();
  const std::byte* iend = src.data() + src.size();
  std::byte* op = dst.data();
  const std::byte* obase = dst.data();
  const std::byte* oend = dst.data() + dst.size();

  while (ip < iend) {
    std::uint8_t token = static_cast<std::uint8_t>(*ip++);
    std::size_t lit_len = token >> 4;
    if (lit_len == 15) {
      std::size_t max_len =
          std::min(static_cast<std::size_t>(iend - ip), static_cast<std::size_t>(oend - op));
      if (!detail::read_ext_len(ip, iend, lit_len, max_len)) [[unlikely]] {
        return std::nullopt;
      }
    }

    if (static_cast<std::size_t>(iend - ip) < lit_len ||
        static_cast<std::size_t>(oend - op) < lit_len) [[unlikely]] {
      return std::nullopt;
    }

    if (lit_len > 0) {
      std::memcpy(op, ip, lit_len);
      ip += lit_len;
      op += lit_len;
    }

    if (ip == iend) {
      return ((token & 0x0Fu) == 0)
                 ? std::optional<std::size_t>{static_cast<std::size_t>(op - obase)}
                 : std::nullopt;
    }

    if (static_cast<std::size_t>(iend - ip) < 2) [[unlikely]] {
      return std::nullopt;
    }

    std::uint16_t offset = static_cast<std::uint16_t>(static_cast<std::uint8_t>(ip[0]) |
                                                      (static_cast<std::uint8_t>(ip[1]) << 8));
    ip += 2;
    if (offset == 0 || offset > static_cast<std::size_t>(op - obase)) [[unlikely]] {
      return std::nullopt;
    }

    std::size_t match_len = (token & 0x0Fu) + MIN_MATCH;
    std::size_t max_out = static_cast<std::size_t>(oend - op);
    if ((token & 0x0Fu) == 15 && !detail::read_ext_len(ip, iend, match_len, max_out)) [[unlikely]] {
      return std::nullopt;
    }

    if (max_out < match_len) [[unlikely]] {
      return std::nullopt;
    }

    const std::byte* match = op - offset;
    // Overlapping copy is valid in LZ4 (e.g. offset == 1 RLE).
    if (offset == 1) {
      std::memset(op, static_cast<int>(op[-1]), match_len);
    } else if (offset >= match_len) {
      std::memcpy(op, match, match_len);
    } else {
      for (std::size_t i = 0; i < match_len; ++i) {
        op[i] = match[i];
      }
    }

    op += match_len;
  }

  return static_cast<std::size_t>(op - obase);
}

// Sub-2 us 4 KiB incompressibility gate: requires >= 12.5% savings (<= 3584 B) on the sample.
[[nodiscard]] inline bool passes_incompressibility_gate(std::span<const std::byte> data) noexcept {
  if (data.size() < BLOCK_SIZE * 2) {
    return false;
  }

  constexpr std::size_t THRESHOLD = SAMPLE_BYTES - (SAMPLE_BYTES / 8);  // 3584 bytes
  std::array<std::byte, THRESHOLD> probe{};
  bool ok = compress_block(data.first(SAMPLE_BYTES), probe).has_value();
  ulib::crypto::secure_zero(probe);
  return ok;
}
}  // namespace orbis::lz4
