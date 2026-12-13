#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <kformat.hpp>
#include <source_location>
#include <string_view>
#include <type_traits>
#include <utility>

#include "rt/runtime.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::rt::log {
enum class Level : std::uint8_t { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4, Fatal = 5 };
enum class Sink : std::uint8_t { Framebuffer = 0, Debug = 1 };

inline constexpr std::size_t MAX_TAG_LEN = 31;
inline constexpr std::size_t LINE_BUFFER_SIZE = 512;
inline constexpr std::uint64_t DEFAULT_RETRY_INTERVAL_NS = 500'000'000ull;

namespace detail {
inline constexpr int FILE_WIDTH = 14;
inline constexpr int LINE_WIDTH = 4;
inline constexpr int ORIGIN_WIDTH = FILE_WIDTH + 1 + LINE_WIDTH;

struct LogStyle {
  ulib::color::fg f;
  ulib::color::bg b;
  ulib::color::style s;
};

[[nodiscard]] constexpr LogStyle get_level_style(const Level lvl) noexcept {
  using namespace ulib;

  switch (lvl) {
    case Level::Trace:
      return {.f = color::fg::white, .b = color::bg::reset, .s = color::style::dim};
    case Level::Debug:
      return {.f = color::fg::cyan, .b = color::bg::reset, .s = color::style::none};
    case Level::Info:
      return {.f = color::fg::green, .b = color::bg::reset, .s = color::style::none};
    case Level::Warn:
      return {.f = color::fg::yellow, .b = color::bg::reset, .s = color::style::bold};
    case Level::Error:
      return {.f = color::fg::red, .b = color::bg::reset, .s = color::style::bold};
    case Level::Fatal:
      return {.f = color::fg::white, .b = color::bg::red, .s = color::style::bold};
    default:
      return {.f = color::fg::reset, .b = color::bg::reset, .s = color::style::none};
  }
}

[[nodiscard]] constexpr std::string_view level_name(const Level lvl) noexcept {
  switch (lvl) {
    case Level::Trace:
      return "TRC";
    case Level::Debug:
      return "DBG";
    case Level::Info:
      return "INF";
    case Level::Warn:
      return "WRN";
    case Level::Error:
      return "ERR";
    case Level::Fatal:
      return "FTL";
    default:
      return "???";
  }
}

[[nodiscard]] constexpr std::string_view basename(const std::string_view path) noexcept {
  const auto idx = path.find_last_of("/\\");
  return (idx == std::string_view::npos) ? path : path.substr(idx + 1);
}
}  // namespace detail

template <typename... Args>
struct LogLocStr {
  ulib::format_string<Args...> fmt;
  std::string_view file;
  std::uint_least32_t line;

  template <std::size_t N>
  consteval LogLocStr(const char (&s)[N],
                      const std::source_location l = std::source_location::current()) noexcept
      : fmt(s), file(detail::basename(l.file_name())), line(l.line()) {}
};

// Thread-safe userspace logger that writes to the framebuffer console (`fb` service) first and
// falls back automatically to `sys::debug::print()` whenever `fb` is unavailable or disconnects.
class Logger {
  mutable rt::Mutex m_lock{};
  rt::CondVar m_fb_cv{};
  sys::CapId m_fb_ep{sys::NULL_CAP};
  std::uint32_t m_fb_users{0};
  bool m_owns_fb_ep{false};
  sys::CapId m_registry_ep{sys::NULL_CAP};
  std::uint64_t m_retry_interval_ns{DEFAULT_RETRY_INTERVAL_NS};
  std::uint64_t m_next_probe_ns{0};
  Level m_min_level{Level::Trace};
  bool m_debug_only{false};
  std::array<char, MAX_TAG_LEN + 1> m_tag{};
  std::size_t m_tag_len{0};

  [[nodiscard]] bool try_probe_fb_locked(bool force) noexcept;
  void wait_fb_idle_locked() noexcept;
  void drop_fb_locked() noexcept;

 public:
  constexpr Logger() noexcept = default;
  Logger(const Logger&) = delete;
  Logger& operator=(const Logger&) = delete;
  Logger(Logger&&) = delete;
  Logger& operator=(Logger&&) = delete;
  ~Logger() noexcept { detach_framebuffer(); }

  void set_min_level(Level level) noexcept;
  [[nodiscard]] Level min_level() const noexcept;

  void set_tag(std::string_view tag) noexcept;
  void set_debug_only(bool debug_only) noexcept;
  [[nodiscard]] bool is_debug_only() const noexcept;

  void set_registry(sys::CapId registry_ep) noexcept;
  void set_retry_interval(std::uint64_t interval_ns) noexcept;

  void set_framebuffer(sys::CapId fb_ep, bool take_ownership = false) noexcept;
  void detach_framebuffer() noexcept;
  [[nodiscard]] bool try_connect_fb() noexcept;
  [[nodiscard]] bool fb_connected() const noexcept;

