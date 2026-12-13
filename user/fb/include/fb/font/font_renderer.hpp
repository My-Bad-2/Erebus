#pragma once

#include <string.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <simd.hpp>
#include <string_view>

#include "fb/backend.hpp"
#include "fb/font/font.hpp"

namespace user::fb {
// Builds a compile-time lookup table mapping an 8-bit MSB-first glyph row to an LSB-first pixel
// bitmask, scaled horizontally by `Scale`.
template <std::uint32_t Scale>
  requires(Scale == 1 || Scale == 2)
consteval std::array<std::uint16_t, 256> make_mask_lut() noexcept {
  constexpr std::uint32_t kNumByteValues = 256;
  constexpr std::uint32_t kMsbMask = 0x80;                    // Bit 7 (leftmost pixel in font data)
  constexpr std::uint32_t kPixelRunMask = (1u << Scale) - 1;  // 0b1 for 1x, 0b11 for 2x

  std::array<std::uint16_t, kNumByteValues> lut{};

  for (std::uint32_t byte_val = 0; byte_val < kNumByteValues; ++byte_val) {
    constexpr std::uint32_t kPixelsPerByte = 8;
    std::uint16_t lsb_mask = 0;

    // Walk pixels from left (px = 0, MSB) to right (px = 7, LSB)
    for (std::uint32_t px = 0; px < kPixelsPerByte; ++px) {
      if ((byte_val & (kMsbMask >> px)) != 0) {
        // Place the scaled pixel run in LSB-first order (px = 0 -> bit 0)
        const std::uint32_t target_bit = px * Scale;
        lsb_mask |= static_cast<std::uint16_t>(kPixelRunMask << target_bit);
      }
    }

    lut[byte_val] = lsb_mask;
  }

  return lut;
}

struct TextStyle {
  std::uint32_t fg{0x00FFFFFF};
  std::uint32_t bg{0x00000000};
  std::uint32_t scale{1};
  bool underline{false};
};

class FontRenderer {
  BitmapFont m_font;

  static constexpr auto kMaskLut1x = make_mask_lut<1u>();
  static constexpr auto kMaskLut2x = make_mask_lut<2u>();

  // Fast glyph rasterizer for 8px-wide fonts at 1x or 2x integer scale.
  template <std::uint32_t Scale>
  void rasterize(const MutableSurfaceView& dest, std::uint32_t dst_x, std::uint32_t dst_y,
                 const std::uint8_t* glyph, const TextStyle& style) const noexcept {
    static_assert(Scale == 1 || Scale == 2, "Fast path only supports 1x and 2x scale");

    // Derive vector dimensions to cover one scaled glyph row (8 or 16 pixels)
    constexpr std::size_t kScaledWidthPx = 8 * Scale;
    constexpr std::size_t kScaledRowBytes = kScaledWidthPx * sizeof(std::uint32_t);
    constexpr std::size_t kVecWidthBytes =
        std::min<std::size_t>(ulib::simd::NativeSimd::kWidth, kScaledRowBytes);

    using SimdBackend = ulib::simd::Simd<kVecWidthBytes>;
    constexpr std::size_t kPixelsPerVec = SimdBackend::kWidth / sizeof(std::uint32_t);
    constexpr std::size_t kVecsPerRow = kScaledWidthPx / kPixelsPerVec;
    constexpr auto& kMaskLut = (Scale == 1) ? kMaskLut1x : kMaskLut2x;

    const auto fg_vec = SimdBackend::broadcast_u32(style.fg);
    const auto bg_vec = SimdBackend::broadcast_u32(style.bg);
    const std::uint32_t glyph_height = m_font.height();
    const std::uint32_t underline_row = glyph_height - 1u;
    const std::size_t pitch = dest.pitch;

    std::uint8_t* dest_row = dest.data + static_cast<std::size_t>(dst_y) * pitch +
                             static_cast<std::size_t>(dst_x) * sizeof(std::uint32_t);

    for (std::uint32_t row = 0; row < glyph_height; ++row, dest_row += pitch * Scale) {
      std::array<typename SimdBackend::Vec, kVecsPerRow> row_vecs;

      // Build pixel vectors for this glyph row
      if (style.underline && row == underline_row) [[unlikely]] {
        row_vecs.fill(fg_vec);
      } else {
        const std::uint16_t scaled_mask = kMaskLut[glyph[row]];

        for (std::size_t vec_idx = 0u; vec_idx < kVecsPerRow; ++vec_idx) {
          auto chunk_mask = static_cast<std::uint16_t>(scaled_mask >> (vec_idx * kPixelsPerVec));
          row_vecs[vec_idx] = SimdBackend::expand_bits_u32(chunk_mask, fg_vec, bg_vec);
        }
      }

      // Store the row vectors across `Scale` vertical scanlines
      for (std::size_t scale_y = 0; scale_y < Scale; ++scale_y) {
        std::uint8_t* const scanline = dest_row + scale_y * pitch;
        for (std::size_t vec_idx = 0; vec_idx < kVecsPerRow; ++vec_idx) {
          SimdBackend::store(scanline + vec_idx * kVecWidthBytes, row_vecs[vec_idx]);
        }
      }
    }
  }

