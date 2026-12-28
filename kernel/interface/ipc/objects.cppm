export module erebus.kernel:ipc_objects;

export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :devices;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :proc;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;
export import :ipc_core;

export namespace kernel::core::ipc {
struct GsiLine;

class alignas(std::hardware_destructive_interference_size) IrqHandler final
    : public TypedCapObject<IrqHandler, CapType::IrqHandler> {
 public:
  static constexpr std::uint8_t FIRST_VECTOR = 32;
  static constexpr std::uint8_t LAST_VECTOR = 0xEF;
  static constexpr std::uint32_t MAX_MSI_MESSAGES = 32;

  struct MsiMessage {
    std::uint64_t address{0};
    std::uint32_t data{0};
  };

  // Vectors of IOAPIC pins user code can take (create_shared_gsi()), the same on every CPU.
  static constexpr std::uint8_t FIRST_LINE_VECTOR = 0xD0;
  static constexpr std::uint8_t LAST_LINE_VECTOR = 0xEF;

  explicit IrqHandler(std::uint8_t vector) noexcept;
  ~IrqHandler() noexcept;

  [[nodiscard]] static std::expected<CapRef<IrqHandler>, Error> create_vector(
      std::uint8_t vector) noexcept;

  // An IOAPIC pin for the kernel's own use, at a vector the caller names. Nobody else joins it.
  [[nodiscard]] static std::expected<CapRef<IrqHandler>, Error> create_gsi(
      std::uint32_t gsi, std::uint8_t vector, std::uint32_t target_apic_id,
      hw::apic::PinPolarity polarity = hw::apic::PinPolarity::High,
      hw::apic::TriggerMode trigger = hw::apic::TriggerMode::Edge) noexcept;

  // A handler on IOAPIC pin gsi, which the first handler routes to CPU at a vector of the
  // line pool. Pins are shared, as PCI INTx lines are: a later one joins the line if it agrees on
  // trigger and polarity. See docs/devices.md.
  [[nodiscard]] static std::expected<CapRef<IrqHandler>, Error> create_shared_gsi(
      std::uint32_t gsi, std::uint32_t cpu, hw::apic::TriggerMode trigger,
      hw::apic::PinPolarity polarity, memory::Quota* quota = nullptr) noexcept;

  [[nodiscard]] static std::expected<CapRef<IrqHandler>, Error> create_msi(
      hw::iommu::Source source, std::uint32_t cpu, std::uint32_t count = 1,
      memory::Quota* quota = nullptr) noexcept;

  [[nodiscard]] std::expected<void, Error> set_notification(CapRights rights,
                                                            Notification& notification,
                                                            std::uint64_t badge) noexcept;

  [[nodiscard]] constexpr std::uint64_t default_badge() const noexcept {
    return m_vector_count == 64 ? ~0ul : (std::uint64_t{1} << m_vector_count) - 1;
  }

  [[nodiscard]] std::expected<void, Error> clear_notification(CapRights rights) noexcept;
  [[nodiscard]] std::expected<void, Error> acknowledge(CapRights rights) noexcept;
  [[nodiscard]] std::expected<MsiMessage, Error> move_to(CapRights rights,
                                                         std::uint32_t cpu) noexcept;
  [[nodiscard]] std::expected<void, Error> finish_move(CapRights rights) noexcept;

  [[nodiscard]] bool is_moving() const noexcept { return m_leaving; }
  [[nodiscard]] constexpr std::uint8_t vector() const noexcept {
    return m_placements[m_current].first;
  }

  [[nodiscard]] constexpr std::uint32_t vector_count() const noexcept { return m_vector_count; }
  [[nodiscard]] constexpr std::optional<std::uint32_t> cpu() const noexcept {
    return m_dynamic ? std::optional{m_placements[m_current].cpu} : std::nullopt;
  }

  [[nodiscard]] std::optional<std::uint32_t> gsi() const noexcept;
  [[nodiscard]] bool is_level_triggered() const noexcept;
  [[nodiscard]] constexpr MsiMessage msi_message() const noexcept { return m_msi; }
  [[nodiscard]] bool is_masked() const noexcept;

  [[nodiscard]] std::uint64_t irq_count() const noexcept {
    return m_count.load(std::memory_order_relaxed);
  }

 private:
  static hw::interrupts::InterruptStatus on_interrupt(const hw::interrupts::Event& event,
                                                      void* self) noexcept;

  // Where a block of the handler's vectors is, and what an interrupt on it calls. Each is the
  // context of a registration of its own, so that an interrupt knows which block it came in on.
  struct Placement {
    IrqHandler* handler{nullptr};
    std::uint32_t cpu{0};  // Of dynamic vectors.
    std::uint8_t first{0};
    bool registered{false};
    bool owned{false};  // From InterruptManager::allocate_vectors(), and goes back to it.
  };

  // One placement, and a second while a move is under way: [m_current] is where the interrupts
  // go, and the other, if m_leaving, where they went.
  std::array<Placement, 2> m_placements{};
  std::uint8_t m_current{0};
  bool m_leaving{false};
  bool m_dynamic{false};  // Vectors from allocate_vectors(): an MSI's.
  std::uint32_t m_vector_count{1};
  GsiLine* m_line{nullptr};    // An IOAPIC pin's, until the handler goes.
  bool m_listening{false};     // Under the line's lock: has a notification.
  bool m_awaiting_ack{false};  // Under the line's lock: the last interrupt waits for acknowledge().
  std::atomic<std::uint64_t> m_count{0};

  utils::QSpinlock m_lock{};
  Notification* m_notification{nullptr};  // With a reference.
  std::uint64_t m_badge{0};

  std::array<hw::interrupts::InterruptRegistration, 2> m_registrations;  // One per placement.

  std::optional<hw::iommu::Remapped> m_remapped{};  // The MSI's remapping entries.
  MsiMessage m_msi{};

  sched::Mutex m_move_lock{};  // Moves, one at a time.

  // A move without remapping ends by itself with the first interrupt through the new message,
  // which the function only sends once it has it (as Linux's irq_complete_move()). m_finish_on is
  // (generation << 8) | (placement + 1) of the move waiting for that, or 0; m_finishing the
  // generation the finisher completes, which a move of its own may have finished already.
  std::uint32_t m_moves{0};  // Under m_move_lock.
  std::atomic<std::uint64_t> m_finish_on{0};
  std::atomic<std::uint32_t> m_finishing{0};
  sched::WorkItem m_finisher{&finish_later, this};

  static void finish_later(void* self) noexcept;

  // Hands interrupts on the vectors of placement index to this, until retire() takes them away.
  void register_handler(std::uint8_t index) noexcept;

  // Takes placement index away: unregisters it, and gives back its vectors once nothing waits on
  // them at their CPU. Requires: the calling thread can sleep.
  void retire(std::uint8_t index) noexcept;
};

class alignas(16) MmioRegion final : public TypedCapObject<MmioRegion, CapType::Mmio> {
 public:
  constexpr MmioRegion(memory::PhysicalAddress base, std::size_t size,
                       memory::vmm::CacheMode cache) noexcept
      : m_base(base), m_size(size), m_cache(cache) {}

