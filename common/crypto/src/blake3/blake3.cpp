module;

#include <macros/compiler.h>

#include <cassert>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;
import :bytes;
import :internal_wipe;
import :internal_blake3;

namespace KLIB_NAMESPACE::crypto {
namespace {
namespace simd = KLIB_NAMESPACE::simd;
namespace b3 = detail::blake3;

[[nodiscard]] std::array<b3::Cv, 4> hash_4_chunks(
    std::span<const std::byte, 4 * Blake3::CHUNK_BYTES> chunks, const b3::Cv& key_words,
    std::uint64_t chunk_counter, std::uint8_t flags) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime(simd::isa::FeatureBit::Sse2)) {
    return b3::hash_4_chunks_sse(chunks, key_words, chunk_counter, flags);
  }
#endif

  std::array<b3::Cv, 4> out{};
  for (std::size_t k = 0; k < 4; ++k) {
    out[k] = b3::hash_full_chunk(
        chunks.subspan(k * Blake3::CHUNK_BYTES).template first<Blake3::CHUNK_BYTES>(), key_words,
        chunk_counter + k, flags);
  }

  return out;
}

[[nodiscard]] std::array<b3::Cv, 8> hash_8_chunks(
    std::span<const std::byte, 8 * Blake3::CHUNK_BYTES> chunks, const b3::Cv& key_words,
    std::uint64_t chunk_counter, std::uint8_t flags) noexcept {
#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
  if (simd::isa::has_runtime(simd::isa::FeatureBit::Avx2)) {
    return b3::hash_8_chunks_avx2(chunks, key_words, chunk_counter, flags);
  }
#endif

  std::array<b3::Cv, 8> out{};
  auto lo = hash_4_chunks(chunks.first<4 * Blake3::CHUNK_BYTES>(), key_words, chunk_counter, flags);
  auto hi =
      hash_4_chunks(chunks.last<4 * Blake3::CHUNK_BYTES>(), key_words, chunk_counter + 4, flags);
  for (std::size_t k = 0; k < 4; ++k) {
    out[k] = lo[k];
    out[k + 4] = hi[k];
  }

  return out;
}

void hash_8kib_fast(std::span<std::byte> out,
                    std::span<const std::byte, 8 * Blake3::CHUNK_BYTES> in, const b3::Cv& key_words,
                    std::uint8_t flags) noexcept {
  std::array<b3::Cv, 8> cvs = hash_8_chunks(in, key_words, 0, flags);
  b3::Cv p0 = b3::parent_output(cvs[0], cvs[1], key_words, flags).chaining_value();
  b3::Cv p1 = b3::parent_output(cvs[2], cvs[3], key_words, flags).chaining_value();
  b3::Cv p2 = b3::parent_output(cvs[4], cvs[5], key_words, flags).chaining_value();
  b3::Cv p3 = b3::parent_output(cvs[6], cvs[7], key_words, flags).chaining_value();
  b3::Cv left = b3::parent_output(p0, p1, key_words, flags).chaining_value();
  b3::Cv right = b3::parent_output(p2, p3, key_words, flags).chaining_value();
  b3::Output root = b3::parent_output(left, right, key_words, flags);
  detail::WipeGuard guard{cvs, p0, p1, p2, p3, left, right, root};
  root.root_output_bytes(0, out);
}

void hash_4kib_fast(std::span<std::byte> out,
                    std::span<const std::byte, 4 * Blake3::CHUNK_BYTES> in, const b3::Cv& key_words,
                    std::uint8_t flags) noexcept {
  std::array<b3::Cv, 4> cvs = hash_4_chunks(in, key_words, 0, flags);
  b3::Cv left = b3::parent_output(cvs[0], cvs[1], key_words, flags).chaining_value();
  b3::Cv right = b3::parent_output(cvs[2], cvs[3], key_words, flags).chaining_value();
  b3::Output root = b3::parent_output(left, right, key_words, flags);
  detail::WipeGuard guard{cvs, left, right, root};
  root.root_output_bytes(0, out);
}
}  // namespace

