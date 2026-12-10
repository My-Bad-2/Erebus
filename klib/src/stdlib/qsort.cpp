#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "../include/string.hpp"
#include "stdlib.h"

namespace KLIB_NAMESPACE {
namespace {
using Compare = int (*)(const void*, const void*);
constexpr std::size_t kInsertionThreshold = 16;

template <typename T>
[[gnu::always_inline]] void swap_val(void* a, void* b) noexcept {
  const auto tmp = string::load<T>(a);
  string::store<T>(a, string::load<T>(b));
  string::store<T>(b, tmp);
}

template <std::size_t W>
[[gnu::always_inline]] void swap_simd_loop(char*& p1, char*& p2, std::size_t& size) noexcept {
  using S = string::Simd<W>;
  for (; size >= W; size -= W, p1 += W, p2 += W) {
    const auto t = S::load(p1);
    S::store(p1, S::load(p2));
    S::store(p2, t);
  }
}

template <std::size_t W>
[[gnu::always_inline]] void swap_simd(char*& p1, char*& p2, std::size_t& size) noexcept {
  swap_simd_loop<W>(p1, p2, size);

  if constexpr (string::isa::kCurrent.avx512) {
    if (size > 0) {
      using S = string::Simd<W>;
      const auto m = string::low_bits(static_cast<std::uint32_t>(size));
      const auto t1 = S::load_masked(p1, m);
      const auto t2 = S::load_masked(p2, m);
      S::store_masked(p1, t2, m);
      S::store_masked(p2, t1, m);
      size = 0;
    }
  } else if constexpr (W > 16) {
    swap_simd_loop<16>(p1, p2, size);
  }
}

[[gnu::always_inline]] void swap_bytes(void* a, void* b, std::size_t size) noexcept {
  if (a == b) {
    return;
  }

  auto* p1 = static_cast<char*>(a);
  auto* p2 = static_cast<char*>(b);

  if constexpr (string::isa::kTuning.vec_width >= 16) {
    swap_simd<string::isa::kTuning.vec_width>(p1, p2, size);
    if constexpr (string::isa::kCurrent.avx512) {
      return;
    }
  }

  for (; size >= 8; size -= 8, p1 += 8, p2 += 8) {
    swap_val<std::uint64_t>(p1, p2);
  }

  if (size >= 4) {
    swap_val<std::uint32_t>(p1, p2);
    size -= 4;
    p1 += 4;
    p2 += 4;
  }

  if (size >= 2) {
    swap_val<std::uint16_t>(p1, p2);
    size -= 2;
    p1 += 2;
    p2 += 2;
  }

  if (size == 1) {
    swap_val<std::uint8_t>(p1, p2);
  }
}

template <std::size_t FixedSize>
class Sorter {
  static constexpr bool kIsFixedScalar = (FixedSize == 4 || FixedSize == 8);
  using FixedElem = std::conditional_t<FixedSize == 8, std::uint64_t, std::uint32_t>;

  char* m_base;
  std::size_t m_dyn_size;
  Compare m_compare;

  [[nodiscard, gnu::always_inline]] std::size_t elem_size() const noexcept {
    return FixedSize != 0 ? FixedSize : m_dyn_size;
  }

  [[nodiscard, gnu::always_inline]] bool less_ptr(const void* a, const void* b) const noexcept {
    return m_compare(a, b) < 0;
  }

  [[gnu::always_inline]] void swap_ptr(void* a, void* b) const noexcept {
    if constexpr (kIsFixedScalar) {
      if (a != b) {
        swap_val<FixedElem>(a, b);
      }
    } else {
      swap_bytes(a, b, m_dyn_size);
    }
  }

  void sift_down(std::size_t root, std::size_t first, std::size_t end) const noexcept {
    const std::size_t sz = elem_size();
    char* const base = m_base + first * sz;
    while (true) {
      std::size_t child = 2 * root + 1;
      if (child >= end) {
        return;
      }

      if (child + 1 < end && less_ptr(base + child * sz, base + (child + 1) * sz)) {
        ++child;
      }

      if (!less_ptr(base + root * sz, base + child * sz)) {
        return;
      }

      swap_ptr(base + root * sz, base + child * sz);
      root = child;
    }
  }

