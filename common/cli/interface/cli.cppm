export module erebus.cli;

import std;

export namespace erebus::cli {
enum class CliErrorKind : std::uint8_t {
  Help = 0,
  UnknownOption,
  MissingValue,
  UnexpectedValue,
  InvalidShortFlag,
  InvalidInteger,
  InvalidSize,
  Overflow,
};

struct CliError {
  CliErrorKind kind{CliErrorKind::UnknownOption};
  std::string_view token{};
  char short_flag{'\0'};
};

enum class FlagKind : std::uint8_t {
  Bool,
  Value,
  RepeatValue,
};

struct FlagSpec {
  std::string_view long_name{};  // e.g. "dev" (without leading "--")
  char short_name{'\0'};         // e.g. 'd', or '\0' for none
  FlagKind kind{FlagKind::Bool};
  std::string_view value_hint{};  // e.g. "PATH", "SIZE"
  std::string_view help{};
};

[[nodiscard]] constexpr const FlagSpec* find_long(std::span<const FlagSpec> specs,
                                                  std::string_view name) noexcept {
  for (const auto& s : specs) {
    if (s.long_name == name) {
      return &s;
    }
  }

  return nullptr;
}

[[nodiscard]] constexpr const FlagSpec* find_short(std::span<const FlagSpec> specs,
                                                   char ch) noexcept {
  if (ch == '\0') {
    return nullptr;
  }

  for (const auto& s : specs) {
    if (s.short_name == ch) {
      return &s;
    }
  }

  return nullptr;
}

[[nodiscard]] constexpr std::expected<std::uint64_t, CliError> parse_u64(
    std::string_view s) noexcept {
  if (s.empty()) {
    return std::unexpected(CliError{CliErrorKind::InvalidInteger, s, '\0'});
  }

  std::uint64_t value = 0;
  constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
  for (char ch : s) {
    if (ch < '0' || ch > '9') {
      return std::unexpected(CliError{CliErrorKind::InvalidInteger, s, '\0'});
    }

    const auto digit = static_cast<std::uint64_t>(ch - '0');
    if (value > (kMax - digit) / 10u) {
      return std::unexpected(CliError{CliErrorKind::Overflow, s, '\0'});
    }

    value = value * 10u + digit;
  }

  return value;
}

[[nodiscard]] constexpr std::expected<std::uint64_t, CliError> parse_size_bytes(
    std::string_view s) noexcept {
  if (s.empty()) {
    return std::unexpected(CliError{CliErrorKind::InvalidSize, s, '\0'});
  }

  std::size_t digits_end = 0;
  while (digits_end < s.size() && s[digits_end] >= '0' && s[digits_end] <= '9') {
    ++digits_end;
  }

  if (digits_end == 0) {
    return std::unexpected(CliError{CliErrorKind::InvalidSize, s, '\0'});
  }

  auto num = parse_u64(s.substr(0, digits_end));
  if (!num) {
    return std::unexpected(num.error());
  }

  std::string_view suffix = s.substr(digits_end);
  std::uint64_t mult = 1;
  if (suffix.empty() || suffix == "B" || suffix == "b") {
    mult = 1;
  } else if (suffix == "K" || suffix == "k" || suffix == "KB" || suffix == "KiB") {
    mult = 1024ul;
  } else if (suffix == "M" || suffix == "m" || suffix == "MB" || suffix == "MiB") {
    mult = 1024ul * 1024ul;
  } else if (suffix == "G" || suffix == "g" || suffix == "GB" || suffix == "GiB") {
    mult = 1024ul * 1024ul * 1024ul;
  } else if (suffix == "T" || suffix == "t" || suffix == "TB" || suffix == "TiB") {
    mult = 1024ul * 1024ul * 1024ul * 1024ul;
  } else {
    return std::unexpected(CliError{CliErrorKind::InvalidSize, s, '\0'});
  }

  if (*num > std::numeric_limits<std::uint64_t>::max() / mult) {
    return std::unexpected(CliError{CliErrorKind::Overflow, s, '\0'});
  }

  return *num * mult;
}

template <typename Fn>
[[nodiscard]] constexpr std::expected<void, CliError> invoke_flag(Fn&& fn, const FlagSpec& spec,
                                                                  std::string_view value) noexcept {
  using R = std::invoke_result_t<Fn&, const FlagSpec&, std::string_view>;
  if constexpr (std::is_void_v<R>) {
    fn(spec, value);
    return {};
  } else {
    return fn(spec, value);
  }
}

template <typename Fn>
[[nodiscard]] constexpr std::expected<void, CliError> invoke_pos(Fn&& fn,
                                                                 std::string_view value) noexcept {
  using R = std::invoke_result_t<Fn&, std::string_view>;
  if constexpr (std::is_void_v<R>) {
    fn(value);
    return {};
  } else {
    return fn(value);
  }
}

// Zero-allocation table-driven argument parser supporting --flag, --opt val, --opt=val,
// short flags, bundled short booleans (-lr), attached short values (-lNAME), -- separator,
// and strict unknown-option rejection.
template <typename FlagHandler, typename PosHandler>
[[nodiscard]] constexpr std::expected<void, CliError> parse_args(std::span<const char* const> args,
                                                                 std::span<const FlagSpec> specs,
                                                                 FlagHandler&& on_flag,
                                                                 PosHandler&& on_pos) noexcept {
  bool positional_only = false;

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view tok{args[i]};
    if (positional_only) {
      if (auto r = invoke_pos(on_pos, tok); !r) {
        return r;
      }

      continue;
    }

    if (tok == "--") {
      positional_only = true;
      continue;
    }

    if (tok == "-h" || tok == "--help") {
      return std::unexpected(CliError{CliErrorKind::Help, tok, '\0'});
    }

    if (tok.starts_with("--")) {
      const std::string_view body = tok.substr(2);
      const std::size_t eq = body.find('=');
      const std::string_view name = eq == std::string_view::npos ? body : body.substr(0, eq);
      const FlagSpec* spec = find_long(specs, name);
      if (spec == nullptr) {
        return std::unexpected(CliError{CliErrorKind::UnknownOption, name, '\0'});
      }

      std::string_view value{"true"};
      if (spec->kind == FlagKind::Bool) {
        if (eq != std::string_view::npos) {
          return std::unexpected(CliError{CliErrorKind::UnexpectedValue, name, '\0'});
        }
      } else if (eq != std::string_view::npos) {
        value = body.substr(eq + 1);
      } else if (i + 1 < args.size()) {
        value = std::string_view{args[++i]};
      } else {
        return std::unexpected(CliError{CliErrorKind::MissingValue, name, '\0'});
      }

      if (auto r = invoke_flag(on_flag, *spec, value); !r) {
        return r;
      }

      continue;
    }

    if (tok.starts_with('-') && tok.size() > 1) {
      const char ch = tok[1];
      const FlagSpec* spec = find_short(specs, ch);
      if (spec == nullptr) {
        return std::unexpected(CliError{CliErrorKind::UnknownOption, {}, ch});
      }

      if (spec->kind == FlagKind::Bool) {
        for (std::size_t j = 1; j < tok.size(); ++j) {
          const FlagSpec* bs = find_short(specs, tok[j]);
          if (bs == nullptr || bs->kind != FlagKind::Bool) {
            return std::unexpected(CliError{CliErrorKind::InvalidShortFlag, {}, tok[j]});
          }

          if (auto r = invoke_flag(on_flag, *bs, "true"); !r) {
            return r;
          }
        }
      } else if (tok.size() > 2) {
        if (auto r = invoke_flag(on_flag, *spec, tok.substr(2)); !r) {
          return r;
        }
      } else if (i + 1 < args.size()) {
        if (auto r = invoke_flag(on_flag, *spec, std::string_view{args[++i]}); !r) {
          return r;
        }
      } else {
        return std::unexpected(CliError{CliErrorKind::MissingValue, {}, ch});
      }

      continue;
    }

    if (auto r = invoke_pos(on_pos, tok); !r) {
      return r;
    }
  }

