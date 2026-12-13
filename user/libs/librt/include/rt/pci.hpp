#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <string_view>
#include <utility>

#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/runtime.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::rt::pci {
inline constexpr std::string_view SERVICE_NAME = "pci";
inline constexpr registry::ProtocolId PROTOCOL_ID = registry::protocol_id("erebus.pci.v1");
inline constexpr std::uint16_t ANY_U16 = 0xFFFF;
inline constexpr std::uint8_t ANY_U8 = 0xFF;

enum class Op : std::uint32_t {
  // Discovery (unbadged "pci" endpoint)
  Count = 1,            // -> CountReply
  GetByIndex = 2,       // IndexReq -> DeviceInfo
  Find = 3,             // FindReq -> FindReply
  Claim = 4,            // BdfReq -> ok_cap(badged device handle)
  ReleaseOwner = 5,     // OwnerReq -> ok() (unbadged supervisor only)
  RawConfigRead = 10,   // RawConfigReq -> Value Reply
  RawConfigWrite = 11,  // RawConfigReq -> ok()
  EnableIntx = 12,      // req: IntxReq -> IntxReply + 1 IrqHandler cap

  // Exclusive device control (badged device handle)
  Release = 16,          // -> ok()
  GetBar = 17,           // BarReq -> BarReply + 1 MmioRegion cap
  SetupDma = 18,         // DomainReq -> ok_cap(DmaDomain)
  EnableBusMaster = 19,  // BusMasterReq -> ok()
  AllocMsix = 20,        // MsixReq -> ok_cap(Irq)
  AllocMsi = 21,         // MsiReq -> ok_cap(Irq)
  AllocGsi = 22,         // GsiReq -> ok_cap(Irq)
  MoveIrq = 23,          // MoveIrqReq -> ok()
  MaskIrq = 24,          // MaskIrqReq -> ok()
  GetVendorCap = 25,     // IndexReq -> VendorCapReply
  ReadConfig = 26,       // ConfigReadReq -> ConfigReadReply
  WriteConfig = 27,      // ConfigWriteReq -> ok()
  ResetFlr = 28,         // -> ok()
  SetPower = 29,         // PowerReq -> ok()
  SetMrrs = 30,          // MrrsReq -> ok()
  SwizzleIntx = 31,      // -> SwizzleIntxReply
  EnableSriov = 32,      // SriovReq -> CountReply (enabled VF count)
  FindCap = 33,          // FindCapReq -> FindCapReply
  ReleaseIrqs = 34,      // -> ok()
};

struct BarDesc {
  std::uint64_t base{0};
  std::uint64_t size{0};
  std::uint8_t present{0};
  std::uint8_t is_io{0};
  std::uint8_t is_64bit{0};
  std::uint8_t prefetchable{0};
  std::uint32_t reserved{0};
};

struct DeviceInfo {
  std::uint64_t bdf{0};  // Packed via sys::dev::pci_function(seg, bus, dev, fn)
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};
  std::uint8_t function{0};
  std::uint8_t header_type{0};
  std::uint16_t vendor_id{0};
  std::uint16_t device_id{0};
  std::uint16_t subsystem_vendor_id{0};
  std::uint16_t subsystem_id{0};
  std::uint8_t class_code{0};
  std::uint8_t subclass{0};
  std::uint8_t prog_if{0};
  std::uint8_t revision_id{0};
  std::uint8_t interrupt_pin{0};
  std::uint8_t interrupt_line{0};
  std::uint16_t msix_vectors{0};
  std::uint8_t msi_vectors{0};
  std::uint8_t flr_capable{0};
  std::uint8_t ats_capable{0};
  std::uint8_t pasid_width{0};
  std::uint8_t vendor_cap_count{0};
  std::uint8_t claimed{0};
  std::uint16_t reserved{0};
  std::array<BarDesc, 6> bars{};
};
static_assert(rpc::Payload<DeviceInfo>);

struct CountReply {
  std::uint32_t count{0};
};
struct IndexReq {
  std::uint32_t index{0};
};
struct BdfReq {
  std::uint64_t bdf{0};
};

