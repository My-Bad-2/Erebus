#include "fb/service.hpp"

#include <cstddef>
#include <maths.hpp>

#include "fb/dirty.hpp"
#include "sys/syscalls.hpp"

namespace user::fb {
namespace {
using rt::fb::AttachReq;
using rt::fb::ConsoleWriteReq;
using rt::fb::InfoReply;
using rt::fb::Op;
using rt::fb::OwnerReq;
using rt::fb::PresentReq;
using rt::fb::SurfaceIdReq;
using rt::fb::SurfaceReply;
using rt::rpc::Reader;
using rt::rpc::Reply;
}  // namespace

void FbService::finish_unmap(const UnmapWork& work) noexcept {
  if (work.mapping != nullptr) {
    (void)sys::mem::unmap(const_cast<std::uint8_t*>(work.mapping));
  }

  if (!work.vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, work.vmo);
  }
}

FbService::SlotScan FbService::scan_slots_locked(std::uint64_t owner_badge) const noexcept {
  SlotScan scan{};
  for (std::size_t i = 0; i < MAX_SURFACES; ++i) {
    const SurfaceSlot& s = m_slots[i];
    if (s.occupied() && !s.pending_destroy && s.owner_badge == owner_badge) {
      ++scan.owner_count;
    } else if (!s.occupied() && scan.free_idx == MAX_SURFACES) {
      scan.free_idx = i;
    }
  }

  return scan;
}

std::uint32_t FbService::alloc_surface_id_locked() noexcept {
  for (;;) {
    const std::uint32_t id = m_next_id++;
    if (m_next_id == 0) {
      m_next_id = 1;
    }

    bool in_use = false;
    for (const SurfaceSlot& s : m_slots) {
      if (s.id == id) {
        in_use = true;
        break;
      }
    }

    if (!in_use) {
      return id;
    }
  }
}

void FbService::maybe_resume_console() noexcept {
  if (m_console.set_active == nullptr) {
    return;
  }

  rt::LockGuard present_guard{m_present_lock};
  if (!m_console_suppressed) {
    return;
  }

  {
    rt::LockGuard table_guard{m_table_lock};
    if (has_live_surfaces_locked()) {
      return;
    }
  }

  m_console_suppressed = false;
  m_console.set_active(m_console.ctx, true);
}

FbService::~FbService() noexcept {
  for (SurfaceSlot& s : m_slots) {
    if (s.occupied()) {
      finish_unmap({.mapping = s.mapping, .vmo = s.vmo});
      s = {};
    }
  }
}

Reply FbService::handle(const Reader& req) noexcept {
  const auto op = static_cast<Op>(req.label());
  if (op != Op::AttachSurface) {
    req.release_caps(0);
  }

  switch (op) {
    case Op::GetInfo:
      return handle_get_info();
    case Op::AttachSurface:
      return handle_attach(req);
    case Op::DetachSurface:
      return handle_detach(req);
    case Op::Present:
      return handle_present(req);
    case Op::ConsoleWrite:
      return handle_console_write(req);
    case Op::ConsoleClear:
      return handle_console_clear();
    case Op::ReleaseOwner:
      return handle_release_owner(req);
    default:
      return Reply::error(sys::Error::InvalidArgument);
  }
}

Reply FbService::handle_get_info() const noexcept {
  const DisplayInfo& d = m_backend.info();
  const InfoReply reply{
      .width = d.width,
      .height = d.height,
      .pitch = d.pitch,
      .bpp = d.format.bpp,
      .edid_width_mm = d.edid_width_mm,
      .edid_height_mm = d.edid_height_mm,
      .rotation = d.rotation,
      .red_mask_size = d.format.r_size,
      .red_mask_shift = d.format.r_shift,
      .green_mask_size = d.format.g_size,
      .green_mask_shift = d.format.g_shift,
      .blue_mask_size = d.format.b_size,
      .blue_mask_shift = d.format.b_shift,
  };

  return Reply::ok(reply);
}