  return {};
}

template <typename EmitFn>
constexpr void format_error(const CliError& err, EmitFn&& emit) noexcept {
  const auto emit_flag = [&]() noexcept {
    if (!err.token.empty()) {
      emit("--");
      emit(err.token);
    } else if (err.short_flag != '\0') {
      char buf[2]{'-', err.short_flag};
      emit(std::string_view{buf, 2});
    }
  };

  switch (err.kind) {
    case CliErrorKind::Help:
      break;
    case CliErrorKind::UnknownOption:
      emit("unknown option: ");
      emit_flag();
      break;
    case CliErrorKind::MissingValue:
      emit("option requires a value: ");
      emit_flag();
      break;
    case CliErrorKind::UnexpectedValue:
      emit("option does not take a value: ");
      emit_flag();
      break;
    case CliErrorKind::InvalidShortFlag:
      emit("invalid short flag: ");
      emit_flag();
      break;
    case CliErrorKind::InvalidInteger:
      emit("invalid integer: ");
      emit(err.token);
      break;
    case CliErrorKind::InvalidSize:
      emit("invalid size: ");
      emit(err.token);
      break;
    case CliErrorKind::Overflow:
      emit("integer overflow: ");
      emit(err.token);
      break;
  }
}

template <typename EmitFn>
constexpr void format_help(std::string_view usage, std::string_view summary,
                           std::span<const FlagSpec> specs, EmitFn&& emit) noexcept {
  if (!summary.empty()) {
    emit(summary);
    emit("\n\n");
  }

  emit("Usage: ");
  emit(usage);
  emit("\n");

  if (specs.empty()) {
    return;
  }

  emit("\nOptions:\n");
  constexpr std::string_view kSpaces = "                                ";
  for (const auto& s : specs) {
    std::size_t col = 2;
    emit("  ");
    if (s.short_name != '\0') {
      char buf[4]{'-', s.short_name, ',', ' '};
      emit(std::string_view{buf, 4});
      col += 4;
    } else {
      emit("    ");
      col += 4;
    }

    emit("--");
    emit(s.long_name);
    col += 2 + s.long_name.size();

    if (s.kind != FlagKind::Bool) {
      std::string_view hint = s.value_hint.empty() ? std::string_view{"VALUE"} : s.value_hint;
      emit(" ");
      emit(hint);
      col += 1 + hint.size();
    }

    if (col < 28) {
      emit(kSpaces.substr(0, 28 - col));
    } else {
      emit("  ");
    }

    emit(s.help);
    emit("\n");
  }
}
}  // namespace erebus::cli
