module;

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

module erebus.host.sys_ctrl;

import std;
import erebus.api;
import erebus.sys.abi;

namespace {
using namespace user::sys;

struct VmoObject {
  std::vector<std::byte> data;
  bool is_slice{false};
  std::shared_ptr<VmoObject> parent{};
  std::size_t slice_offset{0};
  std::size_t slice_size{0};

  std::byte* base_ptr() noexcept {
    if (is_slice && parent) {
      return parent->base_ptr() + slice_offset;
    }

    return data.data();
  }

  std::size_t size() const noexcept { return is_slice ? slice_size : data.size(); }
};

struct NotifObject {
  std::atomic<std::uint64_t> bits{0};
  std::mutex mu{};
  std::condition_variable cv{};
  host::sys_ctrl::NotifHook hook{nullptr};
  void* hook_ctx{nullptr};
};

struct QueuedMsg {
  Message msg{};
  std::array<std::uint64_t, MsgTag::MAX_OVERFLOW_WORDS> overflow{};
  std::array<CapId, MsgTag::MAX_EXTRA_CAPS> caps{};
  std::size_t cap_count{0};
};

struct EndpointObject {
  std::mutex mu{};
  std::condition_variable cv{};
  std::deque<QueuedMsg> queue{};
  bool revoked{false};
  host::sys_ctrl::EndpointHandler handler{nullptr};
  void* handler_ctx{nullptr};
};

struct CapEntry {
  CapType type{CapType::Null};
  CapRights rights{CapRights::All};
  std::uint64_t badge{0};
  bool is_badged{false};
  std::shared_ptr<void> obj{};
  std::uint32_t root_id{0};
};

struct MappingEntry {
  void* addr{nullptr};
  std::size_t size{0};
  bool owned_alloc{false};
  std::shared_ptr<VmoObject> vmo{};
  std::size_t first_page{0};
};

struct MockState {
  std::mutex mu{};
  std::uint32_t next_cap_id{1};
  std::unordered_map<std::uint32_t, CapEntry> caps{};
  std::unordered_map<void*, MappingEntry> mappings{};
  MemoryInfo mem_info{};
  std::size_t alloc_count{0};
  std::size_t oom_after{0};
  std::uint64_t clock_ns{1'000'000'000ull};

  MockState() noexcept {
    mem_info.total_bytes = 256ull * 1024 * 1024;
    mem_info.free_bytes = 192ull * 1024 * 1024;
    mem_info.quota_used = 0;
    mem_info.quota_limit = 128ull * 1024 * 1024;
    mem_info.quota_available = 128ull * 1024 * 1024;
  }

  bool check_oom_locked() noexcept {
    if (oom_after > 0 && alloc_count >= oom_after) {
      return true;
    }

    ++alloc_count;
    return false;
  }

  CapId insert_cap_locked(CapEntry entry) noexcept {
    std::uint32_t id = next_cap_id++;
    if (id == 0) {
      id = next_cap_id++;
    }

    if (entry.root_id == 0) {
      entry.root_id = id;
    }

    caps.emplace(id, std::move(entry));
    return CapId{id};
  }

  CapEntry* find_locked(CapId id) noexcept {
    auto it = caps.find(id.raw());
    return it == caps.end() ? nullptr : &it->second;
  }
};

MockState& state() noexcept {
  static auto* s = new MockState{};
  return *s;
}

thread_local IpcBuffer t_ipc_buf{};
thread_local IpcBuffer* t_ipc_ptr = &t_ipc_buf;

bool has_all(CapRights set, CapRights req) noexcept {
  return (std::to_underlying(set) & std::to_underlying(req)) == std::to_underlying(req);
}

void* alloc_page_aligned(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return nullptr;
  }

  std::size_t aligned = (bytes + PAGE_SIZE - 1) & ~(std::size_t{PAGE_SIZE} - 1);
  void* p = std::aligned_alloc(PAGE_SIZE, aligned);
  if (p != nullptr) {
    std::memset(p, 0, aligned);
  }

  return p;
}
}  // namespace

namespace host::sys_ctrl {
void reset_all() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  for (auto& [addr, m] : s.mappings) {
    if (m.owned_alloc) {
      std::free(addr);
    }
  }

  s.mappings.clear();
  s.caps.clear();
  s.next_cap_id = 1;
  s.alloc_count = 0;
  s.oom_after = 0;
  s.clock_ns = 1'000'000'000ull;
  t_ipc_buf = {};
  t_ipc_ptr = &t_ipc_buf;
}

std::size_t live_cap_count() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  return s.caps.size();
}

std::size_t live_mapping_count() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  return s.mappings.size();
}

