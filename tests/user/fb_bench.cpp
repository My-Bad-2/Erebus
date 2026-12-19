#include <algorithm>
#include <array>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

#include "bench.hpp"
#include "fb/blitter.hpp"
#include "fb/console/palette.hpp"
#include "fb/console/renderer.hpp"
#include "fb/console/text_grid.hpp"
#include "fb/console/vt_parser.hpp"
#include "fb/dirty.hpp"
#include "fb/font/font.hpp"
#include "fb/font/font_renderer.hpp"
#include "ktest.hpp"
#include "root/fault_monitor.hpp"
#include "root/registry.hpp"
#include "rt/fb.hpp"
#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "rt/runtime.hpp"
#include "rt/tar.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::testing {
namespace {
namespace bench = ktest::bench;

constexpr std::uint8_t kBenchFontBytes[] = {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#embed "../../user/fb/src/fonts/spleen-8x16.psf"
#pragma clang diagnostic pop
};

class LiveFbBenchHarness {
  sys::CapId m_reg_ep{sys::NULL_CAP};
  sys::CapId m_fault_ep{sys::NULL_CAP};
  root::ServiceRegistry* m_registry{nullptr};
  rt::Thread m_reg_thread{};
  rt::Thread m_fault_thread{};
  rt::elf::Spawned m_fb_proc{};
  sys::CapId m_fb_ep{sys::NULL_CAP};

 public:
  LiveFbBenchHarness() noexcept = default;
  LiveFbBenchHarness(const LiveFbBenchHarness&) = delete;
  LiveFbBenchHarness& operator=(const LiveFbBenchHarness&) = delete;
  ~LiveFbBenchHarness() noexcept { shutdown(); }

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
    if (!reg_ep || !fault_ep) {
      (void)sys::mem::unmap(*mapped);
      if (reg_ep) (void)sys::cap::remove(sys::NULL_CAP, *reg_ep);
      if (fault_ep) (void)sys::cap::remove(sys::NULL_CAP, *fault_ep);
      return std::unexpected(sys::Error::OutOfMemory);
    }
    m_reg_ep = *reg_ep;
    m_fault_ep = *fault_ep;

    m_registry = new root::ServiceRegistry{m_reg_ep};
    if (m_registry == nullptr) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto rt_th = rt::Thread::spawn(
        "fb-bench-reg", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
        m_registry);
    if (!rt_th) {
      (void)sys::mem::unmap(*mapped);
      return std::unexpected(rt_th.error());
    }
    m_reg_thread = std::move(*rt_th);

