// Unit tests for user::rt::log: framebuffer-first output, ANSI styling, level filtering,
// automatic fallback to sys::debug::print(), and disconnect/reconnect recovery.
#include "rt/log.hpp"

#include <array>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "ktest.hpp"
#include "root/registry.hpp"
#include "rt/fb.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/sync.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"

namespace user::testing {
namespace {
class MockFbConsoleServer {
  rt::Mutex m_lock{};
  ulib::Vector<char> m_captured{};

 public:
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept {
    req.release_caps(0);
    if (static_cast<rt::fb::Op>(req.label()) != rt::fb::Op::ConsoleWrite) {
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
    }

    struct WriteHeader {
      std::uint32_t len{0};
    };
    const auto hdr = req.read<WriteHeader>();
    if (!hdr || hdr->len > rt::fb::MAX_CONSOLE_CHUNK) [[unlikely]] {
      return rt::rpc::Reply::error(sys::Error::InvalidArgument);
    }

    if (hdr->len > 0) {
      std::array<char, rt::fb::MAX_CONSOLE_CHUNK> text{};
      if (!req.read_bytes({reinterpret_cast<std::byte*>(text.data()), hdr->len},
                          sizeof(WriteHeader))) [[unlikely]] {
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      rt::LockGuard guard{m_lock};
      for (std::size_t i = 0; i < hdr->len; ++i) {
        if (!m_captured.push_back(text[i])) [[unlikely]] {
          return rt::rpc::Reply::error(sys::Error::OutOfMemory);
        }
      }
    }

    return rt::rpc::Reply::ok();
  }

  [[nodiscard]] bool contains(std::string_view needle) noexcept {
    rt::LockGuard guard{m_lock};
    const std::string_view hay{m_captured.data(), m_captured.size()};
    return hay.find(needle) != std::string_view::npos;
  }

  void clear() noexcept {
    rt::LockGuard guard{m_lock};
    m_captured.clear();
  }
};
}  // namespace

KTEST(Log, falls_back_to_debug_when_fb_unavailable) {
  rt::log::Logger logger{};
  logger.set_tag("log-fallback");

  KEXPECT(!logger.fb_connected());
  KEXPECT(!logger.try_connect_fb());
  KEXPECT_EQ(logger.write("plain fallback\n"), rt::log::Sink::Debug);
  KEXPECT_EQ(logger.write(""), rt::log::Sink::Debug);
  KEXPECT_EQ(logger.print("formatted fallback {}", 42), rt::log::Sink::Debug);
  KEXPECT_EQ(logger.println("line fallback {}", 7), rt::log::Sink::Debug);
  KEXPECT_EQ(logger.info("leveled fallback {}", "ok"), rt::log::Sink::Debug);

  // Multi-line and over-MAX_LOG_BYTES payloads split cleanly across debug::log chunks.
  std::array<char, sys::MAX_LOG_BYTES + 64> big{};
  big.fill('x');
  big[12] = '\n';
  KEXPECT_EQ(logger.write(std::string_view{big.data(), big.size()}), rt::log::Sink::Debug);
}

KTEST(Log, prefers_fb_console_handles_levels_disconnect_and_reconnect) {
  auto reg_ep = sys::cap::create_endpoint();
  auto fb_ep_a = sys::cap::create_endpoint();
  auto fb_ep_b = sys::cap::create_endpoint();
  KREQUIRE_OK(reg_ep);
  KREQUIRE_OK(fb_ep_a);
  KREQUIRE_OK(fb_ep_b);

  const auto owner = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                    sys::CapRights::ClientCall | sys::CapRights::Grant, 101);
  const auto client_reg = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                         sys::CapRights::ClientCall | sys::CapRights::Grant, 202);
  KREQUIRE_OK(owner);
  KREQUIRE_OK(client_reg);

  root::ServiceRegistry reg{*reg_ep};
  auto reg_thread = rt::Thread::spawn(
      "log-reg-test", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
      &reg);
  KREQUIRE_OK(reg_thread);

  MockFbConsoleServer fb_a{};
  struct ServerCtx {
    sys::CapId ep;
    MockFbConsoleServer* srv;
  } ctx_a{*fb_ep_a, &fb_a};