void register_endpoint_handler(CapId ep, EndpointHandler handler, void* ctx) noexcept {
  std::shared_ptr<EndpointObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(ep);
    if (entry == nullptr || entry->type != CapType::Endpoint) {
      return;
    }

    obj = std::static_pointer_cast<EndpointObject>(entry->obj);
  }

  std::lock_guard elock{obj->mu};
  obj->handler = handler;
  obj->handler_ctx = ctx;
}

void register_notif_hook(CapId notif, NotifHook hook, void* ctx) noexcept {
  std::shared_ptr<NotifObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(notif);
    if (entry == nullptr || entry->type != CapType::Notification) {
      return;
    }

    obj = std::static_pointer_cast<NotifObject>(entry->obj);
  }

  std::lock_guard nlock{obj->mu};
  obj->hook = hook;
  obj->hook_ctx = ctx;
}

std::span<std::byte> vmo_bytes(CapId vmo) noexcept {
  std::shared_ptr<VmoObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(vmo);
    if (entry == nullptr || entry->type != CapType::VmObject) {
      return {};
    }

    obj = std::static_pointer_cast<VmoObject>(entry->obj);
  }

  if (obj->size() == 0) {
    return {};
  }

  return {obj->base_ptr(), obj->size()};
}

void set_mem_info(const MemoryInfo& info) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  s.mem_info = info;
}

void set_oom_after(std::size_t count) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  s.alloc_count = 0;
  s.oom_after = count;
}

void clear_oom() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  s.oom_after = 0;
}

void set_clock_ns(std::uint64_t ns) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  s.clock_ns = ns;
}

namespace impl {
Result<Message> ipc_call(CapId endpoint, const Message& request) noexcept {
  std::shared_ptr<EndpointObject> obj;
  std::uint64_t badge = 0;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(endpoint);
    if (entry == nullptr || entry->type != CapType::Endpoint) {
      return std::unexpected(Error::InvalidArgument);
    }

    obj = std::static_pointer_cast<EndpointObject>(entry->obj);
    badge = entry->badge;
  }

  EndpointHandler handler = nullptr;
  void* ctx = nullptr;
  {
    std::lock_guard elock{obj->mu};
    if (obj->revoked) {
      return std::unexpected(Error::InvalidState);
    }

    handler = obj->handler;
    ctx = obj->handler_ctx;
  }

  if (handler == nullptr) {
    return std::unexpected(Error::NotImplemented);
  }

  Message req = request;
  req.badge = badge;
  if (t_ipc_ptr != nullptr) {
    std::uint8_t ncaps = req.tag.get_extra_caps();
    std::uint8_t copy_n = std::min<std::uint8_t>(ncaps, MsgTag::MAX_EXTRA_CAPS);
    for (std::uint8_t i = 0; i < copy_n; ++i) {
      t_ipc_ptr->recv_caps[i] = t_ipc_ptr->send_caps[i].src_cap;
    }
    t_ipc_ptr->received_cap_count = copy_n;
  }
  return handler(ctx, req, t_ipc_ptr);
}

Result<Message> ipc_recv(CapId endpoint) noexcept {
  std::shared_ptr<EndpointObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(endpoint);
    if (entry == nullptr || entry->type != CapType::Endpoint) {
      return std::unexpected(Error::InvalidArgument);
    }

    obj = std::static_pointer_cast<EndpointObject>(entry->obj);
  }

  std::unique_lock elock{obj->mu};
  obj->cv.wait(elock, [&] { return obj->revoked || !obj->queue.empty(); });
  if (obj->queue.empty()) {
    return std::unexpected(Error::InvalidState);
  }

  QueuedMsg q = std::move(obj->queue.front());
  obj->queue.pop_front();
  if (t_ipc_ptr != nullptr) {
    t_ipc_ptr->overflow_words = q.overflow;
    t_ipc_ptr->recv_caps = q.caps;
    t_ipc_ptr->received_cap_count = static_cast<std::uint8_t>(q.cap_count);
  }

  return q.msg;
}

Result<Message> ipc_try_recv(CapId endpoint) noexcept {
  std::shared_ptr<EndpointObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(endpoint);
    if (entry == nullptr || entry->type != CapType::Endpoint) {
      return std::unexpected(Error::InvalidArgument);
    }

    obj = std::static_pointer_cast<EndpointObject>(entry->obj);
  }

  std::lock_guard elock{obj->mu};
  if (obj->revoked) {
    return std::unexpected(Error::InvalidState);
  }

  if (obj->queue.empty()) {
    return std::unexpected(Error::WouldBlock);
  }

  QueuedMsg q = std::move(obj->queue.front());
  obj->queue.pop_front();
  return q.msg;
}

