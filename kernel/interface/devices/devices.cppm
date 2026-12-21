module;

#include <macros/bitfield.hpp>

export module erebus.kernel:devices;

export import erebus.api;
export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :heap_rcu;
export import :pmm;
export import :vma;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;

export namespace kernel::hw::apic {
struct IoApicConfig {
  static constexpr std::size_t max_isa_overrides = 16;
  static constexpr std::size_t max_pins_per_controller = 120;
};

enum IoApicOffsets : std::size_t {
  IOREGSEL = 0x00,
  IOWIN = 0x10,
  IOAPICEOI = 0x40,

  IdReg = 0x00,
  VersionReg = 0x01,

  RedirTableBase = 0x10,
  RedirEntryStride = 2,
};

struct IoRegSel {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoRegSel(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint8_t, reg_index, 0, 8)
};

struct IoWin {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoWin(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint32_t, data, 0, 32)
};

struct IoApicEoi {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoApicEoi(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint8_t, vector, 0, 8)
};

struct IoApicId {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoApicId(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RW(std::uint8_t, apic_id, 24, 8)
};

struct IoApicVer {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit IoApicVer(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  BF_RO(std::uint8_t, version, 0, 8)
  BF_RO(std::uint8_t, max_redirection_entries, 16, 8)
};

struct RedirectionEntryLow {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit RedirectionEntryLow(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, vector, 0, 8)
  BF_RW(DeliveryMode, delivery_mode, 8, 3)

  BF_RW(DestinationMode, destination_mode, 11, 1)
  BF_BIT_RW(interrupt_index_15, 11)  // Remappable format: bit 15 of the IRTE index

  BF_BIT_RO(delivery_status, 12)
  BF_RW(PinPolarity, pin_polarity, 13, 1)
  BF_BIT_RO(remote_irr, 14)
  BF_RW(TriggerMode, trigger_mode, 15, 1)
  BF_BIT_RW(mask, 16)
};

struct RedirectionEntryHigh {
 private:
  std::uint32_t m_data{0};

 public:
  constexpr explicit RedirectionEntryHigh(std::uint32_t v = 0) noexcept : m_data(v) {}
  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, destination, 24, 8)

  // Bits 8-14 of the destination, where the hypervisor reads them.
  BF_RW(std::uint8_t, extended_destination, 17, 7)

  // Remappable format (Intel VT-d 5.1.5.1): bit 48 of the entry selects it, and bits 63:49 hold
  // the low 15 bits of the interrupt remapping table index.
  BF_BIT_RW(remappable_format, 16)
  BF_RW(std::uint16_t, interrupt_index, 17, 15)
};

struct ShadowEntry {
 private:
  RedirectionEntryLow m_low;
  RedirectionEntryHigh m_high;

 public:
  constexpr ShadowEntry(RedirectionEntryLow lo = RedirectionEntryLow{},
                        RedirectionEntryHigh hi = RedirectionEntryHigh{}) noexcept
      : m_low(lo), m_high(hi) {}

  [[nodiscard]] constexpr RedirectionEntryLow low() const noexcept { return m_low; }
  [[nodiscard]] constexpr RedirectionEntryHigh high() const noexcept { return m_high; }

  constexpr void set_low(std::uint32_t lo) noexcept { m_low = RedirectionEntryLow{lo}; }
  constexpr void set_high(std::uint32_t hi) noexcept { m_high = RedirectionEntryHigh{hi}; }

  [[nodiscard]] constexpr std::uint64_t pack() const noexcept {
    return (static_cast<std::uint64_t>(m_high.raw()) << 32) | m_low.raw();
  }

  [[nodiscard]] static constexpr ShadowEntry unpack(std::uint64_t val) noexcept {
    return ShadowEntry{RedirectionEntryLow{static_cast<std::uint32_t>(val)},
                       RedirectionEntryHigh{static_cast<std::uint32_t>(val >> 32)}};
  }
};

class IoApicController {
  MmioResource m_io{};
  std::uint32_t m_gsi_base{0};
  std::uint32_t m_max_entries{0};
  std::uint8_t m_version{0};
  std::uint8_t m_id{0};  // From the MADT: what the IOMMU knows the IOAPIC by.

  std::atomic<std::uint64_t>* m_shadow_table{nullptr};

