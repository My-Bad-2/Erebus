module;

#include <macros/compiler.h>

module erebus.crypto:internal_blake3;

import std;
import erebus.libc;
import :bytes;
import :blake3;
import :internal_wipe;

namespace KLIB_NAMESPACE::crypto::detail::blake3 {
inline constexpr std::uint8_t FLAG_CHUNK_START = 1u << 0;
inline constexpr std::uint8_t FLAG_CHUNK_END = 1u << 1;
inline constexpr std::uint8_t FLAG_PARENT = 1u << 2;
inline constexpr std::uint8_t FLAG_ROOT = 1u << 3;
inline constexpr std::uint8_t FLAG_KEYED_HASH = 1u << 4;
inline constexpr std::uint8_t FLAG_DERIVE_KEY_CONTEXT = 1u << 5;
inline constexpr std::uint8_t FLAG_DERIVE_KEY_MATERIAL = 1u << 6;

using Cv = std::array<std::uint32_t, 8>;
using BlockWords = std::array<std::uint32_t, 16>;
using State = std::array<std::uint32_t, 16>;

inline constexpr Cv BLAKE3_IV = {
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
};

consteval std::array<std::array<std::uint8_t, 16>, 7> make_msg_schedule() noexcept {
  constexpr std::array<std::uint8_t, 16> perm = {
      2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8,
  };

  std::array<std::array<std::uint8_t, 16>, 7> sched{};
  for (std::uint8_t i = 0; i < 16; ++i) {
    sched[0][i] = i;
  }

  for (std::size_t r = 1; r < 7; ++r) {
    for (std::size_t i = 0; i < 16; ++i) {
      sched[r][i] = sched[r - 1][perm[i]];
    }
  }

  return sched;
}

inline constexpr auto MSG_SCHEDULE = make_msg_schedule();

[[gnu::always_inline]] inline void g(State& s, std::size_t a, std::size_t b, std::size_t c,
                                     std::size_t d, std::uint32_t mx, std::uint32_t my) noexcept {
  s[a] = s[a] + s[b] + mx;
  s[d] = std::rotr(s[d] ^ s[a], 16);
  s[c] = s[c] + s[d];
  s[b] = std::rotr(s[b] ^ s[c], 12);
  s[a] = s[a] + s[b] + my;
  s[d] = std::rotr(s[d] ^ s[a], 8);
  s[c] = s[c] + s[d];
  s[b] = std::rotr(s[b] ^ s[c], 7);
}

template <std::size_t Round>
[[gnu::always_inline]] inline void run_round(State& s, const BlockWords& m) noexcept {
  constexpr auto idx = MSG_SCHEDULE[Round];
  g(s, 0, 4, 8, 12, m[idx[0]], m[idx[1]]);
  g(s, 1, 5, 9, 13, m[idx[2]], m[idx[3]]);
  g(s, 2, 6, 10, 14, m[idx[4]], m[idx[5]]);
  g(s, 3, 7, 11, 15, m[idx[6]], m[idx[7]]);
  g(s, 0, 5, 10, 15, m[idx[8]], m[idx[9]]);
  g(s, 1, 6, 11, 12, m[idx[10]], m[idx[11]]);
  g(s, 2, 7, 8, 13, m[idx[12]], m[idx[13]]);
  g(s, 3, 4, 9, 14, m[idx[14]], m[idx[15]]);
}

template <std::size_t... R>
[[gnu::always_inline]] inline void run_rounds(State& s, const BlockWords& m,
                                              std::index_sequence<R...>) noexcept {
  (run_round<R>(s, m), ...);
}

[[nodiscard]] inline State compress(const Cv& cv, const BlockWords& m, std::uint64_t counter,
                                    std::uint32_t block_len, std::uint32_t flags) noexcept {
  State s = {
      cv[0],
      cv[1],
      cv[2],
      cv[3],
      cv[4],
      cv[5],
      cv[6],
      cv[7],
      BLAKE3_IV[0],
      BLAKE3_IV[1],
      BLAKE3_IV[2],
      BLAKE3_IV[3],
      static_cast<std::uint32_t>(counter),
      static_cast<std::uint32_t>(counter >> 32),
      block_len,
      flags,
  };

  run_rounds(s, m, std::make_index_sequence<7>{});

  for (std::size_t i = 0; i < 8; ++i) {
    s[i] ^= s[i + 8];
    s[i + 8] ^= cv[i];
  }

  return s;
}

[[nodiscard, gnu::always_inline]] inline Cv first8(const State& s) noexcept {
  return {s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]};
}

