#include <cstddef>
#include <cstdint>
#include <limits>
#include <macros/ktest.hpp>
#include <string_view>

import std;
import erebus.cli;
import erebus.ktest;

namespace {
using namespace erebus::cli;

constexpr FlagSpec kSpecs[] = {
    {"verbose", 'v', FlagKind::Bool, "", "Enable verbose output"},
    {"list", 'l', FlagKind::Bool, "", "Long listing"},
    {"recursive", 'r', FlagKind::Bool, "", "Recurse into directories"},
    {"output", 'o', FlagKind::Value, "PATH", "Output path"},
    {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
};

static_assert(find_long(kSpecs, "dev") == &kSpecs[4]);
static_assert(find_long(kSpecs, "missing") == nullptr);
static_assert(find_short(kSpecs, 'r') == &kSpecs[2]);
static_assert(find_short(kSpecs, '\0') == nullptr);
static_assert(find_short(kSpecs, 'z') == nullptr);

static_assert(parse_u64("0").value() == 0);
static_assert(parse_u64("42").value() == 42);
static_assert(parse_u64("18446744073709551615").value() ==
              std::numeric_limits<std::uint64_t>::max());
static_assert(parse_u64("").error().kind == CliErrorKind::InvalidInteger);
static_assert(parse_u64("-1").error().kind == CliErrorKind::InvalidInteger);
static_assert(parse_u64("18446744073709551616").error().kind == CliErrorKind::Overflow);

static_assert(parse_size_bytes("4096").value() == 4096);
static_assert(parse_size_bytes("64KiB").value() == 64ul * 1024ul);
static_assert(parse_size_bytes("16M").value() == 16ul * 1024ul * 1024ul);
static_assert(parse_size_bytes("2GB").value() == 2ul * 1024ul * 1024ul * 1024ul);
static_assert(parse_size_bytes("1TiB").value() == 1024ul * 1024ul * 1024ul * 1024ul);
static_assert(parse_size_bytes("10X").error().kind == CliErrorKind::InvalidSize);
static_assert(parse_size_bytes("99999999999999999999T").error().kind == CliErrorKind::Overflow);

template <std::size_t N>
struct FixedSink {
  char buf[N]{};
  std::size_t len{0};

  constexpr void operator()(std::string_view s) noexcept {
    for (char ch : s) {
      if (len + 1 < N) {
        buf[len++] = ch;
      }
    }

    buf[len] = '\0';
  }

  [[nodiscard]] constexpr std::string_view view() const noexcept { return {buf, len}; }
};
}  // namespace

KTEST(Cli, parse_u64_valid_and_errors) {
  KEXPECT_EQ(parse_u64("0").value(), 0ul);
  KEXPECT_EQ(parse_u64("123456789").value(), 123456789ul);
  KEXPECT_EQ(parse_u64("18446744073709551615").value(), std::numeric_limits<std::uint64_t>::max());

  auto empty = parse_u64("");
  KREQUIRE(!empty.has_value());
  KEXPECT_EQ(empty.error().kind, CliErrorKind::InvalidInteger);

  auto neg = parse_u64("-5");
  KREQUIRE(!neg.has_value());
  KEXPECT_EQ(neg.error().kind, CliErrorKind::InvalidInteger);

  auto plus = parse_u64("+5");
  KREQUIRE(!plus.has_value());
  KEXPECT_EQ(plus.error().kind, CliErrorKind::InvalidInteger);

  auto alpha = parse_u64("12a");
  KREQUIRE(!alpha.has_value());
  KEXPECT_EQ(alpha.error().kind, CliErrorKind::InvalidInteger);

  auto ovf = parse_u64("18446744073709551616");
  KREQUIRE(!ovf.has_value());
  KEXPECT_EQ(ovf.error().kind, CliErrorKind::Overflow);
}

KTEST(Cli, parse_size_bytes_suffixes_and_overflow) {
  constexpr std::uint64_t kKiB = 1024ul;
  constexpr std::uint64_t kMiB = kKiB * 1024ul;
  constexpr std::uint64_t kGiB = kMiB * 1024ul;
  constexpr std::uint64_t kTiB = kGiB * 1024ul;

  KEXPECT_EQ(parse_size_bytes("0").value(), 0ul);
  KEXPECT_EQ(parse_size_bytes("512").value(), 512ul);
  KEXPECT_EQ(parse_size_bytes("512B").value(), 512ul);
  KEXPECT_EQ(parse_size_bytes("512b").value(), 512ul);
  KEXPECT_EQ(parse_size_bytes("4K").value(), 4ul * kKiB);
  KEXPECT_EQ(parse_size_bytes("4k").value(), 4ul * kKiB);
  KEXPECT_EQ(parse_size_bytes("4KB").value(), 4ul * kKiB);
  KEXPECT_EQ(parse_size_bytes("4KiB").value(), 4ul * kKiB);
  KEXPECT_EQ(parse_size_bytes("8M").value(), 8ul * kMiB);
  KEXPECT_EQ(parse_size_bytes("8m").value(), 8ul * kMiB);
  KEXPECT_EQ(parse_size_bytes("8MB").value(), 8ul * kMiB);
  KEXPECT_EQ(parse_size_bytes("8MiB").value(), 8ul * kMiB);
  KEXPECT_EQ(parse_size_bytes("2G").value(), 2ul * kGiB);
  KEXPECT_EQ(parse_size_bytes("2g").value(), 2ul * kGiB);
  KEXPECT_EQ(parse_size_bytes("2GB").value(), 2ul * kGiB);
  KEXPECT_EQ(parse_size_bytes("2GiB").value(), 2ul * kGiB);
  KEXPECT_EQ(parse_size_bytes("1T").value(), kTiB);
  KEXPECT_EQ(parse_size_bytes("1t").value(), kTiB);
  KEXPECT_EQ(parse_size_bytes("1TB").value(), kTiB);
  KEXPECT_EQ(parse_size_bytes("1TiB").value(), kTiB);

  KEXPECT_EQ(parse_size_bytes("").error().kind, CliErrorKind::InvalidSize);
  KEXPECT_EQ(parse_size_bytes("M").error().kind, CliErrorKind::InvalidSize);
  KEXPECT_EQ(parse_size_bytes("16P").error().kind, CliErrorKind::InvalidSize);
  KEXPECT_EQ(parse_size_bytes("16777216T").error().kind, CliErrorKind::Overflow);
  KEXPECT_EQ(parse_size_bytes("18446744073709551616M").error().kind, CliErrorKind::Overflow);
}

KTEST(Cli, parse_args_long_short_repeat_and_separator) {
  const char* argv[] = {
      "--verbose",    "-lr",      "--output=first.img",
      "-osecond.img", "--output", "",
      "--dev",        "dev0.img", "-d",
      "dev1.img",     "-",        "pos1",
      "--",           "--help",   "-x",
      "pos2",
  };

  bool verbose = false;
  bool list = false;
  bool recursive = false;
  std::size_t out_count = 0;
  std::string_view outs[3]{};
  std::size_t dev_count = 0;
  std::string_view devs[2]{};
  std::size_t pos_count = 0;
  std::string_view pos[5]{};

  auto res = parse_args(
      argv, kSpecs,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "verbose") {
          verbose = (val == "true");
        } else if (spec.long_name == "list") {
          list = (val == "true");
        } else if (spec.long_name == "recursive") {
          recursive = (val == "true");
        } else if (spec.long_name == "output" && out_count < 3) {
          outs[out_count++] = val;
        } else if (spec.long_name == "dev" && dev_count < 2) {
          devs[dev_count++] = val;
        }
      },
      [&](std::string_view val) noexcept {
        if (pos_count < 5) {
          pos[pos_count++] = val;
        }
      });

  KREQUIRE(res.has_value());
  KEXPECT(verbose);
  KEXPECT(list);
  KEXPECT(recursive);
  KREQUIRE(out_count == 3);
  KEXPECT(outs[0] == "first.img");
  KEXPECT(outs[1] == "second.img");
  KEXPECT(outs[2].empty());
  KREQUIRE(dev_count == 2);
  KEXPECT(devs[0] == "dev0.img");
  KEXPECT(devs[1] == "dev1.img");
  KREQUIRE(pos_count == 5);
  KEXPECT(pos[0] == "-");
  KEXPECT(pos[1] == "pos1");
  KEXPECT(pos[2] == "--help");
  KEXPECT(pos[3] == "-x");
  KEXPECT(pos[4] == "pos2");
}

