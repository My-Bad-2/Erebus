#include <macros/compiler.h>

#include <cstdint>
#include <cstring>
#include <macros/ktest.hpp>

import std;
import erebus.format;
import erebus.ktest;

KTEST(FixedPoint, uptime_formatting) {
  char buf[128] = {0};
  uint64_t uptime_ms = 12345;  // 12 seconds, 345 ms

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "Uptime: {}s", KLIB_NAMESPACE::fixed<1000>(uptime_ms));
  KEXPECT_STREQ(buf, "Uptime: 12.345s");

  std::memset(buf, 0, sizeof(buf));
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "Uptime: {:.2f}s",
                         KLIB_NAMESPACE::fixed<1000>(uptime_ms));
  KEXPECT_STREQ(buf, "Uptime: 12.35s");
}

KTEST(FixedPoint, carry_over_rounding_edge_case) {
  char buf[128] = {0};
  uint32_t val = 9999;

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{:.1f}", KLIB_NAMESPACE::fixed<100>(val));
  KEXPECT_STREQ(buf, "100.0");
}

KTEST(FixedPoint, hardware_voltage_math) {
  // Imagine an ADC returns a 12-bit integer where 4096 = 3.3 Volts.
  char buf[128] = {0};
  uint32_t adc_reading = 2048;  // Exactly half (1.65 Volts)

  // adc_reading * 3300 gives millivolts.
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "VCORE: {:.2f}V",
                         KLIB_NAMESPACE::fixed<4096>((adc_reading * 3300) / 1000));

  KEXPECT_STREQ(buf, "VCORE: 1.65V");
}

KTEST(FixedPoint, signed_values_and_width_padding) {
  char buf[128] = {0};
  int32_t temp = -456;

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "Temp: {:>5.1f}C", KLIB_NAMESPACE::fixed<100>(temp));
  KEXPECT_STREQ(buf, "Temp:  -4.6C");
}

KTEST(FixedPoint, most_negative_value) {
  char buf[64];
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{}",
                         KLIB_NAMESPACE::fixed<1000>(std::numeric_limits<std::int64_t>::min()));
  KEXPECT_STREQ(buf, "-9223372036854775.808");
}

KTEST(FixedPoint, large_scale_does_not_overflow) {
  // rem * 10^prec needs more than 64 bits here.
  char buf[64];
  constexpr std::uint64_t scale = 1'000'000'000'000'000'000ul;
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{:.18}",
                         KLIB_NAMESPACE::fixed<scale>(scale + scale / 4));
  KEXPECT_STREQ(buf, "1.250000000000000000");
}

KTEST(FixedPoint, zero_decimals_rounds) {
  char buf[64];
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{:.0}|{:.0}", KLIB_NAMESPACE::fixed<10>(14u),
                         KLIB_NAMESPACE::fixed<10>(15u));
  KEXPECT_STREQ(buf, "1|2");
}

KTEST(FixedPoint, tiny_negative_loses_its_sign) {
  char buf[64];
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{:.2}", KLIB_NAMESPACE::fixed<10000>(-1));
  KEXPECT_STREQ(buf, "0.00");
}

KTEST(FixedPoint, alignment_and_zero_padding) {
  char buf[64];
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "[{:^9.1}]", KLIB_NAMESPACE::fixed<10>(-25));
  KEXPECT_STREQ(buf, "[  -2.5   ]");

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "[{:<7.1}]", KLIB_NAMESPACE::fixed<10>(25));
  KEXPECT_STREQ(buf, "[2.5    ]");

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "[{:07.1}]", KLIB_NAMESPACE::fixed<10>(-25));
  KEXPECT_STREQ(buf, "[-0002.5]");
}

KTEST(FixedPoint, precision_above_18_and_scale_1e19) {
  char buf[64];
  constexpr std::uint64_t scale_19 = 10'000'000'000'000'000'000ull;
  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{}",
                         KLIB_NAMESPACE::fixed<scale_19>(scale_19 + 1234567890123456789ull));
  KEXPECT_STREQ(buf, "1.1234567890123456789");

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{:.20}", KLIB_NAMESPACE::fixed<3u>(1u));
  KEXPECT_STREQ(buf, "0.33333333333333333333");

  KLIB_NAMESPACE::kprint(buf, sizeof(buf), "{:.20}", KLIB_NAMESPACE::fixed<3u>(2u));
  KEXPECT_STREQ(buf, "0.66666666666666666667");
}
