module;

#include <macros/bitfield.hpp>

export module erebus.svc.pci;

export import erebus.api;
export import erebus.base;
export import erebus.containers;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::pci {
// Lazy, thread-safe, cached client for resolving PCI INTx pins via the "acpi" service's _PRT.
// Never blocks on ServiceRegistry during PCI startup (uses non-blocking lookup on demand).
class AcpiIrqRouter {
 public:
  AcpiIrqRouter() noexcept = default;
  ~AcpiIrqRouter() noexcept;

  AcpiIrqRouter(const AcpiIrqRouter&) = delete;
  AcpiIrqRouter& operator=(const AcpiIrqRouter&) = delete;

  // Resolves a root-bus PCI INTx pin (pin_1based: 1 = INTA# .. 4 = INTD#) to an IOAPIC GSI + flags.
  [[nodiscard]] sys::Result<rt::acpi::RouteIrqReply> route(std::uint16_t segment,
                                                           std::uint8_t root_bus,
                                                           std::uint8_t root_device,
                                                           std::uint8_t pin_1based) noexcept;

 private:
  struct CachedRoute : ulib::AvlNode {
    std::uint64_t key{0};
    rt::acpi::RouteIrqReply reply{};
  };

  struct RouteTraits {
    [[nodiscard]] static bool less(const CachedRoute& a, const CachedRoute& b) noexcept {
      return a.key < b.key;
    }
  };

  using RouteTree = ulib::AvlTree<CachedRoute, RouteTraits>;

  [[nodiscard]] static constexpr std::uint64_t make_key(std::uint16_t segment, std::uint8_t bus,
                                                        std::uint8_t device,
                                                        std::uint8_t pin0) noexcept {
    return (std::uint64_t{segment} << 16) | (std::uint64_t{bus} << 8) |
           (std::uint64_t{device} << 2) | pin0;
  }

  [[nodiscard]] CachedRoute* find_route_locked(std::uint64_t key) noexcept;
  [[nodiscard]] sys::Result<sys::CapId> ensure_endpoint() noexcept;

  rt::Mutex m_lock{};
  sys::CapId m_acpi_ep{sys::NULL_CAP};
  RouteTree m_cache{};
};
}  // namespace user::pci

export namespace user::pci {
inline constexpr std::size_t CONFIG_SPACE_BYTES = erebus::pci::CONFIG_SPACE_BYTES;
inline constexpr std::uint16_t INVALID_VENDOR_ID = erebus::pci::INVALID_VENDOR_ID;

struct Bdf {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};
  std::uint8_t function{0};

  [[nodiscard]] constexpr std::uint64_t packed() const noexcept {
    return sys::dev::pci_function(segment, bus, device, function);
  }

  [[nodiscard]] constexpr std::uint8_t ari_function() const noexcept {
    return static_cast<std::uint8_t>((device << 3) | (function & 0x7));
  }

  [[nodiscard]] static constexpr Bdf from_ari(std::uint16_t seg, std::uint8_t bus,
                                              std::uint8_t function) noexcept {
    return {
        .segment = seg,
        .bus = bus,
        .device = static_cast<std::uint8_t>(function >> 3),
        .function = static_cast<std::uint8_t>(function & 0x7),
    };
  }

  [[nodiscard]] friend constexpr auto operator<=>(const Bdf& a, const Bdf& b) noexcept {
    return a.packed() <=> b.packed();
  }

  [[nodiscard]] friend constexpr bool operator==(const Bdf&, const Bdf&) noexcept = default;
};

