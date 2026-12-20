#include <algorithm>
#include <array>
#include <atomic>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <math/maths.hpp>
#include <span>
#include <string_view>
#include <utility>

#include "fb/backend.hpp"
#include "fb/console/palette.hpp"
#include "fb/console/renderer.hpp"
#include "fb/console/text_grid.hpp"
#include "fb/console/vt_parser.hpp"
#include "fb/dirty.hpp"
#include "fb/font/font.hpp"
#include "fb/font/font_renderer.hpp"
#include "fb/service.hpp"
#include "ktest.hpp"
#include "root/fault_monitor.hpp"
#include "root/registry.hpp"
#include "rt/fb.hpp"
#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/runtime.hpp"
#include "rt/sync.hpp"
#include "rt/tar.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::testing {
namespace {
constexpr std::uint32_t MOCK_W = 128;
constexpr std::uint32_t MOCK_H = 64;
constexpr std::uint32_t MOCK_PITCH = MOCK_W * 4;

struct Psf2Blob {
  std::array<std::uint8_t, sizeof(fb::Psf2Header) + 256 * 16> bytes{};
};

void build_test_font(Psf2Blob& out) noexcept {
  const fb::Psf2Header hdr{
      .magic = fb::Psf2Header::MAGIC,
      .version = 0,
      .header_size = sizeof(fb::Psf2Header),
      .flags = 0,
      .num_glyphs = 256,
      .bytes_per_glyph = 16,
      .height = 16,
      .width = 8,
  };
  std::memcpy(out.bytes.data(), &hdr, sizeof(hdr));

  // Populate glyph 'A' (0x41) with an asymmetric pattern and '#' (0x23) with checkerboard.
  auto* glyphs = out.bytes.data() + sizeof(fb::Psf2Header);
  for (std::size_t row = 0; row < 16; ++row) {
    glyphs['A' * 16 + row] = static_cast<std::uint8_t>((row & 1u) ? 0xC3u : 0x3Cu);
    glyphs['#' * 16 + row] = static_cast<std::uint8_t>((row & 1u) ? 0xAAu : 0x55u);
  }
}

class MockDisplayBackend final : public fb::DisplayBackend {
  fb::DisplayInfo m_info{
      .width = MOCK_W,
      .height = MOCK_H,
      .pitch = MOCK_PITCH,
      .format =
          {
              .kind = fb::PixelKind::Bgrx8888,
              .bpp = 32,
              .r_size = 8,
              .r_shift = 16,
              .g_size = 8,
              .g_shift = 8,
              .b_size = 8,
              .b_shift = 0,
          },
      .edid_width_mm = 340,
      .edid_height_mm = 190,
      .rotation = 0,
  };

 public:
  ulib::Vector<std::uint32_t> vram{};
  std::uint64_t present_calls{0};
  std::uint64_t blitted_rects{0};

  MockDisplayBackend() noexcept {
    (void)vram.resize(static_cast<std::size_t>(MOCK_W) * MOCK_H);
    clear_vram(0x11223344u);
  }

  void clear_vram(std::uint32_t px) noexcept { std::fill_n(vram.data(), vram.size(), px); }

  [[nodiscard]] const fb::DisplayInfo& info() const noexcept override { return m_info; }

  [[nodiscard]] sys::Result<void> present(const fb::SurfaceView& src,
                                          std::span<const fb::Rect> dirty) noexcept override {
    if (src.data == nullptr || src.pitch < src.width * 4u) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    ++present_calls;
    const std::uint32_t max_w = std::min(m_info.width, src.width);
    const std::uint32_t max_h = std::min(m_info.height, src.height);

    for (const fb::Rect& raw : dirty) {
      const fb::Rect r = raw.clip(max_w, max_h);
      if (r.empty()) {
        continue;
      }

      ++blitted_rects;
      for (std::uint32_t y = r.y; y < r.y + r.h; ++y) {
        const auto* s = reinterpret_cast<const std::uint32_t*>(
            src.data + static_cast<std::size_t>(y) * src.pitch);
        std::uint32_t* d = vram.data() + static_cast<std::size_t>(y) * m_info.width;
        std::memcpy(d + r.x, s + r.x, static_cast<std::size_t>(r.w) * sizeof(std::uint32_t));
      }
    }

    return {};
  }
};

struct MockConsoleState {
  rt::Mutex lock{};
  std::atomic<bool> active{true};
  std::uint32_t set_active_false_count{0};
  std::uint32_t set_active_true_count{0};
  std::uint32_t clear_count{0};
  std::size_t bytes_written{0};
  std::array<char, 1024> log{};

