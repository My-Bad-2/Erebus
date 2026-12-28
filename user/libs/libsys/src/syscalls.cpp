module erebus.sys;

import std;
import :invoker;

namespace user::sys {
namespace {
// The kernel knows an IPC buffer per thread (see docs/user-runtime.md), so these are
// per thread too. A buffer every thread has for nothing, and the one the kernel was told about.
constinit thread_local IpcBuffer t_default_ipc_buffer{};
constinit thread_local IpcBuffer* t_ipc_buffer = nullptr;

[[nodiscard]] auto stage_message(std::uint32_t label, std::span<const std::uint64_t> words,
                                 std::span<const CapTransfer> caps) noexcept -> Result<Message> {
  if (words.size() > MsgTag::MAX_TOTAL_WORDS || caps.size() > MsgTag::MAX_EXTRA_CAPS) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  Message msg{};
  msg.tag = MsgTag::make(label, static_cast<std::uint8_t>(words.size()),
                         static_cast<std::uint8_t>(caps.size()));

  std::size_t inline_count = std::min<std::size_t>(words.size(), MsgTag::MAX_INLINE_WORDS);
  std::copy_n(words.begin(), inline_count, msg.words.begin());

  if (words.size() > MsgTag::MAX_INLINE_WORDS || !caps.empty()) {
    IpcBuffer* buf = t_ipc_buffer;
    if (buf == nullptr) [[unlikely]] {
      auto init = ipc::init_default_buffer();
      if (!init) [[unlikely]] {
        return std::unexpected(init.error());
      }

      buf = *init;
    }

    std::ranges::copy(words.subspan(inline_count), buf->overflow_words.begin());
    std::ranges::copy(caps, buf->send_caps.begin());
  }

  return msg;
}
}  // namespace

namespace ipc {
Result<Message> call(CapId endpoint, const Message& request) noexcept {
  return SyscallInvoker::invoke_ipc_call(Syscall::IpcCall, endpoint, request);
}

Result<Message> reply_recv(CapId endpoint, const Message& reply) noexcept {
  return SyscallInvoker::invoke_ipc_call(Syscall::IpcReplyRecv, endpoint, reply);
}

Result<void> send(CapId endpoint, const Message& msg) noexcept {
  return SyscallInvoker::invoke_ipc_send(Syscall::IpcSend, endpoint, msg);
}

Result<void> try_send(CapId endpoint, const Message& msg) noexcept {
  return SyscallInvoker::invoke_ipc_send(Syscall::IpcTrySend, endpoint, msg);
}

Result<Message> recv(CapId endpoint) noexcept {
  return SyscallInvoker::invoke_ipc_recv(Syscall::IpcRecv, endpoint);
}

Result<Message> try_recv(CapId endpoint) noexcept {
  return SyscallInvoker::invoke_ipc_recv(Syscall::IpcTryRecv, endpoint);
}

Result<void> reply(const Message& msg, CapId saved_reply) noexcept {
  return SyscallInvoker::invoke_ipc_send(Syscall::IpcReply, saved_reply, msg);
}

Result<CapId> save_reply() noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::IpcSaveReply);
}

Result<void> signal(CapId notification) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::IpcSignal, notification);
}

Result<std::uint64_t> wait(CapId notification, std::uint64_t timeout_ns) noexcept {
  return SyscallInvoker::invoke_dual(Syscall::IpcWait, notification, timeout_ns)
      .transform([](const DualReturn& r) { return r.rdi; });
}

Result<std::uint64_t> poll(CapId notification) noexcept {
  return SyscallInvoker::invoke_dual(Syscall::IpcPoll, notification)
      .transform([](const DualReturn& r) { return r.rdi; });
}

Result<void> set_buffer(IpcBuffer* buffer) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::IpcSetBuffer, buffer).transform([buffer] {
    t_ipc_buffer = buffer;
  });
}

Result<IpcBuffer*> init_default_buffer() noexcept {
  IpcBuffer* buffer = &t_default_ipc_buffer;
  return set_buffer(buffer).transform([buffer] { return buffer; });
}

IpcBuffer* default_buffer() noexcept { return t_ipc_buffer; }

Result<void> send_extended(CapId endpoint, std::uint32_t label,
                           std::span<const std::uint64_t> words,
                           std::span<const CapTransfer> caps) noexcept {
  auto staged = stage_message(label, words, caps);
  if (!staged) [[unlikely]] {
    return std::unexpected(staged.error());
  }

  return send(endpoint, *staged);
}

