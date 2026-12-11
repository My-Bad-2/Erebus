#pragma once

#include <algorithm>
#include <cstdint>
#include <maths.hpp>
#include <vector.hpp>

#include "backend.hpp"
#include "blitter.hpp"
#include "console/palette.hpp"
#include "console/text_grid.hpp"
#include "dirty.hpp"
#include "font/font_renderer.hpp"

namespace user::fb::console {
[[nodiscard]] constexpr std::uint32_t compute_hidpi_scale(std::uint32_t width_px,
                                                          std::uint32_t height_px,
                                                          std::uint32_t phys_w_mm,
                                                          std::uint32_t phys_h_mm) noexcept {
  if (phys_w_mm >= 100 && phys_h_mm >= 60) {
    const auto dpi =
        (static_cast<std::uint64_t>(width_px) * 254) / (static_cast<std::uint64_t>(phys_w_mm) * 10);
    if (dpi >= 240) {
      return 3;
    }

    if (dpi >= 144) {
      return 2;
    }

    return 1;
  }

  if (height_px >= 2160u) {
    return 3;
  }

  if (height_px >= 1440u) {
    return 2;
  }

  return 1;
}

class ConsoleRenderer {
 public:
  static constexpr std::uint32_t kPadPx = 8;
  static constexpr std::uint32_t kDividerPx = 1;

 private:
  ulib::Vector<std::uint32_t> m_buffer{};
  Theme m_theme{kDefaultTheme};

  std::uint32_t m_fb_w{0};
  std::uint32_t m_fb_h{0};
  std::uint32_t m_scale{1};
  std::uint32_t m_cell_w{8};
  std::uint32_t m_cell_h{16};
  std::uint32_t m_status_h{24};
  std::uint32_t m_origin_x{kPadPx};
  std::uint32_t m_origin_y{32};
  std::uint32_t m_cols{0};
  std::uint32_t m_rows{0};
  bool m_full_surface_dirty{true};

 public:
  void fill_rect(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                 std::uint32_t color) noexcept {
    if (x >= m_fb_w || y >= m_fb_h || w == 0 || h == 0) {
      return;
    }

    const std::uint32_t x1 = x + std::min(w, m_fb_w - x);
    const std::uint32_t y1 = y + std::min(h, m_fb_h - y);

    if (x == 0 && x1 == m_fb_w) {
      blitter::fill_u32(m_buffer.data() + static_cast<std::size_t>(y) * m_fb_w,
                        static_cast<std::size_t>(y1 - y) * m_fb_w, color);
      return;
    }

    const std::size_t span = x1 - x;
    std::uint32_t* dst = m_buffer.data() + static_cast<std::size_t>(y) * m_fb_w + x;
    for (std::uint32_t row = y; row < y1; ++row, dst += m_fb_w) {
      blitter::fill_u32(dst, span, color);
    }
  }

  [[nodiscard]] bool init(std::uint32_t fb_w, std::uint32_t fb_h, std::uint32_t scale,
                          const FontRenderer& font_renderer,
                          const Theme& theme = kDefaultTheme) noexcept {
    if (fb_w == 0 || fb_w > (~std::uint32_t{0} / 4u) || fb_h == 0 || scale == 0 ||
        !font_renderer.font().valid()) {
      return false;
    }

    const std::uint32_t clamped_scale = std::clamp(scale, 1u, 4u);
    const std::uint32_t cell_w = font_renderer.cell_width(clamped_scale);
    const std::uint32_t cell_h = font_renderer.cell_height(clamped_scale);
    const std::uint32_t status_h = cell_h + 2 * (4 * clamped_scale);
    const std::uint32_t origin_x = kPadPx;
    const std::uint32_t origin_y = status_h + kDividerPx + kPadPx;

    if (fb_w <= 2 * origin_x || fb_h <= origin_y + kPadPx) {
      return false;
    }

    const std::uint32_t cols = (fb_w - 2 * origin_x) / cell_w;
    const std::uint32_t rows = (fb_h - origin_y - kPadPx) / cell_h;
    if (cols == 0 || cols >= RowDirtySpan::kClean || rows == 0) {
      return false;
    }

    const auto pixels = ulib::maths::checked_mul<std::size_t>(fb_w, fb_h);
    if (!pixels || !m_buffer.resize(*pixels)) {
      return false;
    }

    m_fb_w = fb_w;
    m_fb_h = fb_h;
    m_scale = clamped_scale;
    m_cell_w = cell_w;
    m_cell_h = cell_h;
    m_theme = theme;
    m_status_h = status_h;
    m_origin_x = origin_x;
    m_origin_y = origin_y;
    m_cols = cols;
    m_rows = rows;

    clear_background();
    return true;
  }