struct FindReq {
  std::uint32_t start_index{0};
  std::uint16_t vendor_id{ANY_U16};
  std::uint16_t device_id{ANY_U16};
  std::uint8_t class_code{ANY_U8};
  std::uint8_t subclass{ANY_U8};
  std::uint8_t prog_if{ANY_U8};
  std::uint8_t reserved{0};
};

struct FindReply {
  std::uint32_t index{0};
  std::uint32_t reserved{0};
  DeviceInfo info{};
};
static_assert(rpc::Payload<FindReply>);

struct BarReq {
  std::uint64_t sub_offset{0};
  std::uint64_t sub_length{0};  // 0 = entire BAR from sub_offset
  std::uint8_t bar_index{0};
  std::uint8_t want_wc{0};
  std::uint8_t reserved[6]{};
};

struct BarReply {
  std::uint64_t offset{0};  // Offset inside mapped page
  std::uint64_t size{0};
  std::uint8_t write_combining{0};
  std::uint8_t reserved[7]{};
};

struct MappedBar {
  sys::CapId mmio{sys::NULL_CAP};
  std::uint64_t offset{0};
  std::uint64_t size{0};
  bool write_combining{false};
};

struct DomainReq {
  std::uint64_t first_stage_root{0};
  std::uint32_t pasid{sys::dev::NO_PASID};
  std::uint8_t first_stage{0};
  std::uint8_t enable_ats{0};
  std::uint8_t pasid_exec{0};
  std::uint8_t pasid_priv{0};
  std::uint8_t nested{0};
  std::uint8_t gcr3_levels{0};
  std::uint8_t untagged_first_stage{0};
  std::uint8_t reserved{0};
};

struct BusMasterReq {
  std::uint8_t enable_bus_master{1};
  std::uint8_t enable_memory_space{1};
  std::uint8_t reserved[6]{};
};

struct MsixReq {
  std::uint32_t target_cpu{0};
  std::uint16_t vector_index{0};
  std::uint16_t reserved{0};
};

struct MsiReq {
  std::uint32_t target_cpu{0};
  std::uint32_t count{1};
};

struct GsiReq {
  std::uint32_t gsi{0};
  std::uint32_t target_cpu{0};
  std::uint32_t flags{0};
};

struct MoveIrqReq {
  std::uint32_t new_cpu{0};
  std::uint16_t vector_index{0};
  std::uint16_t reserved{0};
};

struct MaskIrqReq {
  std::uint16_t vector_index{0};
  std::uint8_t masked{0};
  std::uint8_t reserved{0};
};

struct VendorCapReply {
  std::uint8_t offset{0};
  std::uint8_t length{0};
  std::uint16_t reserved{0};
};

struct ConfigReadReq {
  std::uint16_t offset{0};
  std::uint8_t width{4};  // 1, 2, or 4 bytes
  std::uint8_t reserved{0};
};

struct ConfigReadReply {
  std::uint32_t value{0};
};

struct ConfigWriteReq {
  std::uint32_t value{0};
  std::uint16_t offset{0};
  std::uint8_t width{4};  // 1, 2, or 4 bytes
  std::uint8_t reserved{0};
};

struct PowerReq {
  std::uint8_t state{0};  // 0 = D0, 1 = D1, 2 = D2, 3 = D3hot
  std::uint8_t reserved[3]{};
};
static_assert(rpc::Payload<PowerReq>);

struct FindCapReq {
  std::uint16_t cap_id{0};
  std::uint8_t extended{0};
  std::uint8_t reserved{0};
};
static_assert(rpc::Payload<FindCapReq>);

struct FindCapReply {
  std::uint16_t offset{0};
  std::uint8_t present{0};
  std::uint8_t reserved{0};
};
static_assert(rpc::Payload<FindCapReply>);

struct OwnerReq {
  std::uint64_t owner_badge{0};
};

struct MrrsReq {
  std::uint16_t bytes{512};
  std::uint16_t reserved{0};
};

struct SwizzleIntxReply {
  std::uint64_t root_bdf{0};
  std::uint8_t root_pin{0};
  std::uint8_t reserved[7]{};
};

struct SriovReq {
  std::uint16_t num_vfs{0};
  std::uint16_t reserved{0};
};

