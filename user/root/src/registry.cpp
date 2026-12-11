#include "registry.hpp"

#include <new>

#include "sys/syscalls.hpp"

namespace user::root {
namespace {
[[nodiscard]] bool is_valid_wire_name(const rt::registry::NamePayload& payload) noexcept {
  const std::string_view raw{payload.name, rt::registry::MAX_SERVICE_NAME};
  const std::size_t nul = raw.find('\0');
  return nul != std::string_view::npos && nul > 0;
}
}  // namespace

ServiceRegistry::~ServiceRegistry() noexcept {
  while (Waiter* const w = m_waiters.first()) {
    m_waiters.erase(*w);
    if (const auto staged = rt::rpc::Reply::error(sys::Error::InvalidState).stage()) {
      (void)sys::ipc::reply(*staged, w->reply_cap);
    }

    (void)sys::cap::remove(sys::NULL_CAP, w->reply_cap);
    delete w;
  }

  while (Entry* const e = m_entries.first()) {
    m_entries.erase(*e);
    (void)sys::cap::remove(sys::NULL_CAP, e->endpoint);
    delete e;
  }

  m_waiter_count = 0;
  m_entry_count = 0;
}

ServiceRegistry::Entry* ServiceRegistry::find_entry(std::string_view name) noexcept {
  Entry* const candidate = m_entries.lower_bound(
      name,
      [](const Entry& item, std::string_view key) noexcept { return item.name.view() < key; });
  if (candidate != nullptr && candidate->name.view() == name) {
    return candidate;
  }

  return nullptr;
}

void ServiceRegistry::wake_waiters(std::string_view name, sys::CapId service_ep) noexcept {
  Waiter* w = m_waiters.lower_bound(name, [](const Waiter& item, std::string_view key) noexcept {
    return item.name.view() < key;
  });

  while (w != nullptr && w->name.view() == name) {
    Waiter* const next = WaiterTree::next(*w);
    m_waiters.erase(*w);
    --m_waiter_count;

    const sys::CapId reply_cap = w->reply_cap;
    delete w;

    // Reuses this thread's IpcBuffer for deferred replies; caller must not read `req` after.
    const auto reply =
        rt::rpc::Reply::ok_cap(service_ep, sys::CapRights::ClientCall | sys::CapRights::Grant);
    if (const auto staged = reply.stage()) {
      (void)sys::ipc::reply(*staged, reply_cap);
    }

    (void)sys::cap::remove(sys::NULL_CAP, reply_cap);
    w = next;
  }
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

  for (Entry* e = m_entries.first(); e != nullptr;) {
    Entry* const next = EntryTree::next(*e);
    if (e->owner_badge == owner->owner_badge) {
      sys::debug::print("registry: cleaned up '{}' (owner #{})\n", e->name.view(),
                        owner->owner_badge);
      m_entries.erase(*e);
      --m_entry_count;
      (void)sys::cap::remove(sys::NULL_CAP, e->endpoint);
      delete e;
    }

    e = next;
  }

  for (Waiter* w = m_waiters.first(); w != nullptr;) {
    Waiter* const next = WaiterTree::next(*w);
    if (w->owner_badge == owner->owner_badge) {
      m_waiters.erase(*w);
      --m_waiter_count;
      (void)sys::cap::remove(sys::NULL_CAP, w->reply_cap);
      delete w;
    }

    w = next;
  }

  return rt::rpc::Reply::ok();
}

rt::rpc::Reply ServiceRegistry::handle(const rt::rpc::Request& req) noexcept {
  using rt::registry::NamePayload;
  using rt::registry::Op;

  if (static_cast<Op>(req.label()) == Op::UnregisterOwner) {
    return handle_unregister_owner(req);
  }

  const auto payload = req.read<NamePayload>();
  if (!payload || !is_valid_wire_name(*payload)) [[unlikely]] {
    req.release_caps(0);
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  const std::string_view name = payload->view();
  switch (static_cast<Op>(req.label())) {
    case Op::Register: {
      const sys::CapId ep = req.cap(0);
      req.release_caps(1);
      if (ep.is_null()) [[unlikely]] {
        return rt::rpc::Reply::error(sys::Error::InvalidArgument);
      }

      if (find_entry(name) != nullptr) {
        (void)sys::cap::remove(sys::NULL_CAP, ep);
        return rt::rpc::Reply::error(sys::Error::InvalidState);
      }

      if (m_entry_count >= MAX_ENTRIES) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, ep);
        return rt::rpc::Reply::error(sys::Error::OutOfMemory);
      }

      auto* const entry = new (std::nothrow_t{}) Entry{};
      if (entry == nullptr) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, ep);
        return rt::rpc::Reply::error(sys::Error::OutOfMemory);
      }

      entry->name = *payload;
      entry->endpoint = ep;
      entry->owner_badge = req.badge();
      m_entries.insert(*entry);
      ++m_entry_count;

      sys::debug::print("registry: published '{}'\n", name);
      wake_waiters(name, ep);
      return rt::rpc::Reply::ok();
    }

    case Op::Lookup: {
      req.release_caps(0);
      const Entry* const entry = find_entry(name);
      if (entry == nullptr) {
        return rt::rpc::Reply::error(sys::Error::NotFound);
      }

      return rt::rpc::Reply::ok_cap(entry->endpoint,
                                    sys::CapRights::ClientCall | sys::CapRights::Grant);
    }

    case Op::WaitLookup: {
      req.release_caps(0);
      if (!req.reply_required()) {
        return rt::rpc::Reply::none();
      }

      if (const Entry* const entry = find_entry(name); entry != nullptr) {
        return rt::rpc::Reply::ok_cap(entry->endpoint,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant);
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
      waiter->seq = m_next_waiter_seq++;
      waiter->reply_cap = *saved;
      waiter->owner_badge = req.badge();
      m_waiters.insert(*waiter);
      ++m_waiter_count;
      return rt::rpc::Reply::defer();
    }

    case Op::Unregister: {
      req.release_caps(0);
      Entry* const entry = find_entry(name);
      if (entry == nullptr) {
        return rt::rpc::Reply::error(sys::Error::NotFound);
      }

      if (entry->owner_badge != req.badge()) [[unlikely]] {
        return rt::rpc::Reply::error(sys::Error::AccessDenied);
      }

      m_entries.erase(*entry);
      --m_entry_count;
      (void)sys::cap::remove(sys::NULL_CAP, entry->endpoint);
      delete entry;
      sys::debug::print("registry: unpublished '{}'\n", name);
      return rt::rpc::Reply::ok();
    }

    default:
      break;
  }

  req.release_caps(0);
  return rt::rpc::Reply::error(sys::Error::NotImplemented);
}

void ServiceRegistry::run() noexcept {
  rt::rpc::Server server{m_endpoint};
  (void)server.run([this](const rt::rpc::Request& req) noexcept { return handle(req); });
}
}  // namespace user::root