  [[nodiscard]] std::uint32_t cols() const noexcept { return m_cols; }
  [[nodiscard]] std::uint32_t rows() const noexcept { return m_rows; }
  [[nodiscard]] std::uint32_t scale() const noexcept { return m_scale; }

  [[nodiscard]] MutableSurfaceView mutable_surface() noexcept {
    return MutableSurfaceView{
        .data = reinterpret_cast<std::uint8_t*>(m_buffer.data()),
        .width = m_fb_w,
        .height = m_fb_h,
        .pitch = m_fb_w * static_cast<std::uint32_t>(sizeof(std::uint32_t)),
    };
  }

  [[nodiscard]] SurfaceView surface() const noexcept {
    return SurfaceView{
        .data = reinterpret_cast<const std::uint8_t*>(m_buffer.data()),
        .width = m_fb_w,
        .height = m_fb_h,
        .pitch = m_fb_w * static_cast<std::uint32_t>(sizeof(std::uint32_t)),
    };
  }

  void clear_background() noexcept {
    fill_rect(0, 0, m_fb_w, m_fb_h, m_theme.default_bg);
    m_full_surface_dirty = true;
  }

  void render_grid(const TextGrid& grid, const FontRenderer& font_renderer,
                   DirtyRegion<16>& dirty) noexcept {
    const bool emit_row_dirty = !m_full_surface_dirty;
    if (m_full_surface_dirty) {
      const Rect rect{.x = 0, .y = 0, .w = m_fb_w, .h = m_fb_h};
      dirty.add(rect, m_fb_w, m_fb_h);
      m_full_surface_dirty = false;
    }

    const std::uint32_t rows = std::min(m_rows, grid.rows());
    const std::uint32_t cols = std::min(m_cols, grid.cols());
    if (rows == 0 || cols == 0) {
      return;
    }

    const MutableSurfaceView dst = mutable_surface();
    const auto spans = grid.dirty_spans();
    const bool show_cursor = grid.cursor_visible();
    const std::uint32_t cur_col = grid.cursor_col();
    const std::uint32_t cur_row = grid.cursor_row();
    const bool fast_8px =
        font_renderer.font().valid() && font_renderer.font().width() == 8 &&
        font_renderer.font().row_bytes() == 1 && (m_scale == 1 || m_scale == 2) &&
        dst.data != nullptr && dst.pitch >= static_cast<std::size_t>(dst.width) * 4u &&
        (reinterpret_cast<std::uintptr_t>(dst.data) % alignof(std::uint32_t)) == 0 &&
        m_origin_x + cols * m_cell_w <= dst.width && m_origin_y + rows * m_cell_h <= dst.height;

    for (std::uint32_t row = 0; row < rows; ++row) {
      const RowDirtySpan span = spans[row];
      if (!span.dirty() || span.min_col >= cols) {
        continue;
      }

      const auto cells = grid.visible_row(row);
      if (cells.size() < cols) {
        continue;
      }

      const std::uint32_t py = m_origin_y + row * m_cell_h;
      const std::uint32_t c0 = span.min_col;
      const std::uint32_t c1 = std::min<std::uint32_t>(span.max_col, cols - 1u);

      for (std::uint32_t col = c0; col <= c1; ++col) {
        const Cell& cell = cells[col];
        bool invert = (cell.flags & CELL_INVERSE) != 0;
        if (show_cursor && row == cur_row && col == cur_col) {
          invert = !invert;
        }

        std::uint32_t fg = invert ? cell.bg : cell.fg;
        const std::uint32_t bg = invert ? cell.fg : cell.bg;
        if (cell.flags & CELL_DIM) {
          fg = dim_color(fg);
        }

        const TextStyle style{
            .fg = fg,
            .bg = bg,
            .scale = m_scale,
            .underline = (cell.flags & CELL_UNDERLINE) != 0,
        };

        const std::uint32_t px = m_origin_x + col * m_cell_w;
        if (fast_8px) [[likely]] {
          if (m_scale == 1) {
            font_renderer.draw_glyph_unchecked<1>(dst, px, py, cell.ch, style);
          } else {
            font_renderer.draw_glyph_unchecked<2>(dst, px, py, cell.ch, style);
          }
        } else {
          font_renderer.draw_glyph(dst, px, py, cell.ch, style);
        }
      }

      if (emit_row_dirty) {
        const Rect rect{
            .x = m_origin_x + c0 * m_cell_w,
            .y = py,
            .w = (c1 - c0 + 1) * m_cell_w,
            .h = m_cell_h,
        };

        dirty.add(rect, m_fb_w, m_fb_h);
      }
    }
  }
};
}  // namespace user::fb::console