  [[nodiscard]] static std::expected<CapRef<MmioRegion>, Error> create(
      memory::PhysicalAddress base, std::size_t size,
      memory::vmm::CacheMode cache = memory::vmm::CacheMode::Uncacheable,
      memory::Quota* quota = nullptr) noexcept;

  [[nodiscard]] std::expected<CapRef<MmioRegion>, Error> derive(
      CapRights rights, std::size_t offset, std::size_t size, memory::vmm::CacheMode cache,
      memory::Quota* quota = nullptr) const noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> map_into(
      memory::vmm::AddressSpace& space, CapRights rights, std::size_t offset = 0,
      std::size_t length = 0, bool user_accessible = true,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] constexpr memory::PhysicalAddress base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return m_size; }
  [[nodiscard]] constexpr memory::vmm::CacheMode cache() const noexcept { return m_cache; }

 private:
  memory::PhysicalAddress m_base;
  std::size_t m_size;
  memory::vmm::CacheMode m_cache;
};

using ::erebus::abi::DmaSegment;

struct DmaBufferAllocation {
  memory::VirtualAddress virt_addr{};
  memory::PhysicalAddress first_phys_addr{};
  std::size_t size_bytes{0};
};

class DmaDomain;

class alignas(16) DmaPool final : public TypedCapObject<DmaPool, CapType::DmaPool> {
 public:
  explicit DmaPool(std::size_t quota) noexcept : m_quota(quota) {}
  ~DmaPool() noexcept;