  [[nodiscard]] fb::ConsoleHooks hooks() noexcept {
    return {
        .ctx = this,
        .write =
            [](void* raw, std::string_view text) noexcept {
              auto* st = static_cast<MockConsoleState*>(raw);
              rt::LockGuard guard{st->lock};
              const std::size_t space =
                  st->bytes_written < st->log.size() ? st->log.size() - st->bytes_written : 0;
              const std::size_t take = std::min(space, text.size());
              if (take > 0) {
                std::memcpy(st->log.data() + st->bytes_written, text.data(), take);
              }
              st->bytes_written += text.size();
            },
        .clear =
            [](void* raw) noexcept {
              auto* st = static_cast<MockConsoleState*>(raw);
              rt::LockGuard guard{st->lock};
              ++st->clear_count;
              st->bytes_written = 0;
            },
        .set_active =
            [](void* raw, bool active) noexcept {
              auto* st = static_cast<MockConsoleState*>(raw);
              st->active.store(active, std::memory_order_release);
              rt::LockGuard guard{st->lock};
              if (active) {
                ++st->set_active_true_count;
              } else {
                ++st->set_active_false_count;
              }
            },
    };
  }
};

struct MockFbServer {
  MockDisplayBackend backend{};
  MockConsoleState console{};
  rt::Mutex present_lock{};
  fb::FbService service;
  sys::CapId ep{sys::NULL_CAP};
  rt::Thread worker{};

  MockFbServer() noexcept : service(backend, present_lock, console.hooks()) {}

  ~MockFbServer() noexcept { stop(); }

  [[nodiscard]] sys::Result<void> start() noexcept {
    const auto created = sys::cap::create_endpoint();
    if (!created) {
      return std::unexpected(created.error());
    }
    ep = *created;

    auto th = rt::Thread::spawn(
        "mock-fb",
        [](void* raw) noexcept {
          auto* self = static_cast<MockFbServer*>(raw);
          rt::rpc::Server server{self->ep};
          (void)server.run(
              [self](const rt::rpc::Reader& req) noexcept { return self->service.handle(req); });
        },
        this);
    if (!th) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
      ep = sys::NULL_CAP;
      return std::unexpected(th.error());
    }
    worker = std::move(*th);
    return {};
  }

  void stop() noexcept {
    if (!ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, ep);
      (void)sys::cap::remove(sys::NULL_CAP, ep);
      ep = sys::NULL_CAP;
    }
    if (worker.joinable()) {
      (void)worker.join();
    }
  }
};

// Launches ServiceRegistry, FaultMonitor, and fb.elf from initrd.tar with BootInfo::framebuffer.
class FbHarness {
  sys::CapId m_reg_ep{sys::NULL_CAP};
  sys::CapId m_fault_ep{sys::NULL_CAP};
  sys::CapId m_service_ep{sys::NULL_CAP};
  root::ServiceRegistry* m_registry{nullptr};
  rt::Thread m_reg_thread{};
  rt::Thread m_fault_thread{};
  rt::elf::Spawned m_fb_proc{};
  sys::CapId m_fb_ep{sys::NULL_CAP};

 public:
  FbHarness() noexcept = default;
  FbHarness(const FbHarness&) = delete;
  FbHarness& operator=(const FbHarness&) = delete;
  ~FbHarness() noexcept { shutdown(); }

