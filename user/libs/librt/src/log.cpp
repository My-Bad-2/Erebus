#include "rt/log.hpp"

#include <string.h>

#include <algorithm>

#include "rt/fb.hpp"
#include "rt/registry.hpp"

namespace user::rt::log {
namespace {
constinit Logger g_default_logger{};

void ensure_trailing_newline(ulib::StringBuffer& buf) noexcept {
  const std::span<char> active = buf.active_span();
  if (active.empty()) {
    if (const auto slot = buf.advance(1); !slot.empty()) {
      slot.front() = '\n';
    }

    return;
  }

  if (active.back() != '\n') {
    if (const auto slot = buf.advance(1); !slot.empty()) {
      slot.front() = '\n';
    } else {
      active.back() = '\n';
    }
  }
}

void write_debug(std::string_view text) noexcept {
  if (text.empty()) {
    return;
  }

  while (!text.empty()) {
    const std::size_t nl = text.find('\n');
    std::string_view line = (nl == std::string_view::npos) ? text : text.substr(0, nl);
    while (!line.empty()) {
      const std::size_t chunk_len = std::min(line.size(), sys::MAX_LOG_BYTES);
      (void)sys::debug::log(line.substr(0, chunk_len));
      line.remove_prefix(chunk_len);
    }

    if (nl == std::string_view::npos) {
      break;
    }

    text.remove_prefix(nl + 1);
  }
}

void format_origin(ulib::StringBuffer& buf, std::string_view tag, std::string_view file,
                   std::uint_least32_t line) noexcept {
  if (!tag.empty()) {
    ulib::format_to(buf, "{} | ", ulib::dyn(tag, ulib::log::ORIGIN_WIDTH));
  } else {
    ulib::format_to(buf, "{}:{} | ", ulib::dyn(file, ulib::log::FILE_WIDTH),
                    ulib::dyn(line, ulib::log::LINE_WIDTH));
  }
}

[[nodiscard]] std::string_view format_styled_line(ulib::StringBuffer& buf, Level level,
                                                  std::string_view tag, std::string_view file,
                                                  std::uint_least32_t line,
                                                  std::string_view msg) noexcept {
  const ulib::log::LogStyle style = ulib::log::get_level_style(level);
  const std::string_view name = ulib::log::level_name(level);
  ulib::format_to(buf, "[{}] ", ulib::styled(name, style.f, style.b, style.s));
  format_origin(buf, tag, file, line);
  ulib::format_to(buf, "{}", msg);
  ensure_trailing_newline(buf);
  return buf.view();
}

[[nodiscard]] std::string_view format_plain_line(ulib::StringBuffer& buf, Level level,
                                                 std::string_view tag, std::string_view file,
                                                 std::uint_least32_t line,
                                                 std::string_view msg) noexcept {
  ulib::format_to(buf, "[{}] ", ulib::log::level_name(level));
  format_origin(buf, tag, file, line);
  ulib::format_to(buf, "{}", msg);
  return buf.view();
}
}  // namespace

Logger& default_logger() noexcept { return g_default_logger; }

void Logger::drop_fb_locked() noexcept {
  if (m_owns_fb_ep && !m_fb_ep.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_fb_ep);
  }

  m_fb_ep = sys::NULL_CAP;
  m_owns_fb_ep = false;
  m_next_probe_ns = (m_retry_interval_ns == 0) ? 0 : (sys::time::now() + m_retry_interval_ns);
}

void Logger::wait_fb_idle_locked() noexcept {
  m_fb_cv.wait(m_lock, [this]() noexcept { return m_fb_users == 0; });
}

bool Logger::try_probe_fb_locked(bool force) noexcept {
  if (m_debug_only) {
    return false;
  }

  if (!m_fb_ep.is_null()) {
    return true;
  }

  const std::uint64_t now = (m_retry_interval_ns == 0 || force) ? 0 : sys::time::now();
  if (!force && m_retry_interval_ns != 0 && now < m_next_probe_ns) {
    return false;
  }

  const sys::CapId reg_ep = !m_registry_ep.is_null() ? m_registry_ep : registry::default_endpoint();
  if (reg_ep.is_null()) {
    m_next_probe_ns = (m_retry_interval_ns == 0) ? 0 : (now + m_retry_interval_ns);
    return false;
  }

  const auto client = fb::Client::try_connect(reg_ep);
  if (!client) {
    m_next_probe_ns = (m_retry_interval_ns == 0) ? 0 : (sys::time::now() + m_retry_interval_ns);
    return false;
  }

  m_fb_ep = client->endpoint();
  m_owns_fb_ep = true;
  m_next_probe_ns = 0;
  return true;
}

void Logger::set_min_level(Level level) noexcept {
  LockGuard guard{m_lock};
  m_min_level = level;
}

Level Logger::min_level() const noexcept {
  LockGuard guard{m_lock};
  return m_min_level;
}

void Logger::set_tag(std::string_view tag) noexcept {
  LockGuard guard{m_lock};
  const std::size_t n = std::min(tag.size(), MAX_TAG_LEN);
  if (n > 0) {
    ulib::memcpy(m_tag.data(), tag.data(), n);
  }

  m_tag[n] = '\0';
  m_tag_len = n;
}