  // The IOMMU's remapping entry behind each pin, as REMAPPED | unit << 32 | index, or 0.
  std::uint64_t* m_remapped{nullptr};
  mutable utils::QSpinlock m_lock;

  template <typename T>
  [[nodiscard]] T read_direct(std::size_t offset) const noexcept {
    return T{m_io.read<std::uint32_t>(offset)};
  }

  template <typename T>
  void write_direct(std::size_t offset, T val) const noexcept {
    m_io.write<std::uint32_t>(offset, val.raw());
  }

  template <typename Schema>
  [[nodiscard]] Schema read_indirect(std::uint8_t reg) const noexcept {
    utils::IrqSaveGuard guard{m_lock};
    write_direct(IOREGSEL, IoRegSel{}.with_reg_index(reg));
    return Schema{read_direct<IoWin>(IOWIN).get_data()};
  }

  void write_indirect_unsafe(std::uint8_t reg, std::uint32_t data) const noexcept {
    write_direct(IOREGSEL, IoRegSel{}.with_reg_index(reg));
    write_direct(IOWIN, IoWin{}.with_data(data));
  }

 public:
  constexpr IoApicController() noexcept = default;
  ~IoApicController() noexcept;

  IoApicController(const IoApicController&) = delete ("IoApicController cannot be copied");
  IoApicController& operator=(const IoApicController&) =
      delete ("IoApicController cannot be copied");

  IoApicController(IoApicController&& other) noexcept
      : m_io(other.m_io),
        m_gsi_base(other.m_gsi_base),
        m_max_entries(other.m_max_entries),
        m_version(other.m_version),
        m_id(other.m_id),
        m_shadow_table(std::exchange(other.m_shadow_table, nullptr)),
        m_remapped(std::exchange(other.m_remapped, nullptr)),
        m_lock() {}

  IoApicController& operator=(IoApicController&& other) noexcept;

  [[nodiscard]] std::expected<void, Error> initialize(memory::VirtualAddress mmio_base,
                                                      std::uint32_t gsi_base,
                                                      std::uint8_t id) noexcept;

  [[nodiscard]] constexpr std::uint8_t id() const noexcept { return m_id; }

  void configure_gsi_raw(std::uint32_t gsi, std::uint64_t entry) const noexcept {
    configure_gsi(gsi, RedirectionEntryLow{static_cast<std::uint32_t>(entry)},
                  RedirectionEntryHigh{static_cast<std::uint32_t>(entry >> 32)});
  }

  [[nodiscard]] std::uint64_t exchange_remapped(std::uint32_t gsi,
                                                std::uint64_t handle) const noexcept {
    std::uint32_t pin = gsi - m_gsi_base;
    utils::IrqSaveGuard guard{m_lock};
    return std::exchange(m_remapped[pin], handle);
  }

  [[nodiscard]] constexpr std::uint32_t get_gsi_base() const noexcept { return m_gsi_base; }
  [[nodiscard]] constexpr std::uint32_t get_max_entries() const noexcept { return m_max_entries; }
  [[nodiscard]] constexpr bool handles_gsi(std::uint32_t gsi) const noexcept {
    return gsi >= m_gsi_base && gsi < (m_gsi_base + m_max_entries);
  }

  [[nodiscard]] constexpr std::uint8_t version() const noexcept { return m_version; }

  [[nodiscard]] std::uint64_t get_cached_state(std::uint32_t gsi) const noexcept {
    std::uint32_t pin = gsi - m_gsi_base;
    return m_shadow_table[pin].load(std::memory_order_acquire);
  }

  void configure_gsi(std::uint32_t gsi, RedirectionEntryLow low,
                     RedirectionEntryHigh high) const noexcept;
  [[nodiscard]] std::uint64_t configure_gsi_and_exchange_remapped(
      std::uint32_t gsi, RedirectionEntryLow low, RedirectionEntryHigh high,
      std::uint64_t handle) const noexcept;
  [[nodiscard]] std::uint64_t configure_gsi_raw_and_exchange_remapped(
      std::uint32_t gsi, std::uint64_t entry, std::uint64_t handle) noexcept {
    return configure_gsi_and_exchange_remapped(
        gsi, RedirectionEntryLow{static_cast<std::uint32_t>(entry)},
        RedirectionEntryHigh{static_cast<std::uint32_t>(entry >> 32)}, handle);
  }