  [[nodiscard]] sys::Result<void> start(const sys::BootInfo& bi) noexcept {
    if (bi.initrd.is_null() || bi.initrd_size == 0 || !bi.has_framebuffer()) {
      return std::unexpected(sys::Error::NotFound);
    }

    const auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
    if (!mapped) {
      return std::unexpected(mapped.error());
    }

    const std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};
    const auto elf_bytes = rt::tar::find(archive, "fb.elf");
    if (!elf_bytes) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(elf_bytes.error());
    }

    const auto reg_ep = sys::cap::create_endpoint();
    const auto fault_ep = sys::cap::create_endpoint();
    const auto svc_ep = sys::cap::create_endpoint();
    if (!reg_ep || !fault_ep || !svc_ep) {
      (void)sys::mem::unmap(*mapped);
      if (reg_ep) (void)sys::cap::remove(sys::NULL_CAP, *reg_ep);
      if (fault_ep) (void)sys::cap::remove(sys::NULL_CAP, *fault_ep);
      if (svc_ep) (void)sys::cap::remove(sys::NULL_CAP, *svc_ep);
      return std::unexpected(sys::Error::OutOfMemory);
    }
    m_reg_ep = *reg_ep;
    m_fault_ep = *fault_ep;
    m_service_ep = *svc_ep;

    m_registry = new root::ServiceRegistry{m_reg_ep};
    if (m_registry == nullptr) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto rt_th = rt::Thread::spawn(
        "fb-test-reg", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
        m_registry);
    if (!rt_th) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(rt_th.error());
    }
    m_reg_thread = std::move(*rt_th);

    auto ft_th = rt::Thread::spawn(
        "fb-test-flt",
        [](void* raw) noexcept {
          const auto ep =
              sys::CapId{static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(raw))};
          root::run_fault_monitor(ep);
        },
        reinterpret_cast<void*>(static_cast<std::uintptr_t>(m_fault_ep.raw())));
    if (!ft_th) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(ft_th.error());
    }
    m_fault_thread = std::move(*ft_th);

    auto spawned =
        rt::ProcessBuilder::create("fb", *elf_bytes).and_then([&](rt::ProcessBuilder&& b) {
          return std::move(
                     b.with_fault_endpoint(m_fault_ep, 1)
                         .with_registry(m_reg_ep,
                                        sys::CapRights::ClientCall | sys::CapRights::Grant, 1)
                         .with_framebuffer(bi)
                         .grant_cap("service_ep", m_service_ep, sys::CapRights::ServerEndpoint))
              .spawn();
        });
    (void)sys::mem::unmap(*mapped);

    if (!spawned) {
      return std::unexpected(spawned.error());
    }
    m_fb_proc = *spawned;

    const auto ep = rt::registry::wait_for(rt::fb::SERVICE_NAME, m_reg_ep);
    if (!ep) {
      return std::unexpected(ep.error());
    }
    m_fb_ep = *ep;
    return {};
  }

  [[nodiscard]] rt::fb::Client public_client() const noexcept { return rt::fb::Client{m_fb_ep}; }
  [[nodiscard]] rt::fb::Client supervisor_client() const noexcept {
    return rt::fb::Client{m_service_ep};
  }
  [[nodiscard]] sys::CapId service_ep() const noexcept { return m_service_ep; }

  void shutdown() noexcept {
    if (!m_fb_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_fb_ep);
      m_fb_ep = sys::NULL_CAP;
    }

    if (!m_fb_proc.process.is_null()) {
      const auto pid = sys::proc::id(m_fb_proc.process);
      (void)sys::proc::exit(0, m_fb_proc.process);
      if (pid) {
        (void)sys::proc::wait(*pid);
      }
      (void)sys::cap::remove(sys::NULL_CAP, m_fb_proc.thread);
      (void)sys::cap::remove(sys::NULL_CAP, m_fb_proc.process);
      m_fb_proc = {};
    }

    if (!m_service_ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, m_service_ep);
      (void)sys::cap::remove(sys::NULL_CAP, m_service_ep);
      m_service_ep = sys::NULL_CAP;
    }
    if (!m_reg_ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, m_reg_ep);
      (void)sys::cap::remove(sys::NULL_CAP, m_reg_ep);
      m_reg_ep = sys::NULL_CAP;
    }
    if (!m_fault_ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, m_fault_ep);
      (void)sys::cap::remove(sys::NULL_CAP, m_fault_ep);
      m_fault_ep = sys::NULL_CAP;
    }

    if (m_reg_thread.joinable()) {
      (void)m_reg_thread.join();
    }
    if (m_fault_thread.joinable()) {
      (void)m_fault_thread.join();
    }

    delete m_registry;
    m_registry = nullptr;
  }
};
}  // namespace