Result<Message> call_extended(CapId endpoint, std::uint32_t label,
                              std::span<const std::uint64_t> words,
                              std::span<const CapTransfer> caps) noexcept {
  auto staged = stage_message(label, words, caps);
  if (!staged) [[unlikely]] {
    return std::unexpected(staged.error());
  }

  return call(endpoint, *staged);
}
}  // namespace ipc

namespace cap {
Result<CapId> create(CapType type, std::uint64_t size, PageSize page_size) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::CapCreate, type, size, page_size);
}

Result<CapId> create_endpoint() noexcept { return create(CapType::Endpoint); }

Result<CapId> create_notification() noexcept { return create(CapType::Notification); }

Result<CapId> create_cspace() noexcept { return create(CapType::CSpace); }

Result<CapId> create_vmo(std::size_t size_bytes, PageSize page_size) noexcept {
  return create(CapType::VmObject, size_bytes, page_size);
}

Result<CapId> mint(CapId src_cspace, CapId src, CapId dst_cspace, CapRights rights,
                   std::uint64_t badge, CapFlags flags) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::CapMint, src_cspace, src, dst_cspace, rights,
                                          badge, flags);
}

Result<CapId> copy(CapId src_cspace, CapId src, CapId dst_cspace, CapRights rights_mask) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::CapCopy, src_cspace, src, dst_cspace,
                                          rights_mask);
}

Result<CapId> move(CapId src_cspace, CapId src, CapId dst_cspace) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::CapMove, src_cspace, src, dst_cspace);
}

Result<void> remove(CapId cspace, CapId cap) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::CapDelete, cspace, cap);
}

Result<std::uint32_t> revoke(CapId cspace, CapId original) noexcept {
  return SyscallInvoker::invoke_as<std::uint32_t>(Syscall::CapRevoke, cspace, original);
}
}  // namespace cap

namespace mem {
Result<void*> allocate(std::size_t size, AccessFlags access, PageSize page_size, void* hint,
                       CapId process) noexcept {
  return SyscallInvoker::invoke_as<void*>(Syscall::MemAllocate, process, size, access, page_size,
                                          hint);
}

Result<void> protect(void* address, std::size_t size, AccessFlags access, CapId process) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::MemProtect, process, address, size, access);
}

Result<void> unmap(void* address, CapId process) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::MemUnmap, process, address);
}

Result<void*> map_object(CapId object, AccessFlags access, std::size_t first_page,
                         std::size_t pages, void* hint, CapId process) noexcept {
  return SyscallInvoker::invoke_as<void*>(Syscall::MemMapObject, process, object, access,
                                          first_page, pages, hint);
}

Result<CapId> derive_object(CapId object, std::size_t first_page, std::size_t pages,
                            CapRights rights) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::MemDeriveObject, object, first_page, pages,
                                          rights);
}

Result<void> resize_object(CapId object, std::size_t pages) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::MemResizeObject, object, pages);
}

Result<void> unmap_object_range(CapId object, std::size_t first_page, std::size_t pages,
                                VmoUnmapFlags flags) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::MemUnmapObjectRange, object, first_page, pages,
                                         flags);
}

Result<std::uint64_t> translate_object(CapId object, std::size_t page) noexcept {
  return SyscallInvoker::invoke_as<std::uint64_t>(Syscall::MemTranslateObject, object, page);
}

Result<MemoryInfo> info() noexcept {
  MemoryInfo out{};
  return SyscallInvoker::invoke_as<void>(Syscall::MemInfo, &out).transform([&] { return out; });
}
}  // namespace mem

namespace dev {
Result<void> irq_bind(CapId irq, CapId notification, std::uint64_t badge) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevIrqBind, irq, notification, badge);
}

Result<void> irq_unbind(CapId irq) noexcept { return irq_bind(irq, NULL_CAP, 0); }

Result<void> irq_ack(CapId irq) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevIrqAck, irq);
}

Result<void*> mmio_map(CapId region, std::size_t offset, std::size_t length, void* hint,
                       CapId process) noexcept {
  return SyscallInvoker::invoke_as<void*>(Syscall::DevMmioMap, process, region, offset, length,
                                          hint);
}

Result<CapId> mmio_derive(CapId region, std::size_t offset, std::size_t size, CacheMode cache,
                          CapRights rights) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::DevMmioDerive, region, offset, size, cache,
                                          rights);
}