  [[nodiscard]] static std::expected<CapRef<DmaPool>, Error> create(std::size_t quota) noexcept;
  [[nodiscard]] std::expected<DmaBufferAllocation, Error> allocate(
      memory::vmm::AddressSpace& space, CapRights rights, std::size_t size,
      bool user_accessible = true, memory::vmm::CacheMode cache = memory::vmm::CacheMode::WriteBack,
      std::span<DmaSegment> segments = {}, DmaDomain* domain = nullptr,
      CapRights domain_rights = CapRights::None) noexcept;

  [[nodiscard]] std::expected<void, Error> free(memory::vmm::AddressSpace& space, CapRights rights,
                                                memory::VirtualAddress virt) noexcept;

  [[nodiscard]] constexpr std::size_t quota() const noexcept { return m_quota; }
  [[nodiscard]] std::size_t allocated() const noexcept {
    return m_allocated.load(std::memory_order_acquire);
  }

 private:
  struct Buffer {
    Buffer* next;
    memory::vmm::VMObject* object;  // With the pool's reference.
    memory::vmm::AddressSpace* space;
    memory::VirtualAddress virt;
    std::size_t size;
    DmaDomain* domain;  // Where a device sees it, with a reference, or null.
    std::uint64_t iova;
  };

  std::size_t m_quota;
  std::atomic<std::size_t> m_allocated{0};
  utils::QSpinlock m_lock{};
  Buffer* m_buffers{nullptr};
};

class alignas(16) SharedVmObject final : public TypedCapObject<SharedVmObject, CapType::VmObject> {
 public:
  // Requires: object comes with a reference for this to keep.
  SharedVmObject(memory::vmm::VMObject* object, std::size_t first_page, std::size_t pages,
                 bool is_slice) noexcept;
  ~SharedVmObject() noexcept;

  [[nodiscard]] static std::expected<CapRef<SharedVmObject>, Error> create(
      std::size_t size, memory::vmm::PageSize page_size = memory::vmm::PageSize::Size4K,
      memory::Quota* quota = nullptr) noexcept;

  [[nodiscard]] static std::expected<CapRef<SharedVmObject>, Error> wrap(
      memory::vmm::VMObject& object, std::size_t first_page, std::size_t pages) noexcept;

  [[nodiscard]] std::expected<CapRef<SharedVmObject>, Error> derive(
      CapRights rights, std::size_t first_page, std::size_t pages,
      memory::Quota* quota = nullptr) const noexcept;

  [[nodiscard]] std::expected<void, Error> resize(CapRights rights, std::size_t pages) noexcept;

  [[nodiscard]] std::expected<void, Error> unmap_range(CapRights rights, std::size_t first_page,
                                                       std::size_t pages,
                                                       bool discard_pages) noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> map_into(
      memory::vmm::AddressSpace& space, CapRights rights, memory::vmm::AccessFlags access,
      std::size_t first_page = 0, std::size_t pages = 0,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<memory::PhysicalAddress, Error> translate(
      CapRights rights, std::size_t page) const noexcept;

  [[nodiscard]] constexpr memory::vmm::VMObject* vm_object() const noexcept { return m_object; }
  [[nodiscard]] constexpr std::size_t first_page() const noexcept { return m_first_page; }
  [[nodiscard]] constexpr bool is_slice() const noexcept { return m_is_slice; }
  [[nodiscard]] std::size_t pages() const noexcept {
    return m_pages.load(std::memory_order_acquire);
  }

 private:
  memory::vmm::VMObject* m_object;
  std::size_t m_first_page;
  std::atomic<std::size_t> m_pages;
  bool m_is_slice;
};

class alignas(16) DmaDomain final : public TypedCapObject<DmaDomain, CapType::DmaDomain> {
 public:
  explicit DmaDomain(hw::iommu::Domain* domain) noexcept : m_domain(domain) {}
  ~DmaDomain() noexcept;

