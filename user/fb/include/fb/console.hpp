#pragma once

#include <atomic>
#include <cstdint>
#include <format/kformat.hpp>
#include <string_view>

#include "fb/backend.hpp"
#include "fb/console/renderer.hpp"
#include "fb/console/text_grid.hpp"
#include "fb/console/vt_parser.hpp"
#include "fb/font/font_renderer.hpp"
#include "rt/sync.hpp"
#include "rt/thread.hpp"

namespace user::fb::console {
class Console {
  DisplayBackend& m_backend;
  rt::Mutex& m_present_lock;  // Lock order: m_present_lock -> m_lock.
  rt::Mutex m_lock{};

  FontRenderer m_font_renderer{BitmapFont{}};
  VtParser m_parser{};
  TextGrid m_grid{};
  ConsoleRenderer m_renderer{};

  std::atomic<bool> m_active{true};
  std::atomic<bool> m_running{false};
  std::atomic<bool> m_dirty{false};
  bool m_need_bg_clear{false};
  rt::Thread m_thread{};

  void run_loop() noexcept;

 public:
  Console(DisplayBackend& backend, rt::Mutex& present_lock) noexcept
      : m_backend(backend), m_present_lock(present_lock) {}

  ~Console() noexcept { stop(); }

  Console(const Console&) = delete;
  Console& operator=(const Console&) = delete;

  [[nodiscard]] bool init(const BitmapFont& font, std::uint32_t phys_w_mm = 0,
                          std::uint32_t phys_h_mm = 0, const Theme& theme = kDefaultTheme) noexcept;

  [[nodiscard]] bool start() noexcept;
  void stop() noexcept;

  void write(std::string_view text) noexcept;

  template <typename... Args>
  void print(ulib::format_string<Args...> fmt, Args&&... args) noexcept {
    char buf[512];
    ulib::StringBuffer sink{buf, sizeof(buf)};
    ulib::format_to(sink, fmt, std::forward<Args>(args)...);
    write(sink.view());
  }

  void set_active(bool active) noexcept;
  [[nodiscard]] bool is_active() const noexcept { return m_active.load(std::memory_order_acquire); }
  void clear() noexcept;

  void scroll_up(std::uint32_t lines) noexcept;
  void scroll_down(std::uint32_t lines) noexcept;
  void flush_now() noexcept;
};
}  // namespace user::fb::console