Result<DmaAllocation> dma_alloc(CapId pool, std::size_t size, CacheMode cache,
                                std::span<DmaSegment> segments, CapId domain) noexcept {
  return SyscallInvoker::invoke_dual(Syscall::DevDmaAlloc, pool, size, cache, segments.data(),
                                     segments.size(), domain)
      .transform([](const DualReturn& r) {
        return DmaAllocation{
            .virt_addr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.rax)),
            .first_phys_addr = r.rdi,
        };
      });
}

Result<void> dma_free(CapId pool, void* buffer) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevDmaFree, pool, buffer);
}

Result<CapId> domain_create(CapId iommu, bool first_stage) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::DevDomainCreate, iommu,
                                          first_stage ? 1u << 0 : 0);
}

Result<void> domain_attach(CapId domain, CapId iommu, std::uint64_t function,
                           const AttachOptions& options) noexcept {
  if (options.ats_queue_depth > 0x1Fu || options.gcr3_levels > 0x3u) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  bool tagged = options.pasid != NO_PASID;
  std::uint64_t flags =
      (options.device_iotlb ? 1u << 0 : 0) | (tagged ? 1u << 1 : 0) |
      (options.nested ? 1u << 2 : 0) | (std::uint64_t{options.ats_queue_depth} << 8) |
      (std::uint64_t{options.gcr3_levels} << 16) | (options.untagged_first_stage ? 1u << 18 : 0);
  return SyscallInvoker::invoke_as<void>(Syscall::DevDomainAttach, domain, iommu, function, flags,
                                         tagged ? options.pasid : 0, options.first_stage_root);
}

Result<void> domain_detach(CapId domain, CapId iommu, std::uint64_t function,
                           std::uint32_t pasid) noexcept {
  bool tagged = pasid != NO_PASID;
  return SyscallInvoker::invoke_as<void>(Syscall::DevDomainDetach, domain, iommu, function,
                                         tagged ? 1u << 1 : 0, tagged ? pasid : 0);
}

Result<void> domain_flush(CapId domain) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevDomainFlush, domain);
}

Result<void> domain_map(CapId domain, CapId object, std::size_t first_page, std::size_t pages,
                        std::uint64_t iova, bool writable) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevDomainMap, domain, object, first_page, pages,
                                         iova, std::uint64_t{writable ? 1u : 0u});
}

Result<void> domain_unmap(CapId domain, std::uint64_t iova) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevDomainUnmap, domain, iova);
}

Result<CapId> ioport_derive(CapId port, std::uint32_t offset, std::uint32_t count,
                            CapRights rights) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::DevIoPortDerive, port, offset, count, rights);
}

Result<std::uint32_t> ioport_read(CapId port, std::uint32_t offset, std::uint8_t width) noexcept {
  return SyscallInvoker::invoke_as<std::uint32_t>(Syscall::DevIoPortRead, port, offset, width);
}

Result<void> ioport_write(CapId port, std::uint32_t offset, std::uint8_t width,
                          std::uint32_t value) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevIoPortWrite, port, offset, width, value);
}

Result<Msi> irq_create_msi(CapId irq_control, std::uint64_t function, std::uint32_t cpu,
                           std::uint32_t count) noexcept {
  return SyscallInvoker::invoke_dual(Syscall::DevIrqCreateMsi, irq_control, function, cpu, count)
      .transform([](const DualReturn& r) {
        return Msi{.irq = CapId{static_cast<std::uint32_t>(r.rax)},
                   .address = r.rdi & 0xFFFFFFFF,
                   .data = static_cast<std::uint32_t>(r.rdi >> 32)};
      });
}

Result<Msi> irq_move(CapId irq, std::uint32_t cpu) noexcept {
  return SyscallInvoker::invoke_dual(Syscall::DevIrqMove, irq, cpu)
      .transform([irq](const DualReturn& r) {
        return Msi{.irq = irq,
                   .address = r.rdi & 0xFFFFFFFF,
                   .data = static_cast<std::uint32_t>(r.rdi >> 32)};
      });
}

Result<void> irq_move_done(CapId irq) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DevIrqMoveDone, irq);
}

Result<CapId> irq_create_gsi(CapId irq_control, std::uint32_t gsi, std::uint32_t cpu,
                             GsiFlags flags) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::DevIrqCreateGsi, irq_control, gsi, cpu,
                                          std::to_underlying(flags));
}

Result<CapId> memory_create(CapId device_memory, std::uint64_t base, std::size_t size,
                            CacheMode cache) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::DevMemoryCreate, device_memory, base, size,
                                          cache);
}
}  // namespace dev