KTEST(Cli, parse_args_errors_and_handler_propagation) {
  auto noop_flag = [](const FlagSpec&, std::string_view) noexcept {};
  auto noop_pos = [](std::string_view) noexcept {};

  {
    const char* argv[] = {"-h"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::Help);
  }

  {
    const char* argv[] = {"--help"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::Help);
  }

  {
    const char* argv[] = {"--bogus"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::UnknownOption);
    KEXPECT(r.error().token == "bogus");
  }

  {
    const char* argv[] = {"-z"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::UnknownOption);
    KEXPECT_EQ(r.error().short_flag, 'z');
  }

  {
    const char* argv[] = {"--output"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::MissingValue);
    KEXPECT(r.error().token == "output");
  }

  {
    const char* argv[] = {"-o"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::MissingValue);
    KEXPECT_EQ(r.error().short_flag, 'o');
  }

  {
    const char* argv[] = {"--verbose=1"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::UnexpectedValue);
    KEXPECT(r.error().token == "verbose");
  }

  {
    const char* argv[] = {"-lo"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::InvalidShortFlag);
    KEXPECT_EQ(r.error().short_flag, 'o');
  }

  {
    const char* argv[] = {"-lx"};
    auto r = parse_args(argv, kSpecs, noop_flag, noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::InvalidShortFlag);
    KEXPECT_EQ(r.error().short_flag, 'x');
  }

  {
    const char* argv[] = {"--output", "bad"};
    auto r = parse_args(
        argv, kSpecs,
        [](const FlagSpec&, std::string_view v) noexcept -> std::expected<void, CliError> {
          return std::unexpected(CliError{CliErrorKind::InvalidInteger, v, '\0'});
        },
        noop_pos);
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::InvalidInteger);
    KEXPECT(r.error().token == "bad");
  }

  {
    const char* argv[] = {"badpos"};
    auto r = parse_args(argv, kSpecs, noop_flag,
                        [](std::string_view v) noexcept -> std::expected<void, CliError> {
                          return std::unexpected(CliError{CliErrorKind::InvalidSize, v, '\0'});
                        });
    KREQUIRE(!r.has_value());
    KEXPECT_EQ(r.error().kind, CliErrorKind::InvalidSize);
    KEXPECT(r.error().token == "badpos");
  }
}