    auto ft_th = rt::Thread::spawn(
        "fb-bench-flt",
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
          return std::move(b.with_fault_endpoint(m_fault_ep, 1)
                               .with_registry(m_reg_ep,
                                              sys::CapRights::ClientCall | sys::CapRights::Grant, 1)
                               .with_framebuffer(bi))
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

  [[nodiscard]] rt::fb::Client client() const noexcept { return rt::fb::Client{m_fb_ep}; }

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

KTEST(BenchFb, rendering_and_blitting) {
  fb::BitmapFont font;
  KREQUIRE(font.load_psf2(std::as_bytes(std::span{kBenchFontBytes})));
  const fb::FontRenderer fr{font};

  fb::console::ConsoleRenderer cr;
  KREQUIRE(cr.init(1024, 768, 1, fr));

  bench::report("fb.fill_rect_full_1024x768", 4, 32, [&] {
    cr.clear_background();
    bench::do_not_optimize(cr.surface().data);
  });

  bench::report("fb.fill_rect_sub_256x128", 8, 128, [&] {
    cr.fill_rect(128, 128, 256, 128, 0x001E293Bu);
    bench::do_not_optimize(cr.surface().data);
  });

  constexpr std::size_t BUF_BYTES = 64u * 1024u;
  alignas(64) std::array<std::uint8_t, BUF_BYTES + 64> src_buf{};
  alignas(64) std::array<std::uint8_t, BUF_BYTES + 64> dst_buf{};
  for (std::size_t i = 0; i < src_buf.size(); ++i) {
    src_buf[i] = static_cast<std::uint8_t>(i);
  }

  bench::report("fb.stream_copy_aligned_64k", 8, 64, [&] {
    fb::blitter::stream_copy(dst_buf.data(), src_buf.data(), BUF_BYTES);
    ulib::simd::sfence();
    bench::clobber_memory();
  });

  bench::report("fb.stream_copy_unaligned_64k", 8, 64, [&] {
    fb::blitter::stream_copy(dst_buf.data() + 7, src_buf.data() + 3, BUF_BYTES);
    ulib::simd::sfence();
    bench::clobber_memory();
  });

  bench::report("fb.stream_swap_rb_aligned_16kpx", 8, 64, [&] {
    fb::blitter::stream_swap_rb(dst_buf.data(), src_buf.data(), BUF_BYTES / 4u);
    ulib::simd::sfence();
    bench::clobber_memory();
  });

  const fb::MutableSurfaceView surf = cr.mutable_surface();
  const fb::TextStyle st1{.fg = 0x00E2E8F0u, .bg = 0x000F141Bu, .scale = 1, .underline = false};
  const fb::TextStyle st2{.fg = 0x00E2E8F0u, .bg = 0x000F141Bu, .scale = 2, .underline = false};

  bench::report("fb.font_draw_glyph_1x_256", 8, 64, [&] {
    for (std::uint32_t i = 0; i < 256; ++i) {
      const std::uint8_t ch = (i & 3u) == 0 ? ' ' : static_cast<std::uint8_t>('!' + (i % 90u));
      fr.draw_glyph(surf, (i & 63u) * 8u, (i >> 6) * 16u, ch, st1);
    }
    bench::do_not_optimize(surf.data);
  });

  bench::report("fb.font_draw_glyph_2x_256", 8, 32, [&] {
    for (std::uint32_t i = 0; i < 256; ++i) {
      const std::uint8_t ch = (i & 3u) == 0 ? ' ' : static_cast<std::uint8_t>('!' + (i % 90u));
      fr.draw_glyph(surf, (i & 31u) * 16u, (i >> 5) * 32u, ch, st2);
    }
    bench::do_not_optimize(surf.data);
  });

  fb::console::TextGrid grid;
  KREQUIRE(grid.init(cr.cols(), cr.rows()));
  fb::console::VtParser parser;

  constexpr std::string_view kLine =
      "\x1b[1;36m[fb]\x1b[0m rendering 128-column terminal line with ANSI style 0123456789\n";
  bench::report("fb.text_grid_feed_scroll_40l", 4, 32, [&] {
    for (int i = 0; i < 40; ++i) {
      parser.feed(kLine, grid);
    }
    bench::do_not_optimize(grid.visible_row(0).data());
  });

  fb::DirtyRegion<16> dirty;
  bench::report("fb.console_render_full_grid", 4, 32, [&] {
    dirty.clear();
    grid.mark_all_dirty();
    cr.render_grid(grid, fr, dirty);
    bench::do_not_optimize(dirty.size());
  });
}

KTEST(BenchFb, live_service_ipc_and_mmio) {
  const auto* bi = rt::boot_info();
  if (bi == nullptr || !bi->has_framebuffer() || bi->initrd.is_null()) {
    KTEST_SKIP("no boot framebuffer or initrd on this machine");
  }

  LiveFbBenchHarness harness;
  KREQUIRE_OK(harness.start(*bi));
  const rt::fb::Client cli = harness.client();

  const auto info = cli.get_info();
  KREQUIRE_OK(info);

  bench::report("fb.ipc_get_info_rt", 8, 128, [&] {
    const auto r = cli.get_info();
    bench::do_not_optimize(r);
  });

  auto surf = rt::fb::Surface::create(cli, info->width, info->height);
  KREQUIRE_OK(surf);
  std::fill_n(surf->pixels(), (surf->pitch() / 4u) * surf->height(), 0x001E293Bu);

  const std::array<rt::fb::DirtyRect, 1> one_rect{{{.x = 0, .y = 0, .w = 64, .h = 64}}};
  bench::report("fb.ipc_present_1rect_64x64", 8, 64, [&] {
    const auto r = surf->present(one_rect);
    bench::do_not_optimize(r);
  });

  std::array<rt::fb::DirtyRect, rt::fb::MAX_INLINE_RECTS> overlap_rects{};
  for (std::size_t i = 0; i < overlap_rects.size(); ++i) {
    const std::uint32_t off = static_cast<std::uint32_t>(i * 4u);
    overlap_rects[i] = {.x = off, .y = off, .w = 64, .h = 64};
  }
  bench::report("fb.ipc_present_16rects_overlap", 4, 32, [&] {
    const auto r = surf->present(overlap_rects);
    bench::do_not_optimize(r);
  });

  bench::report("fb.ipc_present_fullscreen", 2, 16, [&] {
    const auto r = surf->present();
    bench::do_not_optimize(r);
  });

  bench::report("fb.ipc_console_write_64b", 8, 64, [&] {
    const auto r = cli.console_write(
        "\x1b[32m[bench]\x1b[0m framebuffer console throughput sample line 012345\n");
    bench::do_not_optimize(r);
  });
}
}  // namespace user::testing