namespace reg {
inline constexpr std::uint16_t VENDOR_ID = erebus::pci::REG_VENDOR_ID;
inline constexpr std::uint16_t DEVICE_ID = erebus::pci::REG_DEVICE_ID;
inline constexpr std::uint16_t COMMAND = erebus::pci::REG_COMMAND;
inline constexpr std::uint16_t STATUS = erebus::pci::REG_STATUS;
inline constexpr std::uint16_t REVISION_ID = erebus::pci::REG_REVISION_ID;
inline constexpr std::uint16_t PROG_IF = erebus::pci::REG_PROG_IF;
inline constexpr std::uint16_t SUBCLASS = erebus::pci::REG_SUBCLASS;
inline constexpr std::uint16_t CLASS_CODE = erebus::pci::REG_CLASS_CODE;
inline constexpr std::uint16_t CACHE_LINE_SIZE = erebus::pci::REG_CACHE_LINE_SIZE;
inline constexpr std::uint16_t HEADER_TYPE = erebus::pci::REG_HEADER_TYPE;
inline constexpr std::uint16_t BAR0 = erebus::pci::REG_BAR0;
inline constexpr std::uint16_t BAR1 = erebus::pci::REG_BAR1;
inline constexpr std::uint16_t BAR2 = erebus::pci::REG_BAR2;
inline constexpr std::uint16_t BAR3 = erebus::pci::REG_BAR3;
inline constexpr std::uint16_t BAR4 = erebus::pci::REG_BAR4;
inline constexpr std::uint16_t BAR5 = erebus::pci::REG_BAR5;

// Type 0 (Endpoint)
inline constexpr std::uint16_t SUBSYSTEM_VENDOR_ID = erebus::pci::REG_SUBSYSTEM_VENDOR_ID;
inline constexpr std::uint16_t SUBSYSTEM_ID = erebus::pci::REG_SUBSYSTEM_ID;
inline constexpr std::uint16_t CAP_PTR = erebus::pci::REG_CAP_PTR;
inline constexpr std::uint16_t INTERRUPT_LINE = erebus::pci::REG_INTERRUPT_LINE;
inline constexpr std::uint16_t INTERRUPT_PIN = erebus::pci::REG_INTERRUPT_PIN;

// Type 1 (PCI-to-PCI Bridge)
inline constexpr std::uint16_t PRIMARY_BUS = erebus::pci::REG_PRIMARY_BUS;
inline constexpr std::uint16_t SECONDARY_BUS = erebus::pci::REG_SECONDARY_BUS;
inline constexpr std::uint16_t SUBORDINATE_BUS = erebus::pci::REG_SUBORDINATE_BUS;

// Type 2 (PCI-to-CARD Bridge)
inline constexpr std::uint16_t CARDBUS_CAP_PTR = erebus::pci::REG_CARDBUS_CAP_PTR;

// PCIe Extended Capability header start
inline constexpr std::uint16_t EXT_CAP_START = erebus::pci::EXT_CAP_START;
inline constexpr std::uint16_t EXT_CAP_ARI = erebus::pci::EXT_CAP_ARI;
}  // namespace reg

class CommandReg {
  std::uint16_t m_data{0};

 public:
  constexpr explicit CommandReg(std::uint16_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint16_t raw() const noexcept { return m_data; }

  BF_BIT_RW(io_space, 0)
  BF_BIT_RW(memory_space, 1)
  BF_BIT_RW(bus_master, 2)
  BF_BIT_RW(special_cycle, 3)
  BF_BIT_RW(memory_write_invalidate_enable, 4)
  BF_BIT_RW(vga_paletter_snoop, 5)
  BF_BIT_RW(parity_error_response, 6)
  BF_BIT_RW(serr_enable, 8)
  BF_BIT_RW(fast_b2b_enable, 9)
  BF_BIT_RW(interrupt_disable, 10)
};

class StatusReg {
  std::uint16_t m_data{0};

 public:
  constexpr explicit StatusReg(std::uint16_t data = 0) noexcept : m_data{data} {}
  [[nodiscard]] constexpr std::uint16_t raw() const noexcept { return m_data; }

  BF_BIT_RW(interrupt_status, 3)
  BF_BIT_RW(capabilities_list, 4)
  BF_BIT_RW(mhz_66_capable, 5)
  BF_BIT_RW(fast_b2b_capable, 7)
  BF_BIT_RW(master_data_parity_error, 8)
  BF_RW(std::uint8_t, devsel_timing, 9, 2)
  BF_BIT_RW(signaled_target_abort, 11)
  BF_BIT_RW(received_target_abort, 12)
  BF_BIT_RW(received_master_abort, 13)
  BF_BIT_RW(signaled_system_error, 14)
  BF_BIT_RW(detected_parity_error, 15)
};

enum class HeaderKind : std::uint8_t {
  Endpoint = 0x00,
  PciBridge = 0x01,
  CardBusBridge = 0x02,
};

[[nodiscard]] constexpr HeaderKind header_kind(std::uint8_t raw_header_type) noexcept {
  return static_cast<HeaderKind>(raw_header_type & 0x7F);
}

[[nodiscard]] constexpr bool is_multifunction(std::uint8_t raw_header_type) noexcept {
  return (raw_header_type & 0x80) != 0;
}

[[nodiscard]] constexpr std::string_view class_name(std::uint8_t base_class) noexcept {
  switch (base_class) {
    case 0x01:
      return "Mass Storage";
    case 0x02:
      return "Network";
    case 0x03:
      return "Display";
    case 0x04:
      return "Multimedia";
    case 0x05:
      return "Memory";
    case 0x06:
      return "Bridge";
    case 0x07:
      return "Simple Comm";
    case 0x08:
      return "Base System";
    case 0x09:
      return "Input";
    case 0x0C:
      return "Serial Bus";
    case 0x0D:
      return "Wireless";
    case 0x10:
      return "Encryption";
    case 0x12:
      return "Processing Accel";
    default:
      return "Other";
  }
}
}  // namespace user::pci