  void heap_sort(std::size_t first, std::size_t count) const noexcept {
    for (std::size_t i = count / 2; i-- > 0;) {
      sift_down(i, first, count);
    }

    const std::size_t sz = elem_size();
    char* const base = m_base + first * sz;
    for (std::size_t end = count - 1; end > 0; --end) {
      swap_ptr(base, base + end * sz);
      sift_down(0, first, end);
    }
  }

  [[nodiscard]] std::size_t partition(std::size_t first, std::size_t count) const noexcept {
    const std::size_t sz = elem_size();
    char* const p_first = m_base + first * sz;
    char* const p_mid = m_base + (first + count / 2) * sz;
    char* const p_last = m_base + (first + count - 1) * sz;

    if (less_ptr(p_mid, p_first)) swap_ptr(p_mid, p_first);
    if (less_ptr(p_last, p_first)) swap_ptr(p_last, p_first);
    if (less_ptr(p_last, p_mid)) swap_ptr(p_last, p_mid);
    swap_ptr(p_mid, p_first);

    char* p_left = p_first + sz;
    char* p_right = p_last;
    while (true) {
      while (p_left <= p_right && less_ptr(p_left, p_first)) p_left += sz;
      while (p_left <= p_right && less_ptr(p_first, p_right)) p_right -= sz;
      if (p_left >= p_right) {
        break;
      }

      swap_ptr(p_left, p_right);
      p_left += sz;
      p_right -= sz;
    }

    swap_ptr(p_first, p_right);
    return static_cast<std::size_t>(p_right - m_base) / sz;
  }

 public:
  Sorter(void* base, std::size_t size, Compare compare) noexcept
      : m_base(static_cast<char*>(base)), m_dyn_size(size), m_compare(compare) {}

  void introsort(std::size_t first, std::size_t count, std::size_t depth_limit) const noexcept {
    while (count > kInsertionThreshold) {
      if (depth_limit-- == 0) [[unlikely]] {
        heap_sort(first, count);
        return;
      }

      const std::size_t pivot = partition(first, count);
      const std::size_t left_count = pivot - first;
      const std::size_t right_count = count - left_count - 1;

      if (left_count < right_count) {
        introsort(first, left_count, depth_limit);
        first = pivot + 1;
        count = right_count;
      } else {
        introsort(pivot + 1, right_count, depth_limit);
        count = left_count;
      }
    }
  }

  void insertion_sort(std::size_t count) const noexcept {
    const std::size_t sz = elem_size();
    if constexpr (kIsFixedScalar) {
      for (std::size_t i = 1; i < count; ++i) {
        char* const cur = m_base + i * FixedSize;
        if (!less_ptr(cur, cur - FixedSize)) {
          continue;
        }

        char* j = cur;
        const auto saved = string::load<FixedElem>(cur);
        do {
          string::store<FixedElem>(j, string::load<FixedElem>(j - FixedSize));
          j -= FixedSize;
        } while (j > m_base && less_ptr(&saved, j - FixedSize));

        string::store<FixedElem>(j, saved);
      }
    } else {
      for (std::size_t i = 1; i < count; ++i) {
        char* j = m_base + i * sz;
        while (j > m_base && less_ptr(j, j - sz)) {
          swap_bytes(j, j - sz, sz);
          j -= sz;
        }
      }
    }
  }
};

template <std::size_t FixedSize>
void run_sort(void* ptr, std::size_t count, std::size_t size, Compare compare,
              std::size_t depth) noexcept {
  const Sorter<FixedSize> sorter{ptr, size, compare};
  sorter.introsort(0, count, depth);
  sorter.insertion_sort(count);
}
}  // namespace

void qsort(void* ptr, std::size_t count, std::size_t size, Compare compare) noexcept {
  if (count < 2 || size == 0) {
    return;
  }

  const std::size_t depth = 2 * static_cast<std::size_t>(std::bit_width(count));
  if (size == 8) {
    run_sort<8>(ptr, count, 8, compare, depth);
  } else if (size == 4) {
    run_sort<4>(ptr, count, 4, compare, depth);
  } else {
    run_sort<0>(ptr, count, size, compare, depth);
  }
}
}  // namespace KLIB_NAMESPACE