[[nodiscard]] inline BlockWords load_block_words(std::span<const std::byte> block) noexcept {
  std::array<std::byte, Blake3::BLOCK_BYTES> padded{};
  WipeGuard guard{padded};
  if (!block.empty()) {
    std::memcpy(padded.data(), block.data(), std::min(block.size(), Blake3::BLOCK_BYTES));
  }

  BlockWords m{};
  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le32(std::span{padded}.subspan(4 * i).template first<4>());
  }

  return m;
}

[[nodiscard]] inline BlockWords load_full_block_words(
    std::span<const std::byte, Blake3::BLOCK_BYTES> block) noexcept {
  BlockWords m{};
  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le32(block.subspan(4 * i).template first<4>());
  }

  return m;
}

[[nodiscard]] inline Cv load_key_words(Blake3::KeyView key) noexcept {
  Cv words{};
  for (std::size_t i = 0; i < 8; ++i) {
    words[i] = load_le32(key.subspan(4 * i).template first<4>());
  }

  return words;
}

struct Output {
  Cv input_cv{};
  BlockWords block_words{};
  std::uint64_t counter{0};
  std::uint32_t block_len{0};
  std::uint32_t flags{0};

  [[nodiscard]] Cv chaining_value() const noexcept {
    State s = compress(input_cv, block_words, counter, block_len, flags);
    WipeGuard guard{s};
    return first8(s);
  }

  void root_output_bytes(std::uint64_t seek, std::span<std::byte> out) const noexcept {
    std::uint64_t output_block_counter = seek / Blake3::BLOCK_BYTES;
    std::size_t offset_in_block = static_cast<std::size_t>(seek % Blake3::BLOCK_BYTES);

    while (!out.empty()) {
      State words =
          compress(input_cv, block_words, output_block_counter, block_len, flags | FLAG_ROOT);
      std::array<std::byte, Blake3::BLOCK_BYTES> block_bytes{};
      WipeGuard guard{words, block_bytes};
      for (std::size_t i = 0; i < 16; ++i) {
        store_le32(std::span{block_bytes}.subspan(4 * i).template first<4>(), words[i]);
      }

      std::size_t take = std::min(out.size(), Blake3::BLOCK_BYTES - offset_in_block);
      std::memcpy(out.data(), block_bytes.data() + offset_in_block, take);
      out = out.subspan(take);

      offset_in_block = 0;
      ++output_block_counter;
    }
  }
};

[[nodiscard]] inline Output parent_output(const Cv& left_cv, const Cv& right_cv,
                                          const Cv& key_words, std::uint8_t flags) noexcept {
  BlockWords m{};
  for (std::size_t i = 0; i < 8; ++i) {
    m[i] = left_cv[i];
    m[i + 8] = right_cv[i];
  }

  return Output{
      .input_cv = key_words,
      .block_words = m,
      .counter = 0,
      .block_len = Blake3::BLOCK_BYTES,
      .flags = static_cast<std::uint32_t>(flags | FLAG_PARENT),
  };
}

[[nodiscard]] inline Cv hash_full_chunk(std::span<const std::byte, Blake3::CHUNK_BYTES> chunk,
                                        const Cv& key_words, std::uint64_t chunk_counter,
                                        std::uint8_t flags) noexcept {
  Cv cv = key_words;
  constexpr std::size_t BLOCKS_PER_CHUNK = Blake3::CHUNK_BYTES / Blake3::BLOCK_BYTES;
  BlockWords m{};
  State s{};
  WipeGuard guard{m, s};

  for (std::size_t i = 0; i < BLOCKS_PER_CHUNK; ++i) {
    m = load_full_block_words(
        chunk.subspan(i * Blake3::BLOCK_BYTES).template first<Blake3::BLOCK_BYTES>());
    std::uint32_t block_flags = flags;
    if (i == 0) {
      block_flags |= FLAG_CHUNK_START;
    }

    if (i + 1 == BLOCKS_PER_CHUNK) {
      block_flags |= FLAG_CHUNK_END;
    }

    s = compress(cv, m, chunk_counter, Blake3::BLOCK_BYTES, block_flags);
    cv = first8(s);
  }

  return cv;
}

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
[[nodiscard]] std::array<Cv, 4> hash_4_chunks_sse(
    std::span<const std::byte, 4 * Blake3::CHUNK_BYTES> chunks, const Cv& key_words,
    std::uint64_t chunk_counter, std::uint8_t flags) noexcept;

[[nodiscard]] std::array<Cv, 8> hash_8_chunks_avx2(
    std::span<const std::byte, 8 * Blake3::CHUNK_BYTES> chunks, const Cv& key_words,
    std::uint64_t chunk_counter, std::uint8_t flags) noexcept;
#endif
}  // namespace KLIB_NAMESPACE::crypto::detail::blake3
