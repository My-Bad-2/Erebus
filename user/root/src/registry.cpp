#include "root/registry.hpp"

#include <algorithm>
#include <array>
#include <new>
#include <span>

#include "rt/log.hpp"
#include "sys/syscalls.hpp"

namespace user::root {
namespace {
constexpr auto ALLOWED_CLIENT_RIGHTS = sys::CapRights::ClientCall | sys::CapRights::Grant;

[[nodiscard]] bool is_valid_wire_name(const rt::registry::NamePayload& payload) noexcept {
  const std::string_view raw{payload.name, rt::registry::MAX_SERVICE_NAME};
  const std::size_t nul = raw.find('\0');
  return nul != std::string_view::npos && nul > 0;
}

[[nodiscard]] sys::CapTransfer make_client_cap(std::uint64_t caller_badge, sys::CapId endpoint,
                                               sys::CapRights rights,
                                               rt::registry::ServiceFlags flags) noexcept {
  std::uint64_t badge = rt::registry::has_flag(flags, rt::registry::ServiceFlags::PerClientBadge)
                            ? (caller_badge != 0 ? caller_badge : rt::registry::ANON_CLIENT_BADGE)
                            : 0;
  return {
      .src_cap = endpoint,
      .rights_mask = rights,
      .new_badge = badge,
  };
}

[[nodiscard]] sys::Result<void> validate_endpoint_cap(sys::CapId ep, sys::CapRights client_rights,
                                                      rt::registry::ServiceFlags flags) noexcept {
  if (ep.is_null() || client_rights == sys::CapRights::None ||
      (client_rights & ~ALLOWED_CLIENT_RIGHTS) != sys::CapRights::None) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (rt::registry::has_flag(flags, rt::registry::ServiceFlags::PerClientBadge)) {
    // Probing two distinct non-zero badges guarantees `ep` is unbadged and mintable.
    for (std::uint64_t probe_badge : {1, 2}) {
      auto probe = sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP, client_rights, probe_badge);
      if (!probe) [[unlikely]] {
        return std::unexpected(probe.error());
      }

      (void)sys::cap::remove(sys::NULL_CAP, *probe);
    }

    return {};
  }

  const auto copy_probe = sys::cap::copy(sys::NULL_CAP, ep, sys::NULL_CAP, client_rights);
  if (!copy_probe) [[unlikely]] {
    return std::unexpected(copy_probe.error());
  }

  (void)sys::cap::remove(sys::NULL_CAP, *copy_probe);
  return {};
}
}  // namespace

ServiceRegistry::~ServiceRegistry() noexcept {
  while (Waiter* const w = m_name_waiters.first()) {
    erase_waiter(w, true);
  }

  while (Waiter* const w = m_proto_waiters.first()) {
    erase_waiter(w, true);
  }

  while (Entry* const e = m_by_name.first()) {
    erase_entry(e);
  }
}

ServiceRegistry::Entry* ServiceRegistry::find_by_name(std::string_view name) noexcept {
  Entry* candidate = m_by_name.lower_bound(
      name,
      [](const Entry& item, std::string_view key) noexcept { return item.name.view() < key; });
  if (candidate != nullptr && candidate->name.view() == name) {
    return candidate;
  }

  return nullptr;
}

ServiceRegistry::Entry* ServiceRegistry::find_by_protocol(rt::registry::ProtocolId protocol_id,
                                                          std::uint32_t min_version,
                                                          std::uint32_t instance_index) noexcept {
  Entry* e = m_by_protocol.lower_bound(
      protocol_id, [](const Entry& item, rt::registry::ProtocolId key) noexcept {
        return item.protocol_id < key;
      });

  std::uint32_t seen = 0;
  while (e != nullptr && e->protocol_id == protocol_id) {
    if (e->version >= min_version) {
      if (seen == instance_index) {
        return e;
      }

      ++seen;
    }

    e = ProtocolTree::next(*e);
  }

  return nullptr;
}

