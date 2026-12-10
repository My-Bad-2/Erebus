#include <cstddef>
#include <cstdint>

#include "../include/string.hpp"
#include "string.h"

namespace KLIB_NAMESPACE {
namespace {
[[nodiscard, gnu::always_inline]] bool match_at(const char* p, const char* needle,
                                                std::size_t needle_len) noexcept {
  for (std::size_t i = 1; i < needle_len; ++i) {
    if (p[i] != needle[i]) {
      return false;
    }
  }

  return true;
}

template <std::size_t W>
[[nodiscard]] char* strstr_simd(const char* haystack, const char* needle,
                                std::size_t needle_len) noexcept {
  using S = string::Simd<W>;

  const auto first_byte = static_cast<std::uint8_t>(needle[0]);
  const auto last_byte = static_cast<std::uint8_t>(needle[needle_len - 1]);
  const auto first_vec = S::broadcast(first_byte);
  const auto last_vec = S::broadcast(last_byte);
  const std::size_t span_bytes = needle_len - 1 + W;

  auto p = reinterpret_cast<std::uintptr_t>(haystack);

  while (true) {
    while ((p & 4095) + span_bytes <= 4096) {
      const auto v_first = S::load(reinterpret_cast<const void*>(p));
      const auto v_last = S::load(reinterpret_cast<const void*>(p + needle_len - 1));
      const auto nul = S::zero_mask(v_first);
      auto cand = S::eq_mask(v_first, first_vec) & S::eq_mask(v_last, last_vec);

      if (nul != 0) {
        cand &= (nul - 1);
      }

      while (cand != 0) {
        const std::size_t pos = string::first_set_bit(cand);
        if (needle_len == 2 ||
            memcmp(reinterpret_cast<const void*>(p + pos + 1), needle + 1, needle_len - 2) == 0) {
          return reinterpret_cast<char*>(p + pos);
        }

        cand = string::clear_lowest_bit(cand);
      }

      if (nul != 0) {
        return nullptr;
      }

      p += W;
    }

    do {
      const auto* cur = reinterpret_cast<const char*>(p);
      if (*cur == '\0') {
        return nullptr;
      }

      if (*cur == needle[0] && match_at(cur, needle, needle_len)) {
        return const_cast<char*>(cur);
      }

      ++p;
    } while ((p & 4095) + span_bytes > 4096);
  }
}

[[nodiscard]] char* strstr_scalar(const char* haystack, const char* needle,
                                  std::size_t needle_len) noexcept {
  const auto first_char = static_cast<unsigned char>(needle[0]);
  const char* current = haystack;

  while ((current = strchr(current, first_char)) != nullptr) {
    std::size_t i = 1;
    while (i < needle_len && current[i] == needle[i]) {
      ++i;
    }

    if (i == needle_len) {
      return const_cast<char*>(current);
    }

    if (current[i] == '\0') {
      return nullptr;
    }

    ++current;
  }

  return nullptr;
}
}  // namespace

char* strpbrk(const char* dest, const char* src) noexcept {
  if (src[0] == '\0') [[unlikely]] {
    return nullptr;
  }

  if (src[1] == '\0') {
    return strchr(dest, static_cast<unsigned char>(src[0]));
  }

  const std::size_t span = strcspn(dest, src);
  return dest[span] != '\0' ? const_cast<char*>(dest + span) : nullptr;
}

char* strstr(const char* haystack, const char* needle) noexcept {
  if (needle[0] == '\0') [[unlikely]] {
    return const_cast<char*>(haystack);
  }

  if (needle[1] == '\0') {
    return strchr(haystack, static_cast<unsigned char>(needle[0]));
  }

  const std::size_t needle_len = strlen(needle);
  constexpr std::size_t kW = string::isa::kTuning.vec_width;

  if constexpr (kW >= 16) {
    if (needle_len + kW <= 4096u) {
      return strstr_simd<kW>(haystack, needle, needle_len);
    }
  }

  return strstr_scalar(haystack, needle, needle_len);
}
}  // namespace KLIB_NAMESPACE