KTEST(Cli, format_error_and_help_zero_alloc) {
  auto check_err = [](CliError err, std::string_view expected) {
    FixedSink<128> sink{};
    format_error(err, sink);
    KEXPECT(sink.view() == expected);
  };

  check_err({CliErrorKind::Help, "", '\0'}, "");
  check_err({CliErrorKind::UnknownOption, "foo", '\0'}, "unknown option: --foo");
  check_err({CliErrorKind::UnknownOption, "", 'q'}, "unknown option: -q");
  check_err({CliErrorKind::MissingValue, "size", '\0'}, "option requires a value: --size");
  check_err({CliErrorKind::UnexpectedValue, "json", '\0'}, "option does not take a value: --json");
  check_err({CliErrorKind::InvalidShortFlag, "", 'x'}, "invalid short flag: -x");
  check_err({CliErrorKind::InvalidInteger, "abc", '\0'}, "invalid integer: abc");
  check_err({CliErrorKind::InvalidSize, "9Q", '\0'}, "invalid size: 9Q");
  check_err({CliErrorKind::Overflow, "999", '\0'}, "integer overflow: 999");

  FixedSink<512> help{};
  format_help("tool [options] <file>", "Sample summary.", kSpecs, help);
  KEXPECT(help.view().find("Sample summary.") != std::string_view::npos);
  KEXPECT(help.view().find("Usage: tool [options] <file>") != std::string_view::npos);
  KEXPECT(help.view().find("-o, --output PATH") != std::string_view::npos);
  KEXPECT(help.view().find("Additional pool device") != std::string_view::npos);
}
