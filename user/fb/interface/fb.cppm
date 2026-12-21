export module erebus.svc.fb;

export import erebus.base;
export import erebus.containers;
export import erebus.format;
import erebus.libc;
export import erebus.rt;
import erebus.simd;
export import erebus.sys;
import std;

export namespace user::fb {
using Rect = rt::fb::DirtyRect;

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

    bool is_888 = f.r_size == 8 && f.g_size == 8 && f.b_size == 8;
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
    auto pack_channel = [](std::uint32_t c8, std::uint8_t bits,
                           std::uint8_t shift) constexpr noexcept -> std::uint32_t {
      if (bits == 0 || bits > 32 || shift >= 32) {
        return 0;
      }

      std::uint32_t scaled = bits >= 8 ? (c8 << (bits - 8)) : (c8 >> (8 - bits));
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

export namespace user::fb::blitter {
namespace detail {
[[gnu::always_inline]] inline void copy_scalar_wc(std::uint8_t*& dst, const std::uint8_t*& src,
                                                  std::size_t n) noexcept {
  for (; n >= 8; dst += 8, src += 8, n -= 8) {
    std::uint64_t v = 0;
    __builtin_memcpy(&v, src, 8);
    __builtin_memcpy(dst, &v, 8);
  }

  for (; n >= 4; dst += 4, src += 4, n -= 4) {
    std::uint32_t v = 0;
    __builtin_memcpy(&v, src, 4);
    __builtin_memcpy(dst, &v, 4);
  }

  while (n-- > 0) {
    *dst++ = *src++;
  }
}

[[gnu::always_inline]] inline void swap_rb_scalar_wc(std::uint8_t*& dst, const std::uint8_t*& src,
                                                     std::size_t bytes) noexcept {
  for (std::size_t i = 0; i < bytes; i += 4) {
    std::uint32_t px = 0;
    __builtin_memcpy(&px, src + i, 4);
    std::uint32_t out = ((px & 0x00FF0000) >> 16) | (px & 0xFF00FF00) | ((px & 0x000000FF) << 16);
    __builtin_memcpy(dst + i, &out, 4);
  }

  dst += bytes;
  src += bytes;
}

template <typename S>
[[nodiscard, gnu::always_inline]] S::Vec shuffle_swap_rb(typename S::Vec v) noexcept {
  using U8 [[gnu::vector_size(S::kWidth)]] = std::uint8_t;
  auto bytes = __builtin_bit_cast(U8, v);
  U8 out{};
  if constexpr (S::kWidth == 16) {
    out =
        __builtin_shufflevector(bytes, bytes, 2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  } else if constexpr (S::kWidth == 32) {
    out =
        __builtin_shufflevector(bytes, bytes, 2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
                                18, 17, 16, 19, 22, 21, 20, 23, 26, 25, 24, 27, 30, 29, 28, 31);
  } else {
    static_assert(S::kWidth == 64);
    out = __builtin_shufflevector(
        bytes, bytes, 2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15, 18, 17, 16, 19, 22, 21,
        20, 23, 26, 25, 24, 27, 30, 29, 28, 31, 34, 33, 32, 35, 38, 37, 36, 39, 42, 41, 40, 43, 46,
        45, 44, 47, 50, 49, 48, 51, 54, 53, 52, 55, 58, 57, 56, 59, 62, 61, 60, 63);
  }
  return __builtin_bit_cast(typename S::Vec, out);
}
}  // namespace detail

// Streams `bytes` from WB `src` into WC `dst`. Caller issues a single ulib::simd::sfence() once all
// dirty rects are written.
[[gnu::always_inline]] inline void stream_copy(std::uint8_t* dest, const std::uint8_t* src,
                                               std::size_t bytes) noexcept {
  if (bytes == 0) {
    return;
  }

  using S = ulib::simd::NativeSimd;
  constexpr std::size_t W = S::kWidth;
  constexpr std::size_t UNROLL = ulib::simd::isa::kTuning.unroll_bytes / W;
  constexpr std::size_t STRIDE = UNROLL * W;

  if (std::uintptr_t mis = reinterpret_cast<std::uintptr_t>(dest) & (W - 1); mis != 0) {
    std::size_t head = std::min(bytes, W - mis);
    detail::copy_scalar_wc(dest, src, head);
    bytes -= head;
  }

  for (; bytes >= STRIDE; dest += STRIDE, src += STRIDE, bytes -= STRIDE) {
    ulib::simd::prefetch_read<0>(src + STRIDE * 4);
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      std::array<S::Vec, UNROLL> v = {S::load(src + I * W)...};
      (S::stream_store(dest + I * W, v[I]), ...);
    }(std::make_index_sequence<UNROLL>{});
  }

  for (; bytes >= W; dest += W, src += W, bytes -= W) {
    S::stream_store(dest, S::load(src));
  }

  if (bytes > 0) {
    detail::copy_scalar_wc(dest, src, bytes);
  }
}

// Streams `pixels` 32-bpp BGRX8888 pixels from WB `src` into WC `dst` as RGBX8888.
[[gnu::always_inline]] inline void stream_swap_rb(std::uint8_t* dst, const std::uint8_t* src,
                                                  std::size_t pixels) noexcept {
  if (pixels == 0) {
    return;
  }

  using S = ulib::simd::NativeSimd;
  constexpr std::size_t W = S::kWidth;
  constexpr std::size_t UNROLL = ulib::simd::isa::kTuning.unroll_bytes / W;
  constexpr std::size_t STRIDE = UNROLL * W;
  std::size_t bytes = pixels * 4;

  // Non-4-byte-aligned destinations cannot be aligned to W in whole-pixel units.
  if ((reinterpret_cast<std::uintptr_t>(dst) & 3u) != 0) [[unlikely]] {
    detail::swap_rb_scalar_wc(dst, src, bytes);
    return;
  }

  std::uintptr_t mis = reinterpret_cast<std::uintptr_t>(dst) & (W - 1);
  if (mis != 0) {
    std::size_t head = std::min(bytes, W - mis);
    detail::swap_rb_scalar_wc(dst, src, head);
    bytes -= head;
  }

  for (; bytes >= STRIDE; dst += STRIDE, src += STRIDE, bytes -= STRIDE) {
    ulib::simd::prefetch_read<0>(src + STRIDE * 4);
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      (S::stream_store(dst + I * W, detail::shuffle_swap_rb<S>(S::load(src + I * W))), ...);
    }(std::make_index_sequence<UNROLL>{});
  }

  for (; bytes >= W; dst += W, src += W, bytes -= W) {
    S::stream_store(dst, detail::shuffle_swap_rb<S>(S::load(src)));
  }

  if (bytes > 0) {
    detail::swap_rb_scalar_wc(dst, src, bytes);
  }
}

// Fills `count` 32-bpp pixels in WB RAM using aligned SIMD vector stores.
[[gnu::always_inline]] inline void fill_u32(std::uint32_t* dst, std::size_t count,
                                            std::uint32_t color) noexcept {
  if (count == 0) {
    return;
  }

  using S = ulib::simd::NativeSimd;
  constexpr std::size_t W = S::kWidth;
  constexpr std::size_t UNROLL = ulib::simd::isa::kTuning.unroll_bytes / W;
  constexpr std::size_t STRIDE = UNROLL * W;

  auto* out = reinterpret_cast<std::uint8_t*>(dst);
  std::size_t bytes = count * sizeof(std::uint32_t);

  if ((reinterpret_cast<std::uintptr_t>(out) & 3u) == 0) [[likely]] {
    while ((reinterpret_cast<std::uintptr_t>(out) & (W - 1)) != 0 && bytes >= 4) {
      __builtin_memcpy(out, &color, 4);
      out += 4;
      bytes -= 4;
    }

    if (bytes >= W) {
      auto vec = S::broadcast_u32(color);
      for (; bytes >= STRIDE; out += STRIDE, bytes -= STRIDE) {
        [&]<std::size_t... I>(std::index_sequence<I...>) {
          (S::store_aligned(out + I * W, vec), ...);
        }(std::make_index_sequence<UNROLL>{});
      }

      for (; bytes >= W; out += W, bytes -= W) {
        S::store_aligned(out, vec);
      }
    }
  }

  for (; bytes >= 4; out += 4, bytes -= 4) {
    __builtin_memcpy(out, &color, 4);
  }
}
}  // namespace user::fb::blitter

export namespace user::fb::console {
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
    std::uint8_t n = static_cast<std::uint8_t>(idx - 16);
    std::uint8_t r_i = static_cast<std::uint8_t>(n / 36);
    std::uint8_t g_i = static_cast<std::uint8_t>((n / 6) % 6);
    std::uint8_t b_i = static_cast<std::uint8_t>(n % 6);
    constexpr std::array<std::uint8_t, 6> kLevels{0, 95, 135, 175, 215, 255};
    return bgrx(kLevels[r_i], kLevels[g_i], kLevels[b_i]);
  }

