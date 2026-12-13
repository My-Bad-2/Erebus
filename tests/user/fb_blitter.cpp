#include <string.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <maths.hpp>
#include <simd.hpp>
#include <span>
#include <vector.hpp>

#include "fb/backend.hpp"
#include "fb/blitter.hpp"
#include "fb/dirty.hpp"
#include "ktest.hpp"

namespace user::testing {
namespace {
using fb::DirtyRegion;
using fb::PixelFormat;
using fb::PixelKind;
using fb::Rect;

constexpr std::uint8_t CANARY{0xA5};

void fill_pattern(std::span<std::uint8_t> buf, std::uint32_t seed) noexcept {
  for (std::size_t i = 0; i < buf.size(); ++i) {
    buf[i] = static_cast<std::uint8_t>(((i * 131u) ^ (seed * 17u) ^ (i >> 3)) & 0xFFu);
  }
}

[[nodiscard]] bool all_canary(std::span<const std::uint8_t> buf) noexcept {
  for (std::uint8_t b : buf) {
    if (b != CANARY) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] constexpr std::uint32_t swap_rb_ref(std::uint32_t px) noexcept {
  return ((px & 0x00FF0000u) >> 16) | (px & 0xFF00FF00u) | ((px & 0x000000FFu) << 16);
}
}  // namespace

KTEST(FbBlitter, rect_clip_and_unite) {
  const Rect inside = Rect{10, 20, 30, 40}.clip(100, 100);
  KEXPECT_EQ(inside.x, 10u);
  KEXPECT_EQ(inside.y, 20u);
  KEXPECT_EQ(inside.w, 30u);
  KEXPECT_EQ(inside.h, 40u);

  const Rect clamped = Rect{90, 80, 50, 50}.clip(100, 100);
  KEXPECT_EQ(clamped.x, 90u);
  KEXPECT_EQ(clamped.y, 80u);
  KEXPECT_EQ(clamped.w, 10u);
  KEXPECT_EQ(clamped.h, 20u);

  // Near-UINT32_MAX width/height must not wrap around.
  const Rect overflow = Rect{50, 50, ~std::uint32_t{0}, ~std::uint32_t{0}}.clip(100, 80);
  KEXPECT_EQ(overflow.w, 50u);
  KEXPECT_EQ(overflow.h, 30u);

  KEXPECT((Rect{.x = 100, .y = 0, .w = 10, .h = 10}.clip(100, 100).empty()));
  KEXPECT((Rect{.x = 0, .y = 100, .w = 10, .h = 10}.clip(100, 100).empty()));
  KEXPECT((Rect{.x = 10, .y = 10, .w = 0, .h = 10}.clip(100, 100).empty()));

  const Rect u = Rect{10, 20, 30, 40}.unite(Rect{25, 5, 50, 10});
  KEXPECT_EQ(u.x, 10u);
  KEXPECT_EQ(u.y, 5u);
  KEXPECT_EQ(u.w, 65u);
  KEXPECT_EQ(u.h, 55u);
}

KTEST(FbBlitter, pixel_format_classification_and_packing) {
  auto make_fb = [](std::uint16_t bpp, std::uint8_t rs, std::uint8_t rsh, std::uint8_t gs,
                    std::uint8_t gsh, std::uint8_t bs, std::uint8_t bsh) {
    sys::BootInfo::Framebuffer fb{};
    fb.bpp = bpp;
    fb.red_mask_size = rs;
    fb.red_mask_shift = rsh;
    fb.green_mask_size = gs;
    fb.green_mask_shift = gsh;
    fb.blue_mask_size = bs;
    fb.blue_mask_shift = bsh;
    return PixelFormat::from_boot_info(fb);
  };

  KEXPECT_EQ(make_fb(32, 8, 16, 8, 8, 8, 0).kind, PixelKind::Bgrx8888);
  KEXPECT_EQ(make_fb(32, 8, 0, 8, 8, 8, 16).kind, PixelKind::Rgbx8888);
  KEXPECT_EQ(make_fb(24, 8, 16, 8, 8, 8, 0).kind, PixelKind::Bgr888);
  KEXPECT_EQ(make_fb(24, 8, 0, 8, 8, 8, 16).kind, PixelKind::Rgb888);

  const PixelFormat rgb565 = make_fb(16, 5, 11, 6, 5, 5, 0);
  KEXPECT_EQ(rgb565.kind, PixelKind::CustomMask);
  KEXPECT_EQ(rgb565.bytes_per_pixel(), 2u);
  KEXPECT_EQ(rgb565.pack_from_bgrx(0x00FF0000u), 0xF800u);  // Pure red
  KEXPECT_EQ(rgb565.pack_from_bgrx(0x0000FF00u), 0x07E0u);  // Pure green
  KEXPECT_EQ(rgb565.pack_from_bgrx(0x000000FFu), 0x001Fu);  // Pure blue
  KEXPECT_EQ(rgb565.pack_from_bgrx(0x00FFFFFFu), 0xFFFFu);

  constexpr PixelFormat rgb10 = make_fb(32, 10, 20, 10, 10, 10, 0);
  KEXPECT_EQ(rgb10.kind, PixelKind::CustomMask);
  KEXPECT_EQ(rgb10.pack_from_bgrx(0x00804020u), (0x200u << 20) | (0x100u << 10) | 0x080u);
}

KTEST(FbBlitter, dirty_region_keeps_distant_rects_disjoint) {
  DirtyRegion<16> dirty{};
  // Top status bar and bottom console line must not collapse into a full-screen rect.
  dirty.add({0, 0, 1920, 32}, 1920, 1080);
  dirty.add({0, 1048, 1920, 32}, 1920, 1080);

  KEXPECT_EQ(dirty.size(), 2u);
  KEXPECT_EQ(dirty.rects()[0].area() + dirty.rects()[1].area(), 1920ull * 64ull);
}

KTEST(FbBlitter, dirty_region_coalesces_adjacent_and_contained) {
  DirtyRegion<16> dirty{};
  dirty.add({10, 10, 16, 16}, 800, 600);
  dirty.add({26, 10, 16, 16}, 800, 600);  // Adjacent glyph
  KEXPECT_EQ(dirty.size(), 1u);
  KEXPECT_EQ(dirty.rects()[0].x, 10u);
  KEXPECT_EQ(dirty.rects()[0].w, 32u);

  // Fully contained rect is a no-op.
  dirty.add({14, 12, 8, 8}, 800, 600);
  KEXPECT_EQ(dirty.size(), 1u);
  KEXPECT_EQ(dirty.rects()[0].w, 32u);

  // Superset absorbs existing rects.
  dirty.add({0, 0, 64, 64}, 800, 600);
  KEXPECT_EQ(dirty.size(), 1u);
  KEXPECT_EQ(dirty.rects()[0].x, 0u);
  KEXPECT_EQ(dirty.rects()[0].w, 64u);
}

KTEST(FbBlitter, dirty_region_overflow_preserves_coverage) {
  DirtyRegion<8> dirty{};
  std::array<Rect, 12> added{};

  // 12 widely separated 8x8 rects (100 px apart) force capacity merges.
  for (std::size_t i = 0; i < added.size(); ++i) {
    added[i] = {static_cast<std::uint32_t>(i * 100u), static_cast<std::uint32_t>(i * 100u), 8, 8};
    dirty.add(added[i], 2000, 2000);
  }

  KEXPECT_EQ(dirty.size(), 8u);
  for (const Rect& req : added) {
    bool covered = false;
    for (const Rect& out : dirty.rects()) {
      if (out.contains(req)) {
        covered = true;
        break;
      }
    }
    KEXPECT(covered);
  }
}

KTEST(FbBlitter, stream_copy_alignment_and_lengths) {
  constexpr std::size_t GUARD = 64;
  constexpr std::size_t MAX_LEN = 1024;
  alignas(64) std::array<std::uint8_t, MAX_LEN + 128> src{};
  alignas(64) std::array<std::uint8_t, GUARD + MAX_LEN + 128 + GUARD> dst{};

  fill_pattern(src, 0x1337u);

  constexpr std::array<std::size_t, 12> OFFSETS = {0, 1, 3, 4, 7, 8, 12, 15, 16, 20, 31, 48};
  constexpr std::array<std::size_t, 19> LENGTHS = {0,  1,  3,  4,  7,  8,   15,  16,  17,  31,
                                                   32, 33, 63, 64, 65, 127, 128, 257, 1024};

  for (const std::size_t dst_off : OFFSETS) {
    for (const std::size_t len : LENGTHS) {
      ulib::memset(dst.data(), static_cast<int>(CANARY), dst.size());

      std::uint8_t* const target = dst.data() + GUARD + dst_off;
      const std::uint8_t* const source = src.data() + (dst_off & 7u);

      fb::blitter::stream_copy(target, source, len);
      ulib::simd::sfence();

      KREQUIRE_BYTES_EQ((std::span<const std::uint8_t>{target, len}),
                        (std::span<const std::uint8_t>{source, len}));
      KREQUIRE(all_canary({dst.data(), GUARD + dst_off}));
      KREQUIRE(all_canary({target + len, dst.size() - (GUARD + dst_off + len)}));
    }
  }
}

KTEST(FbBlitter, stream_swap_rb_alignment_and_lengths) {
  constexpr std::size_t GUARD = 64;
  constexpr std::size_t MAX_PX = 256;
  alignas(64) std::array<std::uint32_t, MAX_PX + 16> src{};
  alignas(64) std::array<std::uint32_t, MAX_PX + 16> expected{};
  alignas(64) std::array<std::uint8_t, GUARD + (MAX_PX + 16) * 4 + GUARD> dst{};

  for (std::size_t i = 0; i < src.size(); ++i) {
    const std::uint32_t px = static_cast<std::uint32_t>(
        0xAB000000u | ((i * 7u & 0xFFu) << 16) | ((i * 13u & 0xFFu) << 8) | (i * 29u & 0xFFu));
    src[i] = px;
    expected[i] = swap_rb_ref(px);
  }

  constexpr std::array<std::size_t, 8> BYTE_OFFSETS = {0, 4, 8, 12, 16, 20, 28, 60};
  constexpr std::array<std::size_t, 14> PIXELS = {0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 32, 65, 256};

  for (const std::size_t off : BYTE_OFFSETS) {
    for (const std::size_t count : PIXELS) {
      ulib::memset(dst.data(), static_cast<int>(CANARY), dst.size());

      std::uint8_t* const target = dst.data() + GUARD + off;
      const auto* const source = reinterpret_cast<const std::uint8_t*>(src.data());
      const std::size_t bytes = count * 4;

      fb::blitter::stream_swap_rb(target, source, count);
      ulib::simd::sfence();

      KREQUIRE_BYTES_EQ((std::span<const std::uint8_t>{target, bytes}),
                        (std::span<const std::uint8_t>{
                            reinterpret_cast<const std::uint8_t*>(expected.data()), bytes}));
      KREQUIRE(all_canary({dst.data(), GUARD + off}));
      KREQUIRE(all_canary({target + bytes, dst.size() - (GUARD + off + bytes)}));
    }
  }
}

KTEST(FbBlitter, partial_2d_blit_unaligned_pitch) {
  // Non-power-of-two width and unaligned destination pitch (556 % 16 == 12).
  constexpr std::uint32_t W = 137;
  constexpr std::uint32_t H = 32;
  constexpr std::uint32_t SRC_PITCH = W * 4;
  constexpr std::uint32_t DST_PITCH = 556;

  ulib::Vector<std::uint8_t> src_buf;
  ulib::Vector<std::uint8_t> dst_buf;
  KREQUIRE(src_buf.resize(static_cast<std::size_t>(SRC_PITCH) * H));
  KREQUIRE(dst_buf.resize(static_cast<std::size_t>(DST_PITCH) * H));

  fill_pattern(src_buf.view(), 0xCAFEu);
  ulib::memset(dst_buf.view().data(), static_cast<int>(CANARY), dst_buf.size());

  const Rect dirty = {.x = 19, .y = 5, .w = 43, .h = 11};
  const std::uint32_t x0 = ulib::maths::align_down(dirty.x, 16u);
  const std::uint32_t x1 = std::min(ulib::maths::align_up(dirty.x + dirty.w, 16u), W);
  const std::size_t span_bytes = static_cast<std::size_t>(x1 - x0) * 4;

  for (std::uint32_t row = dirty.y; row < dirty.y + dirty.h; ++row) {
    const std::uint8_t* s =
        src_buf.view().data() + static_cast<std::size_t>(row) * SRC_PITCH + x0 * 4;
    std::uint8_t* d = dst_buf.view().data() + static_cast<std::size_t>(row) * DST_PITCH + x0 * 4;
    fb::blitter::stream_copy(d, s, span_bytes);
  }
  ulib::simd::sfence();

  for (std::uint32_t row = 0; row < H; ++row) {
    const std::uint8_t* d_row = dst_buf.view().data() + static_cast<std::size_t>(row) * DST_PITCH;
    const std::uint8_t* s_row = src_buf.view().data() + static_cast<std::size_t>(row) * SRC_PITCH;

    if (row < dirty.y || row >= dirty.y + dirty.h) {
      KREQUIRE(all_canary({d_row, DST_PITCH}));
    } else {
      KREQUIRE(all_canary({d_row, x0 * 4}));
      KREQUIRE_BYTES_EQ((std::span<const std::uint8_t>{d_row + x0 * 4, span_bytes}),
                        (std::span<const std::uint8_t>{s_row + x0 * 4, span_bytes}));
      KREQUIRE(all_canary({d_row + x1 * 4, DST_PITCH - x1 * 4}));
    }
  }
}
}  // namespace user::testing