  auto fb_thread_a = rt::Thread::spawn(
      "log-fb-a",
      [](void* raw) noexcept {
        const auto* c = static_cast<const ServerCtx*>(raw);
        rt::rpc::Server srv{c->ep};
        (void)srv.run([c](const rt::rpc::Request& req) noexcept { return c->srv->handle(req); });
      },
      &ctx_a);
  KREQUIRE_OK(fb_thread_a);

  MockFbConsoleServer fb_b{};
  ServerCtx ctx_b{*fb_ep_b, &fb_b};
  auto fb_thread_b = rt::Thread::spawn(
      "log-fb-b",
      [](void* raw) noexcept {
        const auto* c = static_cast<const ServerCtx*>(raw);
        rt::rpc::Server srv{c->ep};
        (void)srv.run([c](const rt::rpc::Request& req) noexcept { return c->srv->handle(req); });
      },
      &ctx_b);
  KREQUIRE_OK(fb_thread_b);

  const auto stop_ep = [](sys::CapId& ep) noexcept {
    if (!ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, ep);
      (void)sys::cap::remove(sys::NULL_CAP, ep);
      ep = sys::NULL_CAP;
    }
  };

  // Publish first mock fb service into the mock registry.
  KEXPECT_OK(rt::registry::publish(rt::fb::SERVICE_NAME, *fb_ep_a,
                                   sys::CapRights::ClientCall | sys::CapRights::Grant, *owner));

  rt::log::Logger logger{};
  logger.set_registry(*client_reg);
  logger.set_retry_interval(0);
  logger.set_tag("test-app");

  KEXPECT_EQ(logger.write("hello fb\n"), rt::log::Sink::Framebuffer);
  KEXPECT(logger.fb_connected());
  KEXPECT(fb_a.contains("hello fb\n"));

  KEXPECT_EQ(logger.println("line {}", 123), rt::log::Sink::Framebuffer);
  KEXPECT(fb_a.contains("line 123\n"));

  KEXPECT_EQ(logger.info("styled msg {}", 7), rt::log::Sink::Framebuffer);
  KEXPECT(fb_a.contains("\x1b["));
  KEXPECT(fb_a.contains("INF"));
  KEXPECT(fb_a.contains("test-app"));
  KEXPECT(fb_a.contains("styled msg 7\n"));

  // Min level filtering suppresses lower levels without emitting to FB.
  fb_a.clear();
  logger.set_min_level(rt::log::Level::Warn);
  (void)logger.info("suppressed info");
  KEXPECT(!fb_a.contains("suppressed info"));
  KEXPECT_EQ(logger.warn("visible warn"), rt::log::Sink::Framebuffer);
  KEXPECT(fb_a.contains("visible warn"));

  // Debug-only bypasses FB while retaining or skipping FB sink.
  fb_a.clear();
  logger.set_debug_only(true);
  KEXPECT_EQ(logger.write("debug only line"), rt::log::Sink::Debug);
  KEXPECT(!fb_a.contains("debug only line"));
  logger.set_debug_only(false);
  KEXPECT_EQ(logger.write("resumed fb\n"), rt::log::Sink::Framebuffer);
  KEXPECT(fb_a.contains("resumed fb\n"));

  // When fb disconnects (endpoint revoked), logger drops the dead cap and falls back cleanly.
  stop_ep(*fb_ep_a);
  KEXPECT_OK(fb_thread_a->join());
  KEXPECT_EQ(logger.write("after disconnect"), rt::log::Sink::Debug);
  KEXPECT(!logger.fb_connected());

  // Republish a new fb instance; logger reconnects transparently on the next write.
  KEXPECT_OK(rt::registry::unpublish(rt::fb::SERVICE_NAME, *owner));
  KEXPECT_OK(rt::registry::publish(rt::fb::SERVICE_NAME, *fb_ep_b,
                                   sys::CapRights::ClientCall | sys::CapRights::Grant, *owner));
  KEXPECT_EQ(logger.write("reconnected fb\n"), rt::log::Sink::Framebuffer);
  KEXPECT(logger.fb_connected());
  KEXPECT(fb_b.contains("reconnected fb\n"));

  logger.detach_framebuffer();
  stop_ep(*fb_ep_b);
  KEXPECT_OK(fb_thread_b->join());

  (void)sys::cap::remove(sys::NULL_CAP, *owner);
  (void)sys::cap::remove(sys::NULL_CAP, *client_reg);
  stop_ep(*reg_ep);
  KEXPECT_OK(reg_thread->join());
}
}  // namespace user::testing