  void set_mask(std::uint32_t gsi, bool mask) const noexcept;
  void send_eoi(std::uint8_t delivered, std::uint8_t entry_vector) const noexcept;
};

struct InterruptOverride {
  std::uint32_t gsi;
  std::uint16_t flags;
  bool active;
};

class IoApicManager {
  klib::Vector<IoApicController> m_controllers{};
  std::array<InterruptOverride, IoApicConfig::max_isa_overrides> m_overrides{};

  [[nodiscard]] std::uint32_t resolve_isa_to_gsi(std::uint8_t isa_irq) const noexcept;
  [[nodiscard]] std::pair<PinPolarity, TriggerMode> resolve_acpi_flags(
      std::uint8_t isa_irq) const noexcept;
  [[nodiscard]] IoApicController* find_controller(std::uint32_t gsi) noexcept;

 public:
  constexpr IoApicManager() noexcept = default;

  void initialize() noexcept;

  [[nodiscard]] std::expected<void, Error> register_controller(memory::VirtualAddress mmio_base,
                                                               std::uint32_t gsi_base,
                                                               std::uint8_t id) noexcept;
  [[nodiscard]] std::expected<void, Error> register_isa_override(std::uint8_t isa_irq,
                                                                 std::uint32_t mapped_gsi,
                                                                 std::uint16_t acpi_flags) noexcept;

  [[nodiscard]] std::expected<void, Error> route_isa_irq(std::uint8_t isa_irq, std::uint8_t vector,
                                                         std::uint32_t apic_id,
                                                         bool masked = false) noexcept;
  [[nodiscard]] std::expected<void, Error> route_direct_gsi(
      std::uint32_t gsi, std::uint8_t vector, std::uint32_t apic_id,
      PinPolarity polarity = PinPolarity::High, TriggerMode trigger = TriggerMode::Edge,
      bool masked = false) noexcept;

  [[nodiscard]] std::expected<void, Error> mask_gsi(std::uint32_t gsi) noexcept;
  [[nodiscard]] std::expected<void, Error> unmask_gsi(std::uint32_t gsi) noexcept;

  [[nodiscard]] bool supports_directed_eoi() const noexcept {
    if (m_controllers.empty()) {
      return false;
    }

    for (const auto& controller : m_controllers) {
      if (controller.version() < 0x20) {
        return false;
      }
    }

    return true;
  }
};

extern IoApicManager io_apic_manager;
}  // namespace kernel::hw::apic

export namespace kernel::hw::apic {
class IoApicController;
}

export namespace kernel::hw::interrupts {
enum class InterruptStatus : std::uint8_t {
  Handled,
  Unhandled,
  YieldRequested,
  ScheduleDPC,  // ISR requests Bottom-Half deferral
};

using Callback = InterruptStatus (*)(const Event&, void* ctx);
using DpcCallback = sched::Dpc::Callback;
using UserFaultHandler = void (*)(const Event& event) noexcept;

class InterruptRegistration {
  friend class InterruptManager;

  // nothing to queue for a handler that does not defer anything.
  [[nodiscard]] constexpr sched::Dpc* deferred_call() noexcept {
    return m_dpc.has_callback() ? &m_dpc : nullptr;
  }

  Callback m_callback{nullptr};
  void* m_ctx{nullptr};
  sched::Dpc m_dpc;

  utils::rcu::Ptr<InterruptRegistration> m_next{};
  bool m_registered{false};  // To catch a registration made twice.

 public:
  constexpr InterruptRegistration(Callback cb, void* ctx, DpcCallback dpc = nullptr) noexcept
      : m_callback(cb), m_ctx(ctx), m_dpc(dpc, ctx) {}