KTEST(FbConsole, vt_parser_and_text_grid_behavior) {
  fb::console::VtParser parser;
  fb::console::TextGrid grid;
  KREQUIRE(grid.init(10, 4, 8));

  // Printable chars, SGR RGB/256, wrapping, and scrolling.
  parser.feed("\x1b[1;31mABC\x1b[38;2;10;20;30mD\x1b[0m", grid);
  const auto row0 = grid.visible_row(0);
  KREQUIRE_EQ(row0.size(), 10u);
  KEXPECT_EQ(row0[0].ch, 'A');
  KEXPECT_EQ(row0[0].fg, fb::console::kDefaultTheme.ansi[1 + 8]);
  KEXPECT_EQ(row0[3].ch, 'D');
  KEXPECT_EQ(row0[3].fg, fb::console::bgrx(10, 20, 30));

  // Exceed kMaxParams (16) and verify param 15 is not corrupted by param 16+.
  parser.feed("\x1b[1;2;3;4;5;6;7;8;9;10;11;12;13;14;15;31;99;99mZ", grid);
  KEXPECT_EQ(grid.visible_row(0)[4].ch, 'Z');
  KEXPECT_EQ(grid.visible_row(0)[4].fg, fb::console::kDefaultTheme.ansi[1 + 8]);

  // Wrap at column 10 and scroll past 4 rows into 8-row ring buffer.
  parser.feed("\n0123456789XY", grid);
  KEXPECT_EQ(grid.visible_row(1)[9].ch, '9');
  KEXPECT_EQ(grid.visible_row(2)[0].ch, 'X');
  KEXPECT_EQ(grid.visible_row(2)[1].ch, 'Y');

  parser.feed("\nL3\nL4\nL5\nL6", grid);
  KEXPECT_EQ(grid.visible_row(3)[0].ch, 'L');
  KEXPECT_EQ(grid.visible_row(3)[1].ch, '6');

  // Scrollback + uint32_t overflow clamping.
  grid.scroll_up(std::numeric_limits<std::uint32_t>::max());
  KEXPECT_GT(grid.scroll_offset(), 0u);
  KEXPECT(!grid.cursor_visible());
  grid.scroll_down(std::numeric_limits<std::uint32_t>::max());
  KEXPECT_EQ(grid.scroll_offset(), 0u);
  KEXPECT(grid.cursor_visible());

  // Unknown erase_line mode is ignored; ED 2 clears screen without moving cursor; ED 3 resets all.
  parser.feed("\x1b[2;3H\x1b[99K", grid);
  KEXPECT_EQ(grid.cursor_row(), 1u);
  KEXPECT_EQ(grid.cursor_col(), 2u);
  parser.feed("\x1b[2J", grid);
  KEXPECT_EQ(grid.cursor_row(), 1u);
  KEXPECT_EQ(grid.cursor_col(), 2u);
  KEXPECT_EQ(grid.visible_row(0)[0].ch, ' ');
  parser.feed("\x1b[3J", grid);
  KEXPECT_EQ(grid.cursor_row(), 0u);
  KEXPECT_EQ(grid.cursor_col(), 0u);

  // CAN aborts escape sequence; OSC terminates on BEL and ESC \.
  parser.feed("\x1b[31\x18Q", grid);
  KEXPECT_EQ(grid.visible_row(0)[0].ch, 'Q');
  parser.feed("\x1b]0;title\x07R\x1b]0;title2\x1b\\S", grid);
  KEXPECT_EQ(grid.visible_row(0)[1].ch, 'R');
  KEXPECT_EQ(grid.visible_row(0)[2].ch, 'S');

  // Invalid TextGrid dimensions fail cleanly.
  fb::console::TextGrid bad;
  KEXPECT(!bad.init(0, 4));
  KEXPECT(!bad.init(4, 0));
  KEXPECT(!bad.init(fb::console::RowDirtySpan::kClean, 4));
}