  // Scalar fallback rasterizer supporting arbitrary glyph widths, scales, and surface clipping.
  void rasterize_general(const MutableSurfaceView& dest, std::uint32_t dst_x, std::uint32_t dst_y,
                         const std::uint8_t* glyph, const TextStyle& style) const noexcept {
    const std::uint32_t scale = style.scale;
    const std::uint32_t glyph_width = m_font.width();
    const std::uint32_t glyph_height = m_font.height();
    const std::uint32_t glyph_row_bytes = m_font.row_bytes();
    const std::uint32_t underline_row = glyph_height - 1;
    const std::size_t pitch = dest.pitch;
    const std::size_t x_off_bytes = static_cast<std::size_t>(dst_x) * sizeof(std::uint32_t);

    // Clamp horizontal draw width to the right edge of the destination surface
    const std::uint64_t avail_width = dest.width - dst_x;
    const std::uint64_t scaled_width = static_cast<std::uint64_t>(glyph_width) * scale;
    const auto draw_width = static_cast<std::uint32_t>(std::min(scaled_width, avail_width));

    for (std::uint32_t row = 0; row < glyph_height; ++row) {
      auto base_y64 = static_cast<std::uint64_t>(dst_y) + static_cast<std::uint64_t>(row) * scale;
      if (base_y64 >= dest.height) {
        break;  // Remaining rows fall completely below the bottom edge
      }

      const auto base_y = static_cast<std::uint32_t>(base_y64);
      const std::uint8_t* src_bits = glyph + static_cast<std::size_t>(row) * glyph_row_bytes;
      auto* first_scanline = reinterpret_cast<std::uint32_t*>(
          dest.data + static_cast<std::size_t>(base_y) * pitch + x_off_bytes);

      // Render the first scanline of this glyph row
      if (style.underline && row == underline_row) [[unlikely]] {
        std::fill_n(first_scanline, draw_width, style.fg);
      } else {
        std::uint32_t out_x = 0;
        for (std::uint32_t col = 0; col < glyph_width && out_x < draw_width; ++col) {
          const std::uint8_t byte_val = src_bits[col >> 3];
          const auto bit_mask = static_cast<std::uint8_t>(0x80u >> (col & 7));
          const bool is_pixel_set = (byte_val & bit_mask) != 0;
          const std::uint32_t color = is_pixel_set ? style.fg : style.bg;

          for (std::uint32_t scale_x = 0; scale_x < scale && out_x < draw_width; ++scale_x) {
            first_scanline[out_x++] = color;
          }
        }
      }

      // Vertically duplicate the rendered scanline (scale - 1) times
      const std::size_t copy_bytes = static_cast<std::size_t>(draw_width) * sizeof(std::uint32_t);
      for (std::uint32_t scale_y = 1; scale_y < scale && (base_y + scale_y) < dest.height;
           ++scale_y) {
        std::uint8_t* const dup_scanline =
            dest.data + static_cast<std::size_t>(base_y + scale_y) * pitch + x_off_bytes;
        ulib::memcpy(dup_scanline, first_scanline, copy_bytes);
      }
    }
  }

