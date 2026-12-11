#pragma once

#include <string.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace user::fb {
struct Psf2Header {
  static constexpr std::uint32_t MAGIC = 0x864AB572u;

  std::uint32_t magic;
  std::uint32_t version;
  std::uint32_t header_size;
  std::uint32_t flags;
  std::uint32_t num_glyphs;
  std::uint32_t bytes_per_glyph;
  std::uint32_t height;
  std::uint32_t width;
};

class BitmapFont {
  const std::uint8_t* m_glyphs{nullptr};
  std::uint32_t m_width{8};
  std::uint32_t m_height{16};
  std::uint32_t m_row_bytes{1};
  std::uint32_t m_stride{16};
  std::uint32_t m_count{0};

 public:
  BitmapFont() noexcept = default;

  [[nodiscard]] bool load_psf2(std::span<const std::byte> blob) noexcept {
    if (blob.size() < sizeof(Psf2Header)) {
      return false;
    }

    Psf2Header hdr{};
    ulib::memcpy(&hdr, blob.data(), sizeof(hdr));

    if (hdr.magic != Psf2Header::MAGIC || hdr.version != 0) {
      return false;
    }

    if (hdr.header_size < sizeof(Psf2Header) || hdr.header_size > blob.size()) {
      return false;
    }

    const bool valid_width = hdr.width > 0 && hdr.width <= 16;
    const bool valid_height = hdr.height > 0 && hdr.height <= 32;

    if (!valid_width || !valid_height || hdr.num_glyphs == 0) {
      return false;
    }

    const std::size_t row_bytes = (hdr.width + 7) / 8;
    if (hdr.bytes_per_glyph < row_bytes * hdr.height) {
      return false;
    }

    const std::size_t data_bytes = blob.size() - hdr.header_size;
    if (data_bytes / hdr.bytes_per_glyph < hdr.num_glyphs) {
      return false;
    }

    m_glyphs = reinterpret_cast<const std::uint8_t*>(blob.data() + hdr.header_size);
    m_width = hdr.width;
    m_height = hdr.height;
    m_row_bytes = static_cast<std::uint32_t>(row_bytes);
    m_stride = hdr.bytes_per_glyph;
    m_count = hdr.num_glyphs;
    return true;
  }

  void load_raw_8x16(std::span<const std::uint8_t> table) noexcept {
    m_glyphs = table.data();
    m_width = 8;
    m_height = 16;
    m_row_bytes = 1;
    m_stride = 16;
    m_count = static_cast<std::uint32_t>(table.size() / 16);
  }

  [[nodiscard]] bool valid() const noexcept {
    return m_glyphs != nullptr && m_count > 0 && m_width > 0 && m_height > 0;
  }

  [[nodiscard]] std::uint32_t width() const noexcept { return m_width; }
  [[nodiscard]] std::uint32_t height() const noexcept { return m_height; }
  [[nodiscard]] std::uint32_t row_bytes() const noexcept { return m_row_bytes; }
  [[nodiscard]] std::uint32_t glyph_count() const noexcept { return m_count; }

  // Returns pointer to the raw glyph bitmap (m_height * m_row_bytes readable), or nullptr if empty.
  [[nodiscard]] const std::uint8_t* glyph(std::uint8_t ch) const noexcept {
    if (!valid()) [[unlikely]] {
      return nullptr;
    }

    std::uint32_t idx = ch < m_count ? ch : (static_cast<std::uint32_t>('?') < m_count ? '?' : 0);
    return m_glyphs + static_cast<std::size_t>(idx) * m_stride;
  }
};
}  // namespace user::fb