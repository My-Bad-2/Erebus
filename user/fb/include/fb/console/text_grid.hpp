#pragma once

#include <maths.hpp>
#include <span>
#include <vector.hpp>

#include "fb/console/palette.hpp"
#include "fb/console/vt_parser.hpp"

namespace user::fb::console {
struct RowDirtySpan {
  static constexpr std::uint16_t kClean = std::numeric_limits<std::uint16_t>::max();
  std::uint16_t min_col{kClean};
  std::uint16_t max_col{0};  // Inclusive

  [[nodiscard]] constexpr bool dirty() const noexcept { return min_col != kClean; }

  constexpr void mark(std::uint16_t col) noexcept {
    if (min_col == kClean) {
      min_col = col;
      max_col = col;
    } else {
      min_col = std::min(min_col, col);
      max_col = std::max(max_col, col);
    }
  }

  constexpr void mark_range(std::uint16_t first, std::uint16_t last_inclusive) noexcept {
    if (first > last_inclusive) {
      return;
    }

    if (min_col == kClean) {
      min_col = first;
      max_col = last_inclusive;
    } else {
      min_col = std::min(min_col, first);
      max_col = std::max(max_col, last_inclusive);
    }
  }

  constexpr void clear() noexcept {
    min_col = kClean;
    max_col = 0;
  }
};

class TextGrid {
 public:
  static constexpr std::uint32_t kDefaultScrollback = 512;

 private:
  Theme m_theme{kDefaultTheme};
  ulib::Vector<Cell> m_cells{};
  ulib::Vector<RowDirtySpan> m_dirty{};

  std::uint32_t m_cols{0};
  std::uint32_t m_rows{0};
  std::uint32_t m_ring_rows{0};
  std::uint32_t m_top_ring_row{0};
  std::uint32_t m_history_len{0};
  std::uint32_t m_scroll_offset{0};

  std::uint32_t m_cur_col{0};
  std::uint32_t m_cur_row{0};
  std::uint32_t m_saved_col{0};
  std::uint32_t m_saved_row{0};
  bool m_cursor_visible{true};
  bool m_wrap_pending{false};
  bool m_any_dirty{true};

  std::uint32_t m_fg{kDefaultTheme.default_fg};
  std::uint32_t m_bg{kDefaultTheme.default_bg};
  std::uint8_t m_flags{CELL_NONE};

  [[nodiscard]] std::uint32_t ring_row(std::uint32_t offset) const noexcept {
    const std::uint32_t sum = m_top_ring_row + offset;
    return sum >= m_ring_rows ? sum - m_ring_rows : sum;
  }

  [[nodiscard]] std::uint32_t view_to_ring(std::uint32_t view_row) const noexcept {
    // Live top is `m_top_ring_row`. Scrolling up by `m_scroll_offset` moves backward in the ring.
    const std::uint32_t base = m_top_ring_row >= m_scroll_offset
                                   ? m_top_ring_row - m_scroll_offset
                                   : m_top_ring_row + m_ring_rows - m_scroll_offset;
    const std::uint32_t sum = base + view_row;
    return sum >= m_ring_rows ? sum - m_ring_rows : sum;
  }

  [[nodiscard]] Cell& live_cell(std::uint32_t row, std::uint32_t col) noexcept {
    return m_cells[static_cast<std::size_t>(ring_row(row)) * m_cols + col];
  }

  [[nodiscard]] Cell make_blank() const noexcept {
    return Cell{.fg = m_fg, .bg = m_bg, .ch = ' ', .flags = CELL_NONE, .pad = 0};
  }

  void snap_to_live_bottom() noexcept {
    if (m_scroll_offset != 0) {
      m_scroll_offset = 0;
      mark_all_dirty();
    }
  }

  void mark_cell_dirty(const std::uint32_t row, const std::uint32_t col) noexcept {
    if (row < m_rows && col < m_cols) {
      m_dirty[row].mark(static_cast<std::uint16_t>(col));
      m_any_dirty = true;
    }
  }

