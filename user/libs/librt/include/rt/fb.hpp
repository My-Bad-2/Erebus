#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <math/maths.hpp>
#include <span>
#include <string_view>
#include <utility>

#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::rt::fb {
inline constexpr std::string_view SERVICE_NAME = "fb";
inline constexpr registry::ProtocolId PROTOCOL_ID = registry::protocol_id("erebus.fb.v1");
inline constexpr std::size_t MAX_INLINE_RECTS = 16;
inline constexpr std::size_t MAX_CONSOLE_CHUNK = 480;

enum class Op : std::uint32_t {
  GetInfo = 1,        // -> InfoReply
  AttachSurface = 2,  // AttachReq + 1 SharedVmObject cap (Read) -> SurfaceReply
  DetachSurface = 3,  // SurfaceIdReq -> ok()
  Present = 4,        // PresentReq -> ok()
  ConsoleWrite = 5,   // ConsoleWriteReq -> ok()
  ConsoleClear = 6,   // -> ok()
  ReleaseOwner = 7,   // rpc::OwnerReq -> ok() (supervisor badge == 0 only)
};

struct DirtyRect {
  std::uint32_t x{0};
  std::uint32_t y{0};
  std::uint32_t w{0};
  std::uint32_t h{0};

  [[nodiscard]] constexpr bool empty() const noexcept { return w == 0 || h == 0; }
  [[nodiscard]] constexpr std::uint64_t right() const noexcept { return std::uint64_t{x} + w; }
  [[nodiscard]] constexpr std::uint64_t bottom() const noexcept { return std::uint64_t{y} + h; }
  [[nodiscard]] constexpr std::uint64_t area() const noexcept { return std::uint64_t{w} * h; }

  [[nodiscard]] constexpr DirtyRect clip(std::uint32_t max_w, std::uint32_t max_h) const noexcept {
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

  [[nodiscard]] constexpr bool contains(const DirtyRect& o) const noexcept {
    return !o.empty() && x <= o.x && y <= o.y && right() >= o.right() && bottom() >= o.bottom();
  }

  [[nodiscard]] constexpr DirtyRect unite(const DirtyRect& o) const noexcept {
    if (empty()) {
      return o;
    }

    if (o.empty()) {
      return *this;
    }

    const std::uint32_t nx = std::min(x, o.x);
    const std::uint32_t ny = std::min(y, o.y);
    const std::uint64_t nw = std::max(right(), o.right()) - nx;
    const std::uint64_t nh = std::max(bottom(), o.bottom()) - ny;
    return {
        .x = nx,
        .y = ny,
        .w = static_cast<std::uint32_t>(std::min<std::uint64_t>(nw, ~std::uint32_t{0})),
        .h = static_cast<std::uint32_t>(std::min<std::uint64_t>(nh, ~std::uint32_t{0})),
    };
  }
};
static_assert(sizeof(DirtyRect) == 16 && rpc::Payload<DirtyRect>);

struct InfoReply {
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t pitch{0};
  std::uint16_t bpp{0};
  std::uint16_t edid_width_mm{0};
  std::uint16_t edid_height_mm{0};
  std::uint8_t rotation{0};
  std::uint8_t red_mask_size{0};
  std::uint8_t red_mask_shift{0};
  std::uint8_t green_mask_size{0};
  std::uint8_t green_mask_shift{0};
  std::uint8_t blue_mask_size{0};
  std::uint8_t blue_mask_shift{0};
  std::uint8_t reserved[3]{};
};
static_assert(rpc::Payload<InfoReply>);

struct AttachReq {
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t pitch{0};
  std::uint32_t vmo_bytes{0};
};
static_assert(rpc::Payload<AttachReq>);

struct SurfaceReply {
  std::uint32_t surface_id{0};
};
static_assert(rpc::Payload<SurfaceReply>);

struct SurfaceIdReq {
  std::uint32_t surface_id{0};
};
static_assert(rpc::Payload<SurfaceIdReq>);

struct PresentReq {
  std::uint32_t surface_id{0};
  std::uint32_t rect_count{0};  // 0 means present full surface.
  std::array<DirtyRect, MAX_INLINE_RECTS> rects{};
};
static_assert(rpc::Payload<PresentReq>);

struct ConsoleWriteReq {
  std::uint32_t len{0};
  std::array<char, MAX_CONSOLE_CHUNK> data{};
};
static_assert(rpc::Payload<ConsoleWriteReq>);

class Client {
 public:
  explicit Client(sys::CapId ep) noexcept : m_ep(ep) {}