Result<void> ipc_signal(CapId notification) noexcept {
  std::shared_ptr<NotifObject> obj;
  std::uint64_t badge = 0;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(notification);
    if (entry == nullptr || entry->type != CapType::Notification) {
      return std::unexpected(Error::InvalidArgument);
    }

    obj = std::static_pointer_cast<NotifObject>(entry->obj);
    badge = entry->badge;
  }

  std::uint64_t sig_bits = badge != 0 ? badge : 1ull;
  obj->bits.fetch_or(sig_bits, std::memory_order_release);
  NotifHook hook = nullptr;
  void* ctx = nullptr;
  {
    std::lock_guard nlock{obj->mu};
    hook = obj->hook;
    ctx = obj->hook_ctx;
    obj->cv.notify_all();
  }

  if (hook != nullptr) {
    std::uint64_t consumed = obj->bits.exchange(0, std::memory_order_acq_rel);
    if (consumed != 0) {
      hook(ctx, consumed);
    }
  }

  return {};
}

Result<std::uint64_t> ipc_wait(CapId notification, std::uint64_t timeout_ns) noexcept {
  std::shared_ptr<NotifObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(notification);
    if (entry == nullptr || entry->type != CapType::Notification) {
      return std::unexpected(Error::InvalidArgument);
    }

    obj = std::static_pointer_cast<NotifObject>(entry->obj);
  }

  if (auto b = obj->bits.exchange(0, std::memory_order_acq_rel); b != 0) {
    return b;
  }

  std::unique_lock nlock{obj->mu};
  if (timeout_ns == 0) {
    if (auto b = obj->bits.exchange(0, std::memory_order_acq_rel); b != 0) {
      return b;
    }

    return std::unexpected(Error::Timeout);
  }

  auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns);
  obj->cv.wait_until(nlock, deadline,
                     [&] { return obj->bits.load(std::memory_order_acquire) != 0; });
  std::uint64_t b = obj->bits.exchange(0, std::memory_order_acq_rel);
  if (b == 0) {
    return std::unexpected(Error::Timeout);
  }

  return b;
}

Result<std::uint64_t> ipc_poll(CapId notification) noexcept {
  std::shared_ptr<NotifObject> obj;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(notification);
    if (entry == nullptr || entry->type != CapType::Notification) {
      return std::unexpected(Error::InvalidArgument);
    }

    obj = std::static_pointer_cast<NotifObject>(entry->obj);
  }

  return obj->bits.exchange(0, std::memory_order_acq_rel);
}

Result<void> ipc_set_buffer(IpcBuffer* buffer) noexcept {
  t_ipc_ptr = buffer;
  return {};
}

Result<IpcBuffer*> ipc_init_default_buffer() noexcept {
  if (t_ipc_ptr == nullptr) {
    t_ipc_ptr = &t_ipc_buf;
  }

  return t_ipc_ptr;
}

IpcBuffer* ipc_default_buffer() noexcept { return t_ipc_ptr; }

Result<Message> ipc_call_extended(CapId endpoint, std::uint32_t label,
                                  std::span<const std::uint64_t> words,
                                  std::span<const CapTransfer> caps) noexcept {
  if (words.size() > MsgTag::MAX_TOTAL_WORDS || caps.size() > MsgTag::MAX_EXTRA_CAPS) {
    return std::unexpected(Error::InvalidArgument);
  }

  Message req{};
  std::size_t inline_n = std::min<std::size_t>(words.size(), MsgTag::MAX_INLINE_WORDS);
  for (std::size_t i = 0; i < inline_n; ++i) {
    req.words[i] = words[i];
  }

  if (words.size() > inline_n && t_ipc_ptr != nullptr) {
    for (std::size_t i = inline_n; i < words.size(); ++i) {
      t_ipc_ptr->overflow_words[i - inline_n] = words[i];
    }
  }

  if (t_ipc_ptr != nullptr) {
    for (std::size_t i = 0; i < caps.size(); ++i) {
      t_ipc_ptr->send_caps[i] = caps[i];
      t_ipc_ptr->recv_caps[i] = caps[i].src_cap;
    }

    t_ipc_ptr->received_cap_count = static_cast<std::uint8_t>(caps.size());
  }

  req.tag = MsgTag::make(label, static_cast<std::uint8_t>(words.size()),
                         static_cast<std::uint8_t>(caps.size()), MsgFlags::ReplyRequired);
  return ipc_call(endpoint, req);
}