KTEST(FbConsole, font_and_console_renderer_clipping_and_rasterization) {
  Psf2Blob blob{};
  build_test_font(blob);

  fb::BitmapFont font;
  KREQUIRE(font.load_psf2(std::as_bytes(std::span{blob.bytes})));
  KEXPECT(font.valid());
  KEXPECT_EQ(font.width(), 8u);
  KEXPECT_EQ(font.height(), 16u);

  // Reject corrupted PSF2 headers.
  auto bad_magic = blob;
  bad_magic.bytes[0] = 0;
  KEXPECT(!font.load_psf2(std::as_bytes(std::span{bad_magic.bytes})));
  KEXPECT(!font.load_psf2(std::as_bytes(std::span{blob.bytes}.first(12))));

  fb::FontRenderer fr{font};
  KEXPECT_EQ(fr.measure_width("hi", 0x80000000u), std::numeric_limits<std::uint32_t>::max());

  ulib::Vector<std::uint32_t> surf_buf;
  constexpr std::uint32_t W = 64;
  constexpr std::uint32_t H = 48;
  KREQUIRE(surf_buf.resize(W * H));
  const fb::MutableSurfaceView view{
      .data = reinterpret_cast<std::uint8_t*>(surf_buf.data()),
      .width = W,
      .height = H,
      .pitch = W * 4u,
  };

  // Verify 1x and 2x SIMD glyph rasterization pixel-by-pixel against glyph bitmap.
  const fb::TextStyle st1{.fg = 0x00AABBCCu, .bg = 0x00112233u, .scale = 1, .underline = true};
  fr.draw_glyph(view, 4, 2, 'A', st1);
  for (std::uint32_t row = 0; row < 16; ++row) {
    const std::uint8_t bits = (row == 15) ? 0xFFu : font.glyph('A')[row];
    for (std::uint32_t col = 0; col < 8; ++col) {
      const bool on = (bits & (0x80u >> col)) != 0;
      KEXPECT_EQ(surf_buf[(2 + row) * W + (4 + col)], on ? st1.fg : st1.bg);
    }
  }

  const fb::TextStyle st2{.fg = 0x00FFEEDDu, .bg = 0x00010203u, .scale = 2, .underline = false};
  fr.draw_glyph(view, 16, 4, '#', st2);
  for (std::uint32_t row = 0; row < 16; ++row) {
    const std::uint8_t bits = font.glyph('#')[row];
    for (std::uint32_t col = 0; col < 8; ++col) {
      const std::uint32_t expected = (bits & (0x80u >> col)) != 0 ? st2.fg : st2.bg;
      for (std::uint32_t dy = 0; dy < 2; ++dy) {
        for (std::uint32_t dx = 0; dx < 2; ++dx) {
          KEXPECT_EQ(surf_buf[(4 + row * 2 + dy) * W + (16 + col * 2 + dx)], expected);
        }
      }
    }
  }

  // Huge scale must clip cleanly without wrapping cur_x.
  const std::uint32_t next_x =
      fr.draw_text(view, 0, 0, "ABCD", {.fg = 1, .bg = 2, .scale = 0x40000000u});
  KEXPECT_EQ(next_x, std::numeric_limits<std::uint32_t>::max());

  // ConsoleRenderer renders dirty cells and emits covering dirty rects.
  fb::console::ConsoleRenderer cr;
  KREQUIRE(cr.init(160, 120, 1, fr));
  fb::console::TextGrid grid;
  KREQUIRE(grid.init(cr.cols(), cr.rows()));
  grid.clear_dirty();
  grid.on_print('A');

  fb::DirtyRegion<16> dirty;
  cr.render_grid(grid, fr, dirty);
  KEXPECT(!dirty.empty());
  cr.fill_rect(150, 110, std::numeric_limits<std::uint32_t>::max(),
               std::numeric_limits<std::uint32_t>::max(), 0x00123456u);
  const auto* pixels = reinterpret_cast<const std::uint32_t*>(cr.surface().data);
  KEXPECT_EQ(pixels[119 * 160 + 159], 0x00123456u);
}