std::size_t ServiceRegistry::count_owner_entries(std::uint64_t owner_badge) const noexcept {
  const Entry* e = m_by_owner.lower_bound(
      owner_badge,
      [](const Entry& item, std::uint64_t key) noexcept { return item.owner_badge < key; });

  std::size_t count = 0;
  while (e != nullptr && e->owner_badge == owner_badge) {
    ++count;
    e = OwnerTree::next(*e);
  }

  return count;
}

void ServiceRegistry::erase_entry(Entry* entry) noexcept {
  m_by_name.erase(*entry);
  if (entry->protocol_id != rt::registry::PROTOCOL_NONE) {
    m_by_protocol.erase(*entry);
  }

  m_by_owner.erase(*entry);
  if (rt::registry::has_flag(entry->flags, rt::registry::ServiceFlags::TrackOwner)) {
    m_trackers.erase(*entry);
    --m_tracker_count;
  }

  --m_entry_count;
  (void)sys::cap::remove(sys::NULL_CAP, entry->endpoint);
  delete entry;
}

void ServiceRegistry::erase_waiter(Waiter* waiter, bool send_abort) noexcept {
  if (waiter->by_protocol) {
    m_proto_waiters.erase(*waiter);
  } else {
    m_name_waiters.erase(*waiter);
  }

  m_waiters_by_owner.erase(*waiter);
  --m_waiter_count;

  const sys::CapId reply_cap = waiter->reply_cap;
  delete waiter;

  if (send_abort) {
    if (const auto staged = rt::rpc::Reply::error(sys::Error::InvalidState).stage()) {
      (void)sys::ipc::reply(*staged, reply_cap);
    }
  }

  (void)sys::cap::remove(sys::NULL_CAP, reply_cap);
}

void ServiceRegistry::wake_waiters_for(const Entry& entry) noexcept {
  const std::string_view name = entry.name.view();
  Waiter* nw = m_name_waiters.lower_bound(
      name,
      [](const Waiter& item, std::string_view key) noexcept { return item.name.view() < key; });

  while (nw != nullptr && nw->name.view() == name) {
    Waiter* const next = NameWaiterTree::next(*nw);
    const sys::CapId reply_cap = nw->reply_cap;
    const std::uint64_t caller_badge = nw->owner_badge;
    m_name_waiters.erase(*nw);
    m_waiters_by_owner.erase(*nw);
    --m_waiter_count;
    delete nw;

    // Reuses this thread's IpcBuffer for deferred replies; caller must not read `req` after.
    const auto xfer =
        make_client_cap(caller_badge, entry.endpoint, entry.client_rights, entry.flags);
    const auto reply = rt::rpc::Reply::ok_cap(xfer.src_cap, xfer.rights_mask, xfer.new_badge);
    if (const auto staged = reply.stage()) {
      (void)sys::ipc::reply(*staged, reply_cap);
    }

    (void)sys::cap::remove(sys::NULL_CAP, reply_cap);
    nw = next;
  }

  if (entry.protocol_id == rt::registry::PROTOCOL_NONE) {
    return;
  }

  Waiter* pw = m_proto_waiters.lower_bound(
      entry.protocol_id, [](const Waiter& item, rt::registry::ProtocolId key) noexcept {
        return item.protocol_id < key;
      });

  while (pw != nullptr && pw->protocol_id == entry.protocol_id) {
    Waiter* next = ProtoWaiterTree::next(*pw);
    if (entry.version >= pw->min_version) {
      const Entry* match = find_by_protocol(pw->protocol_id, pw->min_version, pw->instance_index);
      if (match != nullptr) {
        const sys::CapId reply_cap = pw->reply_cap;
        const std::uint64_t caller_badge = pw->owner_badge;
        m_proto_waiters.erase(*pw);
        m_waiters_by_owner.erase(*pw);
        --m_waiter_count;
        delete pw;

        auto xfer =
            make_client_cap(caller_badge, match->endpoint, match->client_rights, match->flags);
        auto reply = rt::rpc::Reply::ok(match->desc(), std::span{&xfer, 1});
        if (auto staged = reply.stage()) {
          (void)sys::ipc::reply(*staged, reply_cap);
        }

        (void)sys::cap::remove(sys::NULL_CAP, reply_cap);
      }
    }

    pw = next;
  }
}