export namespace user::pci {
template <typename T>
concept ConfigWord = std::same_as<T, std::uint8_t> || std::same_as<T, std::uint16_t> ||
                     std::same_as<T, std::uint32_t>;

class EcamSpace {
 public:
  struct MappedWindow {
    std::uint16_t segment{0};
    std::uint8_t start_bus{0};
    std::uint8_t end_bus{0};
    std::uint64_t offset{0};  // Byte offset inside the segment's [start_bus...end_bus] window.
    std::uint64_t bytes{0};

    std::byte* base{nullptr};
  };

 private:
  ulib::Vector<MappedWindow> m_windows{};
  // Serializes read-modify-write config sequences across concurrent worker threads.
  mutable rt::SpinLock m_rmw_lock{};

  void unmap_all() noexcept;

 public:
  EcamSpace() noexcept = default;
  EcamSpace(const EcamSpace&) = delete;
  EcamSpace& operator=(const EcamSpace&) = delete;
  EcamSpace(EcamSpace&& other) noexcept;
  EcamSpace& operator=(EcamSpace&& other) noexcept;
  ~EcamSpace() noexcept;

  [[nodiscard]] static sys::Result<EcamSpace> map_all(
      std::span<const sys::BootInfo::PciConfig> configs) noexcept;

  [[nodiscard]] std::span<const MappedWindow> windows() const noexcept { return m_windows.view(); }

  // Returns the 4 KiB ECAM base pointer for `bdf`, or nullptr if unmapped / kernel-reserved.
  [[nodiscard]] volatile std::byte* function_base(Bdf bdf) const noexcept;

  [[nodiscard]] bool has_function(Bdf bdf) const noexcept { return function_base(bdf) != nullptr; }

