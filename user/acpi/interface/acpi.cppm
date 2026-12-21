module;

#include <uacpi/event.h>
#include <uacpi/types.h>

export module erebus.svc.acpi;

export import erebus.containers;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::acpi::osal {
// Optional PCI config-space backend for AML PCI_Config OperationRegions.
// To be wired once user/pci exposes raw segment:bus:dev:fn config read/write RPCs.
struct PciOps {
  void* ctx{nullptr};
  uacpi_status (*read)(void* ctx, uacpi_pci_address addr, std::size_t offset, std::uint8_t width,
                       std::uint32_t* out_value) noexcept {nullptr};
  uacpi_status (*write)(void* ctx, uacpi_pci_address addr, std::size_t offset, std::uint8_t width,
                        std::uint32_t value) noexcept {nullptr};
};

// Initializes the uACPI OSAL from StartupInfo (rsdp_phys, device_memory, io_port, irq_control)
// and starts the deferred workqueue thread.
[[nodiscard]] sys::Result<void> init(const rt::StartupInfo& info) noexcept;

// Installs or replaces the PCI config-space backend (thread-safe).
void set_pci_ops(const PciOps& ops) noexcept;

// Drains deferred work, stops any installed IRQ threads, and releases tracked MMIO mappings.
void shutdown() noexcept;
}  // namespace user::acpi::osal

export namespace user::acpi {
class PciBridge {
 public:
  PciBridge() noexcept = default;
  ~PciBridge() noexcept;

  PciBridge(const PciBridge&) = delete;
  PciBridge& operator=(const PciBridge&) = delete;

  [[nodiscard]] osal::PciOps ops() noexcept;

 private:
  [[nodiscard]] sys::CapId ensure_endpoint() noexcept;

  static uacpi_status read_cb(void* ctx, uacpi_pci_address addr, std::size_t offset,
                              std::uint8_t width, std::uint32_t* out_value) noexcept;
  static uacpi_status write_cb(void* ctx, uacpi_pci_address addr, std::size_t offset,
                               std::uint8_t width, std::uint32_t value) noexcept;

  rt::Mutex m_lock{};
  sys::CapId m_pci_ep{sys::NULL_CAP};
  bool m_owns_cap{false};
};
}  // namespace user::acpi

export namespace user::acpi {
class AcpiService {
 public:
  AcpiService() noexcept = default;
  ~AcpiService() noexcept;

  AcpiService(const AcpiService&) = delete;
  AcpiService& operator=(const AcpiService&) = delete;

  // Installs Power/Sleep button fixed-event handlers.
  void install_event_handlers() noexcept;

  // Main RPC dispatch entry point for rt::rpc::Server.
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Reader& req) noexcept;

 private:
  struct Subscriber {
    std::uint64_t owner_badge{0};
    sys::CapId power_cap{sys::NULL_CAP};
    sys::CapId sleep_cap{sys::NULL_CAP};
    std::uint64_t mask{0};
  };

  static void destroy_subscriber(Subscriber& s) noexcept;

  [[nodiscard]] static rt::rpc::Reply handle_get_info() noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_route_pci_irq(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_list_devices(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_find_by_hid(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_get_resources(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_eval_integer(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_set_power_state(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] static rt::rpc::Reply handle_get_table(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_subscribe(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unsubscribe(const rt::rpc::Reader& req) noexcept;

  void notify_event(std::uint64_t event_bit) noexcept;

  static uacpi_interrupt_ret on_power_button(uacpi_handle ctx) noexcept;
  static uacpi_interrupt_ret on_sleep_button(uacpi_handle ctx) noexcept;
  static uacpi_status on_power_button_notify(uacpi_handle ctx, uacpi_namespace_node* node,
                                             uacpi_u64 value) noexcept;
  static uacpi_status on_sleep_button_notify(uacpi_handle ctx, uacpi_namespace_node* node,
                                             uacpi_u64 value) noexcept;

  rt::Mutex m_sub_lock{};
  ulib::Vector<Subscriber> m_subscribers{};
  ulib::Vector<uacpi_namespace_node*> m_power_button_nodes{};
  ulib::Vector<uacpi_namespace_node*> m_sleep_button_nodes{};
  bool m_fixed_events_installed{false};
};
}  // namespace user::acpi