  std::uint8_t gray = static_cast<std::uint8_t>(8 + (idx - 232) * 10);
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

export namespace user::fb::console {
struct CsiCommand {
  std::span<const std::uint16_t> params;
  char final_byte{0};
  bool private_mode{false};  // True when prefixed with `?`

  constexpr std::uint16_t param_or(std::size_t idx, std::uint16_t def) const noexcept {
    if (idx >= params.size() || params[idx] == 0) {
      return def;
    }

    return params[idx];
  }
};

template <typename T>
concept VtSink = requires(T& sink, std::uint8_t ch, const CsiCommand& csi) {
  { sink.on_print(ch) } noexcept;
  { sink.on_control(ch) } noexcept;
  { sink.on_csi(csi) } noexcept;
};

class VtParser {
 public:
  static constexpr std::size_t kMaxParams = 16;

 private:
  enum class State : std::uint8_t {
    Ground,
    Escape,
    CsiEntry,
    CsiParam,
    CsiIgnore,
    OscString,
  };

  State m_state{State::Ground};
  std::array<std::uint16_t, kMaxParams> m_params{};
  std::size_t m_param_count{0};
  bool m_private_mode{false};
  bool m_has_param_digits{false};
  bool m_osc_esc{false};

 public:
  constexpr void reset() noexcept {
    m_state = State::Ground;
    m_params.fill(0);
    m_param_count = 0;
    m_private_mode = false;
    m_has_param_digits = false;
    m_osc_esc = false;
  }

