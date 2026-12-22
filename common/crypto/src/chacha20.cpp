module;

#include <macros/compiler.h>

module erebus.crypto;

import std;
import erebus.libc;
import erebus.simd;

namespace KLIB_NAMESPACE::crypto {
namespace {
constexpr chacha20::Nonce RNG_NONCE{};
}  // namespace

namespace chacha20 {
namespace {
namespace simd = KLIB_NAMESPACE::simd;

// "expand 32-byte k" (RFC 8439 2.3)
inline constexpr std::array SIGMA = {
    0x61707865u,
    0x3320646eu,
    0x79622d32u,
    0x6b206574u,
};

template <typename S>
struct SimdBackend {
  using Vec = typename S::Vec;

  struct State {
    Vec r0;
    Vec r1;
    Vec r2;
    Vec r3;
  };

  [[gnu::always_inline]] static void quarter_round(Vec& a, Vec& b, Vec& c, Vec& d) noexcept {
    a = S::add_u32(a, b);
    d = S::template rotl_u32<16>(S::bit_xor(d, a));
    c = S::add_u32(c, d);
    b = S::template rotl_u32<12>(S::bit_xor(b, c));
    a = S::add_u32(a, b);
    d = S::template rotl_u32<8>(S::bit_xor(d, a));
    c = S::add_u32(c, d);
    b = S::template rotl_u32<7>(S::bit_xor(b, c));
  }

  [[nodiscard]] static State initial_state(KeyView key, std::uint32_t counter,
                                           NonceView nonce) noexcept {
    return State{
        .r0 = S::make_u32(SIGMA[0], SIGMA[1], SIGMA[2], SIGMA[3]),
        .r1 = S::load(key.data()),
        .r2 = S::load(key.data() + 16),
        .r3 = S::make_u32(counter, load_le32(nonce.subspan(0).template first<4>()),
                          load_le32(nonce.subspan(4).template first<4>()),
                          load_le32(nonce.subspan(8).template first<4>())),
    };
  }

  template <bool Xor>
  static void next_block(State& input, std::span<std::byte, BLOCK_BYTES> out) noexcept {
    State x = input;
    for (int round = 0; round < 10; ++round) {
      quarter_round(x.r0, x.r1, x.r2, x.r3);

      x.r1 = S::template rotate_lanes_u32<1>(x.r1);
      x.r2 = S::template rotate_lanes_u32<2>(x.r2);
      x.r3 = S::template rotate_lanes_u32<3>(x.r3);

      quarter_round(x.r0, x.r1, x.r2, x.r3);

      x.r1 = S::template rotate_lanes_u32<-1>(x.r1);
      x.r2 = S::template rotate_lanes_u32<-2>(x.r2);
      x.r3 = S::template rotate_lanes_u32<-3>(x.r3);
    }

    Vec o0 = S::add_u32(x.r0, input.r0);
    Vec o1 = S::add_u32(x.r1, input.r1);
    Vec o2 = S::add_u32(x.r2, input.r2);
    Vec o3 = S::add_u32(x.r3, input.r3);

    std::byte* dst = out.data();
    if constexpr (Xor) {
      S::xor_store(dst + 0, o0);
      S::xor_store(dst + 16, o1);
      S::xor_store(dst + 32, o2);
      S::xor_store(dst + 48, o3);
    } else {
      S::store(dst + 0, o0);
      S::store(dst + 16, o1);
      S::store(dst + 32, o2);
      S::store(dst + 48, o3);
    }

    // Wrap counter lane modulo 2^32 without carrying into nonce words.
    input.r3 = S::add_u32(input.r3, S::make_u32(1, 0, 0, 0));
    secure_zero(x);
  }

  static void hchacha_subkey(KeyView key, HNonceView nonce,
                             std::span<std::byte, KEY_BYTES> out) noexcept {
    State x{
        .r0 = S::make_u32(SIGMA[0], SIGMA[1], SIGMA[2], SIGMA[3]),
        .r1 = S::load(key.data()),
        .r2 = S::load(key.data() + 16),
        .r3 = S::load(nonce.data()),
    };

    for (int round = 0; round < 10; ++round) {
      quarter_round(x.r0, x.r1, x.r2, x.r3);

      x.r1 = S::template rotate_lanes_u32<1>(x.r1);
      x.r2 = S::template rotate_lanes_u32<2>(x.r2);
      x.r3 = S::template rotate_lanes_u32<3>(x.r3);

      quarter_round(x.r0, x.r1, x.r2, x.r3);

      x.r1 = S::template rotate_lanes_u32<-1>(x.r1);
      x.r2 = S::template rotate_lanes_u32<-2>(x.r2);
      x.r3 = S::template rotate_lanes_u32<-3>(x.r3);
    }

    S::store(out.data(), x.r0);
    S::store(out.data() + 16, x.r3);
    secure_zero(x);
  }
};

template <typename = void>
struct ScalarBackend {
  using State = std::array<std::uint32_t, 16>;

  [[gnu::always_inline]] static void quarter_round(std::uint32_t& a, std::uint32_t& b,
                                                   std::uint32_t& c, std::uint32_t& d) noexcept {
    a += b;
    d = std::rotl(d ^ a, 16);
    c += d;
    b = std::rotl(b ^ c, 12);
    a += b;
    d = std::rotl(d ^ a, 8);
    c += d;
    b = std::rotl(b ^ c, 7);
  }