  [[nodiscard]] static sys::Result<Client> try_connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    auto ep = registry::lookup(SERVICE_NAME, registry_ep);
    if (!ep) {
      return std::unexpected(ep.error());
    }

    return Client{*ep};
  }

  [[nodiscard]] static sys::Result<Client> connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    auto ep = registry::wait_for(SERVICE_NAME, registry_ep);
    if (!ep) {
      return std::unexpected(ep.error());
    }

    return Client{*ep};
  }

  [[nodiscard]] sys::CapId endpoint() const noexcept { return m_ep; }
  [[nodiscard]] sys::Result<InfoReply> get_info() const noexcept {
    return rpc::call<InfoReply>(m_ep, std::to_underlying(Op::GetInfo));
  }

  [[nodiscard]] sys::Result<std::uint32_t> attach_surface(sys::CapId vmo, std::uint32_t width,
                                                          std::uint32_t height, std::uint32_t pitch,
                                                          std::uint32_t vmo_bytes) const noexcept {
    const AttachReq req{.width = width, .height = height, .pitch = pitch, .vmo_bytes = vmo_bytes};
    // Grant Read-only (no Write, no Manage) so fb maps safely and cannot be resized by peer.
    const std::array<sys::CapTransfer, 1> caps = {{
        {.src_cap = vmo, .rights_mask = sys::CapRights::Read},
    }};

    return rpc::call<SurfaceReply>(m_ep, std::to_underlying(Op::AttachSurface), req, caps)
        .transform([](const SurfaceReply& r) { return r.surface_id; });
  }

  [[nodiscard]] sys::Result<void> detach_surface(std::uint32_t surface_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::DetachSurface),
                          SurfaceIdReq{.surface_id = surface_id});
  }

  [[nodiscard]] sys::Result<void> present(std::uint32_t surface_id,
                                          std::span<const DirtyRect> rects = {}) const noexcept {
    if (rects.size() > MAX_INLINE_RECTS) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    PresentReq req{
        .surface_id = surface_id,
        .rect_count = static_cast<std::uint32_t>(rects.size()),
    };

    std::copy_n(rects.begin(), rects.size(), req.rects.begin());
    const std::size_t payload_bytes =
        offsetof(PresentReq, rects) + rects.size() * sizeof(DirtyRect);
    return rpc::call_bytes(m_ep, std::to_underlying(Op::Present),
                           {reinterpret_cast<const std::byte*>(&req), payload_bytes})
        .transform([](const rpc::Reader& r) { r.release_caps(0); });
  }

  [[nodiscard]] sys::Result<void> console_write(std::string_view text) const noexcept {
    while (!text.empty()) {
      const std::size_t n = std::min(text.size(), MAX_CONSOLE_CHUNK);
      ConsoleWriteReq req{.len = static_cast<std::uint32_t>(n)};
      std::memcpy(req.data.data(), text.data(), n);
      const std::size_t payload_bytes = offsetof(ConsoleWriteReq, data) + n;
      auto res = rpc::call_bytes(m_ep, std::to_underlying(Op::ConsoleWrite),
                                 {reinterpret_cast<const std::byte*>(&req), payload_bytes});
      if (!res) {
        return std::unexpected(res.error());
      }

      res->release_caps(0);
      text.remove_prefix(n);
    }

    return {};
  }

  [[nodiscard]] sys::Result<void> console_clear() const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::ConsoleClear));
  }

  [[nodiscard]] sys::Result<void> release_owner(std::uint64_t owner_badge) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::ReleaseOwner),
                          rpc::OwnerReq{.owner_badge = owner_badge});
  }

 private:
  sys::CapId m_ep{sys::NULL_CAP};
};

