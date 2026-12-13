#pragma once

#include <array>
#include <cstdint>

namespace user::fb::console {
[[nodiscard]] constexpr std::uint32_t bgrx(std::uint8_t r, std::uint8_t g,
                                           std::uint8_t b) noexcept {
  return (static_cast<std::uint32_t>(r) << 16) | (static_cast<std::uint32_t>(g) << 8) |
         static_cast<std::uint32_t>(b);
}

[[nodiscard]] constexpr std::uint32_t dim_color(std::uint32_t px) noexcept {
  // Halfs the brightness of an RGB pixel
  return (px >> 1) & 0x007F7F7F;
}

struct Theme {
  std::uint32_t default_fg;
  std::uint32_t default_bg;
  std::array<std::uint32_t, 16> ansi;
};

// High-contrast dark slate palette (BGRX8888).
inline constexpr Theme kDefaultTheme{
    .default_fg = bgrx(0xE2, 0xE8, 0xF0),
    .default_bg = bgrx(0x0F, 0x14, 0x1B),
    .ansi =
        {
            bgrx(0x1E, 0x29, 0x3B),  // 0  Black
            bgrx(0xEF, 0x44, 0x44),  // 1  Red
            bgrx(0x22, 0xC5, 0x5E),  // 2  Green
            bgrx(0xEA, 0xB3, 0x08),  // 3  Yellow
            bgrx(0x3B, 0x82, 0xF6),  // 4  Blue
            bgrx(0xA8, 0x55, 0xF7),  // 5  Magenta
            bgrx(0x06, 0xB6, 0xD4),  // 6  Cyan
            bgrx(0xCB, 0xD5, 0xE1),  // 7  White
            bgrx(0x64, 0x74, 0x8B),  // 8  Bright Black
            bgrx(0xF8, 0x71, 0x71),  // 9  Bright Red
            bgrx(0x4A, 0xDE, 0x80),  // 10 Bright Green
            bgrx(0xFA, 0xCC, 0x15),  // 11 Bright Yellow
            bgrx(0x60, 0xA5, 0xFA),  // 12 Bright Blue
            bgrx(0xC0, 0x84, 0xFC),  // 13 Bright Magenta
            bgrx(0x22, 0xD3, 0xEE),  // 14 Bright Cyan
            bgrx(0xF8, 0xFA, 0xFC),  // 15 Bright White
        },
};

[[nodiscard]] constexpr std::uint32_t resolve_xterm_256(
    std::uint8_t idx, const Theme& theme = kDefaultTheme) noexcept {
  if (idx < 16) {
    return theme.ansi[idx];
  }

  if (idx < 232) {
    const std::uint8_t n = static_cast<std::uint8_t>(idx - 16);
    const std::uint8_t r_i = static_cast<std::uint8_t>(n / 36);
    const std::uint8_t g_i = static_cast<std::uint8_t>((n / 6) % 6);
    const std::uint8_t b_i = static_cast<std::uint8_t>(n % 6);
    constexpr std::array<std::uint8_t, 6> kLevels{0, 95, 135, 175, 215, 255};
    return bgrx(kLevels[r_i], kLevels[g_i], kLevels[b_i]);
  }

  const std::uint8_t gray = static_cast<std::uint8_t>(8 + (idx - 232) * 10);
  return bgrx(gray, gray, gray);
}

enum CellFlags : std::uint8_t {
  CELL_NONE = 0,
  CELL_BOLD = 1u << 0,
  CELL_DIM = 1u << 1,
  CELL_INVERSE = 1u << 2,
  CELL_UNDERLINE = 1u << 3,
};

struct Cell {
  std::uint32_t fg{kDefaultTheme.default_fg};
  std::uint32_t bg{kDefaultTheme.default_bg};
  unsigned char ch{' '};
  std::uint8_t flags{CELL_NONE};
  std::uint16_t pad{0};

  [[nodiscard]] constexpr bool operator==(const Cell&) const noexcept = default;
};
static_assert(sizeof(Cell) == 12);
}  // namespace user::fb::console