Result<CapId> cap_create_endpoint() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  if (s.check_oom_locked()) {
    return std::unexpected(Error::OutOfMemory);
  }

  return s.insert_cap_locked(CapEntry{
      .type = CapType::Endpoint,
      .rights = CapRights::All,
      .obj = std::make_shared<EndpointObject>(),
  });
}

Result<CapId> cap_create_notification() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  if (s.check_oom_locked()) {
    return std::unexpected(Error::OutOfMemory);
  }

  return s.insert_cap_locked(CapEntry{
      .type = CapType::Notification,
      .rights = CapRights::All,
      .obj = std::make_shared<NotifObject>(),
  });
}

Result<CapId> cap_create_vmo(std::size_t size_bytes) noexcept {
  if (size_bytes == 0 || (size_bytes % PAGE_SIZE) != 0 || size_bytes > 64ull * 1024 * 1024) {
    return std::unexpected(Error::InvalidArgument);
  }

  auto& s = state();
  std::lock_guard lock{s.mu};
  if (s.check_oom_locked()) {
    return std::unexpected(Error::OutOfMemory);
  }

  auto vmo = std::make_shared<VmoObject>();
  vmo->data.resize(size_bytes, std::byte{0});
  return s.insert_cap_locked(CapEntry{
      .type = CapType::VmObject,
      .rights = CapRights::All,
      .obj = std::move(vmo),
  });
}

Result<CapId> cap_mint(CapId src, CapRights rights, std::uint64_t badge) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  auto* entry = s.find_locked(src);
  if (entry == nullptr) {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!has_all(entry->rights, CapRights::Mint)) {
    return std::unexpected(Error::AccessDenied);
  }

  if (entry->is_badged && badge != 0 && badge != entry->badge) {
    return std::unexpected(Error::AccessDenied);
  }

  CapEntry minted{
      .type = entry->type,
      .rights = static_cast<CapRights>(std::to_underlying(entry->rights) &
                                       std::to_underlying(rights)),
      .badge = entry->is_badged ? entry->badge : badge,
      .is_badged = entry->is_badged || (badge != 0),
      .obj = entry->obj,
      .root_id = entry->root_id,
  };
  return s.insert_cap_locked(std::move(minted));
}

Result<CapId> cap_copy(CapId src, CapRights rights_mask) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  auto* entry = s.find_locked(src);
  if (entry == nullptr) {
    return std::unexpected(Error::InvalidArgument);
  }

  CapEntry copied{
      .type = entry->type,
      .rights = static_cast<CapRights>(std::to_underlying(entry->rights) &
                                       std::to_underlying(rights_mask)),
      .badge = entry->badge,
      .is_badged = entry->is_badged,
      .obj = entry->obj,
      .root_id = entry->root_id,
  };
  return s.insert_cap_locked(std::move(copied));
}

Result<void> cap_remove(CapId cap) noexcept {
  if (cap.is_null()) {
    return {};
  }

  auto& s = state();
  std::lock_guard lock{s.mu};
  auto it = s.caps.find(cap.raw());
  if (it == s.caps.end()) {
    return std::unexpected(Error::InvalidArgument);
  }

  s.caps.erase(it);
  return {};
}

Result<std::uint32_t> cap_revoke(CapId original) noexcept {
  std::vector<std::shared_ptr<EndpointObject>> eps;
  std::uint32_t count = 0;
  {
    auto& s = state();
    std::lock_guard lock{s.mu};
    auto* entry = s.find_locked(original);
    if (entry == nullptr) {
      return std::unexpected(Error::InvalidArgument);
    }

    std::uint32_t root = entry->root_id;
    for (auto it = s.caps.begin(); it != s.caps.end();) {
      if (it->second.root_id == root && it->first != original.raw()) {
        if (it->second.type == CapType::Endpoint) {
          eps.push_back(std::static_pointer_cast<EndpointObject>(it->second.obj));
        }

        it = s.caps.erase(it);
        ++count;
      } else {
        ++it;
      }
    }

    if (entry->type == CapType::Endpoint) {
      eps.push_back(std::static_pointer_cast<EndpointObject>(entry->obj));
    }
  }

  for (auto& ep : eps) {
    std::lock_guard elock{ep->mu};
    ep->revoked = true;
    ep->cv.notify_all();
  }

  return count;
}

