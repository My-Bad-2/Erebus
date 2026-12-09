#pragma once

#include <cstdint>
#include <kformat.hpp>
#include <span>
#include <string_view>
#include <utility>

#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::sys {
// Family 0x0: IPC (`sys::ipc`)
namespace ipc {
[[nodiscard]] Result<Message> call(CapId endpoint, const Message& request) noexcept;
[[nodiscard]] Result<Message> reply_recv(CapId endpoint, const Message& reply) noexcept;
[[nodiscard]] Result<void> send(CapId endpoint, const Message& msg) noexcept;
[[nodiscard]] Result<void> try_send(CapId endpoint, const Message& msg) noexcept;
[[nodiscard]] Result<Message> recv(CapId endpoint) noexcept;
[[nodiscard]] Result<Message> try_recv(CapId endpoint) noexcept;
[[nodiscard]] Result<void> reply(const Message& msg, CapId saved_reply = NULL_CAP) noexcept;
[[nodiscard]] Result<CapId> save_reply() noexcept;
[[nodiscard]] Result<void> signal(CapId notification) noexcept;
[[nodiscard]] Result<std::uint64_t> wait(CapId notification) noexcept;
[[nodiscard]] Result<std::uint64_t> poll(CapId notification) noexcept;
[[nodiscard]] Result<void> set_buffer(IpcBuffer* buffer) noexcept;

[[nodiscard]] Result<IpcBuffer*> init_default_buffer() noexcept;

[[nodiscard]] IpcBuffer* default_buffer() noexcept;

[[nodiscard]] Result<void> send_extended(CapId endpoint, std::uint32_t label,
                                         std::span<const std::uint64_t> words,
                                         std::span<const CapTransfer> caps = {}) noexcept;
[[nodiscard]] Result<Message> call_extended(CapId endpoint, std::uint32_t label,
                                            std::span<const std::uint64_t> words,
                                            std::span<const CapTransfer> caps = {}) noexcept;
}  // namespace ipc

// Family 0x1: Capabilities (`sys::cap`)
namespace cap {
[[nodiscard]] Result<CapId> create(CapType type, std::uint64_t size = 0,
                                   PageSize page_size = PageSize::Size4K) noexcept;
[[nodiscard]] Result<CapId> create_endpoint() noexcept;
[[nodiscard]] Result<CapId> create_notification() noexcept;
[[nodiscard]] Result<CapId> create_cspace() noexcept;
[[nodiscard]] Result<CapId> create_vmo(std::size_t size_bytes,
                                       PageSize page_size = PageSize::Size4K) noexcept;

[[nodiscard]] Result<CapId> mint(CapId src_cspace, CapId src, CapId dst_cspace, CapRights rights,
                                 std::uint64_t badge = 0, CapFlags flags = CapFlags::None) noexcept;
[[nodiscard]] Result<CapId> copy(CapId src_cspace, CapId src, CapId dst_cspace,
                                 CapRights rights_mask = CapRights::All) noexcept;
[[nodiscard]] Result<CapId> move(CapId src_cspace, CapId src, CapId dst_cspace) noexcept;
[[nodiscard]] Result<void> remove(CapId cspace, CapId cap) noexcept;
[[nodiscard]] Result<std::uint32_t> revoke(CapId cspace, CapId original) noexcept;
}  // namespace cap

