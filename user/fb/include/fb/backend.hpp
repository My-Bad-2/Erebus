#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::fb {
struct Rect {
  std::uint32_t x{0};
  std::uint32_t y{0};
  std::uint32_t w{0};
  std::uint32_t h{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return w == 0 || h == 0; }
  [[nodiscard]] constexpr std::uint64_t right() const noexcept { return std::uint64_t{x} + w; }
  [[nodiscard]] constexpr std::uint64_t bottom() const noexcept { return std::uint64_t{y} + h; }
  [[nodiscard]] constexpr std::uint64_t area() const noexcept { return std::uint64_t{w} * h; }

  [[nodiscard]] constexpr Rect clip(std::uint32_t max_w, std::uint32_t max_h) const noexcept {
    if (empty() || x >= max_w || y >= max_h) {
      return {};
    }

    return {
        .x = x,
        .y = y,
        .w = static_cast<std::uint32_t>(std::min<std::uint64_t>(right(), max_w) - x),
        .h = static_cast<std::uint32_t>(std::min<std::uint64_t>(bottom(), max_h) - y),
    };
  }

  [[nodiscard]] constexpr bool contains(const Rect& o) const noexcept {
    return !o.empty() && x <= o.x && y <= o.y && right() >= o.right() && bottom() >= o.bottom();
  }

  [[nodiscard]] constexpr Rect unite(const Rect& o) const noexcept {
    if (empty()) {
      return o;
    }

    if (o.empty()) {
      return *this;
    }

    const std::uint32_t nx = std::min(x, o.x);
    const std::uint32_t ny = std::min(y, o.y);
    const std::uint64_t w = std::max(right(), o.right()) - nx;
    const std::uint64_t h = std::max(bottom(), o.bottom()) - ny;
    return {
        .x = nx,
        .y = ny,
        .w = static_cast<std::uint32_t>(std::min<std::uint64_t>(w, ~std::uint32_t{0})),
        .h = static_cast<std::uint32_t>(std::min<std::uint64_t>(h, ~std::uint32_t{0})),
    };
  }
};

enum class PixelKind : std::uint8_t { Bgrx8888, Rgbx8888, Bgr888, Rgb888, CustomMask };

struct PixelFormat {
  PixelKind kind{PixelKind::Bgrx8888};
  std::uint16_t bpp{32};
  std::uint8_t r_size{8}, r_shift{16};
  std::uint8_t g_size{8}, g_shift{8};
  std::uint8_t b_size{8}, b_shift{0};

  [[nodiscard]] static constexpr PixelFormat from_boot_info(
      const sys::BootInfo::Framebuffer& fb) noexcept {
    PixelFormat f{
        .kind = PixelKind::CustomMask,
        .bpp = fb.bpp,
        .r_size = fb.red_mask_size,
        .r_shift = fb.red_mask_shift,
        .g_size = fb.green_mask_size,
        .g_shift = fb.green_mask_shift,
        .b_size = fb.blue_mask_size,
        .b_shift = fb.blue_mask_shift,
    };

    const bool is_888 = f.r_size == 8 && f.g_size == 8 && f.b_size == 8;
    if (is_888 && f.bpp == 32) {
      if (f.r_shift == 16 && f.g_shift == 8 && f.b_shift == 0) {
        f.kind = PixelKind::Bgrx8888;
      } else if (f.r_shift == 0 && f.g_shift == 8 && f.b_shift == 16) {
        f.kind = PixelKind::Rgbx8888;
      }
    } else if (is_888 && f.bpp == 24) {
      if (f.r_shift == 16 && f.g_shift == 8 && f.b_shift == 0) {
        f.kind = PixelKind::Bgr888;
      } else if (f.r_shift == 0 && f.g_shift == 8 && f.b_shift == 16) {
        f.kind = PixelKind::Rgb888;
      }
    }

    return f;
  }

  [[nodiscard]] constexpr std::uint32_t bytes_per_pixel() const noexcept { return bpp / 8; }

  // Packs a canonical 0x00RRGGBB (Bgrx8888) pixel into this format's native representation.
  [[nodiscard]] constexpr std::uint32_t pack_from_bgrx(std::uint32_t bgrx) const noexcept {
    const auto pack_channel = [](std::uint32_t c8, std::uint8_t bits,
                                 std::uint8_t shift) constexpr noexcept -> std::uint32_t {
      if (bits == 0 || bits > 32 || shift >= 32) {
        return 0;
      }

      const std::uint32_t scaled = bits >= 8 ? (c8 << (bits - 8)) : (c8 >> (8 - bits));
      return scaled << shift;
    };

    return pack_channel((bgrx >> 16) & 0xFF, r_size, r_shift) |
           pack_channel((bgrx >> 8) & 0xFF, g_size, g_shift) |
           pack_channel(bgrx & 0xFF, b_size, b_shift);
  }
};

struct DisplayInfo {
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t pitch{0};
  PixelFormat format{};
  std::uint16_t edid_width_mm{0};
  std::uint16_t edid_height_mm{0};
  std::uint8_t rotation{0};
};

// Canonical Write-Back RAM surface (32-bpp BGRX8888).
struct SurfaceView {
  const std::uint8_t* data{nullptr};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t pitch{0};
};

struct MutableSurfaceView {
  std::uint8_t* data{nullptr};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t pitch{0};  // Row stride in bytes

  [[nodiscard]] constexpr SurfaceView as_view() const noexcept {
    return SurfaceView{.data = data, .width = width, .height = height, .pitch = pitch};
  }
};

class DisplayBackend {
 public:
  virtual ~DisplayBackend() noexcept = default;
  [[nodiscard]] virtual const DisplayInfo& info() const noexcept = 0;
  [[nodiscard]] virtual sys::Result<void> present(const SurfaceView& src,
                                                  std::span<const Rect> dirty) noexcept = 0;
  virtual void wait_vblank() noexcept {}
};
}  // namespace user::fb