  Sink write(std::string_view text) noexcept;
  Sink write_leveled(Level level, std::string_view file, std::uint_least32_t line,
                     std::string_view msg) noexcept;

  template <typename... Args>
  Sink print(const ulib::format_string<Args...> fmt, Args&&... args) noexcept {
    char buf_mem[LINE_BUFFER_SIZE];
    ulib::StringBuffer buf{buf_mem, sizeof(buf_mem)};
    ulib::format_to(buf, fmt, std::forward<Args>(args)...);
    return write(buf.view());
  }

  template <typename... Args>
  Sink println(const ulib::format_string<Args...> fmt, Args&&... args) noexcept {
    char buf_mem[LINE_BUFFER_SIZE];
    ulib::StringBuffer buf{buf_mem, sizeof(buf_mem)};
    ulib::format_to(buf, fmt, std::forward<Args>(args)...);
    const std::string_view view = buf.view();
    if (view.empty() || view.back() != '\n') {
      if (const auto slot = buf.advance(1); !slot.empty()) {
        slot.front() = '\n';
      } else if (!buf.active_span().empty()) {
        buf.active_span().back() = '\n';
      }
    }

    return write(buf.view());
  }

  template <Level Lvl, typename... Args>
  Sink log(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
    if (static_cast<std::uint8_t>(Lvl) < static_cast<std::uint8_t>(min_level())) {
      return Sink::Debug;
    }

    char buf_mem[LINE_BUFFER_SIZE];
    ulib::StringBuffer buf{buf_mem, sizeof(buf_mem)};
    ulib::format_to(buf, fmt.fmt, std::forward<Args>(args)...);
    return write_leveled(Lvl, fmt.file, fmt.line, buf.view());
  }

  template <typename... Args>
  Sink trace(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
    return log<Level::Trace>(fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  Sink debug(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
    return log<Level::Debug>(fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  Sink info(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
    return log<Level::Info>(fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  Sink warn(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
    return log<Level::Warn>(fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  Sink error(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
    return log<Level::Error>(fmt, std::forward<Args>(args)...);
  }

  template <typename... Args>
  [[noreturn, gnu::cold]] void fatal(const LogLocStr<std::type_identity_t<Args>...> fmt,
                                     Args&&... args) noexcept {
    char buf_mem[LINE_BUFFER_SIZE];
    ulib::StringBuffer buf{buf_mem, sizeof(buf_mem)};
    ulib::format_to(buf, fmt.fmt, std::forward<Args>(args)...);
    (void)write_leveled(Level::Fatal, fmt.file, fmt.line, buf.view());
    rt::abort();
  }
};

[[nodiscard]] Logger& default_logger() noexcept;

inline void set_min_level(Level level) noexcept { default_logger().set_min_level(level); }
[[nodiscard]] inline Level min_level() noexcept { return default_logger().min_level(); }
inline void set_tag(std::string_view tag) noexcept { default_logger().set_tag(tag); }
inline void set_debug_only(bool debug_only) noexcept {
  default_logger().set_debug_only(debug_only);
}

[[nodiscard]] inline bool is_debug_only() noexcept { return default_logger().is_debug_only(); }
inline void set_registry(sys::CapId registry_ep) noexcept {
  default_logger().set_registry(registry_ep);
}

inline void set_retry_interval(std::uint64_t interval_ns) noexcept {
  default_logger().set_retry_interval(interval_ns);
}

inline void set_framebuffer(sys::CapId fb_ep, bool take_ownership = false) noexcept {
  default_logger().set_framebuffer(fb_ep, take_ownership);
}

inline void detach_framebuffer() noexcept { default_logger().detach_framebuffer(); }
[[nodiscard]] inline bool try_connect_fb() noexcept { return default_logger().try_connect_fb(); }
[[nodiscard]] inline bool fb_connected() noexcept { return default_logger().fb_connected(); }

inline Sink write(std::string_view text) noexcept { return default_logger().write(text); }

template <typename... Args>
inline Sink print(const ulib::format_string<Args...> fmt, Args&&... args) noexcept {
  return default_logger().print(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline Sink println(const ulib::format_string<Args...> fmt, Args&&... args) noexcept {
  return default_logger().println(fmt, std::forward<Args>(args)...);
}

template <Level Lvl, typename... Args>
inline Sink log(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  return default_logger().log<Lvl>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline Sink trace(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  return default_logger().trace(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline Sink debug(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  return default_logger().debug(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline Sink info(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  return default_logger().info(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline Sink warn(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  return default_logger().warn(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
inline Sink error(const LogLocStr<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  return default_logger().error(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[noreturn, gnu::cold]] inline void fatal(const LogLocStr<std::type_identity_t<Args>...> fmt,
                                          Args&&... args) noexcept {
  default_logger().fatal(fmt, std::forward<Args>(args)...);
}
}  // namespace user::rt::log