Reply FbService::handle_attach(const Reader& req) noexcept {
  const auto body = req.read<AttachReq>();
  if (!body || req.cap_count() < 1) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::InvalidArgument);
  }

  const sys::CapId vmo = req.cap(0);
  req.release_caps(1);  // Drop any unexpected extra caps

  const DisplayInfo& d = m_backend.info();
  const auto min_pitch = ulib::maths::checked_mul(body->width, 4u);
  const auto needed =
      min_pitch ? ulib::maths::checked_mul<std::uint64_t>(body->pitch, body->height) : std::nullopt;

  if (vmo.is_null() || body->width == 0 || body->height == 0 || body->width > d.width ||
      body->height > d.height || (body->pitch % 4u) != 0 || !min_pitch ||
      body->pitch < *min_pitch || !needed || *needed > body->vmo_bytes) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, vmo);
    return Reply::error(sys::Error::InvalidArgument);
  }

  // Reserve a slot before mapping so we fail fast on quota exhaustion.
  {
    rt::LockGuard guard{m_table_lock};
    const SlotScan scan = scan_slots_locked(req.badge());
    if (scan.owner_count >= MAX_PER_OWNER || scan.free_idx == MAX_SURFACES) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, vmo);
      return Reply::error(sys::Error::OutOfMemory);
    }
  }

  // Map read-only. Even if the client passed extra rights, fb never writes to a client surface.
  const std::size_t needed_pages = ulib::maths::div_round_up<std::size_t>(*needed, 0x1000u);
  const auto mapped = sys::mem::map_object(vmo, sys::AccessFlags::Read, 0, needed_pages);

  if (!mapped) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, vmo);
    return Reply::error(mapped.error());
  }

  std::uint32_t assigned_id;
  {
    rt::LockGuard guard{m_table_lock};
    const SlotScan scan = scan_slots_locked(req.badge());
    if (scan.owner_count >= MAX_PER_OWNER || scan.free_idx == MAX_SURFACES) [[unlikely]] {
      finish_unmap({static_cast<const std::uint8_t*>(*mapped), vmo});
      return Reply::error(sys::Error::OutOfMemory);
    }

    assigned_id = alloc_surface_id_locked();
    m_slots[scan.free_idx] = SurfaceSlot{
        .id = assigned_id,
        .owner_badge = req.badge(),
        .vmo = vmo,
        .mapping = static_cast<const std::uint8_t*>(*mapped),
        .width = body->width,
        .height = body->height,
        .pitch = body->pitch,
        .active_presents = 0,
        .pending_destroy = false,
    };
  }

  return Reply::ok(SurfaceReply{.surface_id = assigned_id});
}