  template <VtSink Sink>
  constexpr void feed(std::string_view text, Sink& sink) noexcept {
    std::size_t i = 0;
    std::size_t n = text.size();
    while (i < n) {
      if (m_state == State::Ground) {
        std::size_t start = i;
        while (i < n) {
          auto b = static_cast<std::uint8_t>(text[i]);
          if (b < 0x20 || b >= 0x7F) {
            break;
          }

          ++i;
        }

        if (i > start) {
          if constexpr (requires { sink.on_print_run(text.substr(start, i - start)); }) {
            sink.on_print_run(text.substr(start, i - start));
          } else {
            for (std::size_t j = start; j < i; ++j) {
              sink.on_print(static_cast<std::uint8_t>(text[j]));
            }
          }

          continue;
        }
      }

      feed_byte(static_cast<std::uint8_t>(text[i++]), sink);
    }
  }

  template <VtSink Sink>
  constexpr void feed_byte(std::uint8_t b, Sink& sink) noexcept {
    // CAN (0x18) / SUB (0x1A) abort any active escape sequence immediately.
    if (b == 0x18 || b == 0x1A) [[unlikely]] {
      reset();
      return;
    }

    switch (m_state) {
      case State::Ground: {
        if (b == 0x1B /* ESC */) [[unlikely]] {
          m_state = State::Escape;
        } else if (b < 0x20 || b == 0x7F /* DEL */) {
          sink.on_control(b);
        } else {
          sink.on_print(b);
        }

        return;
      }

      case State::Escape: {
        if (b == '[') {
          m_state = State::CsiEntry;
          m_param_count = 0;
          m_params.fill(0);
          m_private_mode = false;
          m_has_param_digits = false;
        } else if (b == ']') {
          m_state = State::OscString;
          m_osc_esc = false;
        } else {
          // Single-byte or unsupported ESC sequence: return back to Ground.
          m_state = State::Ground;
        }

        return;
      }

      case State::CsiEntry: {
        if (b == 0x1B) [[unlikely]] {
          m_state = State::Escape;
          return;
        }

        if (b == '?') {
          m_private_mode = true;
          m_state = State::CsiParam;
          return;
        }

        m_state = State::CsiParam;
        [[fallthrough]];
      }

      case State::CsiParam: {
        if (b == 0x1B) [[unlikely]] {
          m_state = State::Escape;
          return;
        }

        if (b >= '0' && b <= '9') {
          if (m_param_count < kMaxParams) {
            std::uint32_t next =
                static_cast<std::uint32_t>(m_params[m_param_count]) * 10 + (b - '0');
            m_params[m_param_count] = next > 0xFFFF ? static_cast<std::uint16_t>(0xFFFF)
                                                    : static_cast<std::uint16_t>(next);
            m_has_param_digits = true;
          }

          return;
        }

        if (b == ';') {
          if (m_param_count < kMaxParams) {
            ++m_param_count;
          }

          m_has_param_digits = true;
          return;
        }

        if (b >= 0x40 /* PAD */ && b <= 0x7E /* ~ */) {
          std::size_t count = m_has_param_digits ? std::min(m_param_count + 1, kMaxParams) : 0;
          sink.on_csi(CsiCommand{
              .params = std::span<const std::uint16_t>{m_params.data(), count},
              .final_byte = static_cast<char>(b),
              .private_mode = m_private_mode,
          });

          m_state = State::Ground;
          return;
        }

        if (b >= 0x20 && b <= 0x2F) {
          m_state = State::CsiIgnore;
          return;
        }

        m_state = State::Ground;
        return;
      }

      case State::CsiIgnore: {
        if (b == 0x1B) [[unlikely]] {
          m_state = State::Escape;
        } else if (b >= 0x40 && b <= 0x7E) {
          m_state = State::Ground;
        }

        return;
      }

      case State::OscString: {
        // OSC terminates on BEL (0x07) or ST (ESC \)
        if (b == 0x07 /* BEL */ || (m_osc_esc && b == '\\')) {
          m_state = State::Ground;
          m_osc_esc = false;
        } else {
          m_osc_esc = b == 0x1B /* ESC */;
        }

        return;
      }
    }
  }
};
}  // namespace user::fb::console

export namespace user::fb::console {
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
    std::uint32_t sum = m_top_ring_row + offset;
    return sum >= m_ring_rows ? sum - m_ring_rows : sum;
  }