  void mark_cursor_dirty() noexcept { mark_cell_dirty(m_cur_row, m_cur_col); }

  void clear_ring_row(const std::uint32_t ring_idx) noexcept {
    const Cell blank = make_blank();
    Cell* const row_ptr = m_cells.data() + static_cast<std::size_t>(ring_idx) * m_cols;
    for (std::uint32_t c = 0; c < m_cols; ++c) {
      row_ptr[c] = blank;
    }
  }

  void advance_row() noexcept {
    if (m_cur_row + 1 < m_rows) {
      ++m_cur_row;
      return;
    }

    // Advance top pointer and clear the newly exposed bottom ring row.
    ++m_top_ring_row;
    if (m_top_ring_row >= m_ring_rows) {
      m_top_ring_row -= m_ring_rows;
    }

    const std::uint32_t max_history = m_ring_rows - m_rows;
    if (m_history_len < max_history) {
      ++m_history_len;
    }

    clear_ring_row(ring_row(m_rows - 1));
    mark_all_dirty();
  }

  [[nodiscard]] bool initialized() const noexcept {
    return m_cols > 0 && m_rows > 0 && m_ring_rows > 0;
  }

  void erase_line(const std::uint16_t mode) noexcept {
    if (mode > 2) {
      return;
    }

    const Cell blank = make_blank();
    std::uint32_t start = 0;
    std::uint32_t end = m_cols;

    if (mode == 0) {
      start = m_cur_col;
    } else if (mode == 1) {
      end = std::min(m_cur_col + 1, m_cols);
    }

    for (std::uint32_t c = start; c < end; ++c) {
      live_cell(m_cur_row, c) = blank;
    }

    if (start < end) {
      m_dirty[m_cur_row].mark_range(static_cast<std::uint16_t>(start),
                                    static_cast<std::uint16_t>(end - 1u));
      m_any_dirty = true;
    }
  }

  void erase_display(const std::uint16_t mode) noexcept {
    if (mode == 3) {
      clear_all();
      return;
    }

    if (mode == 2) {
      for (std::uint32_t r = 0; r < m_rows; ++r) {
        clear_ring_row(ring_row(r));
      }

      mark_all_dirty();
      return;
    }

    if (mode == 0) {
      erase_line(0);
      for (std::uint32_t r = m_cur_row + 1; r < m_rows; ++r) {
        clear_ring_row(ring_row(r));
        m_dirty[r].mark_range(0, static_cast<std::uint16_t>(m_cols - 1));
      }

      m_any_dirty = true;
    } else if (mode == 1) {
      for (std::uint32_t r = 0; r < m_cur_row; ++r) {
        clear_ring_row(ring_row(r));
        m_dirty[r].mark_range(0, static_cast<std::uint16_t>(m_cols - 1));
      }

      erase_line(1);
      m_any_dirty = true;
    }
  }

  void reset_style() noexcept {
    m_fg = m_theme.default_fg;
    m_bg = m_theme.default_bg;
    m_flags = CELL_NONE;
  }