  InterruptRegistration(const InterruptRegistration&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be copied");
  InterruptRegistration& operator=(const InterruptRegistration&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be copied");
  InterruptRegistration(InterruptRegistration&&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be moved");
  InterruptRegistration& operator=(InterruptRegistration&&) =
      delete ("InterruptRegistration is referenced by RCU pointers and cannot be moved");
};

class InterruptManager {
  struct VectorSlot {
    utils::rcu::Ptr<InterruptRegistration> handlers;  // The newest first.
    // Encodes is_level_triggered (bit 8), ioapic_vector (bits 7:0), and higher-half
    // IoApicController* (bits 63:10, shifted from bits 56:3) atomically in one word.
    std::atomic<std::uint64_t> eoi_packed;

    constexpr VectorSlot() noexcept : handlers(nullptr), eoi_packed(0) {}
  };

  // The same on every CPU. The slots of the dynamic range go unused.
  static inline std::array<VectorSlot, IDT_SIZE> s_slots{};
  static inline std::atomic<UserFaultHandler> s_user_fault_handler{nullptr};

  static void handle_exception(const Event& event) noexcept;
  static void handle_nmi(const Event& event) noexcept;

 public:
  static constexpr std::uint8_t FIRST_DYNAMIC_VECTOR = DynamicVectors::FIRST;
  static constexpr std::uint8_t LAST_DYNAMIC_VECTOR = DynamicVectors::LAST;

  static constexpr std::uint32_t MAX_VECTOR_BLOCK = 32;

  [[nodiscard]] static constexpr bool is_dynamic_vector(std::uint8_t vector) noexcept {
    return vector >= FIRST_DYNAMIC_VECTOR && vector <= LAST_DYNAMIC_VECTOR;
  }

  // Requires: `cpu < smp::possible_cpus()`, and the CPU has its per-CPU area.
  [[nodiscard]] static std::optional<std::uint8_t> allocate_vectors(
      std::uint32_t cpu, std::uint32_t count = 1) noexcept;

  // Requires: nothing is registered on any of them anymore.
  static void free_vectors(std::uint32_t cpu, std::uint8_t first, std::uint32_t count = 1) noexcept;

  // Requires: the vectors are the caller's, from allocate_vectors(), with no handler; reg is not
  // registered anywhere.
  static void register_handler(std::uint32_t cpu, std::uint8_t first, std::uint32_t count,
                               InterruptRegistration* reg) noexcept;

  // Requires: the calling thread can sleep.
  static void unregister_handler(std::uint32_t cpu, std::uint8_t first, std::uint32_t count,
                                 InterruptRegistration* reg) noexcept;

  static void set_eoi_strategy(std::uint8_t vector, bool is_lvl,
                               apic::IoApicController* controller = nullptr) noexcept {
    set_eoi_strategy(vector, is_lvl, controller, vector);
  }

  static void set_eoi_strategy(std::uint8_t vector, bool is_lvl, apic::IoApicController* controller,
                               std::uint8_t ioapic_vector) noexcept;

  // Requires: reg is not registered on any vector, and vector is not a dynamic one.
  static void register_handler(std::uint8_t vector, InterruptRegistration* reg) noexcept;

  // Requires: the calling thread can sleep, and reg is registered on vector.
  static void unregister_handler(std::uint8_t vector, InterruptRegistration* reg) noexcept;

  static void route_event(const Event& event) noexcept;
  static void set_user_fault_handler(UserFaultHandler handler) noexcept {
    s_user_fault_handler.store(handler, std::memory_order_release);
  }
};
}  // namespace kernel::hw::interrupts

export namespace kernel::hw::iommu {
enum class Kind : std::uint8_t {
  None,
  IntelVtd,
  AmdVi,
};

inline constexpr std::uint32_t PAGE_SIZE_4K = 1u << 0;
inline constexpr std::uint32_t PAGE_SIZE_2M = 1u << 1;
inline constexpr std::uint32_t PAGE_SIZE_1G = 1u << 2;

struct Source {
  std::uint16_t segment{0};
  std::uint16_t requester_id{0};

  [[nodiscard]] friend constexpr bool operator==(Source, Source) noexcept = default;
};

struct Status {
  Kind kind{Kind::None};
  std::uint32_t units{0};     // Hardware IOMMUs.
  bool dma_remapping{false};  // DMA is translated, and denied without a domain.
  bool interrupt_remapping{false};
  bool x2apic_destinations{false};  // Remapped interrupts may name 32-bit APIC IDs.
  bool fault_interrupts{false};     // Faults raise an interrupt, rather than waiting for a look.
  std::uint32_t msi_entries{0};
  std::uint64_t iova_limit{0};   // One past the highest IOVA a second-stage domain can map.
  bool device_iotlb{false};      // Functions may cache translations (AttachOptions::device_iotlb).
  std::uint32_t pasid_limit{0};  // One past the highest PASID an attach may name; 0 for none.
  bool nested{false};            // AttachOptions::nested works.
  bool first_stage{false};       // create_domain(true) works.
  bool passthrough{false};       // create_passthrough_domain() works.
  std::uint32_t page_sizes{0};   // Bitmask of PAGE_SIZE_4K / 2M / 1G supported by hardware.
};

// The requests a function makes without a PASID.
using ::erebus::abi::NO_PASID;

// How a function is attached to a domain.
using ::erebus::abi::AttachOptions;

// Requires: the VMM, the heap and PCI enumeration work; no device has been given
// DMA or an interrupt yet. Called once, by the BSP.
void initialize() noexcept;

[[nodiscard]] Status status() noexcept;
[[nodiscard]] bool is_covered(Source source) noexcept;

struct Interrupt {
  std::uint32_t destination;  // APIC ID of the CPU, physical destination mode.
  std::uint8_t vector;
  bool level_triggered{false};
  bool active_low{false};
};

struct Remapped {
  std::uint32_t unit{0};
  std::uint32_t index{0};
  std::uint32_t count{1};
};

struct IoApicRoute {
  Remapped handle;
  std::uint64_t redirection_entry;
};

struct MsiRoute {
  Remapped handle;
  std::uint64_t address;
  std::uint32_t data;
};

[[nodiscard]] std::expected<IoApicRoute, Error> remap_ioapic(std::uint8_t ioapic_id,
                                                             const Interrupt& interrupt) noexcept;
[[nodiscard]] std::expected<MsiRoute, Error> remap_msi(Source source, const Interrupt& interrupt,
                                                       std::uint32_t count = 1) noexcept;
[[nodiscard]] std::expected<void, Error> retarget(Remapped handle,
                                                  const Interrupt& interrupt) noexcept;

void release(Remapped handle) noexcept;

class Domain;

// A first-stage domain's tables are in the CPU's own format, and its IOVAs stay below 2^47. On
// AMD-Vi only those serve PASIDs.
[[nodiscard]] std::expected<Domain*, Error> create_domain(bool first_stage = false) noexcept;

// A hardware pass-through (identity bypass) domain for trusted devices.
[[nodiscard]] std::expected<Domain*, Error> create_passthrough_domain() noexcept;

// One past the highest IOVA the domain can map.
[[nodiscard]] std::uint64_t iova_limit(const Domain& domain) noexcept;

void destroy_domain(Domain* domain) noexcept;
void detach_all(Domain& domain) noexcept;

[[nodiscard]] std::expected<void, Error> attach(Domain& domain, Source source,
                                                const AttachOptions& options = {}) noexcept;
[[nodiscard]] std::expected<void, Error> detach(Domain& domain, Source source,
                                                std::uint32_t pasid = NO_PASID) noexcept;

// Every cached translation of the domain, gone when it returns.
void flush(Domain& domain) noexcept;

// Page-selective invalidation for [iova, iova + bytes).
void flush(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept;

[[nodiscard]] std::expected<void, Error> map(Domain& domain, std::uint64_t iova,
                                             memory::PhysicalAddress phys, std::size_t bytes,
                                             memory::vmm::IoAccess access) noexcept;

void unmap(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept;

[[nodiscard]] std::optional<memory::PhysicalAddress> translate(const Domain& domain,
                                                               std::uint64_t iova) noexcept;

struct Fault {
  Source source;
  std::uint64_t address;  // The IOVA, or the interrupt's index.
  bool write;
  std::uint16_t reason;  // The hardware's own code.
};

// Called from interrupt context when a fault is recorded; must not sleep.
using FaultCallback = void (*)(const Fault& fault) noexcept;
void set_fault_handler(FaultCallback callback) noexcept;

[[nodiscard]] std::uint64_t fault_count() noexcept;
[[nodiscard]] std::uint64_t fault_interrupts() noexcept;
[[nodiscard]] std::optional<Fault> last_fault() noexcept;
}  // namespace kernel::hw::iommu
