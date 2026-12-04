#include "crypto/chacha20.hpp"

#include <algorithm>
#include <bit>

#include "crypto/bytes.hpp"

namespace kernel::crypto {
namespace {
chacha20::Nonce RNG_NONCE{};
}  // namespace

namespace chacha20 {
namespace {
using State = std::array<std::uint32_t, 16>;

// "expand 32-byte k" (RFC 8439 2.3)
inline constexpr std::array SIGMA = {
    0x61707865u,
    0x3320646eu,
    0x79622d32u,
    0x6b206574u,
};

[[gnu::always_inline]] void quarter_round(std::uint32_t& a, std::uint32_t& b, std::uint32_t& c,
                                          std::uint32_t& d) noexcept {
  a += b;
  d = std::rotl(d ^ a, 16);
  c += d;
  b = std::rotl(b ^ c, 12);
  a += b;
  d = std::rotl(d ^ a, 8);
  c += d;
  b = std::rotl(b ^ c, 7);
}

[[nodiscard]] State initial_state(KeyView key, std::uint32_t counter, NonceView nonce) noexcept {
  State s{};
  s[0] = SIGMA[0];
  s[1] = SIGMA[1];
  s[2] = SIGMA[2];
  s[3] = SIGMA[3];

  for (std::size_t i = 0; i < 8; ++i) {
    s[4 + i] = load_le32(key.subspan(4 * i).template first<4>());
  }

  s[12] = counter;
  for (std::size_t i = 0; i < 3; ++i) {
    s[13 + i] = load_le32(nonce.subspan(4 * i).template first<4>());
  }

  return s;
}

void next_block(State& input, std::span<std::byte, BLOCK_BYTES> out) noexcept {
  State x = input;
  for (int round = 0; round < 10; ++round) {
    // Column rounds
    quarter_round(x[0], x[4], x[8], x[12]);
    quarter_round(x[1], x[5], x[9], x[13]);
    quarter_round(x[2], x[6], x[10], x[14]);
    quarter_round(x[3], x[7], x[11], x[15]);

    // Diagonal rounds
    quarter_round(x[0], x[5], x[10], x[15]);
    quarter_round(x[1], x[6], x[11], x[12]);
    quarter_round(x[2], x[7], x[8], x[13]);
    quarter_round(x[3], x[4], x[9], x[14]);
  }

  for (std::size_t i = 0; i < 16; ++i) {
    store_le32(out.subspan(4 * i).template first<4>(), x[i] + input[i]);
  }

  ++input[12];
  secure_zero(x);
}

template <bool Xor>
void stream(KeyView key, std::uint32_t counter, NonceView nonce,
            std::span<std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  State state = initial_state(key, counter, nonce);
  std::array<std::byte, BLOCK_BYTES> block_bytes{};

  while (data.size() >= BLOCK_BYTES) {
    auto chunk = data.first<BLOCK_BYTES>();
    if constexpr (!Xor) {
      next_block(state, chunk);
    } else {
      next_block(state, block_bytes);
      for (std::size_t i = 0; i < BLOCK_BYTES; ++i) {
        chunk[i] ^= block_bytes[i];
      }
    }
    data = data.subspan(BLOCK_BYTES);
  }

  if (!data.empty()) {
    next_block(state, block_bytes);
    if constexpr (!Xor) {
      klib::memcpy(data.data(), block_bytes.data(), data.size());
    } else {
      for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] ^= block_bytes[i];
      }
    }
  }

  secure_zero(state);
  secure_zero(block_bytes);
}
}  // namespace

void block(KeyView key, std::uint32_t counter, NonceView nonce,
           std::span<std::byte, BLOCK_BYTES> out) noexcept {
  State state = initial_state(key, counter, nonce);
  next_block(state, out);
  secure_zero(state);
}

void keystream(KeyView key, std::uint32_t counter, NonceView nonce,
               std::span<std::byte> out) noexcept {
  stream<false>(key, counter, nonce, out);
}

void xor_stream(KeyView key, std::uint32_t counter, NonceView nonce,
                std::span<std::byte> data) noexcept {
  stream<true>(key, counter, nonce, data);
}
}  // namespace chacha20

ChaChaRng::ChaChaRng(chacha20::KeyView seed) noexcept { reseed(seed); }

ChaChaRng::ChaChaRng(ChaChaRng&& other) noexcept
    : m_key(other.m_key),
      m_buffer(other.m_buffer),
      m_available(other.m_available),
      m_seeded(other.m_seeded) {
  other.wipe();
}

ChaChaRng& ChaChaRng::operator=(ChaChaRng&& other) noexcept {
  if (this != &other) {
    wipe();
    m_key = other.m_key;
    m_buffer = other.m_buffer;
    m_available = other.m_available;
    m_seeded = other.m_seeded;
    other.wipe();
  }

  return *this;
}

void ChaChaRng::take_buffered(std::span<std::byte>& out) noexcept {
  const std::size_t n = std::min<std::size_t>(out.size(), m_available);
  if (n == 0) {
    return;
  }

  const auto taken = std::span{m_buffer}.subspan(m_buffer.size() - m_available, n);
  klib::memcpy(out.data(), taken.data(), n);
  secure_zero(taken);

  m_available -= static_cast<std::uint32_t>(n);
  out = out.subspan(n);
}

void ChaChaRng::reseed(chacha20::KeyView seed) noexcept {
  if (m_seeded) {
    // Mix new entropy into existing key so a low-entropy reseed cannot weaken state.
    for (std::size_t i = 0; i < chacha20::KEY_BYTES; ++i) {
      m_key[i] ^= seed[i];
    }
  } else {
    klib::memcpy(m_key.data(), seed.data(), chacha20::KEY_BYTES);
    m_seeded = true;
  }

  secure_zero(m_buffer);
  m_available = 0;
}

void ChaChaRng::fill(std::span<std::byte> out) noexcept {
  if (out.empty()) {
    return;
  }

  take_buffered(out);

  while (!out.empty()) {
    chacha20::Key key = m_key;
    std::array<std::byte, chacha20::BLOCK_BYTES> first{};
    chacha20::block(key, 0, RNG_NONCE, first);
    klib::memcpy(m_key.data(), first.data(), chacha20::KEY_BYTES);

    const auto output = std::span{first}.subspan<chacha20::KEY_BYTES>();
    if (out.size() <= output.size()) {
      klib::memcpy(out.data(), output.data(), out.size());

      m_available = static_cast<std::uint32_t>(output.size() - out.size());
      if (m_available != 0) {
        klib::memcpy(m_buffer.data() + (m_buffer.size() - m_available), output.data() + out.size(),
                     m_available);
      }

      out = {};
    } else {
      klib::memcpy(out.data(), output.data(), output.size());
      out = out.subspan(output.size());

      const std::size_t chunk = std::min(out.size(), MAX_BYTES_PER_KEY - output.size());
      chacha20::keystream(key, 1, RNG_NONCE, out.first(chunk));
      out = out.subspan(chunk);
    }

    secure_zero(first);
    secure_zero(key);
  }
}

void ChaChaRng::wipe() noexcept {
  secure_zero(m_key);
  secure_zero(m_buffer);
  m_available = 0;
  m_seeded = false;
}
}  // namespace kernel::crypto
