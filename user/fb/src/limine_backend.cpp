#include "fb/limine_backend.hpp"

#include <algorithm>
#include <math/maths.hpp>
#include <simd/simd.hpp>
#include <utility>

#include "fb/blitter.hpp"
#include "rt/startup.hpp"
#include "sys/syscalls.hpp"

namespace user::fb {
LimineFbBackend::LimineFbBackend(LimineFbBackend&& other) noexcept
    : m_info(other.m_info),
      m_mapping(std::exchange(other.m_mapping, nullptr)),
      m_vram(std::exchange(other.m_vram, nullptr)),
      m_stage(std::move(other.m_stage)) {}

LimineFbBackend& LimineFbBackend::operator=(LimineFbBackend&& other) noexcept {
  if (this != &other) {
    if (m_mapping != nullptr) {
      (void)sys::mem::unmap(m_mapping);
    }

    m_info = other.m_info;
    m_mapping = std::exchange(other.m_mapping, nullptr);
    m_vram = std::exchange(other.m_vram, nullptr);
    m_stage = std::move(other.m_stage);
  }

  return *this;
}

LimineFbBackend::~LimineFbBackend() noexcept {
  if (m_mapping != nullptr) {
    (void)sys::mem::unmap(m_mapping);
  }
}

sys::Result<LimineFbBackend> LimineFbBackend::create(
    const sys::BootInfo::Framebuffer& fb) noexcept {
  if (!rt::validate_framebuffer(fb)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto mapped = sys::dev::mmio_map(fb.mmio, 0, fb.mapped_bytes);
  if (!mapped) [[unlikely]] {
    return std::unexpected(mapped.error());
  }

  LimineFbBackend b{};
  b.m_info = {
      .width = fb.width,
      .height = fb.height,
      .pitch = fb.pitch,
      .format = PixelFormat::from_boot_info(fb),
      .edid_width_mm = fb.edid_width_mm,
      .edid_height_mm = fb.edid_height_mm,
      .rotation = fb.rotation,
  };

  b.m_mapping = *mapped;
  b.m_vram = static_cast<std::uint8_t*>(*mapped) + fb.page_offset;

  if (b.m_info.format.kind != PixelKind::Bgrx8888 && b.m_info.format.kind != PixelKind::Rgbx8888) {
    const auto row_bytes = static_cast<std::size_t>(fb.width) * b.m_info.format.bytes_per_pixel();
    if (!b.m_stage.resize(ulib::maths::align_up(row_bytes, 64u))) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }
  }

  return b;
}

void LimineFbBackend::blit_rect(const SurfaceView& src, Rect r) noexcept {
  const std::uint32_t max_w = std::min(m_info.width, src.width);
  const std::uint32_t max_h = std::min(m_info.height, src.height);
  r = r.clip(max_w, max_h);
  if (r.empty()) {
    return;
  }

  const PixelKind kind = m_info.format.kind;

  if (kind == PixelKind::Bgrx8888 || kind == PixelKind::Rgbx8888) {
    // Round [x0, x1) outward to 16-pixel (64-byte) cache-line boundaries for full WC bursts.
    const std::uint32_t x0 = ulib::maths::align_down(r.x, 16u);
    const std::uint32_t x1 = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(ulib::maths::align_up<std::uint64_t>(r.right(), 16u), max_w));
    const std::size_t span_px = x1 - x0;
    const std::size_t span_bytes = span_px * 4;
    const std::size_t byte_off = static_cast<std::size_t>(x0) * 4;

    const std::uint8_t* s = src.data + static_cast<std::size_t>(r.y) * src.pitch + byte_off;
    std::uint8_t* d = m_vram + static_cast<std::size_t>(r.y) * m_info.pitch + byte_off;

    if (x0 == 0 && span_bytes == src.pitch && src.pitch == m_info.pitch) {
      const std::size_t total_bytes = static_cast<std::size_t>(r.h) * m_info.pitch;
      if (kind == PixelKind::Bgrx8888) {
        blitter::stream_copy(d, s, total_bytes);
      } else {
        blitter::stream_swap_rb(d, s, total_bytes / 4);
      }

      return;
    }

    if (kind == PixelKind::Bgrx8888) {
      for (std::uint32_t row = 0; row < r.h; ++row, s += src.pitch, d += m_info.pitch) {
        blitter::stream_copy(d, s, span_bytes);
      }
    } else {
      for (std::uint32_t row = 0; row < r.h; ++row, s += src.pitch, d += m_info.pitch) {
        blitter::stream_swap_rb(d, s, span_px);
      }
    }

    return;
  }

  const std::uint32_t bpp_bytes = m_info.format.bytes_per_pixel();
  const auto span_bytes = static_cast<std::size_t>(r.w) * bpp_bytes;
  auto* stage = m_stage.view().data();

  for (std::uint32_t row = r.y; row < r.y + r.h; ++row) {
    const std::uint8_t* row_src =
        src.data + static_cast<std::size_t>(row) * src.pitch + static_cast<std::size_t>(r.x) * 4;
    std::uint8_t* out = stage;

    if (kind == PixelKind::Bgr888) {
      for (std::uint32_t i = 0; i < r.w; ++i, out += 3) {
        std::uint32_t px = 0;
        __builtin_memcpy(&px, row_src + static_cast<std::size_t>(i) * 4, 4);
        out[0] = static_cast<std::uint8_t>(px & 0xFF);
        out[1] = static_cast<std::uint8_t>((px >> 8) & 0xFF);
        out[2] = static_cast<std::uint8_t>((px >> 16) & 0xFF);
      }
    } else if (kind == PixelKind::Rgb888) {
      for (std::uint32_t i = 0; i < r.w; ++i, out += 3) {
        std::uint32_t px = 0;
        __builtin_memcpy(&px, row_src + static_cast<std::size_t>(i) * 4, 4);
        out[0] = static_cast<std::uint8_t>((px >> 16) & 0xFF);
        out[1] = static_cast<std::uint8_t>((px >> 8) & 0xFF);
        out[2] = static_cast<std::uint8_t>(px & 0xFF);
      }
    } else {
      for (std::uint32_t i = 0; i < r.w; ++i, out += bpp_bytes) {
        std::uint32_t px = 0;
        __builtin_memcpy(&px, row_src + static_cast<std::size_t>(i) * 4, 4);
        const std::uint32_t packed = m_info.format.pack_from_bgrx(px);
        __builtin_memcpy(out, &packed, bpp_bytes);
      }
    }

    std::uint8_t* d = m_vram + static_cast<std::size_t>(row) * m_info.pitch +
                      static_cast<std::size_t>(r.x) * bpp_bytes;
    blitter::stream_copy(d, stage, span_bytes);
  }
}

sys::Result<void> LimineFbBackend::present(const SurfaceView& src,
                                           std::span<const Rect> dirty) noexcept {
  const auto min_pitch = ulib::maths::checked_mul<std::uint64_t>(src.width, 4u);
  if (src.data == nullptr || !min_pitch || src.pitch < *min_pitch) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  for (const Rect& r : dirty) {
    blit_rect(src, r);
  }

  ulib::simd::sfence();
  return {};
}
}  // namespace user::fb