Reply FbService::handle_detach(const Reader& req) noexcept {
  const auto body = req.read<SurfaceIdReq>();
  if (!body || body->surface_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  UnmapWork work{};
  bool check_resume;
  {
    rt::LockGuard guard{m_table_lock};
    std::size_t found = MAX_SURFACES;
    for (std::size_t i = 0; i < MAX_SURFACES; ++i) {
      if (m_slots[i].id == body->surface_id && !m_slots[i].pending_destroy) {
        found = i;
        break;
      }
    }

    if (found == MAX_SURFACES) [[unlikely]] {
      return Reply::error(sys::Error::NotFound);
    }

    SurfaceSlot& s = m_slots[found];
    if (req.badge() != 0 && s.owner_badge != req.badge()) [[unlikely]] {
      return Reply::error(sys::Error::AccessDenied);
    }

    if (s.active_presents == 0) {
      work = {.mapping = s.mapping, .vmo = s.vmo};
      s = {};
    } else {
      s.pending_destroy = true;
    }

    check_resume = !has_live_surfaces_locked();
  }

  finish_unmap(work);
  if (check_resume) {
    maybe_resume_console();
  }

  return Reply::ok();
}

Reply FbService::handle_present(const Reader& req) noexcept {
  struct PresentHeader {
    std::uint32_t surface_id{0};
    std::uint32_t rect_count{0};
  };
  static_assert(offsetof(PresentReq, rects) == sizeof(PresentHeader));

  const auto hdr = req.read<PresentHeader>();
  if (!hdr || hdr->surface_id == 0 || hdr->rect_count > rt::fb::MAX_INLINE_RECTS) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  std::array<rt::fb::DirtyRect, rt::fb::MAX_INLINE_RECTS> raw_rects{};
  if (hdr->rect_count > 0) {
    const std::size_t rect_bytes = hdr->rect_count * sizeof(rt::fb::DirtyRect);
    if (!req.read_bytes({reinterpret_cast<std::byte*>(raw_rects.data()), rect_bytes},
                        sizeof(PresentHeader))) [[unlikely]] {
      return Reply::error(sys::Error::InvalidArgument);
    }
  }

  SurfaceView view{};
  std::size_t slot_idx = MAX_SURFACES;
  {
    rt::LockGuard guard{m_table_lock};
    for (std::size_t i = 0; i < MAX_SURFACES; ++i) {
      SurfaceSlot& s = m_slots[i];
      if (s.id != hdr->surface_id || s.pending_destroy) {
        continue;
      }

      if (req.badge() != 0 && s.owner_badge != req.badge()) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      ++s.active_presents;
      slot_idx = i;
      view = {.data = s.mapping, .width = s.width, .height = s.height, .pitch = s.pitch};
      break;
    }
  }

  if (slot_idx == MAX_SURFACES) [[unlikely]] {
    return Reply::error(sys::Error::NotFound);
  }

  sys::Result<void> res{};
  if (hdr->rect_count <= 1) {
    const Rect single = hdr->rect_count == 0
                            ? Rect{.x = 0, .y = 0, .w = view.width, .h = view.height}
                            : Rect{.x = raw_rects[0].x,
                                   .y = raw_rects[0].y,
                                   .w = raw_rects[0].w,
                                   .h = raw_rects[0].h}
                                  .clip(view.width, view.height);

    rt::LockGuard guard{m_present_lock};
    if (!m_console_suppressed && m_console.set_active != nullptr) {
      m_console.set_active(m_console.ctx, false);
      m_console_suppressed = true;
    }

    if (!single.empty()) {
      res = m_backend.present(view, {&single, 1});
    }
  } else {
    DirtyRegion<rt::fb::MAX_INLINE_RECTS> dirty{};
    for (std::uint32_t i = 0; i < hdr->rect_count; ++i) {
      const auto& r = raw_rects[i];
      dirty.add({.x = r.x, .y = r.y, .w = r.w, .h = r.h}, view.width, view.height);
    }

    rt::LockGuard guard{m_present_lock};
    if (!m_console_suppressed && m_console.set_active != nullptr) {
      m_console.set_active(m_console.ctx, false);
      m_console_suppressed = true;
    }

    if (!dirty.empty()) {
      res = m_backend.present(view, dirty.rects());
    }
  }

  UnmapWork work{};
  bool check_resume = false;
  {
    rt::LockGuard guard{m_table_lock};
    SurfaceSlot& s = m_slots[slot_idx];
    if (--s.active_presents == 0 && s.pending_destroy) {
      work = {.mapping = s.mapping, .vmo = s.vmo};
      s = {};
      check_resume = !has_live_surfaces_locked();
    }
  }

  finish_unmap(work);
  if (check_resume) {
    maybe_resume_console();
  }

  return res ? Reply::ok() : Reply::error(res.error());
}

Reply FbService::handle_console_write(const Reader& req) const noexcept {
  struct WriteHeader {
    std::uint32_t len{0};
  };
  static_assert(offsetof(ConsoleWriteReq, data) == sizeof(WriteHeader));

  const auto hdr = req.read<WriteHeader>();
  if (!hdr || hdr->len > rt::fb::MAX_CONSOLE_CHUNK) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  if (m_console.write != nullptr && hdr->len > 0) {
    std::array<char, rt::fb::MAX_CONSOLE_CHUNK> text{};
    if (!req.read_bytes({reinterpret_cast<std::byte*>(text.data()), hdr->len}, sizeof(WriteHeader)))
        [[unlikely]] {
      return Reply::error(sys::Error::InvalidArgument);
    }

    m_console.write(m_console.ctx, {text.data(), hdr->len});
  }

  return Reply::ok();
}

Reply FbService::handle_console_clear() const noexcept {
  if (m_console.clear != nullptr) {
    m_console.clear(m_console.ctx);
  }

  return Reply::ok();
}

Reply FbService::handle_release_owner(const Reader& req) noexcept {
  if (req.badge() != 0) [[unlikely]] {
    return Reply::error(sys::Error::AccessDenied);
  }

  const auto body = req.read<OwnerReq>();
  if (!body || body->owner_badge == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  std::array<UnmapWork, MAX_SURFACES> to_unmap{};
  std::size_t count = 0;
  bool check_resume;
  {
    rt::LockGuard guard{m_table_lock};
    for (SurfaceSlot& s : m_slots) {
      if (!s.occupied() || s.owner_badge != body->owner_badge) {
        continue;
      }

      if (s.active_presents == 0) {
        to_unmap[count++] = {.mapping = s.mapping, .vmo = s.vmo};
        s = {};
      } else {
        s.pending_destroy = true;
      }
    }

    check_resume = !has_live_surfaces_locked();
  }

  for (std::size_t i = 0; i < count; ++i) {
    finish_unmap(to_unmap[i]);
  }

  if (check_resume) {
    maybe_resume_console();
  }

  return Reply::ok();
}
}  // namespace user::fb
