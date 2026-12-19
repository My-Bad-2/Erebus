#pragma once

#include <atomic>
#include <cstdint>
#include <time/chrono.hpp>

#include "hal/hal.hpp"
#include "hal/io.hpp"
#include "hal/timer/calibration.hpp"
#include "patch/static_call.hpp"

namespace kernel::drivers {
namespace detail {
struct ClockOps;
}

DECLARE_STATIC_CALL(std::uint64_t, clock_raw_ticks);
struct FrequencyScaler {
  std::uint64_t freq_hz{0};
  std::uint64_t ns_to_ticks_mult{0};  // (freq_hz << 32) / 1e9
  std::uint64_t ticks_to_ns_mult{0};  // (1e9 << 32) / freq_hz

  constexpr FrequencyScaler() noexcept = default;
  constexpr explicit FrequencyScaler(std::uint64_t hz) noexcept : freq_hz(hz) {
    constexpr __uint128_t NS_PER_SEC = 1'000'000'000;
    ns_to_ticks_mult = static_cast<std::uint64_t>(
        ((static_cast<__uint128_t>(hz) << 32) + NS_PER_SEC / 2) / NS_PER_SEC);
    ticks_to_ns_mult = hz != 0 ? static_cast<std::uint64_t>(((NS_PER_SEC << 32) + hz / 2) / hz) : 0;
  }

  [[nodiscard]] constexpr std::uint64_t ns_to_ticks(std::uint64_t ns) const noexcept {
    return static_cast<std::uint64_t>((static_cast<__uint128_t>(ns) * ns_to_ticks_mult) >> 32);
  }

  [[nodiscard]] constexpr std::uint64_t ticks_to_ns(std::uint64_t ticks) const noexcept {
    return static_cast<std::uint64_t>((static_cast<__uint128_t>(ticks) * ticks_to_ns_mult) >> 32);
  }
};

enum class ClockBackend : std::uint8_t {
  InvariantTsc,  // RDTSC, at a constant rate on every CPU.
  Hpet,          // HPET main counter.
  AcpiPmTimer,   // ACPI PM timer: slow to read, and only 24 bits wide on older chipsets.
  None,          // Nothing usable was found; time does not advance.
};

class SystemClock {
  friend struct detail::ClockOps;

  static inline auto s_backend{ClockBackend::InvariantTsc};
  static inline auto s_calib_src{hw::timer::Source::None};
  static inline FrequencyScaler s_scaler{};
  static inline std::uint64_t s_boot_ticks{0};
  static inline std::uint64_t s_cached_apic_bus_hz{0};

  static inline hw::MmioResource s_hpet{};
  static inline std::uint64_t s_hpet_mask{~0ull};
  static inline bool s_hpet_64bit{true};
  static inline hw::PmioResource s_pm_timer{};
  static inline std::uint64_t s_pm_timer_mask{0};

  static inline std::uint64_t s_backend_mask{~0ull};
  static inline std::atomic<std::uint64_t> s_widened{0};

  [[nodiscard]] static std::uint64_t initialize_hpet() noexcept;
  [[nodiscard]] static bool initialize_pm_timer() noexcept;
  [[nodiscard]] static std::uint64_t read_hpet() noexcept;
  [[nodiscard]] static std::uint64_t read_pm_timer() noexcept;
  [[nodiscard]] static std::uint64_t widen(std::uint64_t raw) noexcept;
  static void use_backend(ClockBackend backend, std::uint64_t hz, hw::timer::Source source,
                          std::uint64_t mask) noexcept;

 public:
  [[nodiscard]] static ClockBackend backend() noexcept { return s_backend; }
  [[nodiscard]] static hw::timer::Source source() noexcept { return s_calib_src; }
  [[nodiscard]] static const FrequencyScaler& scaler() noexcept { return s_scaler; }

  [[nodiscard, gnu::always_inline]] static std::uint64_t raw_ticks() noexcept {
    return clock_raw_ticks();
  }

  [[nodiscard]] static std::uint64_t raw_to_ns(std::uint64_t ticks) noexcept {
    // A CPU whose TSC trails the BSP's by a few ticks must not see time before boot.
    const auto elapsed = static_cast<std::int64_t>(ticks - s_boot_ticks);
    return s_scaler.ticks_to_ns(elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0);
  }

  [[nodiscard]] static klib::TimePoint now() noexcept {
    return klib::TimePoint{raw_to_ns(raw_ticks())};
  }

  [[nodiscard, gnu::always_inline]] static std::uint64_t cached_apic_bus_hz() noexcept {
    return s_cached_apic_bus_hz;
  }

  static void spin_wait(klib::Duration d) noexcept {
    if (d.to_ns() <= 0 || s_scaler.freq_hz == 0) {
      return;
    }

    const std::uint64_t delta = s_scaler.ns_to_ticks(static_cast<std::uint64_t>(d.to_ns()));
    const std::uint64_t start = raw_ticks();
    while (raw_ticks() - start < delta) {
      hw::cpu_relax();
    }
  }

  static void initialize() noexcept;
  static void patch_static_calls() noexcept;
};
}  // namespace kernel::drivers