  void on_unreachable() const noexcept { hw::iommu::detach_all(*m_domain); }

  DmaDomain(const DmaDomain&) = delete;
  DmaDomain& operator=(const DmaDomain&) = delete;

  [[nodiscard]] std::expected<void, Error> map(CapRights rights, const SharedVmObject& object,
                                               CapRights object_rights, std::size_t first_page,
                                               std::size_t pages, std::uint64_t iova, bool writable,
                                               memory::Quota* quota) noexcept;

  [[nodiscard]] std::expected<void, Error> unmap(CapRights rights, std::uint64_t iova) noexcept;

  // For nested attachments, whose first-stage tables the driver changes itself.
  [[nodiscard]] std::expected<void, Error> flush(CapRights rights) const noexcept;

  [[nodiscard]] std::expected<std::uint64_t, Error> map_anywhere(
      CapRights rights, std::span<const memory::PhysicalAddress> frames,
      std::uint8_t order) noexcept;

  [[nodiscard]] hw::iommu::Domain& domain() const noexcept { return *m_domain; }

 private:
  struct Mapping {
    std::uint64_t iova;
    std::size_t bytes;
    std::uint8_t order;               // Of every frame: the object's page size.
    memory::PhysicalAddress* frames;  // One per page of the object, each with a reference.
    std::size_t frame_count;
    memory::QuotaCharge charge;
  };

  static void release(Mapping& mapping) noexcept;

  // A mapping of frames at iova, not made yet, with a reference to each frame.
  [[nodiscard]] static std::expected<Mapping, Error> hold(
      std::uint64_t iova, std::span<const memory::PhysicalAddress> frames, std::uint8_t order,
      memory::QuotaCharge charge) noexcept;

  // Maps what hold() made and keeps it, or lets go of it. All or nothing. Requires: m_lock is held.
  [[nodiscard]] std::expected<void, Error> install(Mapping&& mapping, bool writable) noexcept;

  // The lowest IOVA from 1 MiB on where bytes fit, aligned to alignment. Requires: m_lock is held.
  [[nodiscard]] std::expected<std::uint64_t, Error> free_iova(std::size_t bytes,
                                                              std::size_t alignment) const noexcept;

  hw::iommu::Domain* m_domain;
  sched::Mutex m_lock{};
  klib::Vector<Mapping> m_mappings{};
};

class alignas(16) IommuControl final : public TypedCapObject<IommuControl, CapType::Iommu> {
 public:
  [[nodiscard]] static std::expected<CapRef<DmaDomain>, Error> create_domain(
      CapRights rights, memory::Quota* quota, bool first_stage = false) noexcept;

  [[nodiscard]] static std::expected<void, Error> attach(
      CapRights rights, const DmaDomain& domain, CapRights domain_rights,
      hw::iommu::Source function, const hw::iommu::AttachOptions& options = {}) noexcept;

  [[nodiscard]] static std::expected<void, Error> detach(
      CapRights rights, const DmaDomain& domain, CapRights domain_rights,
      hw::iommu::Source function, std::uint32_t pasid = hw::iommu::NO_PASID) noexcept;
};

class alignas(16) IrqControl final : public TypedCapObject<IrqControl, CapType::IrqControl> {
 public:
  [[nodiscard]] static std::expected<CapRef<IrqHandler>, Error> create_msi(
      CapRights rights, hw::iommu::Source function, std::uint32_t cpu, std::uint32_t count,
      memory::Quota* quota) noexcept;

