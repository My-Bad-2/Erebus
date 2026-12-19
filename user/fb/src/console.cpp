#include "fb/console.hpp"

#include <time/chrono.hpp>

#include "sys/syscalls.hpp"

namespace user::fb::console {
namespace {
using namespace ulib::literals;
constexpr std::uint64_t kFramePeriodNs = 16'666'667ul;  // ~60 Hz
constexpr std::uint64_t kFrameSlackNs = (2_ms).to_ns();
}  // namespace

bool Console::init(const BitmapFont& font, std::uint32_t phys_w_mm, std::uint32_t phys_h_mm,
                   const Theme& theme) noexcept {
  if (m_running.load(std::memory_order_acquire)) {
    return false;
  }

  m_font_renderer = FontRenderer{font};

  const auto info = m_backend.info();
  const std::uint32_t scale = compute_hidpi_scale(info.width, info.height, phys_w_mm, phys_h_mm);
  if (!m_renderer.init(info.width, info.height, scale, m_font_renderer, theme)) {
    return false;
  }

  if (!m_grid.init(m_renderer.cols(), m_renderer.rows(), TextGrid::kDefaultScrollback, theme)) {
    return false;
  }

  m_parser.reset();
  m_need_bg_clear = false;
  m_dirty.store(true, std::memory_order_release);
  return true;
}

bool Console::start() noexcept {
  if (m_running.exchange(true, std::memory_order_acq_rel)) {
    return true;
  }

  auto thread = rt::Thread::spawn(
      "fb-console", [](void* raw) noexcept { static_cast<Console*>(raw)->run_loop(); }, this);
  if (!thread) {
    m_running.store(false, std::memory_order_release);
    return false;
  }

  m_thread = std::move(*thread);
  return true;
}

void Console::stop() noexcept {
  if (!m_running.exchange(false, std::memory_order_acq_rel)) {
    return;
  }

  if (m_thread.joinable()) {
    (void)m_thread.join();
  }
}

void Console::write(std::string_view text) noexcept {
  rt::LockGuard guard{m_lock};
  m_parser.feed(text, m_grid);
  if (m_grid.needs_redraw()) {
    m_dirty.store(true, std::memory_order_release);
  }
}

void Console::set_active(bool active) noexcept {
  const bool prev = m_active.exchange(active, std::memory_order_acq_rel);
  if (active && !prev) {
    rt::LockGuard guard{m_lock};
    m_need_bg_clear = true;
    m_grid.mark_all_dirty();
    m_dirty.store(true, std::memory_order_release);
  }
}

void Console::scroll_up(std::uint32_t lines) noexcept {
  rt::LockGuard guard{m_lock};
  m_grid.scroll_up(lines);
  if (m_grid.needs_redraw()) {
    m_dirty.store(true, std::memory_order_release);
  }
}

void Console::scroll_down(std::uint32_t lines) noexcept {
  rt::LockGuard guard{m_lock};
  m_grid.scroll_down(lines);
  if (m_grid.needs_redraw()) {
    m_dirty.store(true, std::memory_order_release);
  }
}

void Console::flush_now() noexcept {
  if (!m_active.load(std::memory_order_acquire) || !m_dirty.load(std::memory_order_acquire)) {
    return;
  }

  DirtyRegion<16> dirty{};
  rt::LockGuard present_guard{m_present_lock};
  if (!m_active.load(std::memory_order_acquire)) {
    return;
  }

  {
    rt::LockGuard guard{m_lock};
    if (!m_need_bg_clear && !m_grid.needs_redraw()) {
      m_dirty.store(false, std::memory_order_release);
      return;
    }

    if (m_need_bg_clear) {
      m_renderer.clear_background();
      m_need_bg_clear = false;
    }

    m_renderer.render_grid(m_grid, m_font_renderer, dirty);
    m_grid.clear_dirty();
    m_dirty.store(false, std::memory_order_release);
  }

  if (!dirty.empty()) {
    (void)m_backend.present(m_renderer.surface(), dirty.rects());
  }
}

void Console::run_loop() noexcept {
  while (m_running.load(std::memory_order_acquire)) {
    if (m_active.load(std::memory_order_acquire)) {
      flush_now();
    }

    (void)sys::time::sleep_for(kFramePeriodNs, kFrameSlackNs);
  }
}

void Console::clear() noexcept {
  rt::LockGuard guard{m_lock};
  m_need_bg_clear = true;
  m_grid.clear_all();
  m_dirty.store(true, std::memory_order_release);
}
}  // namespace user::fb::console