struct RawConfigReq {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  std::uint8_t device{0};
  std::uint8_t function{0};
  std::uint16_t offset{0};
  std::uint8_t width{0};  // 1, 2, or 4
  std::uint8_t reserved{0};
  std::uint32_t value{0};  // Used by RawConfigWrite
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<RawConfigReq>);

struct IntxReq {
  std::uint32_t cpu{0};
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<IntxReq>);

struct ValueReply {
  std::uint32_t value{0};
  std::uint32_t pad{0};
};
static_assert(rpc::Payload<ValueReply>);

struct IntxReply {
  std::uint32_t gsi{0};
  std::uint8_t level_triggered{0};
  std::uint8_t active_low{0};
  std::uint8_t shared{0};
  std::uint8_t pin{0};  // 1..4 (INTA#..INTD#)
};
static_assert(rpc::Payload<IntxReply>);

struct IntxAllocation {
  sys::CapId irq_handler{sys::NULL_CAP};
  IntxReply info{};
};

// Move-only RAII handle to an exclusively claimed PCI function.
class DeviceHandle {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr DeviceHandle() noexcept = default;
  explicit constexpr DeviceHandle(const sys::CapId ep) noexcept : m_ep(ep) {}

  DeviceHandle(const DeviceHandle&) = delete;
  DeviceHandle& operator=(const DeviceHandle&) = delete;

  DeviceHandle(DeviceHandle&& other) noexcept : m_ep(std::exchange(other.m_ep, sys::NULL_CAP)) {}
  DeviceHandle& operator=(DeviceHandle&& other) noexcept {
    if (this != &other) {
      release();
      m_ep = std::exchange(other.m_ep, sys::NULL_CAP);
    }

    return *this;
  }

  ~DeviceHandle() noexcept { release(); }

  void release() noexcept {
    if (!m_ep.is_null()) {
      (void)rpc::call_void(m_ep, std::to_underlying(Op::Release));
      (void)sys::cap::remove(sys::NULL_CAP, m_ep);
      m_ep = sys::NULL_CAP;
    }
  }

  [[nodiscard]] sys::Result<MappedBar> get_bar(std::uint8_t bar_index, std::uint64_t sub_offset = 0,
                                               std::uint64_t sub_length = 0,
                                               bool want_wc = false) const noexcept {
    const BarReq req{
        .sub_offset = sub_offset,
        .sub_length = sub_length,
        .bar_index = bar_index,
        .want_wc = want_wc ? std::uint8_t{1} : std::uint8_t{0},
    };

    return rpc::call_raw(m_ep, std::to_underlying(Op::GetBar), req)
        .and_then([](const rpc::Reader& r) -> sys::Result<MappedBar> {
          auto info = r.read<BarReply>();
          const sys::CapId mmio = r.cap(0);

          if (!info || mmio.is_null()) [[unlikely]] {
            r.release_caps(0);
            return std::unexpected(!info ? info.error() : sys::Error::InvalidState);
          }

          r.release_caps(1);
          return MappedBar{
              .mmio = mmio,
              .offset = info->offset,
              .size = info->size,
              .write_combining = info->write_combining != 0,
          };
        });
  }

  [[nodiscard]] sys::Result<sys::CapId> setup_dma(const DomainReq& req = {}) const noexcept {
    return rpc::call_raw(m_ep, std::to_underlying(Op::SetupDma), req)
        .and_then([](const rpc::Reader& r) -> sys::Result<sys::CapId> {
          sys::CapId dom = r.cap(0);
          if (dom.is_null()) {
            r.release_caps(0);
            return std::unexpected(sys::Error::InvalidState);
          }

          r.release_caps(1);
          return dom;
        });
  }