rt::rpc::Reply ServiceRegistry::register_entry(
    const rt::rpc::Request& req, const rt::registry::RegisterServiceReq& spec) noexcept {
  const sys::CapId ep = req.cap(0);
  req.release_caps(1);

  if (!is_valid_wire_name(spec.name)) [[unlikely]] {
    if (!ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  if (rt::registry::has_flag(spec.flags, rt::registry::ServiceFlags::TrackOwner) &&
      spec.release_owner_op == 0) [[unlikely]] {
    if (!ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  const auto valid = validate_endpoint_cap(ep, spec.client_rights, spec.flags);
  if (!valid) [[unlikely]] {
    if (!ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, ep);
    }

    return rt::rpc::Reply::error(valid.error());
  }

  const std::string_view name = spec.name.view();
  if (find_by_name(name) != nullptr) {
    (void)sys::cap::remove(sys::NULL_CAP, ep);
    return rt::rpc::Reply::error(sys::Error::InvalidState);
  }

  if (m_entry_count >= MAX_ENTRIES || count_owner_entries(req.badge()) >= MAX_ENTRIES_PER_OWNER)
      [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, ep);
    return rt::rpc::Reply::error(sys::Error::OutOfMemory);
  }

  auto* const entry = new (std::nothrow_t{}) Entry{};
  if (entry == nullptr) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, ep);
    return rt::rpc::Reply::error(sys::Error::OutOfMemory);
  }

  entry->name = spec.name;
  entry->protocol_id = spec.protocol_id;
  entry->version = spec.version != 0 ? spec.version : 1;
  entry->flags = spec.flags;
  entry->client_rights = spec.client_rights;
  entry->release_owner_op = spec.release_owner_op;
  entry->endpoint = ep;
  entry->owner_badge = req.badge();
  entry->seq = m_next_seq++;

  m_by_name.insert(*entry);
  if (entry->protocol_id != rt::registry::PROTOCOL_NONE) {
    m_by_protocol.insert(*entry);
  }

  m_by_owner.insert(*entry);
  if (rt::registry::has_flag(entry->flags, rt::registry::ServiceFlags::TrackOwner)) {
    m_trackers.insert(*entry);
    ++m_tracker_count;
  }

  ++m_entry_count;
  rt::log::info("registry: published '{}' (proto {:#x})", name, entry->protocol_id);
  wake_waiters_for(*entry);
  return rt::rpc::Reply::ok();
}

rt::rpc::Reply ServiceRegistry::handle_register(const rt::rpc::Request& req) noexcept {
  const auto payload = req.read<rt::registry::NamePayload>();
  if (!payload) [[unlikely]] {
    req.release_caps(0);
    return rt::rpc::Reply::error(payload.error());
  }

  const rt::registry::RegisterServiceReq rq{
      .name = *payload,
      .protocol_id = rt::registry::PROTOCOL_NONE,
      .version = 1,
      .flags = rt::registry::ServiceFlags::None,
      .client_rights = ALLOWED_CLIENT_RIGHTS,
      .release_owner_op = 0,
  };
  return register_entry(req, rq);
}

rt::rpc::Reply ServiceRegistry::handle_register_service(const rt::rpc::Request& req) noexcept {
  const auto body = req.read<rt::registry::RegisterServiceReq>();
  if (!body) [[unlikely]] {
    req.release_caps(0);
    return rt::rpc::Reply::error(body.error());
  }

  return register_entry(req, *body);
}