  void apply_sgr(const std::span<const std::uint16_t> params) noexcept {
    if (params.empty()) {
      reset_style();
      return;
    }

    for (std::size_t i = 0; i < params.size(); ++i) {
      const std::uint16_t p = params[i];

      if (p == 0 /* RESET */) {
        reset_style();
      } else if (p == 1 /* BOLD */) {
        m_flags |= CELL_BOLD;
      } else if (p == 2 /* FAINT */) {
        m_flags |= CELL_DIM;
      } else if (p == 4 /* UNDERLINE  */) {
        m_flags |= CELL_UNDERLINE;
      } else if (p == 7 /* REVERSE */) {
        m_flags |= CELL_INVERSE;
      } else if (p == 22 /* BOLD and FAINT Off */) {
        m_flags &= static_cast<std::uint8_t>(~(CELL_DIM | CELL_BOLD));
      } else if (p == 24 /* UNDERLINE off */) {
        m_flags &= static_cast<std::uint8_t>(~CELL_UNDERLINE);
      } else if (p == 27 /* REVERSE off */) {
        m_flags &= static_cast<std::uint8_t>(~CELL_INVERSE);
      } else if (p >= 30 && p <= 37 /* Standard FG */) {
        const std::size_t idx = (m_flags & CELL_BOLD) ? (p - 30 + 8) : (p - 30);
        m_fg = m_theme.ansi[idx];
      } else if (p == 39 /* Default FG */) {
        m_fg = m_theme.default_fg;
      } else if (p >= 40 && p <= 47 /* Standard BG */) {
        m_bg = m_theme.ansi[p - 40];
      } else if (p == 49 /* Default BG */) {
        m_bg = m_theme.default_bg;
      } else if (p >= 90 && p <= 97 /* Bright FG */) {
        m_fg = m_theme.ansi[p - 90 + 8];
      } else if (p >= 100 && p <= 107 /* Bright BG */) {
        m_bg = m_theme.ansi[p - 100 + 8];
      } else if ((p == 38 || p == 48) /* Extended colors */ && i + 1 < params.size()) {
        const bool is_fg = (p == 38);
        const std::uint16_t mode = params[i + 1];

        if (mode == 5 /* 5;<n> (256 colors) */ && i + 2 < params.size()) {
          const auto code = static_cast<std::uint8_t>(params[i + 2] & 0xFF);
          const std::uint32_t color = resolve_xterm_256(code, m_theme);
          if (is_fg) {
            m_fg = color;
          } else {
            m_bg = color;
          }

          i += 2;
        } else if (mode == 2 /* 2;<r>;<g>;<b> */ && i + 4 < params.size()) {
          const std::uint8_t r = static_cast<std::uint8_t>(params[i + 2] & 0xFF);
          const std::uint8_t g = static_cast<std::uint8_t>(params[i + 3] & 0xFF);
          const std::uint8_t b = static_cast<std::uint8_t>(params[i + 4] & 0xFF);

          const std::uint32_t color = bgrx(r, g, b);
          if (is_fg) {
            m_fg = color;
          } else {
            m_bg = color;
          }

          i += 4;
        }
      }
    }
  }

 public:
  bool init(std::uint32_t cols, std::uint32_t rows,
            std::uint32_t scrollback_lines = kDefaultScrollback,
            const Theme& theme = kDefaultTheme) noexcept {
    if (cols == 0 || cols >= RowDirtySpan::kClean || rows == 0) {
      return false;
    }

    const std::uint32_t ring_rows = std::max(rows, scrollback_lines);
    const auto total_cells = ulib::maths::checked_mul<std::size_t>(ring_rows, cols);
    if (!total_cells || !m_cells.resize(*total_cells) || !m_dirty.resize(rows)) {
      return false;
    }

    m_theme = theme;
    m_cols = cols;
    m_rows = rows;
    m_ring_rows = ring_rows;

    reset_style();
    clear_all();
    return true;
  }

  [[nodiscard]] std::uint32_t cols() const noexcept { return m_cols; }
  [[nodiscard]] std::uint32_t rows() const noexcept { return m_rows; }
  [[nodiscard]] std::uint32_t cursor_col() const noexcept { return m_cur_col; }
  [[nodiscard]] std::uint32_t cursor_row() const noexcept { return m_cur_row; }
  [[nodiscard]] bool cursor_visible() const noexcept {
    return m_cursor_visible && m_scroll_offset == 0;
  }

  [[nodiscard]] std::uint32_t scroll_offset() const noexcept { return m_scroll_offset; }
  [[nodiscard]] const Theme& theme() const noexcept { return m_theme; }

