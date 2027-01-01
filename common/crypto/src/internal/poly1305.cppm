module;

#include <macros/compiler.h>

module erebus.crypto:internal_poly1305;

import std;

namespace KLIB_NAMESPACE::crypto::detail::poly1305 {
inline constexpr std::uint64_t MASK44 = (1ul << 44) - 1;
inline constexpr std::uint64_t MASK42 = (1ul << 42) - 1;
inline constexpr std::uint64_t MASK26 = (1ul << 26) - 1;

[[gnu::always_inline]] inline void carry_donna(std::uint64_t& h0, std::uint64_t& h1,
                                               std::uint64_t& h2) noexcept {
  std::uint64_t c = h0 >> 44;
  h0 &= MASK44;
  h1 += c;
  c = h1 >> 44;
  h1 &= MASK44;
  h2 += c;
  c = h2 >> 42;
  h2 &= MASK42;
  h0 += c * 5;
  c = h0 >> 44;
  h0 &= MASK44;
  h1 += c;
}

[[gnu::always_inline]] inline void mul_donna(std::uint64_t& h0, std::uint64_t& h1,
                                             std::uint64_t& h2, std::uint64_t r0, std::uint64_t r1,
                                             std::uint64_t r2) noexcept {
  std::uint64_t s1 = r1 * 20;
  std::uint64_t s2 = r2 * 20;

  std::uint128_t d0 = static_cast<std::uint128_t>(h0) * r0 + static_cast<std::uint128_t>(h1) * s2 +
                      static_cast<std::uint128_t>(h2) * s1;
  std::uint128_t d1 = static_cast<std::uint128_t>(h0) * r1 + static_cast<std::uint128_t>(h1) * r0 +
                      static_cast<std::uint128_t>(h2) * s2;
  std::uint128_t d2 = static_cast<std::uint128_t>(h0) * r2 + static_cast<std::uint128_t>(h1) * r1 +
                      static_cast<std::uint128_t>(h2) * r0;

  std::uint64_t c = static_cast<std::uint64_t>(d0 >> 44);
  h0 = static_cast<std::uint64_t>(d0) & MASK44;
  d1 += c;
  c = static_cast<std::uint64_t>(d1 >> 44);
  h1 = static_cast<std::uint64_t>(d1) & MASK44;
  d2 += c;
  c = static_cast<std::uint64_t>(d2 >> 42);
  h2 = static_cast<std::uint64_t>(d2) & MASK42;

  h0 += c * 5;
  c = h0 >> 44;
  h0 &= MASK44;
  h1 += c;
}

[[nodiscard, gnu::always_inline]] inline std::array<std::uint32_t, 5> to_limbs26(
    std::uint64_t h0, std::uint64_t h1, std::uint64_t h2) noexcept {
  return {
      static_cast<std::uint32_t>(h0 & MASK26),
      static_cast<std::uint32_t>(((h0 >> 26) | (h1 << 18)) & MASK26),
      static_cast<std::uint32_t>((h1 >> 8) & MASK26),
      static_cast<std::uint32_t>(((h1 >> 34) | (h2 << 10)) & MASK26),
      static_cast<std::uint32_t>((h2 >> 16) & MASK26),
  };
}

#if defined(__SSE2__) && !defined(EREBUS_CRYPTO_SCALAR_ONLY)
void fold_4blocks_avx2(const std::array<std::array<std::uint32_t, 5>, 4>& rpow, std::uint64_t& h0,
                       std::uint64_t& h1, std::uint64_t& h2,
                       std::span<const std::byte>& data) noexcept;
#endif
}  // namespace KLIB_NAMESPACE::crypto::detail::poly1305