void Logger::set_debug_only(bool debug_only) noexcept {
  LockGuard guard{m_lock};
  m_debug_only = debug_only;
}

bool Logger::is_debug_only() const noexcept {
  LockGuard guard{m_lock};
  return m_debug_only;
}

void Logger::set_registry(sys::CapId registry_ep) noexcept {
  LockGuard guard{m_lock};
  m_registry_ep = registry_ep;
  m_next_probe_ns = 0;
}

void Logger::set_retry_interval(std::uint64_t interval_ns) noexcept {
  LockGuard guard{m_lock};
  m_retry_interval_ns = interval_ns;
  m_next_probe_ns = 0;
}

void Logger::set_framebuffer(sys::CapId fb_ep, bool take_ownership) noexcept {
  LockGuard guard{m_lock};
  if (m_fb_ep != fb_ep) {
    wait_fb_idle_locked();
    if (m_owns_fb_ep && !m_fb_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_fb_ep);
    }
  }

  m_fb_ep = fb_ep;
  m_owns_fb_ep = !fb_ep.is_null() && take_ownership;
  m_next_probe_ns = 0;
}

void Logger::detach_framebuffer() noexcept {
  LockGuard guard{m_lock};
  wait_fb_idle_locked();
  if (m_owns_fb_ep && !m_fb_ep.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_fb_ep);
  }

  m_fb_ep = sys::NULL_CAP;
  m_owns_fb_ep = false;
  m_next_probe_ns = 0;
}

bool Logger::try_connect_fb() noexcept {
  LockGuard guard{m_lock};
  return try_probe_fb_locked(true);
}

bool Logger::fb_connected() const noexcept {
  LockGuard guard{m_lock};
  return !m_fb_ep.is_null();
}

Sink Logger::write(std::string_view text) noexcept {
  if (text.empty()) {
    LockGuard guard{m_lock};
    return (!m_debug_only && !m_fb_ep.is_null()) ? Sink::Framebuffer : Sink::Debug;
  }

  sys::CapId fb_ep{sys::NULL_CAP};
  {
    LockGuard guard{m_lock};
    if (try_probe_fb_locked(false)) {
      fb_ep = m_fb_ep;
      ++m_fb_users;
    }
  }

  if (!fb_ep.is_null()) {
    const bool ok = static_cast<bool>(fb::Client{fb_ep}.console_write(text));
    {
      LockGuard guard{m_lock};
      --m_fb_users;
      if (m_fb_users == 0) {
        m_fb_cv.notify_all();
      }

      if (ok) return Sink::Framebuffer;

      if (m_fb_ep == fb_ep) {
        wait_fb_idle_locked();
        if (m_fb_ep == fb_ep) {
          drop_fb_locked();
        }
      }
    }
  }

  write_debug(text);
  return Sink::Debug;
}

Sink Logger::write_leveled(Level level, std::string_view file, std::uint_least32_t line,
                           std::string_view msg) noexcept {
  std::array<char, MAX_TAG_LEN + 1> tag_copy{};
  std::size_t tag_len = 0;
  sys::CapId fb_ep{sys::NULL_CAP};

  {
    LockGuard guard{m_lock};
    if (static_cast<std::uint8_t>(level) < static_cast<std::uint8_t>(m_min_level)) {
      return (!m_debug_only && !m_fb_ep.is_null()) ? Sink::Framebuffer : Sink::Debug;
    }

    tag_len = m_tag_len;
    if (tag_len > 0) {
      ulib::memcpy(tag_copy.data(), m_tag.data(), tag_len);
    }

    if (try_probe_fb_locked(false)) {
      fb_ep = m_fb_ep;
      ++m_fb_users;
    }
  }

  if (!fb_ep.is_null()) {
    char styled_mem[LINE_BUFFER_SIZE + 32];
    ulib::StringBuffer styled_buf{styled_mem, sizeof(styled_mem)};
    const std::string_view styled_line = format_styled_line(
        styled_buf, level, std::string_view{tag_copy.data(), tag_len}, file, line, msg);
    const bool ok = static_cast<bool>(fb::Client{fb_ep}.console_write(styled_line));

    {
      LockGuard guard{m_lock};
      --m_fb_users;
      if (m_fb_users == 0) {
        m_fb_cv.notify_all();
      }

      if (ok) return Sink::Framebuffer;

      if (m_fb_ep == fb_ep) {
        wait_fb_idle_locked();
        if (m_fb_ep == fb_ep) {
          drop_fb_locked();
        }
      }
    }
  }

  char plain_mem[LINE_BUFFER_SIZE + 32];
  ulib::StringBuffer plain_buf{plain_mem, sizeof(plain_mem)};
  const std::string_view plain_line = format_plain_line(
      plain_buf, level, std::string_view{tag_copy.data(), tag_len}, file, line, msg);
  write_debug(plain_line);
  return Sink::Debug;
}
}  // namespace user::rt::log