  [[nodiscard]] sys::Result<void> enable_bus_master(bool bus_master = true,
                                                    bool mem_space = true) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::EnableBusMaster),
                          BusMasterReq{
                              .enable_bus_master = bus_master ? std::uint8_t{1} : std::uint8_t{0},
                              .enable_memory_space = mem_space ? std::uint8_t{1} : std::uint8_t{0},
                          });
  }

  [[nodiscard]] sys::Result<sys::CapId> alloc_msix(std::uint16_t vector_index,
                                                   std::uint32_t cpu = 0) const noexcept {
    const MsixReq req{.target_cpu = cpu, .vector_index = vector_index};
    return rpc::call_raw(m_ep, std::to_underlying(Op::AllocMsix), req)
        .and_then([](const rpc::Reader& r) -> sys::Result<sys::CapId> {
          sys::CapId irq = r.cap(0);
          if (irq.is_null()) {
            r.release_caps(0);
            return std::unexpected(sys::Error::InvalidState);
          }

          r.release_caps(1);
          return irq;
        });
  }

  [[nodiscard]] sys::Result<sys::CapId> alloc_msi(std::uint32_t cpu = 0,
                                                  std::uint32_t count = 1) const noexcept {
    const MsiReq req{.target_cpu = cpu, .count = count};
    return rpc::call_raw(m_ep, std::to_underlying(Op::AllocMsi), req)
        .and_then([](const rpc::Reader& r) -> sys::Result<sys::CapId> {
          sys::CapId irq = r.cap(0);
          if (irq.is_null()) {
            r.release_caps(0);
            return std::unexpected(sys::Error::InvalidState);
          }

          r.release_caps(1);
          return irq;
        });
  }

  [[nodiscard]] sys::Result<void> move_irq(std::uint16_t vector_index,
                                           std::uint32_t new_cpu) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::MoveIrq),
                          MoveIrqReq{.new_cpu = new_cpu, .vector_index = vector_index});
  }

  [[nodiscard]] sys::Result<void> release_irqs() const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::ReleaseIrqs));
  }

  [[nodiscard]] sys::Result<FindCapReply> find_cap(std::uint16_t cap_id,
                                                   bool extended = false) const noexcept {
    const FindCapReq req{.cap_id = cap_id,
                         .extended = extended ? std::uint8_t{1} : std::uint8_t{0}};
    return rpc::call<FindCapReply>(m_ep, std::to_underlying(Op::FindCap), req);
  }

  [[nodiscard]] sys::Result<void> set_power(std::uint8_t state) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::SetPower), PowerReq{.state = state});
  }

  [[nodiscard]] sys::Result<VendorCapReply> vendor_cap(const std::uint32_t index) const noexcept {
    return rpc::call<VendorCapReply>(m_ep, std::to_underlying(Op::GetVendorCap),
                                     IndexReq{.index = index});
  }

  [[nodiscard]] sys::Result<std::uint32_t> read_config(std::uint16_t offset,
                                                       std::uint8_t width = 4) const noexcept {
    const ConfigReadReq req{.offset = offset, .width = width};
    return rpc::call<ConfigReadReply>(m_ep, std::to_underlying(Op::ReadConfig), req)
        .transform([](const ConfigReadReply& r) { return r.value; });
  }

  [[nodiscard]] sys::Result<void> write_config(std::uint16_t offset, std::uint32_t value,
                                               std::uint8_t width = 4) const noexcept {
    const ConfigWriteReq req{.value = value, .offset = offset, .width = width};
    return rpc::call_void(m_ep, std::to_underlying(Op::WriteConfig), req);
  }

  [[nodiscard]] sys::Result<void> reset_flr() const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(Op::ResetFlr));
  }

  [[nodiscard]] sys::Result<void> set_mrrs(std::uint16_t bytes) const noexcept {
    const MrrsReq req{.bytes = bytes};
    return rpc::call_void(m_ep, std::to_underlying(Op::SetMrrs), req);
  }

  [[nodiscard]] sys::Result<SwizzleIntxReply> swizzle_intx() const noexcept {
    return rpc::call<SwizzleIntxReply>(m_ep, std::to_underlying(Op::SwizzleIntx));
  }

  [[nodiscard]] sys::Result<std::uint32_t> enable_sriov(std::uint16_t num_vfs) const noexcept {
    const SriovReq req{.num_vfs = num_vfs};
    return rpc::call<CountReply>(m_ep, std::to_underlying(Op::EnableSriov), req)
        .transform([](const CountReply& r) { return r.count; });
  }

  [[nodiscard]] sys::Result<IntxAllocation> enable_intx(std::uint32_t cpu = 0) const noexcept {
    return rpc::call_raw(m_ep, std::to_underlying(Op::EnableIntx), IntxReq{.cpu = cpu})
        .and_then([](const rpc::Reader& r) -> sys::Result<IntxAllocation> {
          const auto info = r.read<IntxReply>();
          const sys::CapId irq = r.cap(0);
          if (!info || irq.is_null()) [[unlikely]] {
            r.release_caps(0);
            return std::unexpected(!info ? info.error() : sys::Error::HardwareError);
          }

          r.release_caps(1);
          return IntxAllocation{.irq_handler = irq, .info = *info};
        });
  }
};