  // IrqHandler::create_shared_gsi(), for a user-space ACPI service that knows from _PRT where a
  // PCI function's INTx line goes.
  [[nodiscard]] static std::expected<CapRef<IrqHandler>, Error> create_gsi(
      CapRights rights, std::uint32_t gsi, std::uint32_t cpu, hw::apic::TriggerMode trigger,
      hw::apic::PinPolarity polarity, memory::Quota* quota) noexcept;
};

class alignas(16) DeviceMemory final : public TypedCapObject<DeviceMemory, CapType::DeviceMemory> {
 public:
  static constexpr std::uint64_t INTERRUPT_RANGE_START = 0xFEE00000;
  static constexpr std::uint64_t INTERRUPT_RANGE_END = 0xFEF00000;

  [[nodiscard]] static std::expected<CapRef<MmioRegion>, Error> create_region(
      CapRights rights, memory::PhysicalAddress base, std::size_t size,
      memory::vmm::CacheMode cache, memory::Quota* quota) noexcept;
};

class alignas(16) IoPort final : public TypedCapObject<IoPort, CapType::IoPort> {
  std::uint32_t m_base;
  std::uint32_t m_count;

 public:
  static constexpr std::uint32_t MAX_PORTS = 0x10000;  // x86 16-bit I/O space [0x00000, 0xFFFF].

  constexpr IoPort(std::uint32_t base, std::uint32_t count) noexcept
      : m_base(base), m_count(count) {}

  // Creates an I/O port range capability covering [base, base + count).
  // Root range (0, MAX_PORTS) is permitted for delegation; derived sub-ranges and I/O accesses
  // reject kernel-reserved ports.
  [[nodiscard]] static std::expected<CapRef<IoPort>, Error> create(
      std::uint32_t base, std::uint32_t count, memory::Quota* quota = nullptr) noexcept;

  [[nodiscard]] std::expected<CapRef<IoPort>, Error> derive(
      CapRights rights, std::uint32_t offset, std::uint32_t count,
      memory::Quota* quota = nullptr) const noexcept;

  // Reads 1, 2, or 4 bytes at (m_base + offset).
  [[nodiscard]] std::expected<std::uint32_t, Error> read(CapRights rights, std::uint32_t offset,
                                                         std::uint8_t width) const noexcept;

  // Writes 1, 2, or 4 bytes at (m_base + offset). Unused upper bits of value must be zero.
  [[nodiscard]] std::expected<void, Error> write(CapRights rights, std::uint32_t offset,
                                                 std::uint8_t width,
                                                 std::uint32_t value) const noexcept;

  [[nodiscard]] static constexpr bool is_valid_width(std::uint8_t width) noexcept {
    return width == 1 || width == 2 || width == 4;
  }

  // Returns true if [base, base + count) overlaps kernel-owned I/O ports (masked 8259 PICs).
  // Note: 0xCF9 (ACPI FADT reset register), 0xB2 (SMI_CMD), 0x62/0x66 (EC), 0x70..0x71 (CMOS),
  // 0x80 (POST delay), and PM1/GPE blocks are intentionally permitted for userspace ACPI.
  [[nodiscard]] static constexpr bool is_reserved_range(std::uint32_t base,
                                                        std::uint32_t count) noexcept {
    if (count == 0 || base >= MAX_PORTS || count > MAX_PORTS - base) {
      return true;
    }

    std::uint32_t end = base + count;
    auto overlaps = [base, end](std::uint32_t lo, std::uint32_t hi) noexcept {
      return base < hi && lo < end;
    };

    // Legacy master/slave 8259 PICs. unmasking them can inject spurious IRQs on the API bus.
    return overlaps(0x0020, 0x0022) || overlaps(0x00A0, 0x00A2);
  }

  [[nodiscard]] constexpr std::uint32_t base() const noexcept { return m_base; }
  [[nodiscard]] constexpr std::uint32_t count() const noexcept { return m_count; }
};
}  // namespace kernel::core::ipc

export namespace kernel::hw::interrupts {
struct Event;
}  // namespace kernel::hw::interrupts