namespace proc {
Result<CapId> create(std::string_view name, CapId parent) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::ProcCreate, name.data(), name.size(), parent);
}

Result<CapId> fork(std::string_view name, void (*const entry)(std::uint64_t),
                   std::uint64_t arg) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::ProcFork, name.data(), name.size(), entry, arg);
}

Result<void> exit(int status, CapId process) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ProcExit, process, status);
}

Result<ProcessId> wait(ProcessId child, int* out_status, std::uint64_t timeout_ns,
                       CapId process) noexcept {
  return SyscallInvoker::invoke_as<ProcessId>(Syscall::ProcWait, process, child, timeout_ns,
                                              out_status);
}

Result<ProcessId> id(CapId process) noexcept {
  return SyscallInvoker::invoke_as<ProcessId>(Syscall::ProcId, process);
}

Result<CapId> grant(CapId process, CapId cap, CapRights rights_mask, std::uint64_t badge) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::ProcGrant, process, cap, rights_mask, badge);
}

Result<ForkResult> fork_here(std::string_view name) noexcept {
  return SyscallInvoker::invoke_dual(Syscall::ProcForkHere, name.data(), name.size())
      .transform([](const DualReturn& r) {
        return ForkResult{
            .child_process = CapId{static_cast<std::uint32_t>(r.rax)},
            .child_pid = static_cast<ProcessId>(r.rdi),
        };
      });
}
}  // namespace proc

namespace thread {
Result<CapId> spawn(std::string_view name, void (*const entry)(std::uint64_t), std::uint64_t arg,
                    CapId process) noexcept {
  return SyscallInvoker::invoke_as<CapId>(Syscall::ThreadSpawn, process, name.data(), name.size(),
                                          entry, arg);
}

Result<void> exit(CapId thread) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ThreadExit, thread);
}

Result<void> configure(CapId thread_or_process, CapId notification, CapId fault_endpoint,
                       std::uint64_t fault_badge) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ThreadConfigure, thread_or_process, notification,
                                         fault_endpoint, fault_badge);
}

void yield() noexcept { (void)SyscallInvoker::invoke_raw(Syscall::ThreadYield); }

Result<void> set_priority() noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ThreadSetPriority);
}

ThreadId id() noexcept {
  return static_cast<ThreadId>(SyscallInvoker::invoke_raw(Syscall::ThreadId));
}

std::uint32_t cpu_count() noexcept {
  return static_cast<std::uint32_t>(SyscallInvoker::invoke_raw(Syscall::ThreadCpus));
}

Result<ThreadStats> stats(CapId thread) noexcept {
  ThreadStats out{};
  return SyscallInvoker::invoke_as<void>(Syscall::ThreadStats, thread, &out).transform([&] {
    return out;
  });
}

Result<void> set_priority(PriorityClass priority, CapId thread) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ThreadSetPriority, thread, priority);
}
}  // namespace thread

namespace time {
std::uint64_t now() noexcept {
  return static_cast<std::uint64_t>(SyscallInvoker::invoke_raw(Syscall::TimeNow));
}

Result<void> sleep(std::uint64_t ns, std::uint64_t slack_ns, SleepFlags flags) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::TimeSleep, ns, slack_ns, flags);
}

Result<void> sleep_for(std::uint64_t duration_ns, std::uint64_t slack_ns) noexcept {
  return sleep(duration_ns, slack_ns, SleepFlags::Relative);
}

Result<void> sleep_until(std::uint64_t deadline_ns, std::uint64_t slack_ns) noexcept {
  return sleep(deadline_ns, slack_ns, SleepFlags::Absolute);
}
}  // namespace time

namespace arch {
Result<void> set_fs_base(void* base) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ArchSetFsBase, base);
}

Result<void*> get_fs_base() noexcept {
  return SyscallInvoker::invoke_dual(Syscall::ArchGetFsBase).transform([](const DualReturn& r) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.rdi));
  });
}

Result<void> set_gs_base(void* base) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ArchSetGsBase, base);
}

Result<void*> get_gs_base() noexcept {
  return SyscallInvoker::invoke_dual(Syscall::ArchGetGsBase).transform([](const DualReturn& r) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(r.rdi));
  });
}

Result<void> enable_amx() noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::ArchEnableAmx);
}
}  // namespace arch

namespace debug {
Result<void> log(std::string_view text) noexcept {
  return SyscallInvoker::invoke_as<void>(Syscall::DebugLog, text.data(), text.size());
}
}  // namespace debug
}  // namespace user::sys