  template <ConfigWord T>
  [[nodiscard]] sys::Result<T> read(Bdf bdf, std::uint16_t reg_offset) const noexcept {
    if (!ulib::maths::is_aligned(reg_offset, sizeof(T)) ||
        reg_offset > CONFIG_SPACE_BYTES - sizeof(T)) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    volatile std::byte* base = function_base(bdf);
    if (base == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    return *reinterpret_cast<const volatile T*>(base + reg_offset);
  }

  template <ConfigWord T>
  [[nodiscard]] sys::Result<void> write(Bdf bdf, std::uint16_t reg_offset, T value) const noexcept {
    if (!ulib::maths::is_aligned(reg_offset, sizeof(T)) ||
        reg_offset > CONFIG_SPACE_BYTES - sizeof(T)) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    volatile std::byte* base = function_base(bdf);
    if (base == nullptr) [[unlikely]] {
      return std::unexpected(sys::Error::NotFound);
    }

    *reinterpret_cast<volatile T*>(base + reg_offset) = value;
    return {};
  }

  template <ConfigWord T, typename Fn>
  [[nodiscard]] sys::Result<void> modify(Bdf bdf, std::uint16_t reg_offset,
                                         Fn&& fn) const noexcept {
    rt::LockGuard guard{m_rmw_lock};
    auto cur = read<T>(bdf, reg_offset);
    if (!cur) [[unlikely]] {
      return std::unexpected(cur.error());
    }

    return write<T>(bdf, reg_offset, static_cast<T>(fn(*cur)));
  }
};
}  // namespace user::pci

export namespace user::pci {
namespace cap_id {
inline constexpr std::uint8_t PM = 0x01;
inline constexpr std::uint8_t MSI = 0x05;
inline constexpr std::uint8_t VENDOR = 0x09;
inline constexpr std::uint8_t PCIE = 0x10;
inline constexpr std::uint8_t MSIX = 0x11;
}  // namespace cap_id

namespace ext_cap_id {
inline constexpr std::uint16_t AER = 0x0001;
inline constexpr std::uint16_t ACS = 0x000D;
inline constexpr std::uint16_t ARI = 0x000E;
inline constexpr std::uint16_t ATS = 0x000F;
inline constexpr std::uint16_t SRIOV = 0x0010;
inline constexpr std::uint16_t PRI = 0x0013;
inline constexpr std::uint16_t PASID = 0x001B;
}  // namespace ext_cap_id

struct PmCap {
  std::uint8_t offset{0};
  std::uint8_t version{0};
  bool d1_supported{false};
  bool d2_supported{false};
  std::uint8_t pme_support{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct MsiCap {
  std::uint8_t offset{0};
  bool is_64bit{false};
  bool per_vector_masking{false};
  std::uint8_t max_vectors{0};  // 1..32

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct MsixCap {
  std::uint8_t offset{0};
  std::uint16_t table_size{0};  // 1..2048
  std::uint8_t table_bir{0};    // 0..5
  std::uint8_t pba_bir{0};      // 0..5
  std::uint32_t table_offset{0};
  std::uint32_t pba_offset{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
  [[nodiscard]] constexpr std::uint32_t table_bytes() const noexcept {
    return std::uint32_t{table_size} * 16;
  }

  [[nodiscard]] constexpr std::uint32_t pba_bytes() const noexcept {
    return ((std::uint32_t{table_size} + 63) / 64) * 8u;
  }
};

struct PcieCap {
  std::uint8_t offset{0};
  std::uint8_t version{0};
  std::uint8_t port_type{0};
  bool flr_capable{false};
  bool ari_forwarding_supported{false};
  std::uint16_t max_payload_bytes{128};
  std::uint8_t max_link_speed{0};  // Gen 1..6
  std::uint8_t max_link_width{0};  // x1..x32

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct VendorCap {
  std::uint8_t offset{0};
  std::uint8_t length{0};
};

struct AerCap {
  std::uint16_t offset{0};
  std::uint8_t version{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct AcsCap {
  std::uint16_t offset{0};
  std::uint16_t capability{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct AriCap {
  std::uint16_t offset{0};
  std::uint8_t next_function{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct AtsCap {
  std::uint16_t offset{0};
  std::uint8_t queue_depth{0};  // Raw 5-bit field (0 means 32, matching AttachOptions).
  bool page_aligned_request{false};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct SriovCap {
  std::uint16_t offset{0};
  std::uint16_t initial_vfs{0};
  std::uint16_t total_vfs{0};
  std::uint16_t vf_offset{0};
  std::uint16_t vf_stride{0};
  std::uint16_t vf_device_id{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct PriCap {
  std::uint16_t offset{0};
  std::uint32_t max_requests{0};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct PasidCap {
  std::uint16_t offset{0};
  std::uint8_t max_pasid_width{0};  // 1..20 (supports 2^width PASIDs)
  bool exec_permission{false};
  bool privileged_mode{false};

  [[nodiscard]] constexpr bool present() const noexcept { return offset != 0; }
};

struct DeviceCapabilities {
  PmCap pm{};
  MsiCap msi{};
  MsixCap msix{};
  PcieCap pcie{};
  AerCap aer{};
  AcsCap acs{};
  AriCap ari{};
  AtsCap ats{};
  SriovCap sriov{};
  PriCap pri{};
  PasidCap pasid{};
  ulib::Vector<VendorCap> vendor_caps{};

  [[nodiscard]] static sys::Result<DeviceCapabilities> parse(const EcamSpace& ecam, Bdf bdf,
                                                             std::uint8_t cap_ptr) noexcept;
};
}  // namespace user::pci

export namespace user::pci {
inline constexpr std::size_t MAX_BARS = 6;

struct BarInfo {
  std::uint64_t base{0};
  std::uint64_t size{0};
  bool present{false};
  bool is_io{false};
  bool is_64bit{false};
  bool prefetchable{false};

  // True if this BAR contains either the device's MSI-X vector table or PBA.
  [[nodiscard]] constexpr bool contains_msix(std::uint8_t bar_index,
                                             const MsixCap& msix) const noexcept {
    if (!present || is_io || !msix.present()) {
      return false;
    }

    return msix.table_bir == bar_index || msix.pba_bir == bar_index;
  }
};

struct BarSet {
  std::array<BarInfo, MAX_BARS> bars{};

  // Safely probes all implemented BARs for Type 0 (6 BARs) or Type 1 (2 BARs) devices while
  // temporarily disabling MemSpace/IoSpace decode and restoring PCI_COMMAND unconditionally.
  // Host bridges (0x06.0x00) and CardBus bridges are skipped safely.
  [[nodiscard]] static sys::Result<BarSet> probe(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                                 std::uint8_t class_code,
                                                 std::uint8_t subclass) noexcept;
};
}  // namespace user::pci

export namespace user::pci {
struct GrantedBar {
  sys::CapId mmio{sys::NULL_CAP};  // Derived cap ready to grant/reply to the driver.
  std::uint64_t offset{0};         // Byte offset of the requested range inside the mapped page.
  std::uint64_t size{0};           // Accessible byte length of the granted range.
  bool write_combining{false};
};

// Tracks root BAR MmioRegion caps owned by pci.elf for a single claimed device so all derived
// driver BAR caps can be revoked atomically on release or crash.
class DeviceBarRegions {
  std::array<sys::CapId, MAX_BARS> m_roots{};
  std::array<std::optional<sys::CacheMode>, MAX_BARS> m_cache_modes{};

 public:
  struct PhysRange {
    std::uint64_t start{0};
    std::uint64_t end{0};
  };

  DeviceBarRegions() noexcept = default;
  DeviceBarRegions(const DeviceBarRegions&) = delete;
  DeviceBarRegions& operator=(const DeviceBarRegions&) = delete;
  DeviceBarRegions(DeviceBarRegions&& other) noexcept;
  DeviceBarRegions& operator=(DeviceBarRegions&& other) noexcept;
  ~DeviceBarRegions() noexcept;

  // Computes the page-aligned physical address range [start, end) covered by a BAR request.
  [[nodiscard]] static sys::Result<PhysRange> requested_phys_pages(
      const BarSet& bars, std::uint8_t bar_index, std::uint64_t sub_offset = 0,
      std::uint64_t sub_length = 0) noexcept;

  // Creates/derives a scoped MMIO capability for BAR `bar_index` (or sub-range [sub_offset,
  // sub_offset + sub_length) when sub_length != 0). Rejects ranges overlapping MSI-X table/PBA
  // pages with SecurityViolation so drivers cannot forge MSI-X interrupt targets.
  [[nodiscard]] sys::Result<GrantedBar> acquire(sys::CapId device_memory, const BarSet& bars,
                                                const MsixCap& msix, std::uint8_t bar_index,
                                                std::uint64_t sub_offset = 0,
                                                std::uint64_t sub_length = 0,
                                                bool want_wc = false) noexcept;

  // Revokes every derived BAR capability and removes all root BAR caps.
  void revoke_all() noexcept;
};
}  // namespace user::pci

export namespace user::pci {
struct DomainRequest {
  bool first_stage{false};
  bool enable_ats{false};
  std::uint32_t pasid{sys::dev::NO_PASID};
  bool pasid_exec{false};
  bool pasid_priv{false};
  bool nested{false};
  std::uint64_t first_stage_root{0};
  std::uint8_t gcr3_levels{0};
  bool untagged_first_stage{false};
};

// Manages IOMMU domains, PCIe ATS, and PASID state for a single claimed PCI function.
class DeviceIommu {
  struct Attachment {
    sys::CapId domain{sys::NULL_CAP};  // Root cap held by pci.elf for revocation on teardown.
    std::uint32_t pasid{sys::dev::NO_PASID};
  };

  ulib::Vector<Attachment> m_attachments{};
  bool m_ats_enabled{false};
  bool m_pasid_enabled{false};
  bool m_pasid_exec{false};
  bool m_pasid_priv{false};

  void drop_caps_only() noexcept;

 public:
  DeviceIommu() noexcept = default;
  DeviceIommu(const DeviceIommu&) = delete;
  DeviceIommu& operator=(const DeviceIommu&) = delete;
  DeviceIommu(DeviceIommu&& other) noexcept;
  DeviceIommu& operator=(DeviceIommu&& other) noexcept;
  ~DeviceIommu() noexcept;

  [[nodiscard]] bool has_attachments() const noexcept { return !m_attachments.empty(); }

  // Creates a DmaDomain, enables ATS/PASID in config space if requested, attaches `bdf`, and
  // returns a minted capability (ReadWrite | Manage) for the driver to map/unmap/flush DMA.
  [[nodiscard]] sys::Result<sys::CapId> attach(const EcamSpace& ecam, sys::CapId iommu_cap, Bdf bdf,
                                               const DeviceCapabilities& caps,
                                               const DomainRequest& req) noexcept;

  // Re-enables ATS/PASID config space state after a device reset (FLR / D3hot->D0).
  void resync_after_reset(const EcamSpace& ecam, Bdf bdf,
                          const DeviceCapabilities& caps) const noexcept;

  // Revokes driver caps, disables ATS/PASID in config space, and detaches/removes all domains.
  void detach_all(const EcamSpace& ecam, sys::CapId iommu_cap, Bdf bdf,
                  const DeviceCapabilities& caps) noexcept;
};
}  // namespace user::pci

export namespace user::pci {
enum class IrqMode : std::uint8_t {
  None = 0,
  Msix = 1,
  Msi = 2,
  Gsi = 3,
};

// Manages interrupt allocation, hardware vector programming, masking, live CPU migration, and
// atomic revocation for a single claimed PCI function.
class DeviceIrq {
  struct VectorEntry {
    std::uint16_t index{0};  // MSI-X table slot (or 0 for MSI / GSI).
    sys::CapId root_irq{sys::NULL_CAP};
    bool masked{false};
  };

  IrqMode m_mode{IrqMode::None};
  ulib::Vector<VectorEntry> m_vectors{};
  std::uint32_t m_msi_count{0};
  std::uint32_t m_msi_mask{0};

  // MSI-X table mapping held privately inside pci.elf (never exposed writable to drivers).
  sys::CapId m_msix_mmio{sys::NULL_CAP};
  void* m_msix_map_base{nullptr};
  volatile std::byte* m_msix_table{nullptr};
  std::uint16_t m_msix_table_size{0};

  void cleanup_msix_mapping() noexcept;
  [[nodiscard]] sys::Result<void> init_msix_table(const EcamSpace& ecam, Bdf bdf,
                                                  sys::CapId device_memory, const BarSet& bars,
                                                  const MsixCap& msix) noexcept;
  void write_msix_entry(std::uint16_t index, std::uint64_t addr, std::uint32_t data,
                        bool masked) const noexcept;
  void write_msix_mask(std::uint16_t index, bool masked) const noexcept;

  [[nodiscard]] static sys::Result<void> program_msi_config(const EcamSpace& ecam, Bdf bdf,
                                                            const MsiCap& msi, std::uint64_t addr,
                                                            std::uint32_t data,
                                                            std::uint8_t mme_log2,
                                                            std::uint32_t mask_bits) noexcept;

  [[nodiscard]] VectorEntry* find_vector(std::uint16_t index) noexcept;

 public:
  DeviceIrq() noexcept = default;
  DeviceIrq(const DeviceIrq&) = delete;
  DeviceIrq& operator=(const DeviceIrq&) = delete;
  DeviceIrq(DeviceIrq&& other) noexcept;
  DeviceIrq& operator=(DeviceIrq&& other) noexcept;
  ~DeviceIrq() noexcept;

  [[nodiscard]] IrqMode mode() const noexcept { return m_mode; }

  // Allocates and programs MSI-X vector `vector_index` on `target_cpu`.
  // Returns a revocable Irq capability (Read | Manage) for the driver to bind & ack.
  [[nodiscard]] sys::Result<sys::CapId> alloc_msix(const EcamSpace& ecam, Bdf bdf,
                                                   sys::CapId irq_control, sys::CapId device_memory,
                                                   const BarSet& bars,
                                                   const DeviceCapabilities& caps,
                                                   std::uint16_t vector_index,
                                                   std::uint32_t target_cpu = 0) noexcept;

  // Allocates and programs MSI on `target_cpu` (`count` must be a power of 2 <= msi.max_vectors).
  [[nodiscard]] sys::Result<sys::CapId> alloc_msi(const EcamSpace& ecam, Bdf bdf,
                                                  sys::CapId irq_control,
                                                  const DeviceCapabilities& caps,
                                                  std::uint32_t target_cpu = 0,
                                                  std::uint32_t count = 1) noexcept;

  // Allocates a legacy INTx / IOAPIC GSI interrupt handler.
  [[nodiscard]] sys::Result<sys::CapId> alloc_gsi(
      const EcamSpace& ecam, Bdf bdf, sys::CapId irq_control, const DeviceCapabilities& caps,
      std::uint32_t gsi, std::uint32_t target_cpu = 0,
      sys::GsiFlags flags = sys::GsiFlags::Level) noexcept;

  // Live two-phase CPU migration: irq_move() -> reprogram MSI-X/MSI -> irq_move_done().
  [[nodiscard]] sys::Result<void> move_vector(const EcamSpace& ecam, Bdf bdf,
                                              const DeviceCapabilities& caps,
                                              std::uint16_t vector_index,
                                              std::uint32_t new_cpu) noexcept;

  // Masks or unmasks an allocated MSI-X (or PVM-capable MSI) vector.
  [[nodiscard]] sys::Result<void> set_masked(const EcamSpace& ecam, Bdf bdf,
                                             const DeviceCapabilities& caps,
                                             std::uint16_t vector_index, bool masked) noexcept;

  // Disables hardware interrupts on the function, unmaps MSI-X table, and revokes all Irq caps.
  void release_all(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps) noexcept;
};
}  // namespace user::pci

export namespace user::pci {
struct DeviceDescriptor {
  Bdf bdf{};
  std::uint16_t vendor_id{0};
  std::uint16_t device_id{0};
  std::uint16_t subsystem_vendor_id{0};
  std::uint16_t subsystem_id{0};
  std::uint8_t class_code{0};
  std::uint8_t subclass{0};
  std::uint8_t prog_if{0};
  std::uint8_t revision_id{0};
  std::uint8_t header_type{0};
  std::uint8_t interrupt_pin{0};
  std::uint8_t interrupt_line{0};
  bool has_capabilities{false};
  bool ari_capable{false};

  // Populated for HeaderKind::PciBridge (Type 1).
  std::uint8_t primary_bus{0};
  std::uint8_t secondary_bus{0};
  std::uint8_t subordinate_bus{0};

  std::uint8_t cap_ptr{0};  // 4-byte aligned head of standard capability list (0 if none).
  bool has_parent_bridge{false};
  Bdf parent_bridge{};  // Innermost enclosing Type 1 bridge on this segment.

  DeviceCapabilities caps{};
  BarSet bars{};

  [[nodiscard]] constexpr HeaderKind kind() const noexcept { return header_kind(header_type); }
};

struct DeviceFilter {
  std::uint16_t vendor_id{rt::pci::ANY_U16};
  std::uint16_t device_id{rt::pci::ANY_U16};
  std::uint8_t class_code{rt::pci::ANY_U8};
  std::uint8_t subclass{rt::pci::ANY_U8};
  std::uint8_t prog_if{rt::pci::ANY_U8};

  [[nodiscard]] constexpr bool matches(const DeviceDescriptor& d) const noexcept {
    return (vendor_id == rt::pci::ANY_U16 || d.vendor_id == vendor_id) &&
           (device_id == rt::pci::ANY_U16 || d.device_id == device_id) &&
           (class_code == rt::pci::ANY_U8 || d.class_code == class_code) &&
           (subclass == rt::pci::ANY_U8 || d.subclass == subclass) &&
           (prog_if == rt::pci::ANY_U8 || d.prog_if == prog_if);
  }
};

struct SwizzledIntx {
  Bdf root_device{};        // Device on the root bus (or root bridge) where the swizzled pin lands.
  std::uint8_t root_pin{};  // 1=INTA ... 4=INTD (0 if device uses no INTx pin).
};

class Topology {
 public:
  [[nodiscard]] static sys::Result<Topology> scan(const EcamSpace& ecam) noexcept;
  [[nodiscard]] std::span<const DeviceDescriptor> devices() const noexcept {
    return m_devices.view();
  }

  // Binary-search lookup by BDF.
  [[nodiscard]] const DeviceDescriptor* find(Bdf bdf) const noexcept;

  [[nodiscard]] SwizzledIntx swizzle_intx(const DeviceDescriptor& dev) const noexcept;
  [[nodiscard]] bool bar_page_overlaps_other(Bdf owner, std::uint64_t phys_page_start,
                                             std::uint64_t phys_page_end) const noexcept;
  [[nodiscard]] sys::Result<void> upsert_device(DeviceDescriptor&& desc) noexcept;
  void remove_device(Bdf bdf) noexcept;

  // Iterates all devices matching `filter`; stops early if `fn` returns false.
  template <typename Fn>
  void for_each_matching(const DeviceFilter& filter, Fn&& fn) const noexcept {
    for (const DeviceDescriptor& dev : m_devices.view()) {
      if (filter.matches(dev) && !fn(dev)) {
        break;
      }
    }
  }

 private:
  ulib::Vector<DeviceDescriptor> m_devices{};
};
}  // namespace user::pci

export namespace user::pci {
enum class PowerState : std::uint8_t {
  D0 = 0,
  D1 = 1,
  D2 = 2,
  D3Hot = 3,
};

// Transitions a device between D0 and D3hot (or D1/D2 if advertised), honoring spec delays.
[[nodiscard]] sys::Result<void> set_power_state(const EcamSpace& ecam, Bdf bdf,
                                                const DeviceCapabilities& caps,
                                                PowerState target) noexcept;

[[nodiscard]] sys::Result<PowerState> get_power_state(const EcamSpace& ecam, Bdf bdf,
                                                      const DeviceCapabilities& caps) noexcept;

// Executes a PCIe Function-Level Reset (FLR): quiesces BusMaster & pending transactions,
// triggers FLR, waits the spec-mandated 100 ms, polls CRS completion, and restores BARs & safe
// config state.
[[nodiscard]] sys::Result<void> reset_flr(const EcamSpace& ecam, Bdf bdf, HeaderKind kind,
                                          const DeviceCapabilities& caps) noexcept;

// Clears RW1C Uncorrectable and Correctable AER error status registers if AER is present.
void clear_aer_errors(const EcamSpace& ecam, Bdf bdf, const DeviceCapabilities& caps) noexcept;

// Resets a device via FLR if supported, otherwise falls back to Secondary Bus Reset (SBR)
// on its parent bridge if it is the sole function behind that bridge.
[[nodiscard]] sys::Result<void> reset_device(const EcamSpace& ecam, const Topology& topo,
                                             const DeviceDescriptor& dev) noexcept;

// Programs the largest common MaxPayloadSize across each PCIe root-port -> endpoint path
// and enables Relaxed Ordering. Call once after Topology::scan().
void tune_pcie_tree(const EcamSpace& ecam, const Topology& topo) noexcept;

// Sets DeviceControl.MaxReadRequestSize (128, 256, 512, 1024, 2048, or 4096 bytes).
[[nodiscard]] sys::Result<void> set_mrrs(const EcamSpace& ecam, Bdf bdf,
                                         const DeviceCapabilities& caps,
                                         std::uint16_t bytes) noexcept;
}  // namespace user::pci

export namespace user::pci {
inline constexpr std::uint64_t DEVICE_BADGE_BIT = 1ul << 63;
inline constexpr unsigned DEVICE_INDEX_BITS = 31;
inline constexpr std::uint64_t DEVICE_INDEX_MASK = (1ul << DEVICE_INDEX_BITS) - 1;

class PciService {
  struct Slot {
    rt::Mutex lock{};
    std::atomic<bool> claimed{false};
    bool boot_display{false};
    std::atomic<std::uint32_t> generation{1};
    std::uint64_t owner_badge{0};
    DeviceBarRegions bars{};
    DeviceIommu iommu{};
    DeviceIrq irq{};
  };

  const EcamSpace& m_ecam;
  const Topology& m_topo;
  sys::CapId m_endpoint;
  sys::CapId m_raw_endpoint;
  sys::CapId m_iommu;
  sys::CapId m_irq_control;
  sys::CapId m_device_memory;

  // Heap-allocated Slot objects so worker threads hold stable Slot* pointers without reallocation.
  ulib::Vector<Slot*> m_slots{};
  AcpiIrqRouter m_acpi_irq{};

  [[nodiscard]] static constexpr std::uint64_t make_badge(std::size_t idx,
                                                          std::uint32_t gen) noexcept {
    return (std::uint64_t{gen} << DEVICE_INDEX_BITS) | ((idx + 1) & DEVICE_INDEX_MASK) |
           DEVICE_BADGE_BIT;
  }

  [[nodiscard]] rt::pci::DeviceInfo describe(std::size_t idx) const noexcept;
  [[nodiscard]] bool is_write_allowed(const DeviceDescriptor& dev, std::uint16_t offset,
                                      std::uint8_t width) const noexcept;
  void release_slot_locked(std::size_t idx, Slot& slot) const noexcept;

  [[nodiscard]] rt::rpc::Reply handle_raw_config(const rt::rpc::Request& req) const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_discovery(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_device(std::size_t idx, std::uint32_t expected_gen,
                                             const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;

 public:
  PciService(const EcamSpace& ecam, const Topology& topo, sys::CapId endpoint,
             sys::CapId raw_endpoint, sys::CapId iommu, sys::CapId irq_control,
             sys::CapId device_memory) noexcept;
  PciService(const PciService&) = delete;
  PciService& operator=(const PciService&) = delete;
  ~PciService() noexcept;

  [[nodiscard]] sys::Result<void> init() noexcept;
  void run() noexcept;
  void run_raw() const noexcept;
};
}  // namespace user::pci

export namespace user::pci {
// Enables `num_vfs` Virtual Functions on an SR-IOV Physical Function (0 disables all VFs) and
// writes the resulting VF BDFs into `out_vf_bdfs`.
[[nodiscard]] sys::Result<void> configure_sriov(const EcamSpace& ecam, Bdf pf_bdf,
                                                const DeviceCapabilities& caps,
                                                std::uint16_t num_vfs,
                                                ulib::Vector<Bdf>& out_vf_bdfs) noexcept;
}  // namespace user::pci