 public:
  explicit constexpr FontRenderer(const BitmapFont& font) noexcept : m_font(font) {}

  [[nodiscard]] const BitmapFont& font() const noexcept { return m_font; }
  [[nodiscard]] std::uint32_t cell_width(std::uint32_t scale) const noexcept {
    return m_font.width() * scale;
  }

  [[nodiscard]] std::uint32_t cell_height(std::uint32_t scale) const noexcept {
    return m_font.height() * scale;
  }

  [[nodiscard]] std::uint32_t measure_width(std::string_view text,
                                            std::uint32_t scale) const noexcept {
    const std::uint64_t w = static_cast<std::uint64_t>(text.size()) * m_font.width() * scale;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(w, ~std::uint32_t{0}));
  }

  // Caller guarantees valid 8px font, aligned surface, and in-bounds destination cell.
  template <std::uint32_t Scale>
  void draw_glyph_unchecked(const MutableSurfaceView& dest, std::uint32_t dst_x,
                            std::uint32_t dst_y, std::uint8_t ch,
                            const TextStyle& style) const noexcept {
    rasterize<Scale>(dest, dst_x, dst_y, m_font.glyph(ch), style);
  }

  void draw_glyph(const MutableSurfaceView& dest, std::uint32_t dst_x, std::uint32_t dst_y,
                  std::uint8_t ch, const TextStyle& style) const noexcept {
    const std::uint8_t* const glyph = m_font.glyph(ch);
    const std::size_t min_pitch = static_cast<std::size_t>(dest.width) * sizeof(std::uint32_t);

    if (glyph == nullptr || dest.data == nullptr || style.scale == 0) [[unlikely]] {
      return;
    }

    if (dst_x >= dest.width || dst_y >= dest.height) [[unlikely]] {
      return;
    }

    if (dest.pitch < min_pitch || (dest.pitch % sizeof(std::uint32_t)) != 0 ||
        (reinterpret_cast<std::uintptr_t>(dest.data) % alignof(std::uint32_t)) != 0) [[unlikely]] {
      return;
    }

    const std::uint32_t scale = style.scale;
    const std::uint32_t rem_w = dest.width - dst_x;
    const std::uint32_t rem_h = dest.height - dst_y;

    if (m_font.width() == 8 && m_font.row_bytes() == 1) [[likely]] {
      if (scale == 1 && rem_w >= 8u && rem_h >= m_font.height()) {
        rasterize<1>(dest, dst_x, dst_y, glyph, style);
        return;
      }

      if (scale == 2 && rem_w >= 16 && rem_h >= m_font.height() * 2) {
        rasterize<2>(dest, dst_x, dst_y, glyph, style);
        return;
      }
    }

    rasterize_general(dest, dst_x, dst_y, glyph, style);
  }

  std::uint32_t draw_text(const MutableSurfaceView& dest, std::uint32_t dst_x, std::uint32_t dst_y,
                          std::string_view text, const TextStyle& style) const noexcept {
    if (!m_font.valid() || style.scale == 0u || dst_y >= dest.height) [[unlikely]] {
      return dst_x;
    }

    const std::uint64_t advance = static_cast<std::uint64_t>(m_font.width()) * style.scale;
    std::uint64_t cur_x = dst_x;
    for (const char ch : text) {
      if (cur_x >= dest.width) {
        break;
      }

      draw_glyph(dest, static_cast<std::uint32_t>(cur_x), dst_y, static_cast<unsigned char>(ch),
                 style);
      cur_x += advance;
    }

    return static_cast<std::uint32_t>(std::min<std::uint64_t>(cur_x, ~std::uint32_t{0}));
  }
};
}  // namespace user::fb