Result<void*> mem_allocate(std::size_t size) noexcept {
  if (size == 0 || (size % PAGE_SIZE) != 0 || size > 64ull * 1024 * 1024) {
    return std::unexpected(Error::InvalidArgument);
  }

  auto& s = state();
  std::lock_guard lock{s.mu};
  if (s.check_oom_locked()) {
    return std::unexpected(Error::OutOfMemory);
  }

  void* ptr = alloc_page_aligned(size);
  if (ptr == nullptr) {
    return std::unexpected(Error::OutOfMemory);
  }

  s.mappings.emplace(ptr, MappingEntry{.addr = ptr, .size = size, .owned_alloc = true});
  return ptr;
}

Result<void> mem_unmap(void* address) noexcept {
  if (address == nullptr) {
    return {};
  }

  auto& s = state();
  std::lock_guard lock{s.mu};
  auto it = s.mappings.find(address);
  if (it == s.mappings.end()) {
    return std::unexpected(Error::InvalidArgument);
  }

  bool owned = it->second.owned_alloc;
  s.mappings.erase(it);
  if (owned) {
    std::free(address);
  }

  return {};
}

Result<void*> mem_map_object(CapId object, std::size_t first_page, std::size_t pages) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  auto* entry = s.find_locked(object);
  if (entry == nullptr || entry->type != CapType::VmObject) {
    return std::unexpected(Error::InvalidArgument);
  }

  auto vmo = std::static_pointer_cast<VmoObject>(entry->obj);
  std::size_t total_pages = vmo->size() / PAGE_SIZE;
  if (first_page > total_pages) {
    return std::unexpected(Error::OutOfBounds);
  }

  std::size_t n = (pages == 0) ? (total_pages - first_page) : pages;
  if (n == 0 || n > total_pages - first_page) {
    return std::unexpected(Error::OutOfBounds);
  }

  std::byte* ptr = vmo->base_ptr() + first_page * PAGE_SIZE;
  if (s.mappings.contains(ptr)) {
    void* copy_ptr = alloc_page_aligned(n * PAGE_SIZE);
    if (copy_ptr == nullptr) {
      return std::unexpected(Error::OutOfMemory);
    }

    std::memcpy(copy_ptr, ptr, n * PAGE_SIZE);
    s.mappings.emplace(copy_ptr, MappingEntry{
                                     .addr = copy_ptr,
                                     .size = n * PAGE_SIZE,
                                     .owned_alloc = true,
                                     .vmo = vmo,
                                     .first_page = first_page,
                                 });
    return copy_ptr;
  }

  s.mappings.emplace(ptr, MappingEntry{
                              .addr = ptr,
                              .size = n * PAGE_SIZE,
                              .owned_alloc = false,
                              .vmo = vmo,
                              .first_page = first_page,
                          });
  return ptr;
}

Result<CapId> mem_derive_object(CapId object, std::size_t first_page, std::size_t pages,
                                CapRights rights) noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  auto* entry = s.find_locked(object);
  if (entry == nullptr || entry->type != CapType::VmObject) {
    return std::unexpected(Error::InvalidArgument);
  }

  auto parent = std::static_pointer_cast<VmoObject>(entry->obj);
  std::size_t total_pages = parent->size() / PAGE_SIZE;
  if (first_page > total_pages || pages == 0 || pages > total_pages - first_page) {
    return std::unexpected(Error::OutOfBounds);
  }

  auto child = std::make_shared<VmoObject>();
  child->is_slice = true;
  child->parent = parent;
  child->slice_offset = first_page * PAGE_SIZE;
  child->slice_size = pages * PAGE_SIZE;
  return s.insert_cap_locked(CapEntry{
      .type = CapType::VmObject,
      .rights = static_cast<CapRights>(std::to_underlying(entry->rights) &
                                       std::to_underlying(rights)),
      .obj = std::move(child),
      .root_id = entry->root_id,
  });
}

Result<void> mem_resize_object(CapId object, std::size_t pages) noexcept {
  if (pages > (64ull * 1024 * 1024) / PAGE_SIZE) {
    return std::unexpected(Error::OutOfMemory);
  }

  auto& s = state();
  std::lock_guard lock{s.mu};
  auto* entry = s.find_locked(object);
  if (entry == nullptr || entry->type != CapType::VmObject) {
    return std::unexpected(Error::InvalidArgument);
  }

  auto vmo = std::static_pointer_cast<VmoObject>(entry->obj);
  if (vmo->is_slice) {
    return std::unexpected(Error::InvalidState);
  }

  vmo->data.resize(pages * PAGE_SIZE, std::byte{0});
  return {};
}

Result<MemoryInfo> mem_info() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  return s.mem_info;
}

std::uint64_t time_now() noexcept {
  auto& s = state();
  std::lock_guard lock{s.mu};
  s.clock_ns += 1000;
  return s.clock_ns;
}
}  // namespace impl
}  // namespace host::sys_ctrl
