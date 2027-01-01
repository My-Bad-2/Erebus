module;

#include <cstdlib>

module erebus.sys;

import std;
import erebus.host.sys_ctrl;

namespace user::sys {
namespace impl = host::sys_ctrl::impl;

namespace ipc {
Result<Message> call(CapId endpoint, const Message& request) noexcept {
  return impl::ipc_call(endpoint, request);
}

Result<Message> reply_recv(CapId endpoint, const Message&) noexcept {
  return impl::ipc_recv(endpoint);
}

Result<void> send(CapId, const Message&) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> try_send(CapId, const Message&) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<Message> recv(CapId endpoint) noexcept { return impl::ipc_recv(endpoint); }
Result<Message> try_recv(CapId endpoint) noexcept { return impl::ipc_try_recv(endpoint); }
Result<void> reply(const Message&, CapId) noexcept { return {}; }
Result<CapId> save_reply() noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> signal(CapId notification) noexcept { return impl::ipc_signal(notification); }
Result<std::uint64_t> wait(CapId notification, std::uint64_t timeout_ns) noexcept {
  return impl::ipc_wait(notification, timeout_ns);
}

Result<std::uint64_t> poll(CapId notification) noexcept { return impl::ipc_poll(notification); }
Result<void> set_buffer(IpcBuffer* buffer) noexcept { return impl::ipc_set_buffer(buffer); }
Result<IpcBuffer*> init_default_buffer() noexcept { return impl::ipc_init_default_buffer(); }
IpcBuffer* default_buffer() noexcept { return impl::ipc_default_buffer(); }
Result<void> send_extended(CapId, std::uint32_t, std::span<const std::uint64_t>,
                           std::span<const CapTransfer>) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<Message> call_extended(CapId endpoint, std::uint32_t label,
                              std::span<const std::uint64_t> words,
                              std::span<const CapTransfer> caps) noexcept {
  return impl::ipc_call_extended(endpoint, label, words, caps);
}
}  // namespace ipc

namespace cap {
Result<CapId> create(CapType type, std::uint64_t size, PageSize) noexcept {
  if (type == CapType::Endpoint) {
    return impl::cap_create_endpoint();
  }

  if (type == CapType::Notification) {
    return impl::cap_create_notification();
  }

  if (type == CapType::VmObject) {
    return impl::cap_create_vmo(static_cast<std::size_t>(size));
  }

  return std::unexpected(Error::NotImplemented);
}

Result<CapId> create_endpoint() noexcept { return impl::cap_create_endpoint(); }
Result<CapId> create_notification() noexcept { return impl::cap_create_notification(); }
Result<CapId> create_cspace() noexcept { return std::unexpected(Error::NotImplemented); }
Result<CapId> create_vmo(std::size_t size_bytes, PageSize) noexcept {
  return impl::cap_create_vmo(size_bytes);
}

Result<CapId> mint(CapId, CapId src, CapId, CapRights rights, std::uint64_t badge,
                   CapFlags) noexcept {
  return impl::cap_mint(src, rights, badge);
}

Result<CapId> copy(CapId, CapId src, CapId, CapRights rights_mask) noexcept {
  return impl::cap_copy(src, rights_mask);
}

Result<CapId> move(CapId, CapId src, CapId) noexcept { return src; }
Result<void> remove(CapId, CapId cap) noexcept { return impl::cap_remove(cap); }
Result<std::uint32_t> revoke(CapId, CapId original) noexcept { return impl::cap_revoke(original); }
}  // namespace cap

namespace mem {
Result<void*> allocate(std::size_t size, AccessFlags, PageSize, void*, CapId) noexcept {
  return impl::mem_allocate(size);
}

Result<void> protect(void*, std::size_t, AccessFlags, CapId) noexcept { return {}; }
Result<void> unmap(void* address, CapId) noexcept { return impl::mem_unmap(address); }
Result<void*> map_object(CapId object, AccessFlags, std::size_t first_page, std::size_t pages,
                         void*, CapId) noexcept {
  return impl::mem_map_object(object, first_page, pages);
}

Result<CapId> derive_object(CapId object, std::size_t first_page, std::size_t pages,
                            CapRights rights) noexcept {
  return impl::mem_derive_object(object, first_page, pages, rights);
}

Result<void> resize_object(CapId object, std::size_t pages) noexcept {
  return impl::mem_resize_object(object, pages);
}

Result<void> unmap_object_range(CapId, std::size_t, std::size_t, VmoUnmapFlags) noexcept {
  return {};
}

Result<std::uint64_t> translate_object(CapId, std::size_t page) noexcept {
  return static_cast<std::uint64_t>(page) * PAGE_SIZE;
}

Result<MemoryInfo> info() noexcept { return impl::mem_info(); }
}  // namespace mem

namespace dev {
Result<void> irq_bind(CapId, CapId, std::uint64_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> irq_unbind(CapId) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> irq_ack(CapId) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void*> mmio_map(CapId, std::size_t, std::size_t, void*, CapId) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<CapId> mmio_derive(CapId, std::size_t, std::size_t, CacheMode, CapRights) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<DmaAllocation> dma_alloc(CapId, std::size_t, CacheMode, std::span<DmaSegment>,
                                CapId) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> dma_free(CapId, void*) noexcept { return std::unexpected(Error::NotImplemented); }
Result<CapId> domain_create(CapId, bool) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> domain_attach(CapId, CapId, std::uint64_t, const AttachOptions&) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> domain_detach(CapId, CapId, std::uint64_t, std::uint32_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> domain_flush(CapId) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> domain_map(CapId, CapId, std::size_t, std::size_t, std::uint64_t, bool) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> domain_unmap(CapId, std::uint64_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<Msi> irq_create_msi(CapId, std::uint64_t, std::uint32_t, std::uint32_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<Msi> irq_move(CapId, std::uint32_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> irq_move_done(CapId) noexcept { return std::unexpected(Error::NotImplemented); }
Result<CapId> irq_create_gsi(CapId, std::uint32_t, std::uint32_t, GsiFlags) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<CapId> memory_create(CapId, std::uint64_t, std::size_t, CacheMode) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<CapId> ioport_derive(CapId, std::uint32_t, std::uint32_t, CapRights) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<std::uint32_t> ioport_read(CapId, std::uint32_t, std::uint8_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> ioport_write(CapId, std::uint32_t, std::uint8_t, std::uint32_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}
}  // namespace dev

namespace proc {
Result<CapId> create(std::string_view, CapId) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<CapId> fork(std::string_view, void (*)(std::uint64_t), std::uint64_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> exit(int status, CapId) noexcept { std::_Exit(status); }
Result<ProcessId> wait(ProcessId, int*, std::uint64_t, CapId) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<ProcessId> id(CapId) noexcept { return ProcessId{1}; }
Result<CapId> grant(CapId, CapId, CapRights, std::uint64_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<ForkResult> fork_here(std::string_view) noexcept {
  return std::unexpected(Error::NotImplemented);
}
}  // namespace proc

namespace thread {
Result<CapId> spawn(std::string_view, void (*)(std::uint64_t), std::uint64_t, CapId) noexcept {
  return std::unexpected(Error::NotImplemented);
}

Result<void> exit(CapId) noexcept { std::_Exit(1); }
Result<void> configure(CapId, CapId, CapId, std::uint64_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

void yield() noexcept {}
ThreadId id() noexcept { return ThreadId{1}; }
Result<ThreadStats> stats(CapId) noexcept { return std::unexpected(Error::NotImplemented); }
std::uint32_t cpu_count() noexcept { return 1; }
Result<void> set_priority(PriorityClass, CapId) noexcept { return {}; }
}  // namespace thread

namespace time {
std::uint64_t now() noexcept { return impl::time_now(); }
Result<void> sleep(std::uint64_t, std::uint64_t, SleepFlags) noexcept { return {}; }
Result<void> sleep_for(std::uint64_t, std::uint64_t) noexcept { return {}; }
Result<void> sleep_until(std::uint64_t, std::uint64_t) noexcept { return {}; }
}  // namespace time

namespace arch {
Result<void> set_fs_base(void*) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void*> get_fs_base() noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> set_gs_base(void*) noexcept { return std::unexpected(Error::NotImplemented); }
Result<void*> get_gs_base() noexcept { return std::unexpected(Error::NotImplemented); }
Result<void> enable_amx() noexcept { return std::unexpected(Error::NotImplemented); }
}  // namespace arch

namespace debug {
Result<void> log(std::string_view) noexcept { return {}; }
}  // namespace debug
}  // namespace user::sys