KTEST(FbService, mock_backend_surface_clipping_bounds_and_owner_isolation) {
  MockFbServer srv;
  KREQUIRE_OK(srv.start());

  const auto owner_a = sys::cap::mint(sys::NULL_CAP, srv.ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant, 10);
  const auto owner_b = sys::cap::mint(sys::NULL_CAP, srv.ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant, 20);
  const auto no_grant =
      sys::cap::mint(sys::NULL_CAP, srv.ep, sys::NULL_CAP, sys::CapRights::ClientCall, 30);
  KREQUIRE_OK(owner_a);
  KREQUIRE_OK(owner_b);
  KREQUIRE_OK(no_grant);

  const rt::fb::Client sup_cli{srv.ep};
  const rt::fb::Client cli_a{*owner_a};
  const rt::fb::Client cli_b{*owner_b};

  // GetInfo returns exact mock geometry.
  const auto info = cli_a.get_info();
  KREQUIRE_OK(info);
  KEXPECT_EQ(info->width, MOCK_W);
  KEXPECT_EQ(info->height, MOCK_H);
  KEXPECT_EQ(info->pitch, MOCK_PITCH);
  KEXPECT_EQ(info->bpp, 32u);
  KEXPECT_EQ(info->edid_width_mm, 340u);
  KEXPECT_EQ(info->edid_height_mm, 190u);

  // Surface create, fill, partial clipped present, and full present.
  auto surf_a = rt::fb::Surface::create(cli_a, 64, 32);
  KREQUIRE_OK(surf_a);
  for (std::uint32_t y = 0; y < 32; ++y) {
    for (std::uint32_t x = 0; x < 64; ++x) {
      surf_a->pixels()[y * 64 + x] = 0x00A00000u | (y << 8) | x;
    }
  }

  // Zero-sized rect, out-of-bounds rect, overflow rect, and overlapping partial rect.
  const std::array<rt::fb::DirtyRect, 4> rects{{
      {.x = 0, .y = 0, .w = 0, .h = 10},
      {.x = 200, .y = 200, .w = 10, .h = 10},
      {.x = 48, .y = 16, .w = std::numeric_limits<std::uint32_t>::max(), .h = 4},
      {.x = 8, .y = 4, .w = 16, .h = 8},
  }};
  KEXPECT_OK(surf_a->present(rects));
  KEXPECT(!srv.console.active.load(std::memory_order_acquire));
  KEXPECT_EQ(srv.backend.vram[4 * MOCK_W + 8], surf_a->pixels()[4 * 64 + 8]);
  KEXPECT_EQ(srv.backend.vram[16 * MOCK_W + 63], surf_a->pixels()[16 * 64 + 63]);
  // Untouched corner keeps background sentinel.
  KEXPECT_EQ(srv.backend.vram[0], 0x11223344u);

  // Move semantics on rt::fb::Surface.
  rt::fb::Surface moved_surf = std::move(*surf_a);
  KEXPECT_ERROR(surf_a->present(), sys::Error::InvalidState);
  KEXPECT_OK(moved_surf.present());
  KEXPECT_EQ(srv.backend.vram[0], moved_surf.pixels()[0]);

  // Cross-owner isolation: owner_b cannot present or detach owner_a's surface.
  KEXPECT_ERROR(cli_b.present(moved_surf.id()), sys::Error::AccessDenied);
  KEXPECT_ERROR(cli_b.detach_surface(moved_surf.id()), sys::Error::AccessDenied);

  // Badged caller cannot call ReleaseOwner; supervisor cannot pass owner_badge=0.
  KEXPECT_ERROR(cli_a.release_owner(10), sys::Error::AccessDenied);
  KEXPECT_ERROR(sup_cli.release_owner(0), sys::Error::InvalidArgument);

  // ConsoleWrite (multi-chunk > MAX_CONSOLE_CHUNK) and ConsoleClear.
  std::array<char, 600> long_msg{};
  long_msg.fill('Z');
  KEXPECT_OK(cli_a.console_write({long_msg.data(), long_msg.size()}));
  {
    rt::LockGuard guard{srv.console.lock};
    KEXPECT_EQ(srv.console.bytes_written, long_msg.size());
  }
  KEXPECT_OK(cli_a.console_clear());
  {
    rt::LockGuard guard{srv.console.lock};
    KEXPECT_EQ(srv.console.clear_count, 1u);
    KEXPECT_EQ(srv.console.bytes_written, 0u);
  }

  // Scalability: attach 36 surfaces on one owner (past old MAX_PER_OWNER=4 and MAX_SURFACES=32).
  ulib::Vector<rt::fb::Surface> many_surfaces{};
  KREQUIRE(many_surfaces.reserve(35));
  for (std::size_t i = 0; i < 35; ++i) {
    auto s = rt::fb::Surface::create(cli_a, 16, 16);
    KREQUIRE_OK(s);
    KREQUIRE(many_surfaces.push_back(std::move(*s)));
  }

  many_surfaces.back().pixels()[0] = 0x00C0FFEEu;
  KEXPECT_OK(many_surfaces.back().present());
  KEXPECT_EQ(srv.backend.vram[0], 0x00C0FFEEu);
  // Release surface handles without RPC detach so ReleaseOwner(10) drops all 36 live surfaces.
  const std::uint32_t last_id = many_surfaces.back().id();
  many_surfaces.clear();

  // ReleaseOwner(10) drops all 36 of owner_a's surfaces and resumes the console.
  KEXPECT_OK(sup_cli.release_owner(10));
  KEXPECT(srv.console.active.load(std::memory_order_acquire));
  KEXPECT_ERROR(cli_a.present(moved_surf.id()), sys::Error::NotFound);
  KEXPECT_ERROR(cli_a.present(last_id), sys::Error::NotFound);

  // Bounds, alignment, rights, and invalid opcode checks.
  const auto vmo = sys::cap::create_vmo(4096);
  KREQUIRE_OK(vmo);
  const auto no_read_vmo = sys::cap::mint(sys::NULL_CAP, *vmo, sys::NULL_CAP, sys::CapRights::None);
  KREQUIRE_OK(no_read_vmo);

  KEXPECT_ERROR(cli_a.attach_surface(*vmo, 0, 16, 64, 4096), sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.attach_surface(*vmo, MOCK_W + 1, 16, (MOCK_W + 1) * 4, 4096),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.attach_surface(*vmo, 16, 16, 66, 4096), sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.attach_surface(*vmo, 16, 16, 60, 4096), sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.attach_surface(*vmo, 16, 16, 64, 512), sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.attach_surface(*vmo, 0x40000001u, 1, 64, 4096), sys::Error::InvalidArgument);

  // Missing Grant on endpoint (drops transferred cap) and missing Read on VMO cap.
  KEXPECT_ERROR(rt::fb::Client{*no_grant}.attach_surface(*vmo, 16, 16, 64, 4096),
                sys::Error::InvalidArgument);
  const std::array<sys::CapTransfer, 1> bad_xfer{{
      {.src_cap = *no_read_vmo, .rights_mask = sys::CapRights::None},
  }};
  const rt::fb::AttachReq valid_req{.width = 16, .height = 16, .pitch = 64, .vmo_bytes = 4096};
  KEXPECT_ERROR(rt::rpc::call_void(*owner_a, std::to_underlying(rt::fb::Op::AttachSurface),
                                   valid_req, bad_xfer),
                sys::Error::AccessDenied);

  // Oversized Present rect_count, oversized ConsoleWrite, unknown surface, and invalid opcode.
  const rt::fb::PresentReq bad_present{.surface_id = 1, .rect_count = rt::fb::MAX_INLINE_RECTS + 1};
  KEXPECT_ERROR(rt::rpc::call_void(*owner_a, std::to_underlying(rt::fb::Op::Present), bad_present),
                sys::Error::InvalidArgument);
  const rt::fb::ConsoleWriteReq bad_write{.len = rt::fb::MAX_CONSOLE_CHUNK + 1};
  KEXPECT_ERROR(
      rt::rpc::call_void(*owner_a, std::to_underlying(rt::fb::Op::ConsoleWrite), bad_write),
      sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.detach_surface(0), sys::Error::InvalidArgument);
  KEXPECT_ERROR(cli_a.detach_surface(999), sys::Error::NotFound);
  KEXPECT_ERROR(rt::rpc::call_void(*owner_a, 0x9999u), sys::Error::InvalidArgument);

  (void)sys::cap::remove(sys::NULL_CAP, *no_read_vmo);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);
  (void)sys::cap::remove(sys::NULL_CAP, *no_grant);
  (void)sys::cap::remove(sys::NULL_CAP, *owner_b);
  (void)sys::cap::remove(sys::NULL_CAP, *owner_a);
}