  [[nodiscard]] static State initial_state(KeyView key, std::uint32_t counter,
                                           NonceView nonce) noexcept {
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

  template <bool Xor>
  static void next_block(State& input, std::span<std::byte, BLOCK_BYTES> out) noexcept {
    State x = input;
    for (int round = 0; round < 10; ++round) {
      quarter_round(x[0], x[4], x[8], x[12]);
      quarter_round(x[1], x[5], x[9], x[13]);
      quarter_round(x[2], x[6], x[10], x[14]);
      quarter_round(x[3], x[7], x[11], x[15]);

      quarter_round(x[0], x[5], x[10], x[15]);
      quarter_round(x[1], x[6], x[11], x[12]);
      quarter_round(x[2], x[7], x[8], x[13]);
      quarter_round(x[3], x[4], x[9], x[14]);
    }

    for (std::size_t i = 0; i < 16; ++i) {
      auto word_out = out.subspan(4 * i).template first<4>();
      std::uint32_t val = x[i] + input[i];
      if constexpr (Xor) {
        val ^= load_le32(word_out);
      }
      store_le32(word_out, val);
    }

    ++input[12];
    secure_zero(x);
  }

  static void hchacha_subkey(KeyView key, HNonceView nonce,
                             std::span<std::byte, KEY_BYTES> out) noexcept {
    State x{};
    x[0] = SIGMA[0];
    x[1] = SIGMA[1];
    x[2] = SIGMA[2];
    x[3] = SIGMA[3];

    for (std::size_t i = 0; i < 8; ++i) {
      x[4 + i] = load_le32(key.subspan(4 * i).template first<4>());
    }
    for (std::size_t i = 0; i < 4; ++i) {
      x[12 + i] = load_le32(nonce.subspan(4 * i).template first<4>());
    }

    for (int round = 0; round < 10; ++round) {
      quarter_round(x[0], x[4], x[8], x[12]);
      quarter_round(x[1], x[5], x[9], x[13]);
      quarter_round(x[2], x[6], x[10], x[14]);
      quarter_round(x[3], x[7], x[11], x[15]);

      quarter_round(x[0], x[5], x[10], x[15]);
      quarter_round(x[1], x[6], x[11], x[12]);
      quarter_round(x[2], x[7], x[8], x[13]);
      quarter_round(x[3], x[4], x[9], x[14]);
    }

    for (std::size_t i = 0; i < 4; ++i) {
      store_le32(out.subspan(4 * i).template first<4>(), x[i]);
      store_le32(out.subspan(16 + (4 * i)).template first<4>(), x[12 + i]);
    }

    secure_zero(x);
  }
};

template <typename Fn>
[[gnu::always_inline]] decltype(auto) with_backend(Fn&& fn) noexcept {
  return simd::dispatch<16>(
      [&]<typename S>() noexcept -> decltype(auto) {
        return std::forward<Fn>(fn).template operator()<SimdBackend<S>>();
      },
      [&]() noexcept -> decltype(auto) {
        return std::forward<Fn>(fn).template operator()<ScalarBackend<>>();
      });
}

template <bool Xor>
void stream(KeyView key, std::uint32_t counter, NonceView nonce,
            std::span<std::byte> data) noexcept {
  if (data.empty()) {
    return;
  }

  with_backend([&]<typename Backend>() noexcept {
    auto state = Backend::initial_state(key, counter, nonce);

    while (data.size() >= BLOCK_BYTES) {
      Backend::template next_block<Xor>(state, data.first<BLOCK_BYTES>());
      data = data.subspan(BLOCK_BYTES);
    }

    if (!data.empty()) {
      std::array<std::byte, BLOCK_BYTES> block_bytes{};
      Backend::template next_block<false>(state, block_bytes);
      if constexpr (!Xor) {
        std::memcpy(data.data(), block_bytes.data(), data.size());
      } else {
        for (std::size_t i = 0; i < data.size(); ++i) {
          data[i] ^= block_bytes[i];
        }
      }

      secure_zero(block_bytes);
    }

    secure_zero(state);
  });
}
}  // namespace

void block(KeyView key, std::uint32_t counter, NonceView nonce,
           std::span<std::byte, BLOCK_BYTES> out) noexcept {
  with_backend([&]<typename Backend>() noexcept {
    auto state = Backend::initial_state(key, counter, nonce);
    Backend::template next_block<false>(state, out);
    secure_zero(state);
  });
}

void keystream(KeyView key, std::uint32_t counter, NonceView nonce,
               std::span<std::byte> out) noexcept {
  stream<false>(key, counter, nonce, out);
}

void xor_stream(KeyView key, std::uint32_t counter, NonceView nonce,
                std::span<std::byte> data) noexcept {
  stream<true>(key, counter, nonce, data);
}

void hchacha20(KeyView key, HNonceView nonce, std::span<std::byte, KEY_BYTES> out) noexcept {
  with_backend([&]<typename Backend>() noexcept { Backend::hchacha_subkey(key, nonce, out); });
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
  std::size_t n = std::min<std::size_t>(out.size(), m_available);
  if (n == 0) {
    return;
  }

  auto taken = std::span{m_buffer}.subspan(m_buffer.size() - m_available, n);
  std::memcpy(out.data(), taken.data(), n);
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
    std::memcpy(m_key.data(), seed.data(), chacha20::KEY_BYTES);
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
    std::memcpy(m_key.data(), first.data(), chacha20::KEY_BYTES);

    auto output = std::span{first}.subspan<chacha20::KEY_BYTES>();
    if (out.size() <= output.size()) {
      std::memcpy(out.data(), output.data(), out.size());

      m_available = static_cast<std::uint32_t>(output.size() - out.size());
      if (m_available != 0) {
        std::memcpy(m_buffer.data() + (m_buffer.size() - m_available), output.data() + out.size(),
                    m_available);
      }

      out = {};
    } else {
      std::memcpy(out.data(), output.data(), output.size());
      out = out.subspan(output.size());

      std::size_t chunk = std::min(out.size(), MAX_BYTES_PER_KEY - output.size());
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
}  // namespace KLIB_NAMESPACE::crypto