rt::rpc::Reply ServiceRegistry::handle_lookup_protocol(const rt::rpc::Request& req,
                                                       bool wait) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::registry::ProtocolReq>();
  if (!body || body->protocol_id == rt::registry::PROTOCOL_NONE) [[unlikely]] {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  const Entry* match = find_by_protocol(body->protocol_id, body->min_version, body->instance_index);
  if (match) {
    auto xfer = make_client_cap(req.badge(), match->endpoint, match->client_rights, match->flags);
    return rt::rpc::Reply::ok(match->desc(), std::span{&xfer, 1});
  }

  if (!wait) {
    return rt::rpc::Reply::error(sys::Error::NotFound);
  }

  if (!req.reply_required()) {
    return rt::rpc::Reply::none();
  }

  if (m_waiter_count >= MAX_WAITERS) [[unlikely]] {
    return rt::rpc::Reply::error(sys::Error::OutOfMemory);
  }

  auto* const waiter = new (std::nothrow_t{}) Waiter{};
  if (waiter == nullptr) [[unlikely]] {
    return rt::rpc::Reply::error(sys::Error::OutOfMemory);
  }

  const auto saved = sys::ipc::save_reply();
  if (!saved) [[unlikely]] {
    delete waiter;
    return rt::rpc::Reply::error(saved.error());
  }

  waiter->protocol_id = body->protocol_id;
  waiter->min_version = body->min_version;
  waiter->instance_index = body->instance_index;
  waiter->seq = m_next_seq++;
  waiter->reply_cap = *saved;
  waiter->owner_badge = req.badge();
  waiter->by_protocol = true;
  m_proto_waiters.insert(*waiter);
  m_waiters_by_owner.insert(*waiter);
  ++m_waiter_count;
  return rt::rpc::Reply::defer();
}

rt::rpc::Reply ServiceRegistry::handle_list_services(const rt::rpc::Request& req) noexcept {
  req.release_caps(0);
  const auto body = req.read<rt::registry::ListReq>();
  if (!body) [[unlikely]] {
    return rt::rpc::Reply::error(body.error());
  }

  rt::registry::ListReply reply{};
  std::uint32_t seen = 0;
  for (const Entry* e = m_by_name.first(); e != nullptr; e = NameTree::next(*e)) {
    if (body->filter_protocol_id != rt::registry::PROTOCOL_NONE &&
        e->protocol_id != body->filter_protocol_id) {
      continue;
    }

    if (seen >= body->start_index && reply.count < rt::registry::MAX_LIST_ENTRIES) {
      reply.entries[reply.count++] = e->desc();
    }

    ++seen;
  }

  reply.total = seen;
  return rt::rpc::Reply::ok(reply);
}

rt::rpc::Reply ServiceRegistry::handle_query_trackers(const rt::rpc::Request& req) noexcept {
  req.release_caps(0);
  if (req.badge() != 0) [[unlikely]] {
    return rt::rpc::Reply::error(sys::Error::AccessDenied);
  }

  const auto body = req.read<rt::registry::ListReq>();
  if (!body) [[unlikely]] {
    return rt::rpc::Reply::error(body.error());
  }

  rt::registry::TrackerListReply reply{};
  std::array<sys::CapTransfer, rt::registry::MAX_TRACKER_BATCH> caps{};

  std::uint32_t idx = 0;
  for (const Entry* e = m_trackers.first(); e != nullptr; e = TrackerTree::next(*e)) {
    if (idx >= body->start_index && reply.count < rt::registry::MAX_TRACKER_BATCH) {
      const std::uint32_t slot = reply.count++;
      reply.entries[slot] = {
          .owner_badge = e->owner_badge,
          .release_owner_op = e->release_owner_op,
      };
      caps[slot] = {
          .src_cap = e->endpoint,
          .rights_mask = sys::CapRights::ClientCall,
          .new_badge = 0,
      };
    }

    ++idx;
  }

  reply.total = static_cast<std::uint32_t>(m_tracker_count);
  return rt::rpc::Reply::ok(reply, std::span{caps}.first(reply.count));
}

