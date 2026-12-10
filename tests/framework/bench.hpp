#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <type_traits>

#include "ktest.hpp"
#include "platform.hpp"

namespace ktest::bench {
[[nodiscard, gnu::always_inline]] inline std::uint64_t rdtsc_ordered() noexcept {
  std::uint32_t lo = 0;
  std::uint32_t hi = 0;
  asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
  return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

template <typename T>
[[gnu::always_inline]] inline void do_not_optimize(const T& value) noexcept {
  if constexpr (sizeof(T) <= sizeof(std::uint64_t) &&
                (std::is_integral_v<T> || std::is_pointer_v<T> || std::is_enum_v<T>)) {
    asm volatile("" : : "r"(value) : "memory");
  } else {
    asm volatile("" : : "m"(value) : "memory");
  }
}

[[gnu::always_inline]] inline void clobber_memory() noexcept { asm volatile("" : : : "memory"); }

template <typename Fn>
[[nodiscard]] std::uint64_t measure_cycles10(const std::uint32_t warmup, const std::uint32_t iters,
                                             Fn&& fn) noexcept {
  for (std::uint32_t i = 0; i < warmup; ++i) {
    fn();
  }

  constexpr std::size_t TRIALS = 5;
  std::array<std::uint64_t, TRIALS> samples{};
  for (std::size_t t = 0; t < TRIALS; ++t) {
    const std::uint64_t start = rdtsc_ordered();
    for (std::uint32_t i = 0; i < iters; ++i) {
      fn();
    }
    const std::uint64_t end = rdtsc_ordered();
    samples[t] = end >= start ? (end - start) : 0;
  }

  std::ranges::sort(samples);
  const std::uint64_t median = samples[TRIALS / 2];
  return (median * 10 + iters / 2) / iters;
}

template <typename Fn>
std::uint64_t report(const char* name, const std::uint32_t warmup, const std::uint32_t iters,
                     Fn&& fn) noexcept {
  const std::uint64_t cyc10 = measure_cycles10(warmup, iters, static_cast<Fn&&>(fn));
  detail::print("bench {:<40} {}.{} cyc/op ({} iters)\n", name, cyc10 / 10, cyc10 % 10, iters);
  return cyc10;
}
}  // namespace ktest::bench