// RAII client-owned 32-bpp BGRX8888 surface backed by a WB SharedVmObject.
class Surface {
  sys::CapId m_ep{sys::NULL_CAP};
  sys::CapId m_vmo{sys::NULL_CAP};
  std::uint32_t* m_pixels{nullptr};
  std::uint32_t m_id{0};
  std::uint32_t m_width{0};
  std::uint32_t m_height{0};
  std::uint32_t m_pitch{0};

  Surface() noexcept = default;

 public:
  [[nodiscard]] static sys::Result<Surface> create(const Client& client, std::uint32_t width,
                                                   std::uint32_t height) noexcept {
    const auto pitch = ulib::maths::checked_mul<std::uint32_t>(width, 4u);
    const auto raw_bytes =
        pitch ? ulib::maths::checked_mul<std::uint64_t>(*pitch, height) : std::nullopt;
    const auto vmo_bytes =
        raw_bytes ? ulib::maths::align_up_checked(*raw_bytes, 4096ul) : std::nullopt;
    if (!vmo_bytes || *vmo_bytes == 0 || *vmo_bytes > ~std::uint32_t{0}) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    auto vmo = sys::cap::create_vmo(*vmo_bytes);
    if (!vmo) {
      return std::unexpected(vmo.error());
    }

    auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite);
    if (!mapped) {
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(mapped.error());
    }

    auto id =
        client.attach_surface(*vmo, width, height, *pitch, static_cast<std::uint32_t>(*vmo_bytes));
    if (!id) {
      (void)sys::mem::unmap(*mapped);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(id.error());
    }

    Surface s{};
    s.m_ep = client.endpoint();
    s.m_vmo = *vmo;
    s.m_pixels = static_cast<std::uint32_t*>(*mapped);
    s.m_id = *id;
    s.m_width = width;
    s.m_height = height;
    s.m_pitch = *pitch;
    return s;
  }

  Surface(const Surface&) = delete;
  Surface& operator=(const Surface&) = delete;

  Surface(Surface&& o) noexcept
      : m_ep(std::exchange(o.m_ep, sys::NULL_CAP)),
        m_vmo(std::exchange(o.m_vmo, sys::NULL_CAP)),
        m_pixels(std::exchange(o.m_pixels, nullptr)),
        m_id(std::exchange(o.m_id, 0)),
        m_width(std::exchange(o.m_width, 0)),
        m_height(std::exchange(o.m_height, 0)),
        m_pitch(std::exchange(o.m_pitch, 0)) {}

  Surface& operator=(Surface&& o) noexcept {
    if (this != &o) {
      reset();
      m_ep = std::exchange(o.m_ep, sys::NULL_CAP);
      m_vmo = std::exchange(o.m_vmo, sys::NULL_CAP);
      m_pixels = std::exchange(o.m_pixels, nullptr);
      m_id = std::exchange(o.m_id, 0);
      m_width = std::exchange(o.m_width, 0);
      m_height = std::exchange(o.m_height, 0);
      m_pitch = std::exchange(o.m_pitch, 0);
    }

    return *this;
  }

  ~Surface() noexcept { reset(); }

  void reset() noexcept {
    if (m_id != 0 && !m_ep.is_null()) {
      (void)Client{m_ep}.detach_surface(m_id);
      m_id = 0;
    }

    if (m_pixels != nullptr) {
      (void)sys::mem::unmap(m_pixels);
      m_pixels = nullptr;
    }

    if (!m_vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_vmo);
      m_vmo = sys::NULL_CAP;
    }
  }

  [[nodiscard]] std::uint32_t* pixels() const noexcept { return m_pixels; }
  [[nodiscard]] std::uint32_t id() const noexcept { return m_id; }
  [[nodiscard]] std::uint32_t width() const noexcept { return m_width; }
  [[nodiscard]] std::uint32_t height() const noexcept { return m_height; }
  [[nodiscard]] std::uint32_t pitch() const noexcept { return m_pitch; }

  [[nodiscard]] sys::Result<void> present(std::span<const DirtyRect> rects = {}) const noexcept {
    if (m_id == 0 || m_ep.is_null()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidState);
    }

    return Client{m_ep}.present(m_id, rects);
  }
};
}  // namespace user::rt::fb