KTEST(FbService, live_service_geometry_rendering_and_security) {
  const auto* bi = rt::boot_info();
  if (bi == nullptr || !bi->has_framebuffer() || bi->initrd.is_null()) {
    KTEST_SKIP("no boot framebuffer or initrd on this machine");
  }

  FbHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::fb::Client fb_pub = harness.public_client();
  const rt::fb::Client fb_sup = harness.supervisor_client();

  const auto info = fb_pub.get_info();
  KREQUIRE_OK(info);
  KEXPECT_EQ(info->width, bi->framebuffer.width);
  KEXPECT_EQ(info->height, bi->framebuffer.height);
  KEXPECT_EQ(info->pitch, bi->framebuffer.pitch);
  KEXPECT_EQ(info->bpp, bi->framebuffer.bpp);
  KEXPECT_EQ(info->rotation, bi->framebuffer.rotation);

  // Public registry endpoint (badge=1) must reject supervisor-only ReleaseOwner.
  KEXPECT_ERROR(fb_pub.release_owner(1), sys::Error::AccessDenied);

  // Mint isolated client caps (badges 10 and 20) from service_ep.
  const auto ep_a = sys::cap::mint(sys::NULL_CAP, harness.service_ep(), sys::NULL_CAP,
                                   sys::CapRights::ClientCall | sys::CapRights::Grant, 10);
  const auto ep_b = sys::cap::mint(sys::NULL_CAP, harness.service_ep(), sys::NULL_CAP,
                                   sys::CapRights::ClientCall | sys::CapRights::Grant, 20);
  KREQUIRE_OK(ep_a);
  KREQUIRE_OK(ep_b);

  const rt::fb::Client cli_a{*ep_a};
  const rt::fb::Client cli_b{*ep_b};

  auto sa =
      rt::fb::Surface::create(cli_a, std::min(info->width, 128u), std::min(info->height, 64u));
  auto sb = rt::fb::Surface::create(cli_b, std::min(info->width, 64u), std::min(info->height, 64u));
  KREQUIRE_OK(sa);
  KREQUIRE_OK(sb);

  std::fill_n(sa->pixels(), (sa->pitch() / 4u) * sa->height(), 0x00182838u);
  const std::array<rt::fb::DirtyRect, 2> dirty{{
      {.x = 0, .y = 0, .w = 32, .h = 16},
      {.x = 16, .y = 8, .w = 32, .h = 16},
  }};
  KEXPECT_OK(sa->present(dirty));
  KEXPECT_OK(sa->present());

  // Cross-owner isolation and selective ReleaseOwner(10).
  KEXPECT_ERROR(cli_b.present(sa->id()), sys::Error::AccessDenied);
  KEXPECT_OK(fb_sup.release_owner(10));
  KEXPECT_ERROR(sa->present(), sys::Error::NotFound);
  KEXPECT_OK(sb->present());
  sb->reset();

  // Console write and clear on live fb.elf.
  KEXPECT_OK(fb_pub.console_write("fb live test\n"));
  KEXPECT_OK(fb_pub.console_clear());

  (void)sys::cap::remove(sys::NULL_CAP, *ep_b);
  (void)sys::cap::remove(sys::NULL_CAP, *ep_a);
}
}  // namespace user::testing