// Discovery client connected to the "pci" service endpoint.
class Client {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  explicit constexpr Client(const sys::CapId ep) noexcept : m_ep(ep) {}

  [[nodiscard]] sys::CapId endpoint() const noexcept { return m_ep; }

  [[nodiscard]] static sys::Result<Client> connect() noexcept {
    if (const auto* si = rt::startup_info()) {
      if (const sys::CapId ep = si->find_cap("pci"); !ep.is_null()) {
        return sys::cap::copy(sys::NULL_CAP, ep, sys::NULL_CAP).transform([](const sys::CapId dup) {
          return Client{dup};
        });
      }
    }

    return registry::wait_for("pci").transform([](const sys::CapId ep) { return Client{ep}; });
  }

  [[nodiscard]] sys::Result<std::uint32_t> count() const noexcept {
    return rpc::call<CountReply>(m_ep, std::to_underlying(Op::Count))
        .transform([](const CountReply& r) { return r.count; });
  }

  [[nodiscard]] sys::Result<DeviceInfo> get(std::uint32_t index) const noexcept {
    const IndexReq req{.index = index};
    return rpc::call<DeviceInfo>(m_ep, std::to_underlying(Op::GetByIndex), req);
  }

  [[nodiscard]] sys::Result<FindReply> find(const FindReq& filter) const noexcept {
    return rpc::call<FindReply>(m_ep, std::to_underlying(Op::Find), filter);
  }

  [[nodiscard]] sys::Result<DeviceHandle> claim(std::uint64_t bdf) const noexcept {
    return rpc::call_raw(m_ep, std::to_underlying(Op::Claim), BdfReq{.bdf = bdf})
        .and_then([](const rpc::Reader& r) -> sys::Result<DeviceHandle> {
          const sys::CapId h = r.cap(0);
          if (h.is_null()) {
            r.release_caps(0);
            return std::unexpected(sys::Error::InvalidState);
          }

          r.release_caps(1);
          return DeviceHandle{h};
        });
  }

  [[nodiscard]] sys::Result<void> release_owner(std::uint64_t owner_badge) const noexcept {
    if (owner_badge == 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const OwnerReq req{.owner_badge = owner_badge};
    return rpc::call_void(m_ep, std::to_underlying(Op::ReleaseOwner), req);
  }

  [[nodiscard]] sys::Result<std::uint32_t> raw_config_read(std::uint16_t seg, std::uint8_t bus,
                                                           std::uint8_t dev, std::uint8_t fn,
                                                           std::uint16_t offset,
                                                           std::uint8_t width) const noexcept {
    const RawConfigReq req{
        .segment = seg,
        .bus = bus,
        .device = dev,
        .function = fn,
        .offset = offset,
        .width = width,
    };

    return rpc::call<ValueReply>(m_ep, std::to_underlying(Op::RawConfigRead), req)
        .transform([](const ValueReply& r) { return r.value; });
  }

  [[nodiscard]] sys::Result<void> raw_config_write(std::uint16_t seg, std::uint8_t bus,
                                                   std::uint8_t dev, std::uint8_t fn,
                                                   std::uint16_t offset, std::uint8_t width,
                                                   std::uint32_t value) const noexcept {
    const RawConfigReq req{
        .segment = seg,
        .bus = bus,
        .device = dev,
        .function = fn,
        .offset = offset,
        .width = width,
        .value = value,
    };

    return rpc::call_void(m_ep, std::to_underlying(Op::RawConfigWrite), req);
  }
};
}  // namespace user::rt::pci