Blake3 Blake3::keyed(KeyView key) noexcept {
  Cv key_words = b3::load_key_words(key);
  detail::WipeGuard guard{key_words};
  return Blake3{key_words, b3::FLAG_KEYED_HASH};
}

Blake3 Blake3::derive_key(std::string_view context) noexcept {
  Blake3 ctx_hasher{IV, b3::FLAG_DERIVE_KEY_CONTEXT};
  ctx_hasher.update(std::as_bytes(std::span{context.data(), context.size()}));

  Key ctx_key{};
  ctx_hasher.finalize(ctx_key);
  Cv key_words = b3::load_key_words(ctx_key);
  detail::WipeGuard guard{ctx_key, key_words};
  return Blake3{key_words, b3::FLAG_DERIVE_KEY_MATERIAL};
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
  Cv cv = m_cv_stack[--m_cv_stack_len];
  secure_zero(m_cv_stack[m_cv_stack_len]);
  return cv;
}

void Blake3::add_chunk_cv(Cv new_cv, std::uint64_t total_chunks) noexcept {
  while ((total_chunks & 1u) == 0u) {
    Cv left_cv = pop_cv();
    b3::Output parent = b3::parent_output(left_cv, new_cv, m_key, m_flags);
    new_cv = parent.chaining_value();
    secure_zero(left_cv);
    secure_zero(parent);
    total_chunks >>= 1;
  }

  push_cv(new_cv);
}

void Blake3::update(std::span<const std::byte> data) noexcept {
  while (!data.empty()) {
    if (m_chunk.len() == CHUNK_BYTES) {
      b3::BlockWords m = b3::load_full_block_words(m_chunk.buf);
      auto end_flags =
          static_cast<std::uint32_t>(m_chunk.flags | b3::FLAG_CHUNK_END |
                                     (m_chunk.blocks_compressed == 0 ? b3::FLAG_CHUNK_START : 0));
      b3::State s = b3::compress(m_chunk.cv, m, m_chunk.chunk_counter, BLOCK_BYTES, end_flags);
      Cv chunk_cv = b3::first8(s);
      secure_zero(m);
      secure_zero(s);

      std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
      add_chunk_cv(chunk_cv, total_chunks);
      m_chunk.reset(m_key, total_chunks, m_flags);
    }

    // Hash complete 1 KiB chunks directly from input, keeping the final chunk in m_chunk.
    if (m_chunk.len() == 0 && data.size() > CHUNK_BYTES) {
      constexpr std::size_t BATCH8_BYTES = 8 * CHUNK_BYTES;
      while (data.size() > BATCH8_BYTES) {
        std::array<Cv, 8> cvs =
            hash_8_chunks(data.first<BATCH8_BYTES>(), m_key, m_chunk.chunk_counter, m_flags);
        for (std::size_t k = 0; k < 8; ++k) {
          std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
          add_chunk_cv(cvs[k], total_chunks);
          m_chunk.chunk_counter = total_chunks;
        }

        secure_zero(cvs);
        data = data.subspan(BATCH8_BYTES);
      }

      constexpr std::size_t BATCH_BYTES = 4 * CHUNK_BYTES;
      while (data.size() > BATCH_BYTES) {
        std::array<Cv, 4> cvs =
            hash_4_chunks(data.first<BATCH_BYTES>(), m_key, m_chunk.chunk_counter, m_flags);
        for (std::size_t k = 0; k < 4; ++k) {
          std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
          add_chunk_cv(cvs[k], total_chunks);
          m_chunk.chunk_counter = total_chunks;
        }

        secure_zero(cvs);
        data = data.subspan(BATCH_BYTES);
      }

      while (data.size() > CHUNK_BYTES) {
        Cv chunk_cv =
            b3::hash_full_chunk(data.first<CHUNK_BYTES>(), m_key, m_chunk.chunk_counter, m_flags);
        std::uint64_t total_chunks = m_chunk.chunk_counter + 1;
        add_chunk_cv(chunk_cv, total_chunks);
        m_chunk.chunk_counter = total_chunks;
        data = data.subspan(CHUNK_BYTES);
      }

      continue;
    }

    std::size_t want = CHUNK_BYTES - m_chunk.len();
    std::size_t take_chunk = std::min(want, data.size());
    std::span<const std::byte> piece = data.first(take_chunk);
    data = data.subspan(take_chunk);

    while (!piece.empty()) {
      if (m_chunk.buf_len == BLOCK_BYTES) {
        b3::BlockWords m = b3::load_full_block_words(m_chunk.buf);
        auto block_flags = static_cast<std::uint32_t>(
            m_chunk.flags | (m_chunk.blocks_compressed == 0 ? b3::FLAG_CHUNK_START : 0));
        b3::State s = b3::compress(m_chunk.cv, m, m_chunk.chunk_counter, BLOCK_BYTES, block_flags);
        m_chunk.cv = b3::first8(s);
        secure_zero(m);
        secure_zero(s);

        ++m_chunk.blocks_compressed;
        m_chunk.buf_len = 0;
      }

      // Compress full 64-byte blocks straight from `piece`, keeping the tail in m_chunk.buf.
      if (m_chunk.buf_len == 0 && piece.size() > BLOCK_BYTES) {
        b3::BlockWords m{};
        b3::State s{};
        detail::WipeGuard guard{m, s};
        while (piece.size() > BLOCK_BYTES) {
          m = b3::load_full_block_words(piece.first<BLOCK_BYTES>());
          auto block_flags = static_cast<std::uint32_t>(
              m_chunk.flags | (m_chunk.blocks_compressed == 0 ? b3::FLAG_CHUNK_START : 0));
          s = b3::compress(m_chunk.cv, m, m_chunk.chunk_counter, BLOCK_BYTES, block_flags);
          m_chunk.cv = b3::first8(s);
          ++m_chunk.blocks_compressed;
          piece = piece.subspan(BLOCK_BYTES);
        }
      }

      std::size_t take_block = std::min<std::size_t>(BLOCK_BYTES - m_chunk.buf_len, piece.size());
      std::memcpy(m_chunk.buf.data() + m_chunk.buf_len, piece.data(), take_block);
      m_chunk.buf_len = static_cast<std::uint8_t>(m_chunk.buf_len + take_block);
      piece = piece.subspan(take_block);
    }
  }
}