// Family 0x2: Memory (`sys::mem`)
namespace mem {
[[nodiscard]] Result<void*> allocate(std::size_t size, AccessFlags access = AccessFlags::ReadWrite,
                                     PageSize page_size = PageSize::Size4K, void* hint = nullptr,
                                     CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<void> protect(void* address, std::size_t size, AccessFlags access,
                                   CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<void> unmap(void* address, CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<void*> map_object(CapId object, AccessFlags access = AccessFlags::ReadWrite,
                                       std::size_t first_page = 0, std::size_t pages = 0,
                                       void* hint = nullptr, CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<CapId> derive_object(CapId object, std::size_t first_page, std::size_t pages,
                                          CapRights rights = CapRights::All) noexcept;
[[nodiscard]] Result<void> resize_object(CapId object, std::size_t pages) noexcept;
[[nodiscard]] Result<std::uint64_t> translate_object(CapId object, std::size_t page) noexcept;
[[nodiscard]] Result<MemoryInfo> info() noexcept;
}  // namespace mem

// Family 0x3: Devices (`sys::dev`)
namespace dev {
[[nodiscard]] Result<void> irq_bind(CapId irq, CapId notification,
                                    std::uint64_t badge = 0) noexcept;
[[nodiscard]] Result<void> irq_unbind(CapId irq) noexcept;
[[nodiscard]] Result<void> irq_ack(CapId irq) noexcept;
[[nodiscard]] Result<void*> mmio_map(CapId region, std::size_t offset = 0, std::size_t length = 0,
                                     void* hint = nullptr, CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<CapId> mmio_derive(CapId region, std::size_t offset, std::size_t size,
                                        CacheMode cache = CacheMode::Uncacheable,
                                        CapRights rights = CapRights::All) noexcept;
[[nodiscard]] Result<DmaAllocation> dma_alloc(CapId pool, std::size_t size,
                                              CacheMode cache = CacheMode::Uncacheable,
                                              std::span<DmaSegment> segments = {},
                                              CapId domain = NULL_CAP) noexcept;
[[nodiscard]] Result<void> dma_free(CapId pool, void* buffer) noexcept;

[[nodiscard]] constexpr std::uint64_t pci_function(const std::uint16_t segment,
                                                   const std::uint8_t bus,
                                                   const std::uint8_t device,
                                                   const std::uint8_t function) noexcept {
  return (std::uint64_t{segment} << 16) | (std::uint64_t{bus} << 8) |
         (std::uint64_t{device & 0x1Fu} << 3) | (function & 0x7u);
}

// A first-stage domain has tables in the CPU's own format, with IOVAs below 2^47. On AMD-Vi only
// those take PASIDs.
[[nodiscard]] Result<CapId> domain_create(CapId iommu, bool first_stage = false) noexcept;
// The requests a function makes without a PASID.
inline constexpr std::uint32_t NO_PASID = ~std::uint32_t{0};

struct AttachOptions {
  // The function caches translations (its driver turns PCI ATS on), and is told to forget them on
  // every unmap. queue_depth is from its ATS capability (0 means 32). Every attachment of a
  // function has to agree on it.
  bool device_iotlb{false};
  std::uint8_t queue_depth{0};

  // Only the requests tagged with this PASID. On AMD-Vi, into a first-stage domain only.
  std::uint32_t pasid{NO_PASID};

  // The function's own first-stage tables, at first_stage_root in the domain, translate first, and
  // the domain translates what they say. After changing them, call domain_flush(). On VT-d that's a
  // first-stage page table for this PASID. On AMD-Vi it's a GCR3 table for every PASID, with
  // gcr3_levels levels below the root, attached for the untagged requests, which with
  // untagged_first_stage go through the guest's PASID 0 too.
  bool nested{false};
  std::uint64_t first_stage_root{0};
  std::uint8_t gcr3_levels{0};
  bool untagged_first_stage{false};
};

[[nodiscard]] Result<void> domain_attach(CapId domain, CapId iommu, std::uint64_t function,
                                         const AttachOptions& options = {}) noexcept;
[[nodiscard]] Result<void> domain_detach(CapId domain, CapId iommu, std::uint64_t function,
                                         std::uint32_t pasid = NO_PASID) noexcept;
[[nodiscard]] Result<void> domain_flush(CapId domain) noexcept;
[[nodiscard]] Result<void> domain_map(CapId domain, CapId object, std::size_t first_page,
                                      std::size_t pages, std::uint64_t iova,
                                      bool writable) noexcept;
[[nodiscard]] Result<void> domain_unmap(CapId domain, std::uint64_t iova) noexcept;

struct Msi {
  CapId irq;
  std::uint64_t address;  // Always below 4 GiB.
  std::uint32_t data;
};

[[nodiscard]] Result<Msi> irq_create_msi(CapId irq_control, std::uint64_t function,
                                         std::uint32_t cpu = 0, std::uint32_t count = 1) noexcept;

[[nodiscard]] Result<Msi> irq_move(CapId irq, std::uint32_t cpu) noexcept;

[[nodiscard]] Result<void> irq_move_done(CapId irq) noexcept;

// An interrupt handler on IOAPIC pin gsi, from the IrqControl capability: for a function's INTx
// line, which ACPI's _PRT names. The first handler on a pin routes it to CPU cpu; later ones join
// it, as INTx lines are shared, if their flags agree. Bind, then acknowledge after each interrupt.
[[nodiscard]] Result<CapId> irq_create_gsi(CapId irq_control, std::uint32_t gsi, std::uint32_t cpu,
                                           GsiFlags flags = GsiFlags::Level) noexcept;

[[nodiscard]] Result<CapId> memory_create(CapId device_memory, std::uint64_t base, std::size_t size,
                                          CacheMode cache = CacheMode::Uncacheable) noexcept;

template <typename T>
concept IoPortWidth = std::same_as<T, std::uint8_t> || std::same_as<T, std::uint16_t> ||
                      std::same_as<T, std::uint32_t>;

[[nodiscard]] Result<CapId> ioport_derive(CapId port, std::uint32_t offset, std::uint32_t count,
                                          CapRights rights = CapRights::All) noexcept;

[[nodiscard]] Result<std::uint32_t> ioport_read(CapId port, std::uint32_t offset,
                                                std::uint8_t width) noexcept;
[[nodiscard]] Result<void> ioport_write(CapId port, std::uint32_t offset, std::uint8_t width,
                                        std::uint32_t value) noexcept;

template <IoPortWidth T>
[[nodiscard]] Result<T> ioport_read(CapId port, std::uint32_t offset) noexcept {
  if constexpr (std::same_as<T, std::uint32_t>) {
    return ioport_read(port, offset, sizeof(T));
  } else {
    return ioport_read(port, offset, sizeof(T)).transform([](std::uint32_t v) {
      return static_cast<T>(v);
    });
  }
}

template <IoPortWidth T>
[[nodiscard]] Result<void> ioport_write(CapId port, std::uint32_t offset, T value) noexcept {
  return ioport_write(port, offset, sizeof(T), static_cast<std::uint32_t>(value));
}
}  // namespace dev

// Family 0x4: Processes (`sys::proc`)
namespace proc {
[[nodiscard]] Result<CapId> create(std::string_view name, CapId parent = SELF_CAP) noexcept;
[[nodiscard]] Result<CapId> fork(std::string_view name, void (*entry)(std::uint64_t),
                                 std::uint64_t arg = 0) noexcept;
[[nodiscard]] Result<void> exit(int status, CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<ProcessId> wait(ProcessId child = ANY_CHILD, int* out_status = nullptr,
                                     std::uint64_t timeout_ns = 0,
                                     CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<ProcessId> id(CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<CapId> grant(CapId process, CapId cap, CapRights rights_mask = CapRights::All,
                                  std::uint64_t badge = 0) noexcept;
[[nodiscard]] Result<ForkResult> fork_here(std::string_view name) noexcept;
}  // namespace proc

// Family 0x5: Threads (`sys::thread`)
namespace thread {
[[nodiscard]] Result<CapId> spawn(std::string_view name, void (*entry)(std::uint64_t),
                                  std::uint64_t arg = 0, CapId process = SELF_CAP) noexcept;
[[nodiscard]] Result<void> exit(CapId thread = SELF_CAP) noexcept;
[[nodiscard]] Result<void> configure(CapId thread_or_process, CapId notification,
                                     CapId fault_endpoint, std::uint64_t fault_badge = 0) noexcept;
void yield() noexcept;
[[nodiscard]] ThreadId id() noexcept;
[[nodiscard]] Result<ThreadStats> stats(CapId thread = SELF_CAP) noexcept;
[[nodiscard]] std::uint32_t cpu_count() noexcept;
[[nodiscard]] Result<void> set_priority(PriorityClass priority, CapId thread = SELF_CAP) noexcept;
}  // namespace thread

// Family 0x6: Time (`sys::time`)
namespace time {
[[nodiscard]] std::uint64_t now() noexcept;
[[nodiscard]] Result<void> sleep(std::uint64_t ns, std::uint64_t slack_ns = 0,
                                 SleepFlags flags = SleepFlags::Relative) noexcept;
[[nodiscard]] Result<void> sleep_for(std::uint64_t duration_ns,
                                     std::uint64_t slack_ns = 0) noexcept;
[[nodiscard]] Result<void> sleep_until(std::uint64_t deadline_ns,
                                       std::uint64_t slack_ns = 0) noexcept;
}  // namespace time

// Family 0x7: Architecture (`sys::arch`)
namespace arch {
[[nodiscard]] Result<void> set_fs_base(void* base) noexcept;
[[nodiscard]] Result<void*> get_fs_base() noexcept;
[[nodiscard]] Result<void> set_gs_base(void* base) noexcept;
[[nodiscard]] Result<void*> get_gs_base() noexcept;
[[nodiscard]] Result<void> enable_amx() noexcept;
}  // namespace arch

// Family 0x8: Debugging (`sys::debug`)
namespace debug {
Result<void> log(std::string_view text) noexcept;

template <typename... Args>
void print(const ulib::format_string<Args...> fmt, Args&&... args) noexcept {
  char line[MAX_LOG_BYTES + 1];
  ulib::StringBuffer sink{line, sizeof(line)};
  ulib::format_to(sink, fmt, std::forward<Args>(args)...);
  (void)log(sink.view());
}
}  // namespace debug
}  // namespace user::sys