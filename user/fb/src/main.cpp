#include <span>
#include <utility>

#include "console.hpp"
#include "font/font.hpp"
#include "limine_backend.hpp"
#include "rt/fb.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/startup.hpp"
#include "rt/sync.hpp"
#include "service.hpp"

namespace user {
namespace {
constexpr std::uint64_t PUBLIC_FB_BADGE = 1;

constexpr std::uint8_t kFontBytes[] = {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc23-extensions"
#embed "fonts/spleen-8x16.psf"

#pragma clang diagnostic pop
};
}  // namespace

int main() noexcept {
  const auto* si = rt::startup_info();
  if (si == nullptr) {
    sys::debug::print("fb: missing StartupInfo\n");
    return 1;
  }

  if (!si->has_framebuffer()) {
    sys::debug::print("fb: no boot framebuffer present, exiting\n");
    return 0;
  }

  auto backend = fb::LimineFbBackend::create(si->framebuffer);
  if (!backend) {
    sys::debug::print("fb: failed to map framebuffer: {}\n", sys::to_string(backend.error()));
    return 1;
  }

  sys::CapId ep = si->find_cap("service_ep");
  bool owns_ep = false;
  if (ep.is_null()) {
    auto created = sys::cap::create_endpoint();
    if (!created) {
      sys::debug::print("fb: failed to create endpoint: {}\n", sys::to_string(created.error()));
      return 1;
    }

    ep = *created;
    owns_ep = true;
  }

  // Publish with badge=1 and Grant (needed for AttachSurface VMO transfer); keep badge=0 private.
  constexpr auto PUBLIC_RIGHTS = sys::CapRights::ClientCall | sys::CapRights::Grant;
  auto public_ep = sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP, PUBLIC_RIGHTS, PUBLIC_FB_BADGE);
  if (!public_ep) {
    sys::debug::print("fb: failed to mint public endpoint: {}\n",
                      sys::to_string(public_ep.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  const auto pub = rt::registry::publish(rt::fb::SERVICE_NAME, *public_ep, PUBLIC_RIGHTS);
  (void)sys::cap::remove(sys::NULL_CAP, *public_ep);
  if (!pub) {
    sys::debug::print("fb: failed to publish service: {}\n", sys::to_string(pub.error()));
    if (owns_ep) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return 1;
  }

  const fb::DisplayInfo& info = backend->info();
  sys::debug::print("fb: online ({}x{} {}bpp pitch={})\n", info.width, info.height, info.format.bpp,
                    info.pitch);

  rt::Mutex present_lock{};
  fb::BitmapFont font{};
  fb::console::Console console{*backend, present_lock};

  const bool font_ok = font.load_psf2(std::as_bytes(std::span{kFontBytes}));
  const bool console_ok =
      font_ok &&
      console.init(font, si->framebuffer.edid_width_mm, si->framebuffer.edid_height_mm) &&
      console.start();

  if (!console_ok) {
    sys::debug::print("fb: console init failed, continuing headless service only\n");
  }

  fb::ConsoleHooks hooks{};
  if (console_ok) {
    hooks = {
        .ctx = &console,
        .write =
            [](void* ctx, std::string_view text) noexcept {
              static_cast<fb::console::Console*>(ctx)->write(text);
            },
        .clear = [](void* ctx) noexcept { static_cast<fb::console::Console*>(ctx)->clear(); },
        .set_active =
            [](void* ctx, bool active) noexcept {
              static_cast<fb::console::Console*>(ctx)->set_active(active);
            },
    };
  }

  fb::FbService service{*backend, present_lock, hooks};

  struct WorkerCtx {
    sys::CapId ep;
    fb::FbService* service;
  } ctx{.ep = ep, .service = &service};

  auto run_server = [](void* raw) noexcept {
    const auto* c = static_cast<const WorkerCtx*>(raw);
    rt::rpc::Server server{c->ep};
    (void)server.run([&](const rt::rpc::Reader& req) noexcept { return c->service->handle(req); });
  };

  rt::Thread worker{};
  if (auto wk = rt::Thread::spawn("fb-worker", run_server, &ctx)) {
    worker = std::move(*wk);
  }

  run_server(&ctx);

  (void)rt::registry::unpublish(rt::fb::SERVICE_NAME);
  (void)sys::cap::revoke(sys::NULL_CAP, ep);
  if (worker.joinable()) {
    (void)worker.join();
  }

  (void)sys::cap::remove(sys::NULL_CAP, ep);
  console.stop();
  return 0;
}
}  // namespace user