  // Returns the cell row visible at viewport `view_row` (0 = top of viewport).
  [[nodiscard]] std::span<const Cell> visible_row(std::uint32_t view_row) const noexcept {
    if (!initialized() || view_row >= m_rows) [[unlikely]] {
      return {};
    }

    const std::uint32_t ring_idx = view_to_ring(view_row);
    return {m_cells.data() + static_cast<std::size_t>(ring_idx) * m_cols, m_cols};
  }

  [[nodiscard]] std::span<const RowDirtySpan> dirty_spans() const noexcept {
    return {m_dirty.data(), m_dirty.size()};
  }

  [[nodiscard]] bool needs_redraw() const noexcept { return m_any_dirty; }

  void mark_all_dirty() noexcept {
    for (auto& span : m_dirty) {
      span.mark_range(0, static_cast<std::uint16_t>(m_cols - 1u));
    }

    m_any_dirty = true;
  }

  void clear_dirty() noexcept {
    for (auto& span : m_dirty) {
      span.clear();
    }

    m_any_dirty = false;
  }

  // Viewport scrollback navigation (for PgUp/PgDn once keyboard input is wired).
  void scroll_up(const std::uint32_t lines) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    const std::uint32_t avail = m_history_len - m_scroll_offset;
    const std::uint32_t delta = std::min(lines, avail);
    if (delta != 0u) {
      m_scroll_offset += delta;
      mark_all_dirty();
    }
  }