export namespace kernel::core::ipc {
using FaultMsgLabel = ::erebus::abi::FaultLabel;

class alignas(std::hardware_destructive_interference_size) ThreadCap final
    : public TypedCapObject<ThreadCap, CapType::Thread> {
 public:
  ThreadCap(sched::Thread& thread, CSpace* cspace) noexcept;
  ~ThreadCap() noexcept;

  // Requires: thread has not been handed to the scheduler, so that it cannot be gone meanwhile.
  [[nodiscard]] static std::expected<CapRef<ThreadCap>, Error> attach(sched::Thread& thread,
                                                                      CSpace* cspace) noexcept;

  [[nodiscard]] static std::expected<CapRef<ThreadCap>, Error> spawn_user(
      proc::Process& process, CSpace* cspace, std::string_view name, memory::VirtualAddress entry,
      std::uint64_t arg = 0, const sched::UserThreadCreateOptions& opts = {},
      Endpoint* fault_endpoint = nullptr, std::uint64_t fault_badge = 0) noexcept;

  [[nodiscard]] static std::expected<CapRef<ThreadCap>, Error> create_kernel_thread(
      std::string_view name, sched::Thread::RawEntryFn entry, void* arg, CSpace* cspace,
      const sched::ThreadCreateOptions& opts = {}) noexcept;

  [[nodiscard]] static ThreadIpcContext* current_context() noexcept {
    return sched::current()->ipc_context();
  }

  // The calling thread's, or null for a thread without one. The thread keeps it alive.
  [[nodiscard]] static ThreadCap* current() noexcept {
    const ThreadIpcContext* ctx = current_context();
    return ctx != nullptr ? ctx->owner() : nullptr;
  }

  // Offers a fault from ring 3 that nothing resolved to the calling thread's fault endpoint, and
  // waits for the answer. True if the handler answered: the thread tries the instruction again.
  // Requires: on the faulting thread, from proc's user fault handler (docs/processes.md).
  [[nodiscard]] static bool forward_fault(const hw::interrupts::Event& event) noexcept;
  [[nodiscard]] bool is_alive() const noexcept;
  [[nodiscard]] sched::ThreadId tid() const noexcept { return m_tid; }
  [[nodiscard]] ThreadIpcContext& ipc_context() noexcept { return m_ipc; }
  [[nodiscard]] std::expected<void, Error> request_exit(CapRights rights) const noexcept;

  [[nodiscard]] std::expected<sched::ThreadStats, Error> read_stats(
      CapRights rights) const noexcept;

  [[nodiscard]] std::expected<void, Error> bind_notification(CapRights rights,
                                                             Notification& notification) noexcept;
  [[nodiscard]] std::expected<void, Error> unbind_notification(CapRights rights) noexcept;

  [[nodiscard]] std::expected<void, Error> set_fault_endpoint(CapRights rights, Endpoint* endpoint,
                                                              std::uint64_t badge) noexcept;

  // Requires: the calling thread is this one, and can sleep.
  [[nodiscard]] std::expected<void, Error> send_fault(FaultMsgLabel label, std::uint64_t arg0,
                                                      std::uint64_t arg1,
                                                      std::uint64_t rip) noexcept;

  [[nodiscard]] std::expected<void, Error> set_priority(CapRights rights,
                                                        sched::PriorityClass prio) const noexcept;

 private:
  static void on_thread_destroyed(sched::Thread* thread, void* self) noexcept;

  mutable utils::QSpinlock m_lock{};
  sched::Thread* m_thread;  // Null once destroyed. Under the lock.
  sched::ThreadId m_tid;
  sched::Thread::DestroyHookFn m_next_hook{nullptr};
  void* m_next_cookie{nullptr};

  Endpoint* m_fault_endpoint{nullptr};  // With a reference. Under the lock.
  std::uint64_t m_fault_badge{0};

  IpcBuffer m_buffer{};
  ThreadIpcContext m_ipc;
};

class alignas(std::hardware_destructive_interference_size) ProcessCap final
    : public TypedCapObject<ProcessCap, CapType::Process> {
 public:
  // Requires: the caller holds a reference to process, which this takes one of its own of.
  ProcessCap(proc::Process& process, CapRef<CSpace> cspace) noexcept;
  ~ProcessCap() noexcept;

  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> create(
      std::string_view name, proc::Process* parent = nullptr) noexcept;

  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> wrap(
      proc::Process& process, CSpace* cspace = nullptr) noexcept;

  [[nodiscard]] std::expected<CapRef<ThreadCap>, Error> spawn_thread(
      CapRights rights, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg = 0,
      const sched::UserThreadCreateOptions& opts = {}) const noexcept;

  // Requires: the caller keeps parent's address space there while it runs.
  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> fork_from(
      proc::Process& parent, std::string_view name, memory::VirtualAddress entry,
      std::uint64_t arg = 0, const sched::UserThreadCreateOptions& opts = {},
      Endpoint* fault_endpoint = nullptr, std::uint64_t fault_badge = 0) noexcept;

  // Requires: the calling thread is a user thread of parent, and caller is its IPC context.
  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> fork_here(
      proc::Process& parent, std::string_view name, const hw::user::ResumeFrame& at,
      const ThreadIpcContext& caller, Endpoint* fault_endpoint = nullptr,
      std::uint64_t fault_badge = 0) noexcept;

  [[nodiscard]] std::expected<CapRef<ProcessCap>, Error> fork(
      CapRights rights, std::string_view name, memory::VirtualAddress entry, std::uint64_t arg = 0,
      const sched::UserThreadCreateOptions& opts = {}) const noexcept;

  [[nodiscard]] std::expected<void, Error> terminate(CapRights rights, int status) const noexcept;

  [[nodiscard]] std::expected<proc::ProcessId, Error> wait_child(
      CapRights rights, proc::ProcessId target = proc::ANY_CHILD,
      int* status = nullptr) const noexcept;

  [[nodiscard]] std::expected<proc::ProcessId, Error> wait_child_for(
      CapRights rights, proc::ProcessId target, klib::Duration timeout,
      int* status = nullptr) const noexcept;

  [[nodiscard]] std::expected<void, Error> set_fault_endpoint(CapRights rights, Endpoint* endpoint,
                                                              std::uint64_t badge) noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> allocate(
      CapRights rights, std::size_t size, memory::vmm::AccessFlags access,
      memory::vmm::PageSize page_size = memory::vmm::PageSize::Size4K,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> map_shared(
      CapRights rights, const CSpace& source, CapId object, memory::vmm::AccessFlags access,
      std::size_t first_page = 0, std::size_t pages = 0,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<memory::VirtualAddress, Error> map_mmio(
      CapRights rights, const CSpace& source, CapId region, std::size_t offset = 0,
      std::size_t length = 0,
      memory::VirtualAddress hint = memory::VirtualAddress{}) const noexcept;

  [[nodiscard]] std::expected<void, Error> protect(CapRights rights, memory::VirtualAddress address,
                                                   std::size_t size,
                                                   memory::vmm::AccessFlags access) const noexcept;

  [[nodiscard]] std::expected<void, Error> unmap(CapRights rights,
                                                 memory::VirtualAddress address) const noexcept;

  [[nodiscard]] std::expected<CapId, Error> grant(CapRights rights, const CSpace& source, CapId cap,
                                                  CapRights mask = CapRights::All,
                                                  std::uint64_t badge = 0) const noexcept;

  [[nodiscard]] proc::ProcessId pid() const noexcept { return m_pid; }
  [[nodiscard]] proc::Process& process() const noexcept { return *m_process; }
  [[nodiscard]] CSpace& cspace() const noexcept { return *m_cspace; }

 private:
  // The address space, borrowed for as long as this lives.
  class SpaceLoan;

  // The ProcessCap for a child just forked, with cspace and the fault endpoint its thread has.
  // A child that cannot have one is ended.
  [[nodiscard]] static std::expected<CapRef<ProcessCap>, Error> wrap_forked(
      proc::Process& child, CSpace& cspace, Endpoint* fault_endpoint,
      std::uint64_t fault_badge) noexcept;

  proc::Process* m_process;  // With a reference.
  proc::ProcessId m_pid;
  CapRef<CSpace> m_cspace;

  mutable utils::QSpinlock m_lock{};
  Endpoint* m_fault_endpoint{nullptr};  // With a reference. Under the lock.
  std::uint64_t m_fault_badge{0};
};
}  // namespace kernel::core::ipc