void Blake3::finalize_seek(std::uint64_t seek, std::span<std::byte> out) noexcept {
  if (!out.empty()) {
    b3::Output current{
        .input_cv = m_chunk.cv,
        .block_words = b3::load_block_words(std::span{m_chunk.buf}.first(m_chunk.buf_len)),
        .counter = m_chunk.chunk_counter,
        .block_len = m_chunk.buf_len,
        .flags =
            static_cast<std::uint32_t>(m_chunk.flags | b3::FLAG_CHUNK_END |
                                       (m_chunk.blocks_compressed == 0 ? b3::FLAG_CHUNK_START : 0)),
    };
    detail::WipeGuard guard{current};

    std::uint8_t remaining = m_cv_stack_len;
    while (remaining > 0) {
      --remaining;
      Cv right_cv = current.chaining_value();
      current = b3::parent_output(m_cv_stack[remaining], right_cv, m_key, m_flags);
      secure_zero(right_cv);
    }

    current.root_output_bytes(seek, out);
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

  if (in.size() == 8 * CHUNK_BYTES) {
    hash_8kib_fast(out, in.first<8 * CHUNK_BYTES>(), IV, 0);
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

  if (in.size() == 8 * CHUNK_BYTES) {
    Cv key_words = b3::load_key_words(key);
    detail::WipeGuard guard{key_words};
    hash_8kib_fast(out, in.first<8 * CHUNK_BYTES>(), key_words, b3::FLAG_KEYED_HASH);
    return;
  }

  if (in.size() == 4 * CHUNK_BYTES) {
    Cv key_words = b3::load_key_words(key);
    detail::WipeGuard guard{key_words};
    hash_4kib_fast(out, in.first<4 * CHUNK_BYTES>(), key_words, b3::FLAG_KEYED_HASH);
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
