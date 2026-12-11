#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace user::fb::console {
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
    const std::size_t n = text.size();
    while (i < n) {
      if (m_state == State::Ground) {
        const std::size_t start = i;
        while (i < n) {
          const auto b = static_cast<std::uint8_t>(text[i]);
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
            const std::uint32_t next =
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
          const std::size_t count =
              m_has_param_digits ? std::min(m_param_count + 1, kMaxParams) : 0;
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