rt::rpc::Reply ServiceRegistry::handle_unregister_owner(const rt::rpc::Request& req) noexcept {
  req.release_caps(0);
  if (req.badge() != 0) [[unlikely]] {
    return rt::rpc::Reply::error(sys::Error::AccessDenied);
  }

  const auto owner = req.read<rt::registry::OwnerPayload>();
  if (!owner || owner->owner_badge == 0) [[unlikely]] {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  Entry* e = m_by_owner.lower_bound(
      owner->owner_badge,
      [](const Entry& item, std::uint64_t key) noexcept { return item.owner_badge < key; });
  while (e != nullptr && e->owner_badge == owner->owner_badge) {
    Entry* next = OwnerTree::next(*e);
    rt::log::info("registry: cleaned up '{}' (owner #{})", e->name.view(), owner->owner_badge);
    erase_entry(e);
    e = next;
  }

  Waiter* w = m_waiters_by_owner.lower_bound(
      owner->owner_badge,
      [](const Waiter& item, std::uint64_t key) noexcept { return item.owner_badge < key; });
  while (w != nullptr && w->owner_badge == owner->owner_badge) {
    Waiter* const next = WaiterOwnerTree::next(*w);
    erase_waiter(w, false);
    w = next;
  }

  return rt::rpc::Reply::ok();
}

rt::rpc::Reply ServiceRegistry::handle(const rt::rpc::Request& req) noexcept {
  using rt::registry::NamePayload;
  using rt::registry::Op;

  switch (static_cast<Op>(req.label())) {
    case Op::Register:
      return handle_register(req);
    case Op::RegisterService:
      return handle_register_service(req);
    case Op::LookupByProtocol:
      return handle_lookup_protocol(req, false);
    case Op::WaitLookupByProtocol:
      return handle_lookup_protocol(req, true);
    case Op::ListServices:
      return handle_list_services(req);
    case Op::QueryTrackers:
      return handle_query_trackers(req);
    case Op::UnregisterOwner:
      return handle_unregister_owner(req);
    case Op::Lookup:
    case Op::WaitLookup:
    case Op::Unregister:
      break;
    default:
      req.release_caps(0);
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }

  const auto payload = req.read<NamePayload>();
  if (!payload || !is_valid_wire_name(*payload)) [[unlikely]] {
    req.release_caps(0);
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  const std::string_view name = payload->view();
  req.release_caps(0);

  switch (static_cast<Op>(req.label())) {
    case Op::Lookup: {
      const Entry* entry = find_by_name(name);
      if (entry == nullptr) {
        return rt::rpc::Reply::error(sys::Error::NotFound);
      }

      auto xfer = make_client_cap(req.badge(), entry->endpoint, entry->client_rights, entry->flags);
      return rt::rpc::Reply::ok_cap(xfer.src_cap, xfer.rights_mask, xfer.new_badge);
    }

    case Op::WaitLookup: {
      if (!req.reply_required()) {
        return rt::rpc::Reply::none();
      }

      const Entry* entry = find_by_name(name);
      if (entry != nullptr) {
        auto xfer =
            make_client_cap(req.badge(), entry->endpoint, entry->client_rights, entry->flags);
        return rt::rpc::Reply::ok_cap(xfer.src_cap, xfer.rights_mask, xfer.new_badge);
      }

      if (m_waiter_count >= MAX_WAITERS) [[unlikely]] {
        return rt::rpc::Reply::error(sys::Error::OutOfMemory);
      }

      // Allocate node before consuming the implicit reply capability so OOM cannot orphan caller.
      auto* const waiter = new (std::nothrow_t{}) Waiter{};
      if (waiter == nullptr) [[unlikely]] {
        return rt::rpc::Reply::error(sys::Error::OutOfMemory);
      }

      const auto saved = sys::ipc::save_reply();
      if (!saved) [[unlikely]] {
        delete waiter;
        return rt::rpc::Reply::error(saved.error());
      }

      waiter->name = *payload;
      waiter->seq = m_next_seq++;
      waiter->reply_cap = *saved;
      waiter->owner_badge = req.badge();
      waiter->by_protocol = false;
      m_name_waiters.insert(*waiter);
      m_waiters_by_owner.insert(*waiter);
      ++m_waiter_count;
      return rt::rpc::Reply::defer();
    }

    case Op::Unregister: {
      Entry* const entry = find_by_name(name);
      if (entry == nullptr) {
        return rt::rpc::Reply::error(sys::Error::NotFound);
      }

      if (entry->owner_badge != req.badge()) [[unlikely]] {
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      erase_entry(entry);
      rt::log::info("registry: unpublished '{}'", name);
      return rt::rpc::Reply::ok();
    }

    default:
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }
}

void ServiceRegistry::run() noexcept {
  rt::rpc::Server server{m_endpoint};
  (void)server.run([this](const rt::rpc::Request& req) noexcept { return handle(req); });
}
}  // namespace user::root