  void scroll_down(const std::uint32_t lines) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    const std::uint32_t next = (lines >= m_scroll_offset) ? 0 : (m_scroll_offset - lines);
    if (next != m_scroll_offset) {
      m_scroll_offset = next;
      mark_all_dirty();
    }
  }

  void scroll_to_bottom() noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    if (m_scroll_offset != 0u) {
      m_scroll_offset = 0u;
      mark_all_dirty();
    }
  }

  void clear_all() noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    const Cell blank = make_blank();
    for (auto& c : m_cells) {
      c = blank;
    }

    m_top_ring_row = 0;
    m_history_len = 0;
    m_scroll_offset = 0;
    m_cur_col = 0;
    m_cur_row = 0;
    m_wrap_pending = false;
    mark_all_dirty();
  }

  void on_print(std::uint8_t ch) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    snap_to_live_bottom();
    mark_cursor_dirty();

    if (m_wrap_pending) {
      m_wrap_pending = false;
      m_cur_col = 0;
      advance_row();
    }

    Cell& dest = live_cell(m_cur_row, m_cur_col);
    const Cell next{
        .fg = m_fg,
        .bg = m_bg,
        .ch = ch,
        .flags = m_flags,
        .pad = 0,
    };

    if (dest != next) {
      dest = next;
      mark_cell_dirty(m_cur_row, m_cur_col);
    }

    if (m_cur_col + 1 >= m_cols) {
      m_wrap_pending = true;
    } else {
      ++m_cur_col;
    }

    mark_cursor_dirty();
  }

  void on_print_run(std::string_view run) noexcept {
    if (!initialized() || run.empty()) [[unlikely]] {
      return;
    }

    snap_to_live_bottom();
    mark_cursor_dirty();

    std::size_t pos = 0;
    while (pos < run.size()) {
      if (m_wrap_pending) {
        m_wrap_pending = false;
        m_cur_col = 0;
        advance_row();
      }

      const std::uint32_t avail = m_cols - m_cur_col;
      const std::size_t chunk = std::min<std::size_t>(run.size() - pos, avail);
      Cell* const row_ptr = m_cells.data() + static_cast<std::size_t>(ring_row(m_cur_row)) * m_cols;

      const std::uint32_t start_col = m_cur_col;
      for (std::size_t i = 0; i < chunk; ++i) {
        row_ptr[start_col + i] = Cell{
            .fg = m_fg,
            .bg = m_bg,
            .ch = static_cast<unsigned char>(run[pos + i]),
            .flags = m_flags,
            .pad = 0,
        };
      }

      m_dirty[m_cur_row].mark_range(static_cast<std::uint16_t>(start_col),
                                    static_cast<std::uint16_t>(start_col + chunk - 1u));
      m_any_dirty = true;

      pos += chunk;
      if (chunk == avail) {
        m_cur_col = m_cols - 1u;
        m_wrap_pending = true;
      } else {
        m_cur_col = static_cast<std::uint32_t>(start_col + chunk);
      }
    }

    mark_cursor_dirty();
  }

  void on_control(std::uint8_t ch) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    snap_to_live_bottom();
    mark_cursor_dirty();

    switch (ch) {
      case '\n':
      case '\v':
      case '\f': {
        m_wrap_pending = false;
        m_cur_col = 0;
        advance_row();
        break;
      }

      case '\r': {
        m_wrap_pending = false;
        m_cur_col = 0;
        break;
      }

      case '\b': {
        m_wrap_pending = false;
        if (m_cur_col > 0) {
          --m_cur_col;
        }

        break;
      }

      case '\t': {
        const std::uint32_t tab_len = ulib::maths::align_down(m_cur_col + 4, 4u);
        const std::uint32_t next_tab = std::min(tab_len, m_cols - 1);

        while (m_cur_col < next_tab) {
          on_print(' ');
        }

        return;
      }

      default:
        break;
    }

    mark_cursor_dirty();
  }

  void on_csi(const CsiCommand& csi) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    snap_to_live_bottom();

    if (csi.private_mode) {
      if (csi.param_or(0, 0) == 25 && (csi.final_byte == 'h' || csi.final_byte == 'l')) {
        m_cursor_visible = (csi.final_byte == 'h');
        mark_cursor_dirty();
      }

      return;
    }

    mark_cursor_dirty();
    switch (csi.final_byte) {
      case 'm': {
        apply_sgr(csi.params);
        break;
      }

      case 'A': {
        m_wrap_pending = false;
        m_cur_row = m_cur_row > csi.param_or(0, 1) ? m_cur_row - csi.param_or(0, 1) : 0;
        break;
      }

      case 'B': {
        m_wrap_pending = false;
        m_cur_row = std::min(m_cur_row + csi.param_or(0, 1), m_rows - 1);
        break;
      }

      case 'C': {
        m_wrap_pending = false;
        m_cur_col = std::min(m_cur_col + csi.param_or(0, 1), m_cols - 1);
        break;
      }

      case 'D': {
        m_wrap_pending = false;
        m_cur_col = m_cur_col > csi.param_or(0, 1) ? m_cur_col - csi.param_or(0, 1) : 0;
        break;
      }

      case 'G': {
        m_wrap_pending = false;
        m_cur_col = std::min<std::uint32_t>(csi.param_or(0, 1) - 1, m_cols - 1);
        break;
      }

      case 'H':
      case 'f': {
        m_wrap_pending = false;
        m_cur_row = std::min<std::uint32_t>(csi.param_or(0, 1) - 1, m_rows - 1);
        m_cur_col = std::min<std::uint32_t>(csi.param_or(1, 1) - 1, m_cols - 1);
        break;
      }

      case 'J': {
        erase_display(csi.params.empty() ? 0 : csi.params[0]);
        break;
      }

      case 'K': {
        erase_line(csi.params.empty() ? 0 : csi.params[0]);
        break;
      }

      case 's': {
        m_saved_col = m_cur_col;
        m_saved_row = m_cur_row;
        break;
      }

      case 'u': {
        m_wrap_pending = false;
        m_cur_col = std::min(m_saved_col, m_cols - 1);
        m_cur_row = std::min(m_saved_row, m_rows - 1);
        break;
      }

      default:
        break;
    }

    mark_cursor_dirty();
  }
};
}  // namespace user::fb::console