  [[nodiscard]] std::uint32_t view_to_ring(std::uint32_t view_row) const noexcept {
    // Live top is `m_top_ring_row`. Scrolling up by `m_scroll_offset` moves backward in the ring.
    std::uint32_t base = m_top_ring_row >= m_scroll_offset
                             ? m_top_ring_row - m_scroll_offset
                             : m_top_ring_row + m_ring_rows - m_scroll_offset;
    std::uint32_t sum = base + view_row;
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

  void mark_cell_dirty(std::uint32_t row, std::uint32_t col) noexcept {
    if (row < m_rows && col < m_cols) {
      m_dirty[row].mark(static_cast<std::uint16_t>(col));
      m_any_dirty = true;
    }
  }

  void mark_cursor_dirty() noexcept { mark_cell_dirty(m_cur_row, m_cur_col); }

  void clear_ring_row(std::uint32_t ring_idx) noexcept {
    Cell blank = make_blank();
    Cell* row_ptr = m_cells.data() + static_cast<std::size_t>(ring_idx) * m_cols;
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

    std::uint32_t max_history = m_ring_rows - m_rows;
    if (m_history_len < max_history) {
      ++m_history_len;
    }

    clear_ring_row(ring_row(m_rows - 1));
    mark_all_dirty();
  }

  [[nodiscard]] bool initialized() const noexcept {
    return m_cols > 0 && m_rows > 0 && m_ring_rows > 0;
  }

  void erase_line(std::uint16_t mode) noexcept {
    if (mode > 2) {
      return;
    }

    Cell blank = make_blank();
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

  void erase_display(std::uint16_t mode) noexcept {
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

  void apply_sgr(std::span<const std::uint16_t> params) noexcept {
    if (params.empty()) {
      reset_style();
      return;
    }

    for (std::size_t i = 0; i < params.size(); ++i) {
      std::uint16_t p = params[i];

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
        std::size_t idx = (m_flags & CELL_BOLD) ? (p - 30 + 8) : (p - 30);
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
        bool is_fg = (p == 38);
        std::uint16_t mode = params[i + 1];

        if (mode == 5 /* 5;<n> (256 colors) */ && i + 2 < params.size()) {
          auto code = static_cast<std::uint8_t>(params[i + 2] & 0xFF);
          std::uint32_t color = resolve_xterm_256(code, m_theme);
          if (is_fg) {
            m_fg = color;
          } else {
            m_bg = color;
          }

          i += 2;
        } else if (mode == 2 /* 2;<r>;<g>;<b> */ && i + 4 < params.size()) {
          std::uint8_t r = static_cast<std::uint8_t>(params[i + 2] & 0xFF);
          std::uint8_t g = static_cast<std::uint8_t>(params[i + 3] & 0xFF);
          std::uint8_t b = static_cast<std::uint8_t>(params[i + 4] & 0xFF);

          std::uint32_t color = bgrx(r, g, b);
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

    std::uint32_t ring_rows = std::max(rows, scrollback_lines);
    auto total_cells = ulib::maths::checked_mul<std::size_t>(ring_rows, cols);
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

    std::uint32_t ring_idx = view_to_ring(view_row);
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
  void scroll_up(std::uint32_t lines) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    std::uint32_t avail = m_history_len - m_scroll_offset;
    std::uint32_t delta = std::min(lines, avail);
    if (delta != 0u) {
      m_scroll_offset += delta;
      mark_all_dirty();
    }
  }

  void scroll_down(std::uint32_t lines) noexcept {
    if (!initialized()) [[unlikely]] {
      return;
    }

    std::uint32_t next = (lines >= m_scroll_offset) ? 0 : (m_scroll_offset - lines);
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

    Cell blank = make_blank();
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
    Cell next{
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

      std::uint32_t avail = m_cols - m_cur_col;
      std::size_t chunk = std::min<std::size_t>(run.size() - pos, avail);
      Cell* row_ptr = m_cells.data() + static_cast<std::size_t>(ring_row(m_cur_row)) * m_cols;

      std::uint32_t start_col = m_cur_col;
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
        std::uint32_t tab_len = ulib::maths::align_down(m_cur_col + 4, 4u);
        std::uint32_t next_tab = std::min(tab_len, m_cols - 1);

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

export namespace user::fb {
template <std::size_t Capacity = 16>
class DirtyRegion {
  std::array<Rect, Capacity> m_rects{};
  std::size_t m_count{0};

 public:
  static constexpr std::uint64_t MERGE_SLACK_PX = 2048;

  constexpr void clear() noexcept { m_count = 0; }
  [[nodiscard]] constexpr bool empty() const noexcept { return m_count == 0; }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return m_count; }
  [[nodiscard]] constexpr std::span<const Rect> rects() const noexcept {
    return {m_rects.data(), m_count};
  }

  constexpr void add(Rect incoming, std::uint32_t max_w, std::uint32_t max_h) noexcept {
    incoming = incoming.clip(max_w, max_h);
    if (incoming.empty()) {
      return;
    }

    for (std::size_t i = 0; i < m_count;) {
      if (m_rects[i].contains(incoming)) {
        return;
      }

      if (incoming.contains(m_rects[i])) {
        m_rects[i] = m_rects[--m_count];
        continue;
      }

      Rect joined = m_rects[i].unite(incoming);
      if (joined.area() <= m_rects[i].area() + incoming.area() + MERGE_SLACK_PX) {
        incoming = joined;
        m_rects[i] = m_rects[--m_count];
        i = 0;
        continue;
      }

      ++i;
    }

    if (m_count < Capacity) {
      m_rects[m_count++] = incoming;
      return;
    }

    std::size_t best_idx = 0;
    std::uint64_t best_waste = ~0ul;
    for (std::size_t i = 0; i < m_count; ++i) {
      std::uint64_t waste = m_rects[i].unite(incoming).area() - m_rects[i].area();
      if (waste < best_waste) {
        best_waste = waste;
        best_idx = i;
      }
    }

    m_rects[best_idx] = m_rects[best_idx].unite(incoming);
  }

  constexpr void mark_full(std::uint32_t max_w, std::uint32_t max_h) noexcept {
    m_count = 0;
    if (max_w > 0 && max_h > 0) {
      m_rects[m_count++] = {.x = 0, .y = 0, .w = max_w, .h = max_h};
    }
  }
};
}  // namespace user::fb

export namespace user::fb {
struct Psf2Header {
  static constexpr std::uint32_t MAGIC = 0x864AB572;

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
    std::memcpy(&hdr, blob.data(), sizeof(hdr));

    if (hdr.magic != Psf2Header::MAGIC || hdr.version != 0) {
      return false;
    }

    if (hdr.header_size < sizeof(Psf2Header) || hdr.header_size > blob.size()) {
      return false;
    }

    bool valid_width = hdr.width > 0 && hdr.width <= 16;
    bool valid_height = hdr.height > 0 && hdr.height <= 32;

    if (!valid_width || !valid_height || hdr.num_glyphs == 0) {
      return false;
    }

    std::size_t row_bytes = (hdr.width + 7) / 8;
    if (hdr.bytes_per_glyph < row_bytes * hdr.height) {
      return false;
    }

    std::size_t data_bytes = blob.size() - hdr.header_size;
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

export namespace user::fb {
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
        std::uint32_t target_bit = px * Scale;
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

    auto fg_vec = SimdBackend::broadcast_u32(style.fg);
    auto bg_vec = SimdBackend::broadcast_u32(style.bg);
    std::uint32_t glyph_height = m_font.height();
    std::uint32_t underline_row = glyph_height - 1u;
    std::size_t pitch = dest.pitch;

    std::uint8_t* dest_row = dest.data + static_cast<std::size_t>(dst_y) * pitch +
                             static_cast<std::size_t>(dst_x) * sizeof(std::uint32_t);

    for (std::uint32_t row = 0; row < glyph_height; ++row, dest_row += pitch * Scale) {
      std::array<typename SimdBackend::Vec, kVecsPerRow> row_vecs;

      // Build pixel vectors for this glyph row
      if (style.underline && row == underline_row) [[unlikely]] {
        row_vecs.fill(fg_vec);
      } else {
        std::uint16_t scaled_mask = kMaskLut[glyph[row]];

        for (std::size_t vec_idx = 0u; vec_idx < kVecsPerRow; ++vec_idx) {
          auto chunk_mask = static_cast<std::uint16_t>(scaled_mask >> (vec_idx * kPixelsPerVec));
          row_vecs[vec_idx] = SimdBackend::expand_bits_u32(chunk_mask, fg_vec, bg_vec);
        }
      }

      // Store the row vectors across `Scale` vertical scanlines
      for (std::size_t scale_y = 0; scale_y < Scale; ++scale_y) {
        std::uint8_t* scanline = dest_row + scale_y * pitch;
        for (std::size_t vec_idx = 0; vec_idx < kVecsPerRow; ++vec_idx) {
          SimdBackend::store(scanline + vec_idx * kVecWidthBytes, row_vecs[vec_idx]);
        }
      }
    }
  }

  // Scalar fallback rasterizer supporting arbitrary glyph widths, scales, and surface clipping.
  void rasterize_general(const MutableSurfaceView& dest, std::uint32_t dst_x, std::uint32_t dst_y,
                         const std::uint8_t* glyph, const TextStyle& style) const noexcept {
    std::uint32_t scale = style.scale;
    std::uint32_t glyph_width = m_font.width();
    std::uint32_t glyph_height = m_font.height();
    std::uint32_t glyph_row_bytes = m_font.row_bytes();
    std::uint32_t underline_row = glyph_height - 1;
    std::size_t pitch = dest.pitch;
    std::size_t x_off_bytes = static_cast<std::size_t>(dst_x) * sizeof(std::uint32_t);

    // Clamp horizontal draw width to the right edge of the destination surface
    std::uint64_t avail_width = dest.width - dst_x;
    std::uint64_t scaled_width = static_cast<std::uint64_t>(glyph_width) * scale;
    auto draw_width = static_cast<std::uint32_t>(std::min(scaled_width, avail_width));

    for (std::uint32_t row = 0; row < glyph_height; ++row) {
      auto base_y64 = static_cast<std::uint64_t>(dst_y) + static_cast<std::uint64_t>(row) * scale;
      if (base_y64 >= dest.height) {
        break;  // Remaining rows fall completely below the bottom edge
      }

      auto base_y = static_cast<std::uint32_t>(base_y64);
      const std::uint8_t* src_bits = glyph + static_cast<std::size_t>(row) * glyph_row_bytes;
      auto* first_scanline = reinterpret_cast<std::uint32_t*>(
          dest.data + static_cast<std::size_t>(base_y) * pitch + x_off_bytes);

      // Render the first scanline of this glyph row
      if (style.underline && row == underline_row) [[unlikely]] {
        std::fill_n(first_scanline, draw_width, style.fg);
      } else {
        std::uint32_t out_x = 0;
        for (std::uint32_t col = 0; col < glyph_width && out_x < draw_width; ++col) {
          std::uint8_t byte_val = src_bits[col >> 3];
          auto bit_mask = static_cast<std::uint8_t>(0x80u >> (col & 7));
          bool is_pixel_set = (byte_val & bit_mask) != 0;
          std::uint32_t color = is_pixel_set ? style.fg : style.bg;

          for (std::uint32_t scale_x = 0; scale_x < scale && out_x < draw_width; ++scale_x) {
            first_scanline[out_x++] = color;
          }
        }
      }

      // Vertically duplicate the rendered scanline (scale - 1) times
      std::size_t copy_bytes = static_cast<std::size_t>(draw_width) * sizeof(std::uint32_t);
      for (std::uint32_t scale_y = 1; scale_y < scale && (base_y + scale_y) < dest.height;
           ++scale_y) {
        std::uint8_t* dup_scanline =
            dest.data + static_cast<std::size_t>(base_y + scale_y) * pitch + x_off_bytes;
        std::memcpy(dup_scanline, first_scanline, copy_bytes);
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
    std::uint64_t w = static_cast<std::uint64_t>(text.size()) * m_font.width() * scale;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(w, ~0u));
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
    const std::uint8_t* glyph = m_font.glyph(ch);
    std::size_t min_pitch = static_cast<std::size_t>(dest.width) * sizeof(std::uint32_t);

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

    std::uint32_t scale = style.scale;
    std::uint32_t rem_w = dest.width - dst_x;
    std::uint32_t rem_h = dest.height - dst_y;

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

    std::uint64_t advance = static_cast<std::uint64_t>(m_font.width()) * style.scale;
    std::uint64_t cur_x = dst_x;
    for (char ch : text) {
      if (cur_x >= dest.width) {
        break;
      }

      draw_glyph(dest, static_cast<std::uint32_t>(cur_x), dst_y, static_cast<unsigned char>(ch),
                 style);
      cur_x += advance;
    }

    return static_cast<std::uint32_t>(std::min<std::uint64_t>(cur_x, ~0u));
  }
};
}  // namespace user::fb

export namespace user::fb::console {
[[nodiscard]] constexpr std::uint32_t compute_hidpi_scale(std::uint32_t width_px,
                                                          std::uint32_t height_px,
                                                          std::uint32_t phys_w_mm,
                                                          std::uint32_t phys_h_mm) noexcept {
  if (phys_w_mm >= 100 && phys_h_mm >= 60) {
    auto dpi =
        (static_cast<std::uint64_t>(width_px) * 254) / (static_cast<std::uint64_t>(phys_w_mm) * 10);
    if (dpi >= 240) return 3;
    if (dpi >= 144) return 2;
    return 1;
  }

  if (height_px >= 2160) return 3;
  if (height_px >= 1440) return 2;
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

    std::uint32_t x1 = x + std::min(w, m_fb_w - x);
    std::uint32_t y1 = y + std::min(h, m_fb_h - y);

    if (x == 0 && x1 == m_fb_w) {
      blitter::fill_u32(m_buffer.data() + static_cast<std::size_t>(y) * m_fb_w,
                        static_cast<std::size_t>(y1 - y) * m_fb_w, color);
      return;
    }

    std::size_t span = x1 - x;
    std::uint32_t* dst = m_buffer.data() + static_cast<std::size_t>(y) * m_fb_w + x;
    for (std::uint32_t row = y; row < y1; ++row, dst += m_fb_w) {
      blitter::fill_u32(dst, span, color);
    }
  }

  [[nodiscard]] bool init(std::uint32_t fb_w, std::uint32_t fb_h, std::uint32_t scale,
                          const FontRenderer& font_renderer,
                          const Theme& theme = kDefaultTheme) noexcept {
    if (fb_w == 0 || fb_w > (~0u / 4u) || fb_h == 0 || scale == 0 ||
        !font_renderer.font().valid()) {
      return false;
    }

    std::uint32_t clamped_scale = std::clamp(scale, 1u, 4u);
    std::uint32_t cell_w = font_renderer.cell_width(clamped_scale);
    std::uint32_t cell_h = font_renderer.cell_height(clamped_scale);
    std::uint32_t status_h = cell_h + 2 * (4 * clamped_scale);
    std::uint32_t origin_x = kPadPx;
    std::uint32_t origin_y = status_h + kDividerPx + kPadPx;

    if (fb_w <= 2 * origin_x || fb_h <= origin_y + kPadPx) {
      return false;
    }

    std::uint32_t cols = (fb_w - 2 * origin_x) / cell_w;
    std::uint32_t rows = (fb_h - origin_y - kPadPx) / cell_h;
    if (cols == 0 || cols >= RowDirtySpan::kClean || rows == 0) {
      return false;
    }

    auto pixels = ulib::maths::checked_mul<std::size_t>(fb_w, fb_h);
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
    bool emit_row_dirty = !m_full_surface_dirty;
    if (m_full_surface_dirty) {
      Rect rect{.x = 0, .y = 0, .w = m_fb_w, .h = m_fb_h};
      dirty.add(rect, m_fb_w, m_fb_h);
      m_full_surface_dirty = false;
    }

    std::uint32_t rows = std::min(m_rows, grid.rows());
    std::uint32_t cols = std::min(m_cols, grid.cols());
    if (rows == 0 || cols == 0) {
      return;
    }

    MutableSurfaceView dst = mutable_surface();
    auto spans = grid.dirty_spans();
    bool show_cursor = grid.cursor_visible();
    std::uint32_t cur_col = grid.cursor_col();
    std::uint32_t cur_row = grid.cursor_row();
    bool fast_8px = font_renderer.font().valid() && font_renderer.font().width() == 8 &&
                    font_renderer.font().row_bytes() == 1 && (m_scale == 1 || m_scale == 2) &&
                    dst.data != nullptr && dst.pitch >= static_cast<std::size_t>(dst.width) * 4u &&
                    (reinterpret_cast<std::uintptr_t>(dst.data) % alignof(std::uint32_t)) == 0 &&
                    m_origin_x + cols * m_cell_w <= dst.width &&
                    m_origin_y + rows * m_cell_h <= dst.height;

    for (std::uint32_t row = 0; row < rows; ++row) {
      RowDirtySpan span = spans[row];
      if (!span.dirty() || span.min_col >= cols) {
        continue;
      }

      auto cells = grid.visible_row(row);
      if (cells.size() < cols) {
        continue;
      }

      std::uint32_t py = m_origin_y + row * m_cell_h;
      std::uint32_t c0 = span.min_col;
      std::uint32_t c1 = std::min<std::uint32_t>(span.max_col, cols - 1u);

      for (std::uint32_t col = c0; col <= c1; ++col) {
        const Cell& cell = cells[col];
        bool invert = (cell.flags & CELL_INVERSE) != 0;
        if (show_cursor && row == cur_row && col == cur_col) {
          invert = !invert;
        }

        std::uint32_t fg = invert ? cell.bg : cell.fg;
        std::uint32_t bg = invert ? cell.fg : cell.bg;
        if (cell.flags & CELL_DIM) {
          fg = dim_color(fg);
        }

        TextStyle style{
            .fg = fg,
            .bg = bg,
            .scale = m_scale,
            .underline = (cell.flags & CELL_UNDERLINE) != 0,
        };

        std::uint32_t px = m_origin_x + col * m_cell_w;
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
        Rect rect{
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

export namespace user::fb::console {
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

export namespace user::fb {
class LimineFbBackend final : public DisplayBackend {
  LimineFbBackend() noexcept = default;
  void blit_rect(const SurfaceView& src, Rect r) noexcept;

  DisplayInfo m_info{};
  void* m_mapping{nullptr};
  std::uint8_t* m_vram{nullptr};
  ulib::Vector<std::uint8_t> m_stage{};  // WB scanline staging for 16/24-bpp & custom masks

 public:
  [[nodiscard]] static sys::Result<LimineFbBackend> create(
      const sys::BootInfo::Framebuffer& fb) noexcept;

  LimineFbBackend(const LimineFbBackend&) = delete;
  LimineFbBackend& operator=(const LimineFbBackend&) = delete;
  LimineFbBackend(LimineFbBackend&& other) noexcept;
  LimineFbBackend& operator=(LimineFbBackend&& other) noexcept;
  ~LimineFbBackend() noexcept override;

  [[nodiscard]] const DisplayInfo& info() const noexcept override { return m_info; }
  [[nodiscard]] sys::Result<void> present(const SurfaceView& src,
                                          std::span<const Rect> dirty) noexcept override;
};
}  // namespace user::fb

export namespace user::fb {
struct ConsoleHooks {
  void* ctx{nullptr};
  void (*write)(void* ctx, std::string_view text) noexcept {nullptr};
  void (*clear)(void* ctx) noexcept {nullptr};
  void (*set_active)(void* ctx, bool active) noexcept {nullptr};
};

class FbService {
  struct SurfaceSlot : ulib::AvlNode {
    std::uint32_t id{0};
    std::uint64_t owner_badge{0};
    sys::CapId vmo{sys::NULL_CAP};
    const std::uint8_t* mapping{nullptr};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t pitch{0};
    std::uint32_t active_presents{0};
    bool pending_destroy{false};
    SurfaceSlot* cleanup_next{nullptr};
  };

  struct SurfaceTraits {
    [[nodiscard]] static bool less(const SurfaceSlot& a, const SurfaceSlot& b) noexcept {
      return a.id < b.id;
    }
  };

  using SurfaceTree = ulib::AvlTree<SurfaceSlot, SurfaceTraits>;

  struct UnmapWork {
    const std::uint8_t* mapping{nullptr};
    sys::CapId vmo{sys::NULL_CAP};
  };

  DisplayBackend& m_backend;
  ConsoleHooks m_console{};
  // Lock order: m_present_lock -> m_table_lock (and m_present_lock -> Console::m_lock).
  rt::Mutex m_table_lock{};
  rt::Mutex& m_present_lock;
  SurfaceTree m_surfaces{};
  std::size_t m_live_surfaces{0};
  std::uint32_t m_next_id{1};
  bool m_console_suppressed{false};  // Guarded by m_present_lock.

  static void finish_unmap(const UnmapWork& work) noexcept;
  [[nodiscard]] SurfaceSlot* find_surface_locked(std::uint32_t id) noexcept;
  [[nodiscard]] std::uint32_t alloc_surface_id_locked() noexcept;
  void maybe_resume_console() noexcept;

  [[nodiscard]] rt::rpc::Reply handle_get_info() const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_attach(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_detach(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_present(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_console_write(const rt::rpc::Reader& req) const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_console_clear() const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_release_owner(const rt::rpc::Reader& req) noexcept;

  [[nodiscard]] bool has_live_surfaces_locked() const noexcept { return m_live_surfaces > 0; }

 public:
  explicit FbService(DisplayBackend& backend, rt::Mutex& present_lock,
                     const ConsoleHooks& console = {}) noexcept
      : m_backend(backend), m_console(console), m_present_lock(present_lock) {}
  ~FbService() noexcept;

  FbService(const FbService&) = delete;
  FbService& operator=(const FbService&) = delete;

  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Reader& req) noexcept;
};
}  // namespace user::fb