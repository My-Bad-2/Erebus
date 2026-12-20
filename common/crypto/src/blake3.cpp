#include "crypto/blake3.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <utility>

#include "simd/simd.hpp"

namespace KLIB_NAMESPACE::crypto {
namespace {
constexpr std::uint8_t FLAG_CHUNK_START = 1u << 0;
constexpr std::uint8_t FLAG_CHUNK_END = 1u << 1;
constexpr std::uint8_t FLAG_PARENT = 1u << 2;
constexpr std::uint8_t FLAG_ROOT = 1u << 3;
constexpr std::uint8_t FLAG_KEYED_HASH = 1u << 4;
constexpr std::uint8_t FLAG_DERIVE_KEY_CONTEXT = 1u << 5;
constexpr std::uint8_t FLAG_DERIVE_KEY_MATERIAL = 1u << 6;

using Cv = std::array<std::uint32_t, 8>;
using BlockWords = std::array<std::uint32_t, 16>;
using State = std::array<std::uint32_t, 16>;

constexpr Cv BLAKE3_IV = {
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

constexpr auto MSG_SCHEDULE = make_msg_schedule();

[[gnu::always_inline]] void g(State& s, std::size_t a, std::size_t b, std::size_t c, std::size_t d,
                              std::uint32_t mx, std::uint32_t my) noexcept {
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
[[gnu::always_inline]] void run_round(State& s, const BlockWords& m) noexcept {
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

[[nodiscard]] State compress(const Cv& cv, const BlockWords& m, std::uint64_t counter,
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

  [&]<std::size_t... R>(std::index_sequence<R...>) noexcept {
    (run_round<R>(s, m), ...);
  }(std::make_index_sequence<7>{});

  for (std::size_t i = 0; i < 8; ++i) {
    s[i] ^= s[i + 8];
    s[i + 8] ^= cv[i];
  }

  return s;
}

[[nodiscard, gnu::always_inline]] Cv first8(const State& s) noexcept {
  return {s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]};
}

[[nodiscard]] BlockWords load_block_words(std::span<const std::byte> block) noexcept {
  std::array<std::byte, Blake3::BLOCK_BYTES> padded{};
  if (!block.empty()) {
    std::memcpy(padded.data(), block.data(), std::min(block.size(), Blake3::BLOCK_BYTES));
  }

  BlockWords m{};
  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le32(std::span{padded}.subspan(4 * i).template first<4>());
  }

  secure_zero(padded);
  return m;
}

[[nodiscard]] BlockWords load_full_block_words(
    std::span<const std::byte, Blake3::BLOCK_BYTES> block) noexcept {
  BlockWords m{};
  for (std::size_t i = 0; i < 16; ++i) {
    m[i] = load_le32(block.subspan(4 * i).template first<4>());
  }

  return m;
}

[[nodiscard]] Cv load_key_words(Blake3::KeyView key) noexcept {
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
    const Cv cv = first8(s);
    secure_zero(s);
    return cv;
  }

  void root_output_bytes(std::uint64_t seek, std::span<std::byte> out) const noexcept {
    std::uint64_t output_block_counter = seek / Blake3::BLOCK_BYTES;
    std::size_t offset_in_block = static_cast<std::size_t>(seek % Blake3::BLOCK_BYTES);

    while (!out.empty()) {
      State words =
          compress(input_cv, block_words, output_block_counter, block_len, flags | FLAG_ROOT);
      std::array<std::byte, Blake3::BLOCK_BYTES> block_bytes{};
      for (std::size_t i = 0; i < 16; ++i) {
        store_le32(std::span{block_bytes}.subspan(4 * i).template first<4>(), words[i]);
      }

      const std::size_t take = std::min(out.size(), Blake3::BLOCK_BYTES - offset_in_block);
      std::memcpy(out.data(), block_bytes.data() + offset_in_block, take);
      out = out.subspan(take);

      offset_in_block = 0;
      ++output_block_counter;
      secure_zero(words);
      secure_zero(block_bytes);
    }
  }
};

[[nodiscard]] Output parent_output(const Cv& left_cv, const Cv& right_cv, const Cv& key_words,
                                   std::uint8_t flags) noexcept {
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

[[nodiscard]] Cv hash_full_chunk(std::span<const std::byte, Blake3::CHUNK_BYTES> chunk,
                                 const Cv& key_words, std::uint64_t chunk_counter,
                                 std::uint8_t flags) noexcept {
  Cv cv = key_words;
  constexpr std::size_t BLOCKS_PER_CHUNK = Blake3::CHUNK_BYTES / Blake3::BLOCK_BYTES;
  BlockWords m{};
  State s{};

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

  secure_zero(m);
  secure_zero(s);
  return cv;
}

template <typename S>
[[gnu::always_inline]] void g_simd(std::array<typename S::Vec, 16>& s, std::size_t a, std::size_t b,
                                   std::size_t c, std::size_t d, typename S::Vec mx,
                                   typename S::Vec my) noexcept {
  s[a] = S::add_u32(S::add_u32(s[a], s[b]), mx);
  s[d] = S::template rotr_u32<16>(S::bit_xor(s[d], s[a]));
  s[c] = S::add_u32(s[c], s[d]);
  s[b] = S::template rotr_u32<12>(S::bit_xor(s[b], s[c]));
  s[a] = S::add_u32(S::add_u32(s[a], s[b]), my);
  s[d] = S::template rotr_u32<8>(S::bit_xor(s[d], s[a]));
  s[c] = S::add_u32(s[c], s[d]);
  s[b] = S::template rotr_u32<7>(S::bit_xor(s[b], s[c]));
}

template <typename S, std::size_t Round>
[[gnu::always_inline]] void run_round_simd(std::array<typename S::Vec, 16>& s,
                                           const std::array<typename S::Vec, 16>& m) noexcept {
  constexpr auto idx = MSG_SCHEDULE[Round];
  g_simd<S>(s, 0, 4, 8, 12, m[idx[0]], m[idx[1]]);
  g_simd<S>(s, 1, 5, 9, 13, m[idx[2]], m[idx[3]]);
  g_simd<S>(s, 2, 6, 10, 14, m[idx[4]], m[idx[5]]);
  g_simd<S>(s, 3, 7, 11, 15, m[idx[6]], m[idx[7]]);
  g_simd<S>(s, 0, 5, 10, 15, m[idx[8]], m[idx[9]]);
  g_simd<S>(s, 1, 6, 11, 12, m[idx[10]], m[idx[11]]);
  g_simd<S>(s, 2, 7, 8, 13, m[idx[12]], m[idx[13]]);
  g_simd<S>(s, 3, 4, 9, 14, m[idx[14]], m[idx[15]]);
}

// Hashes 4 contiguous 1 KiB chunks in parallel across the 4x32-bit lanes of SSE2/SSSE3.
[[nodiscard]] std::array<Cv, 4> hash_4_chunks(
    std::span<const std::byte, 4 * Blake3::CHUNK_BYTES> chunks, const Cv& key_words,
    std::uint64_t chunk_counter, std::uint8_t flags) noexcept {
  return simd::dispatch<16>(
      [&]<typename S>() noexcept -> std::array<Cv, 4> {
        using Vec = typename S::Vec;
        constexpr std::size_t BLOCKS_PER_CHUNK = Blake3::CHUNK_BYTES / Blake3::BLOCK_BYTES;

        std::array<Vec, 8> cv{};
        for (std::size_t i = 0; i < 8; ++i) {
          cv[i] = S::broadcast_u32(key_words[i]);
        }

        const Vec counter_lo = S::make_u32(static_cast<std::uint32_t>(chunk_counter + 0),
                                           static_cast<std::uint32_t>(chunk_counter + 1),
                                           static_cast<std::uint32_t>(chunk_counter + 2),
                                           static_cast<std::uint32_t>(chunk_counter + 3));
        const Vec counter_hi = S::make_u32(static_cast<std::uint32_t>((chunk_counter + 0) >> 32),
                                           static_cast<std::uint32_t>((chunk_counter + 1) >> 32),
                                           static_cast<std::uint32_t>((chunk_counter + 2) >> 32),
                                           static_cast<std::uint32_t>((chunk_counter + 3) >> 32));
        const Vec iv0 = S::broadcast_u32(BLAKE3_IV[0]);
        const Vec iv1 = S::broadcast_u32(BLAKE3_IV[1]);
        const Vec iv2 = S::broadcast_u32(BLAKE3_IV[2]);
        const Vec iv3 = S::broadcast_u32(BLAKE3_IV[3]);
        const Vec block_len_v = S::broadcast_u32(Blake3::BLOCK_BYTES);

        const std::byte* c0 = chunks.data() + 0 * Blake3::CHUNK_BYTES;
        const std::byte* c1 = chunks.data() + 1 * Blake3::CHUNK_BYTES;
        const std::byte* c2 = chunks.data() + 2 * Blake3::CHUNK_BYTES;
        const std::byte* c3 = chunks.data() + 3 * Blake3::CHUNK_BYTES;

        std::array<Vec, 16> m{};
        std::array<Vec, 16> v{};

        for (std::size_t b = 0; b < BLOCKS_PER_CHUNK; ++b) {
          const std::size_t off = b * Blake3::BLOCK_BYTES;
          for (std::size_t q = 0; q < 4; ++q) {
            const std::size_t woff = off + q * 16;
            Vec r0 = S::load(c0 + woff);
            Vec r1 = S::load(c1 + woff);
            Vec r2 = S::load(c2 + woff);
            Vec r3 = S::load(c3 + woff);
            S::transpose4x4_u32(r0, r1, r2, r3);
            m[q * 4 + 0] = r0;
            m[q * 4 + 1] = r1;
            m[q * 4 + 2] = r2;
            m[q * 4 + 3] = r3;
          }

          std::uint32_t block_flags = flags;
          if (b == 0) {
            block_flags |= FLAG_CHUNK_START;
          }
          if (b + 1 == BLOCKS_PER_CHUNK) {
            block_flags |= FLAG_CHUNK_END;
          }

          v[0] = cv[0];
          v[1] = cv[1];
          v[2] = cv[2];
          v[3] = cv[3];
          v[4] = cv[4];
          v[5] = cv[5];
          v[6] = cv[6];
          v[7] = cv[7];
          v[8] = iv0;
          v[9] = iv1;
          v[10] = iv2;
          v[11] = iv3;
          v[12] = counter_lo;
          v[13] = counter_hi;
          v[14] = block_len_v;
          v[15] = S::broadcast_u32(block_flags);

          [&]<std::size_t... R>(std::index_sequence<R...>) noexcept {
            (run_round_simd<S, R>(v, m), ...);
          }(std::make_index_sequence<7>{});

          for (std::size_t i = 0; i < 8; ++i) {
            cv[i] = S::bit_xor(v[i], v[i + 8]);
          }
        }

        S::transpose4x4_u32(cv[0], cv[1], cv[2], cv[3]);
        S::transpose4x4_u32(cv[4], cv[5], cv[6], cv[7]);

        std::array<Cv, 4> out{};
        for (std::size_t k = 0; k < 4; ++k) {
          S::store(out[k].data(), cv[k]);
          S::store(out[k].data() + 4, cv[4 + k]);
        }

        secure_zero(cv);
        secure_zero(m);
        secure_zero(v);
        return out;
      },
      [&]() noexcept -> std::array<Cv, 4> {
        std::array<Cv, 4> out{};
        for (std::size_t k = 0; k < 4; ++k) {
          out[k] = hash_full_chunk(
              chunks.subspan(k * Blake3::CHUNK_BYTES).template first<Blake3::CHUNK_BYTES>(),
              key_words, chunk_counter + k, flags);
        }
        return out;
      });
}

void hash_4kib_fast(std::span<std::byte> out,
                    std::span<const std::byte, 4 * Blake3::CHUNK_BYTES> in, const Cv& key_words,
                    std::uint8_t flags) noexcept {
  std::array<Cv, 4> cvs = hash_4_chunks(in, key_words, 0, flags);
  Cv left = parent_output(cvs[0], cvs[1], key_words, flags).chaining_value();
  Cv right = parent_output(cvs[2], cvs[3], key_words, flags).chaining_value();
  Output root = parent_output(left, right, key_words, flags);
  root.root_output_bytes(0, out);
  secure_zero(cvs);
  secure_zero(left);
  secure_zero(right);
  secure_zero(root);
}
}  // namespace

Blake3 Blake3::keyed(KeyView key) noexcept {
  Cv key_words = load_key_words(key);
  Blake3 state{key_words, FLAG_KEYED_HASH};
  secure_zero(key_words);
  return state;
}

Blake3 Blake3::derive_key(std::string_view context) noexcept {
  Blake3 ctx_hasher{IV, FLAG_DERIVE_KEY_CONTEXT};
  ctx_hasher.update(std::as_bytes(std::span{context.data(), context.size()}));

  Key ctx_key{};
  ctx_hasher.finalize(ctx_key);
  Cv key_words = load_key_words(ctx_key);
  secure_zero(ctx_key);

  Blake3 state{key_words, FLAG_DERIVE_KEY_MATERIAL};
  secure_zero(key_words);
  return state;
}

Blake3& Blake3::operator=(const Blake3& other) noexcept {
  if (this != &other) {
    wipe();
    m_chunk = other.m_chunk;
    m_key = other.m_key;
    m_cv_stack = other.m_cv_stack;
    m_cv_stack_len = other.m_cv_stack_len;
    m_flags = other.m_flags;
  }

  return *this;
}

Blake3::Blake3(Blake3&& other) noexcept
    : m_chunk(other.m_chunk),
      m_key(other.m_key),
      m_cv_stack(other.m_cv_stack),
      m_cv_stack_len(other.m_cv_stack_len),
      m_flags(other.m_flags) {
  other.wipe();
}

Blake3& Blake3::operator=(Blake3&& other) noexcept {
  if (this != &other) {
    wipe();
    m_chunk = other.m_chunk;
    m_key = other.m_key;
    m_cv_stack = other.m_cv_stack;
    m_cv_stack_len = other.m_cv_stack_len;
    m_flags = other.m_flags;
    other.wipe();
  }

  return *this;
}

void Blake3::push_cv(const Cv& cv) noexcept {
  assert(m_cv_stack_len < MAX_DEPTH);
  m_cv_stack[m_cv_stack_len++] = cv;
}

Blake3::Cv Blake3::pop_cv() noexcept {
  const Cv cv = m_cv_stack[--m_cv_stack_len];
  secure_zero(m_cv_stack[m_cv_stack_len]);
  return cv;
}

void Blake3::add_chunk_cv(Cv new_cv, std::uint64_t total_chunks) noexcept {
  while ((total_chunks & 1u) == 0u) {
    const Cv left_cv = pop_cv();
    Output parent = parent_output(left_cv, new_cv, m_key, m_flags);
    new_cv = parent.chaining_value();
    secure_zero(parent);
    total_chunks >>= 1;
  }

  push_cv(new_cv);
}

void Blake3::update(std::span<const std::byte> data) noexcept {
  while (!data.empty()) {
    if (m_chunk.len() == CHUNK_BYTES) {
      BlockWords m = load_full_block_words(m_chunk.buf);
      auto end_flags = static_cast<std::uint32_t>(
          m_chunk.flags | FLAG_CHUNK_END | (m_chunk.blocks_compressed == 0 ? FLAG_CHUNK_START : 0));
      State s = compress(m_chunk.cv, m, m_chunk.chunk_counter, BLOCK_BYTES, end_flags);
      Cv chunk_cv = first8(s);
      secure_zero(m);
      secure_zero(s);

      const std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
      add_chunk_cv(chunk_cv, total_chunks);
      m_chunk.reset(m_key, total_chunks, m_flags);
    }

    // Hash complete 1 KiB chunks directly from input, keeping the final chunk in m_chunk.
    if (m_chunk.len() == 0 && data.size() > CHUNK_BYTES) {
      constexpr std::size_t BATCH_BYTES = 4 * CHUNK_BYTES;
      while (data.size() > BATCH_BYTES) {
        std::array<Cv, 4> cvs =
            hash_4_chunks(data.first<BATCH_BYTES>(), m_key, m_chunk.chunk_counter, m_flags);
        for (std::size_t k = 0; k < 4; ++k) {
          const std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
          add_chunk_cv(cvs[k], total_chunks);
          m_chunk.chunk_counter = total_chunks;
        }
        secure_zero(cvs);
        data = data.subspan(BATCH_BYTES);
      }

      while (data.size() > CHUNK_BYTES) {
        Cv chunk_cv =
            hash_full_chunk(data.first<CHUNK_BYTES>(), m_key, m_chunk.chunk_counter, m_flags);
        std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
        add_chunk_cv(chunk_cv, total_chunks);
        m_chunk.chunk_counter = total_chunks;
        data = data.subspan(CHUNK_BYTES);
      }

      continue;
    }

    const std::size_t want = CHUNK_BYTES - m_chunk.len();
    const std::size_t take_chunk = std::min(want, data.size());
    std::span<const std::byte> piece = data.first(take_chunk);
    data = data.subspan(take_chunk);

    while (!piece.empty()) {
      if (m_chunk.buf_len == BLOCK_BYTES) {
        BlockWords m = load_full_block_words(m_chunk.buf);
        auto block_flags = static_cast<std::uint32_t>(
            m_chunk.flags | (m_chunk.blocks_compressed == 0 ? FLAG_CHUNK_START : 0));
        State s = compress(m_chunk.cv, m, m_chunk.chunk_counter, BLOCK_BYTES, block_flags);
        m_chunk.cv = first8(s);
        secure_zero(m);
        secure_zero(s);

        ++m_chunk.blocks_compressed;
        m_chunk.buf_len = 0;
      }

      // Compress full 64-byte blocks straight from `piece`, keeping the tail in m_chunk.buf.
      if (m_chunk.buf_len == 0 && piece.size() > BLOCK_BYTES) {
        BlockWords m{};
        State s{};
        while (piece.size() > BLOCK_BYTES) {
          m = load_full_block_words(piece.first<BLOCK_BYTES>());
          auto block_flags = static_cast<std::uint32_t>(
              m_chunk.flags | (m_chunk.blocks_compressed == 0 ? FLAG_CHUNK_START : 0));
          s = compress(m_chunk.cv, m, m_chunk.chunk_counter, BLOCK_BYTES, block_flags);
          m_chunk.cv = first8(s);
          ++m_chunk.blocks_compressed;
          piece = piece.subspan(BLOCK_BYTES);
        }
        secure_zero(m);
        secure_zero(s);
      }

      const std::size_t take_block =
          std::min<std::size_t>(BLOCK_BYTES - m_chunk.buf_len, piece.size());
      std::memcpy(m_chunk.buf.data() + m_chunk.buf_len, piece.data(), take_block);
      m_chunk.buf_len = static_cast<std::uint8_t>(m_chunk.buf_len + take_block);
      piece = piece.subspan(take_block);
    }
  }
}

void Blake3::finalize_seek(std::uint64_t seek, std::span<std::byte> out) noexcept {
  if (!out.empty()) {
    Output current{
        .input_cv = m_chunk.cv,
        .block_words = load_block_words(std::span{m_chunk.buf}.first(m_chunk.buf_len)),
        .counter = m_chunk.chunk_counter,
        .block_len = m_chunk.buf_len,
        .flags =
            static_cast<std::uint32_t>(m_chunk.flags | FLAG_CHUNK_END |
                                       (m_chunk.blocks_compressed == 0 ? FLAG_CHUNK_START : 0)),
    };

    std::uint8_t remaining = m_cv_stack_len;
    while (remaining > 0) {
      --remaining;
      const Cv right_cv = current.chaining_value();
      current = parent_output(m_cv_stack[remaining], right_cv, m_key, m_flags);
    }

    current.root_output_bytes(seek, out);
    secure_zero(current);
  }

  wipe();
}

void Blake3::wipe() noexcept {
  secure_zero(m_chunk.cv);
  secure_zero(m_chunk.buf);
  m_chunk.chunk_counter = 0;
  m_chunk.buf_len = 0;
  m_chunk.blocks_compressed = 0;
  m_chunk.flags = 0;

  secure_zero(m_key);
  secure_zero(m_cv_stack);
  m_cv_stack_len = 0;
  m_flags = 0;
}

void Blake3::hash(std::span<std::byte> out, std::span<const std::byte> in) noexcept {
  if (out.empty()) {
    return;
  }

  if (in.size() == 4 * CHUNK_BYTES) {
    hash_4kib_fast(out, in.first<4 * CHUNK_BYTES>(), IV, 0);
    return;
  }

  Blake3 state;
  state.update(in);
  state.finalize(out);
}

void Blake3::hash_keyed(std::span<std::byte> out, std::span<const std::byte> in,
                        KeyView key) noexcept {
  if (out.empty()) {
    return;
  }

  if (in.size() == 4 * CHUNK_BYTES) {
    Cv key_words = load_key_words(key);
    hash_4kib_fast(out, in.first<4 * CHUNK_BYTES>(), key_words, FLAG_KEYED_HASH);
    secure_zero(key_words);
    return;
  }

  Blake3 state = Blake3::keyed(key);
  state.update(in);
  state.finalize(out);
}

void Blake3::hash_derive_key(std::span<std::byte> out, std::string_view context,
                             std::span<const std::byte> material) noexcept {
  if (out.empty()) {
    return;
  }

  Blake3 state = Blake3::derive_key(context);
  state.update(material);
  state.finalize(out);
}
}  // namespace KLIB_NAMESPACE::crypto
