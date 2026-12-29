export module erebus.host.sys_ctrl;

import std;
export import erebus.sys.abi;

export namespace host::sys_ctrl {
using EndpointHandler = user::sys::Result<user::sys::Message> (*)(void* ctx,
                                                                  const user::sys::Message& req,
                                                                  user::sys::IpcBuffer* buf) noexcept;
using NotifHook = void (*)(void* ctx, std::uint64_t bits) noexcept;

void reset_all() noexcept;

[[nodiscard]] std::size_t live_cap_count() noexcept;
[[nodiscard]] std::size_t live_mapping_count() noexcept;

// Attaches a synchronous RPC handler to an endpoint so single-threaded fuzz harnesses can drive
// Client -> Driver IPC without spawning threads.
void register_endpoint_handler(user::sys::CapId ep, EndpointHandler handler, void* ctx) noexcept;

// Attaches a synchronous callback fired whenever `sys::ipc::signal` hits a notification.
void register_notif_hook(user::sys::CapId notif, NotifHook hook, void* ctx) noexcept;

// Returns the underlying host buffer pointer for a VMO cap, if valid.
[[nodiscard]] std::span<std::byte> vmo_bytes(user::sys::CapId vmo) noexcept;

// Sets the quota values returned by `sys::mem::info()`.
void set_mem_info(const user::sys::MemoryInfo& info) noexcept;

// Limits total number of successful allocations/VMOs (0 = unlimited).
void set_oom_after(std::size_t count) noexcept;
void clear_oom() noexcept;

// Deterministic monotonic clock used by `sys::time::now()`.
void set_clock_ns(std::uint64_t ns) noexcept;

// Internal mock syscall dispatch hooks called by host_syscalls.cpp (module erebus.sys).
namespace impl {
[[nodiscard]] user::sys::Result<user::sys::Message> ipc_call(user::sys::CapId ep,
                                                             const user::sys::Message& req) noexcept;
[[nodiscard]] user::sys::Result<user::sys::Message> ipc_recv(user::sys::CapId ep) noexcept;
[[nodiscard]] user::sys::Result<user::sys::Message> ipc_try_recv(user::sys::CapId ep) noexcept;
[[nodiscard]] user::sys::Result<void> ipc_signal(user::sys::CapId notif) noexcept;
[[nodiscard]] user::sys::Result<std::uint64_t> ipc_wait(user::sys::CapId notif,
                                                        std::uint64_t timeout_ns) noexcept;
[[nodiscard]] user::sys::Result<std::uint64_t> ipc_poll(user::sys::CapId notif) noexcept;
[[nodiscard]] user::sys::Result<void> ipc_set_buffer(user::sys::IpcBuffer* buf) noexcept;
[[nodiscard]] user::sys::Result<user::sys::IpcBuffer*> ipc_init_default_buffer() noexcept;
[[nodiscard]] user::sys::IpcBuffer* ipc_default_buffer() noexcept;
[[nodiscard]] user::sys::Result<user::sys::Message> ipc_call_extended(
    user::sys::CapId ep, std::uint32_t label, std::span<const std::uint64_t> words,
    std::span<const user::sys::CapTransfer> caps) noexcept;

[[nodiscard]] user::sys::Result<user::sys::CapId> cap_create_endpoint() noexcept;
[[nodiscard]] user::sys::Result<user::sys::CapId> cap_create_notification() noexcept;
[[nodiscard]] user::sys::Result<user::sys::CapId> cap_create_vmo(std::size_t size_bytes) noexcept;
[[nodiscard]] user::sys::Result<user::sys::CapId> cap_mint(user::sys::CapId src,
                                                           user::sys::CapRights rights,
                                                           std::uint64_t badge) noexcept;
[[nodiscard]] user::sys::Result<user::sys::CapId> cap_copy(user::sys::CapId src,
                                                           user::sys::CapRights mask) noexcept;
[[nodiscard]] user::sys::Result<void> cap_remove(user::sys::CapId cap) noexcept;
[[nodiscard]] user::sys::Result<std::uint32_t> cap_revoke(user::sys::CapId original) noexcept;

[[nodiscard]] user::sys::Result<void*> mem_allocate(std::size_t size) noexcept;
[[nodiscard]] user::sys::Result<void> mem_unmap(void* address) noexcept;
[[nodiscard]] user::sys::Result<void*> mem_map_object(user::sys::CapId object,
                                                      std::size_t first_page,
                                                      std::size_t pages) noexcept;
[[nodiscard]] user::sys::Result<user::sys::CapId> mem_derive_object(
    user::sys::CapId object, std::size_t first_page, std::size_t pages,
    user::sys::CapRights rights) noexcept;
[[nodiscard]] user::sys::Result<void> mem_resize_object(user::sys::CapId object,
                                                        std::size_t pages) noexcept;
[[nodiscard]] user::sys::Result<user::sys::MemoryInfo> mem_info() noexcept;
[[nodiscard]] std::uint64_t time_now() noexcept;
}  // namespace impl
}  // namespace host::sys_ctrl
