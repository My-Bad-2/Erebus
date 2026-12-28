export module erebus.rt:blk;

import std;
export import erebus.base;
export import erebus.sys;
export import :cap;
export import :io_ring;
export import :registry;
export import :rpc;
export import :shared_buffer;
export import :startup;
export import :sync;

export namespace user::rt::blk {
inline constexpr std::string_view MGR_SERVICE_NAME = "blk_mgr";
inline constexpr registry::ProtocolId MGR_PROTOCOL_ID = registry::protocol_id("erebus.blk.mgr.v1");
inline constexpr std::size_t RING_CAPACITY = 64;
inline constexpr std::size_t MAX_NAME_LEN = 32;
inline constexpr std::size_t MAX_LIST_ENTRIES = 5;
inline constexpr std::size_t MAX_REGISTER_BATCH = 64;

enum class DeviceFlags : std::uint32_t {
  None = 0,
  ReadOnly = 1u << 0,
  Removable = 1u << 1,
  Slice = 1u << 2,
  SupportsFlush = 1u << 3,
  SupportsDiscard = 1u << 4,
  SupportsFua = 1u << 5,
  SupportsFdp = 1u << 6,
};

enum class IoFlags : std::uint8_t {
  None = 0,
  Fua = 1u << 0,
  PlacementHint = 1u << 1,
};
}  // namespace user::rt::blk

export template <>
struct erebus::enable_bitmask_ops<user::rt::blk::DeviceFlags> : std::true_type {};

export template <>
struct erebus::enable_bitmask_ops<user::rt::blk::IoFlags> : std::true_type {};

export namespace user::rt::blk {
using ulib::has_flag;

[[nodiscard]] constexpr bool is_valid_io_flags(IoFlags flags) noexcept {
  constexpr auto ALLOWED = std::to_underlying(IoFlags::Fua | IoFlags::PlacementHint);
  return (std::to_underlying(flags) & ~ALLOWED) == 0;
}

enum class IoOp : std::uint8_t {
  Read = 1,
  Write = 2,
  Flush = 3,
  Discard = 4,
};

struct alignas(8) SqEntry {
  std::uint64_t user_data{0};
  std::uint64_t lba{0};
  std::uint32_t count{0};
  std::uint32_t buf_id{0};
  std::uint32_t buf_offset{0};
  IoOp op{IoOp::Read};
  IoFlags flags{IoFlags::None};
  std::uint16_t placement_handle{0};
};
static_assert(SharedRingMessage<SqEntry> && sizeof(SqEntry) == 32);

struct alignas(8) CqEntry {
  std::uint64_t user_data{0};
  sys::Error status{sys::Error::Success};
  std::uint32_t transferred_blocks{0};
};
static_assert(SharedRingMessage<CqEntry> && sizeof(CqEntry) == 16);

using RingLayout = IoRingLayout<SqEntry, CqEntry, RING_CAPACITY>;

struct DeviceInfo {
  std::uint32_t device_id{0};
  std::uint32_t block_size{512};
  std::uint64_t block_count{0};
  std::uint32_t parent_id{0};
  DeviceFlags flags{DeviceFlags::None};
  std::uint32_t partition_index{0};  // 1-based for slices, 0 for whole disks
  std::uint8_t mbr_type{0};
  std::uint8_t is_gpt{0};
  std::array<std::uint8_t, 2> reserved{};
  std::array<std::uint8_t, 16> type_guid{};
  std::array<std::uint8_t, 16> unique_guid{};
  char name[MAX_NAME_LEN]{};

  [[nodiscard]] std::string_view name_view() const noexcept { return ulib::bounded_cstr(name); }

  void set_name(std::string_view sv) noexcept {
    std::memset(name, 0, MAX_NAME_LEN);
    std::size_t n = std::min(sv.size(), MAX_NAME_LEN - 1);
    if (n != 0) {
      std::memcpy(name, sv.data(), n);
    }
  }
};
static_assert(sizeof(DeviceInfo) == 96);
static_assert(rpc::Payload<DeviceInfo>);

// Driver Control RPC (sent directly to each block driver process)
enum class DriverOp : std::uint32_t {
  GetInfo = 1,           // DeviceIdReq -> DeviceInfo
  RegisterBuffer = 2,    // RegisterBufferReq + 1 SharedVmObject cap -> BufferReply
  UnregisterBuffer = 3,  // BufferIdReq -> ok()
  OpenQueue = 4,     // OpenQueueReq + 2 caps (RingVmo, ClientDoorbell) -> OpenQueueReply + 1 cap
                     // (DriverDoorbell)
  CloseQueue = 5,    // QueueIdReq -> ok()
  CreateSlice = 6,   // CreateSliceReq -> SliceReply (supervisor badge == 0 only)
  DestroySlice = 7,  // DeviceIdReq -> ok() (supervisor badge == 0 only)
  ReleaseOwner = 8,  // rpc::OwnerReq -> ok() (supervisor badge == 0 only)
};

struct DeviceIdReq {
  std::uint32_t device_id{0};
};
static_assert(rpc::Payload<DeviceIdReq>);

struct OpenQueueReq {
  std::uint32_t device_id{0};
  std::uint32_t ring_bytes{0};
};
static_assert(rpc::Payload<OpenQueueReq>);

struct OpenQueueReply {
  std::uint32_t queue_id{0};
};
static_assert(rpc::Payload<OpenQueueReply>);

struct QueueIdReq {
  std::uint32_t queue_id{0};
};
static_assert(rpc::Payload<QueueIdReq>);

struct CreateSliceReq {
  std::uint32_t parent_id{0};
  std::uint32_t flags{0};
  std::uint64_t start_lba{0};
  std::uint64_t block_count{0};
  std::uint32_t partition_index{0};
  std::uint8_t mbr_type{0};
  std::uint8_t is_gpt{0};
  std::array<std::uint8_t, 2> reserved{};
  std::array<std::uint8_t, 16> type_guid{};
  std::array<std::uint8_t, 16> unique_guid{};
  char name[MAX_NAME_LEN]{};
};
static_assert(sizeof(CreateSliceReq) == 96);
static_assert(rpc::Payload<CreateSliceReq>);

struct SliceReply {
  std::uint32_t slice_id{0};
};
static_assert(rpc::Payload<SliceReply>);

//  Block Manager Control RPC
enum class MgrOp : std::uint32_t {
  RegisterDriver = 1,       // RegisterDriverReq + 1 Driver Endpoint (ClientCall|Grant|Mint)
                            //           -> DriverHandleReply
  ListDevices = 2,          // ListReq -> ListReply
  GetDeviceInfo = 3,        // GlobalIdReq -> DeviceInfo
  OpenDevice = 4,           // GlobalIdReq -> OpenDeviceReply + 1 badged Driver Endpoint
  ReleaseOwner = 5,         // rpc::OwnerReq -> ok() (supervisor badge == 0 only)
  AddDriverDevices = 6,     // AddDriverDevicesReq -> ok() (owner badge must match driver)
  WatchDevices = 7,         // + 1 Notification cap -> WatchReply
  UnwatchDevices = 8,       // WatchIdReq -> ok()
  RemoveDriverDevices = 9,  // RemoveDriverDevicesReq -> ok() (owner badge must match driver)
};

struct RegisterDriverReq {
  std::uint32_t count{0};
  std::array<std::uint32_t, MAX_REGISTER_BATCH> local_device_ids{};
};
static_assert(rpc::Payload<RegisterDriverReq>);

struct AddDriverDevicesReq {
  std::uint32_t driver_id{0};
  std::uint32_t count{0};
  std::array<std::uint32_t, MAX_REGISTER_BATCH> local_device_ids{};
};
static_assert(rpc::Payload<AddDriverDevicesReq>);

struct DriverHandleReply {
  std::uint32_t driver_id{0};
};
static_assert(rpc::Payload<DriverHandleReply>);

struct ListReq {
  std::uint32_t start_index{0};
};
static_assert(rpc::Payload<ListReq>);

struct ListReply {
  std::uint32_t total{0};
  std::uint32_t count{0};
  std::array<DeviceInfo, MAX_LIST_ENTRIES> entries{};
};
static_assert(rpc::Payload<ListReply>);

struct GlobalIdReq {
  std::uint32_t global_id{0};
};
static_assert(rpc::Payload<GlobalIdReq>);

struct OpenDeviceReply {
  std::uint32_t local_device_id{0};
  DeviceInfo info{};
};
static_assert(rpc::Payload<OpenDeviceReply>);

struct WatchReply {
  std::uint32_t watch_id{0};
};
static_assert(rpc::Payload<WatchReply>);

struct WatchIdReq {
  std::uint32_t watch_id{0};
};
static_assert(rpc::Payload<WatchIdReq>);

struct RemoveDriverDevicesReq {
  std::uint32_t driver_id{0};
  std::uint32_t count{0};
  std::array<std::uint32_t, MAX_REGISTER_BATCH> local_device_ids{};
};
static_assert(rpc::Payload<RemoveDriverDevicesReq>);

class DriverClient {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr explicit DriverClient(sys::CapId ep) noexcept : m_ep(ep) {}
  [[nodiscard]] constexpr sys::CapId endpoint() const noexcept { return m_ep; }

  [[nodiscard]] sys::Result<DeviceInfo> get_info(std::uint32_t device_id) const noexcept {
    return rpc::call<DeviceInfo>(m_ep, std::to_underlying(DriverOp::GetInfo),
                                 DeviceIdReq{.device_id = device_id});
  }

  [[nodiscard]] sys::Result<std::uint32_t> register_buffer(sys::CapId vmo, std::uint64_t size_bytes,
                                                           bool writable = true) const noexcept {
    auto rights = writable ? (sys::CapRights::ReadWrite | sys::CapRights::Manage)
                           : (sys::CapRights::Read | sys::CapRights::Manage);
    sys::CapTransfer cap{.src_cap = vmo, .rights_mask = rights};
    return rpc::call<BufferReply>(m_ep, std::to_underlying(DriverOp::RegisterBuffer),
                                  RegisterBufferReq{
                                      .size_bytes = size_bytes,
                                      .writable = static_cast<std::uint8_t>(writable ? 1 : 0),
                                  },
                                  std::span{&cap, 1})
        .transform([](const BufferReply& r) { return r.buf_id; });
  }

  [[nodiscard]] sys::Result<void> unregister_buffer(std::uint32_t buf_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(DriverOp::UnregisterBuffer),
                          BufferIdReq{.buf_id = buf_id});
  }

  [[nodiscard]] sys::Result<void> close_queue(std::uint32_t queue_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(DriverOp::CloseQueue),
                          QueueIdReq{.queue_id = queue_id});
  }

  [[nodiscard]] sys::Result<std::uint32_t> create_slice(const CreateSliceReq& req) const noexcept {
    return rpc::call<SliceReply>(m_ep, std::to_underlying(DriverOp::CreateSlice), req)
        .transform([](const SliceReply& r) { return r.slice_id; });
  }

  [[nodiscard]] sys::Result<void> destroy_slice(std::uint32_t slice_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(DriverOp::DestroySlice),
                          DeviceIdReq{.device_id = slice_id});
  }

  [[nodiscard]] sys::Result<void> release_owner(std::uint64_t owner_badge) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(DriverOp::ReleaseOwner),
                          rpc::OwnerReq{.owner_badge = owner_badge});
  }
};

class QueueSession {
  sys::CapId m_driver_ep{sys::NULL_CAP};
  std::uint32_t m_queue_id{0};
  sys::CapId m_ring_vmo{sys::NULL_CAP};
  RingLayout* m_layout{nullptr};
  sys::CapId m_client_bell{sys::NULL_CAP};
  sys::CapId m_driver_bell{sys::NULL_CAP};
  IoRingClient<SqEntry, CqEntry, RING_CAPACITY> m_ring{nullptr, sys::NULL_CAP, sys::NULL_CAP};

  QueueSession(sys::CapId driver_ep, std::uint32_t queue_id, sys::CapId ring_vmo,
               RingLayout* layout, sys::CapId client_bell, sys::CapId driver_bell) noexcept
      : m_driver_ep(driver_ep),
        m_queue_id(queue_id),
        m_ring_vmo(ring_vmo),
        m_layout(layout),
        m_client_bell(client_bell),
        m_driver_bell(driver_bell),
        m_ring(layout, driver_bell, client_bell) {}

 public:
  QueueSession() noexcept = default;
  QueueSession(const QueueSession&) = delete;
  QueueSession& operator=(const QueueSession&) = delete;

  QueueSession(QueueSession&& other) noexcept
      : m_driver_ep(std::exchange(other.m_driver_ep, sys::NULL_CAP)),
        m_queue_id(std::exchange(other.m_queue_id, 0)),
        m_ring_vmo(std::exchange(other.m_ring_vmo, sys::NULL_CAP)),
        m_layout(std::exchange(other.m_layout, nullptr)),
        m_client_bell(std::exchange(other.m_client_bell, sys::NULL_CAP)),
        m_driver_bell(std::exchange(other.m_driver_bell, sys::NULL_CAP)),
        m_ring(m_layout, m_driver_bell, m_client_bell) {}

  QueueSession& operator=(QueueSession&& other) noexcept {
    if (this != &other) {
      close();
      m_driver_ep = std::exchange(other.m_driver_ep, sys::NULL_CAP);
      m_queue_id = std::exchange(other.m_queue_id, 0);
      m_ring_vmo = std::exchange(other.m_ring_vmo, sys::NULL_CAP);
      m_layout = std::exchange(other.m_layout, nullptr);
      m_client_bell = std::exchange(other.m_client_bell, sys::NULL_CAP);
      m_driver_bell = std::exchange(other.m_driver_bell, sys::NULL_CAP);
      m_ring = IoRingClient{m_layout, m_driver_bell, m_client_bell};
    }

    return *this;
  }

  ~QueueSession() noexcept { close(); }

  [[nodiscard]] bool is_open() const noexcept { return m_layout != nullptr && m_queue_id != 0; }

  void close() noexcept {
    m_ring = IoRingClient<SqEntry, CqEntry, RING_CAPACITY>{nullptr, sys::NULL_CAP, sys::NULL_CAP};

    if (!m_driver_ep.is_null() && m_queue_id != 0) {
      (void)DriverClient{m_driver_ep}.close_queue(m_queue_id);
      m_queue_id = 0;
    }

    if (m_layout != nullptr) {
      (void)sys::mem::unmap(m_layout);
      m_layout = nullptr;
    }

    if (!m_driver_bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_driver_bell);
      m_driver_bell = sys::NULL_CAP;
    }

    if (!m_client_bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_client_bell);
      m_client_bell = sys::NULL_CAP;
    }

    if (!m_ring_vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_ring_vmo);
      m_ring_vmo = sys::NULL_CAP;
    }

    m_driver_ep = sys::NULL_CAP;
  }

  [[nodiscard]] static sys::Result<QueueSession> open(sys::CapId driver_ep,
                                                      std::uint32_t device_id) noexcept {
    constexpr std::size_t ring_bytes = ulib::maths::align_up(sizeof(RingLayout), sys::PAGE_SIZE);
    constexpr std::size_t ring_pages = ring_bytes / sys::PAGE_SIZE;
    auto vmo = sys::cap::create_vmo(ring_bytes);
    if (!vmo) [[unlikely]] {
      return std::unexpected(vmo.error());
    }

    auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, ring_pages);
    if (!mapped) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(mapped.error());
    }

    auto* layout = new (*mapped) RingLayout{};

    auto client_bell = sys::cap::create_notification();
    if (!client_bell) [[unlikely]] {
      (void)sys::mem::unmap(layout);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(client_bell.error());
    }

    std::array<sys::CapTransfer, 2> caps = {{
        {.src_cap = *vmo, .rights_mask = sys::CapRights::ReadWrite},
        {.src_cap = *client_bell, .rights_mask = sys::CapRights::Write},
    }};

    auto reply = rpc::call_raw(
        driver_ep, std::to_underlying(DriverOp::OpenQueue),
        OpenQueueReq{.device_id = device_id, .ring_bytes = static_cast<std::uint32_t>(ring_bytes)},
        caps);

    if (!reply) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *client_bell);
      (void)sys::mem::unmap(layout);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(reply.error());
    }

    auto parsed = reply->read<OpenQueueReply>();
    sys::CapId driver_bell = reply->cap(0);
    reply->release_caps(driver_bell.is_null() ? 0 : 1);

    if (!parsed || driver_bell.is_null() || parsed->queue_id == 0) [[unlikely]] {
      if (parsed && parsed->queue_id != 0) {
        (void)DriverClient{driver_ep}.close_queue(parsed->queue_id);
      }

      if (!driver_bell.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, driver_bell);
      }

      (void)sys::cap::remove(sys::NULL_CAP, *client_bell);
      (void)sys::mem::unmap(layout);
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(parsed ? sys::Error::InvalidState : parsed.error());
    }

    return QueueSession{driver_ep, parsed->queue_id, *vmo, layout, *client_bell, driver_bell};
  }

  [[nodiscard]] sys::Result<bool> submit(const SqEntry& sqe, bool ring = true) noexcept {
    return m_ring.submit(sqe, ring);
  }

  void flush() noexcept { m_ring.flush(); }

  [[nodiscard]] sys::Result<bool> try_complete(CqEntry& out) noexcept {
    return m_ring.try_next_response(out);
  }

  [[nodiscard]] sys::Result<CqEntry> wait_complete() noexcept {
    CqEntry cqe{};
    auto res = m_ring.next_response(cqe);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    return cqe;
  }

  [[nodiscard]] sys::Result<CqEntry> submit_sync(const SqEntry& sqe) noexcept {
    auto pushed = submit(sqe, true);
    if (!pushed) [[unlikely]] {
      return std::unexpected(pushed.error());
    }

    if (!*pushed) [[unlikely]] {
      return std::unexpected(sys::Error::WouldBlock);
    }

    return wait_complete();
  }
};

struct OpenedDevice {
  sys::CapId driver_ep{sys::NULL_CAP};
  std::uint32_t local_device_id{0};
  DeviceInfo info{};
};

class ManagerClient {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr explicit ManagerClient(sys::CapId ep) noexcept : m_ep(ep) {}

  [[nodiscard]] static sys::Result<ManagerClient> connect(
      sys::CapId registry_ep = registry::default_endpoint()) noexcept {
    if (const auto* si = startup_info(); si != nullptr) {
      if (sys::CapId cap = si->find_cap(MGR_SERVICE_NAME); !cap.is_null()) {
        return ManagerClient{cap};
      }
    }

    return registry::wait_for(MGR_SERVICE_NAME, registry_ep).transform([](sys::CapId ep) {
      return ManagerClient{ep};
    });
  }

  [[nodiscard]] sys::Result<void> add_driver_devices(
      std::uint32_t driver_id, std::span<const std::uint32_t> local_device_ids) const noexcept {
    if (driver_id == 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    while (!local_device_ids.empty()) {
      std::size_t batch = std::min(local_device_ids.size(), MAX_REGISTER_BATCH);
      AddDriverDevicesReq req{
          .driver_id = driver_id,
          .count = static_cast<std::uint32_t>(batch),
      };
      std::ranges::copy(local_device_ids.first(batch), req.local_device_ids.begin());

      if (auto res = rpc::call_void(m_ep, std::to_underlying(MgrOp::AddDriverDevices), req); !res)
          [[unlikely]] {
        return res;
      }

      local_device_ids = local_device_ids.subspan(batch);
    }

    return {};
  }

  [[nodiscard]] sys::Result<std::uint32_t> register_driver(
      sys::CapId driver_ep, std::span<const std::uint32_t> local_device_ids) const noexcept {
    if (local_device_ids.empty()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    std::size_t first_batch = std::min(local_device_ids.size(), MAX_REGISTER_BATCH);
    RegisterDriverReq req{.count = static_cast<std::uint32_t>(first_batch)};
    std::ranges::copy(local_device_ids.first(first_batch), req.local_device_ids.begin());

    // Grant Mint so blk_mgr can mint per-client badged endpoints on OpenDevice.
    sys::CapTransfer cap{
        .src_cap = driver_ep,
        .rights_mask = sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint,
    };

    auto driver_id = rpc::call<DriverHandleReply>(m_ep, std::to_underlying(MgrOp::RegisterDriver),
                                                  req, std::span{&cap, 1});
    if (!driver_id) [[unlikely]] {
      return std::unexpected(driver_id.error());
    }

    if (local_device_ids.size() > first_batch) {
      if (auto more =
              add_driver_devices(driver_id->driver_id, local_device_ids.subspan(first_batch));
          !more) [[unlikely]] {
        return std::unexpected(more.error());
      }
    }

    return driver_id->driver_id;
  }

  [[nodiscard]] sys::Result<ListReply> list_devices(std::uint32_t start_index = 0) const noexcept {
    return rpc::call<ListReply>(m_ep, std::to_underlying(MgrOp::ListDevices),
                                ListReq{.start_index = start_index});
  }

  [[nodiscard]] sys::Result<DeviceInfo> get_device_info(std::uint32_t global_id) const noexcept {
    return rpc::call<DeviceInfo>(m_ep, std::to_underlying(MgrOp::GetDeviceInfo),
                                 GlobalIdReq{.global_id = global_id});
  }

  [[nodiscard]] sys::Result<OpenedDevice> open_device(std::uint32_t global_id) const noexcept {
    return rpc::call_raw(m_ep, std::to_underlying(MgrOp::OpenDevice),
                         GlobalIdReq{.global_id = global_id})
        .and_then([](const rpc::Reader& r) -> sys::Result<OpenedDevice> {
          auto body = r.read<OpenDeviceReply>();
          sys::CapId driver_ep = r.cap(0);
          r.release_caps(driver_ep.is_null() ? 0 : 1);
          if (!body || driver_ep.is_null()) [[unlikely]] {
            if (!driver_ep.is_null()) {
              (void)sys::cap::remove(sys::NULL_CAP, driver_ep);
            }

            return std::unexpected(body ? sys::Error::InvalidState : body.error());
          }

          return OpenedDevice{
              .driver_ep = driver_ep,
              .local_device_id = body->local_device_id,
              .info = body->info,
          };
        });
  }

  [[nodiscard]] sys::Result<void> release_owner(std::uint64_t owner_badge) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(MgrOp::ReleaseOwner),
                          rpc::OwnerReq{.owner_badge = owner_badge});
  }

  [[nodiscard]] sys::Result<std::uint32_t> watch_devices(sys::CapId notif) const noexcept {
    sys::CapTransfer cap{.src_cap = notif, .rights_mask = sys::CapRights::Write};
    return rpc::call<WatchReply>(m_ep, std::to_underlying(MgrOp::WatchDevices),
                                 std::span<const sys::CapTransfer>{&cap, 1})
        .transform([](const WatchReply& r) { return r.watch_id; });
  }

  [[nodiscard]] sys::Result<void> unwatch_devices(std::uint32_t watch_id) const noexcept {
    return rpc::call_void(m_ep, std::to_underlying(MgrOp::UnwatchDevices),
                          WatchIdReq{.watch_id = watch_id});
  }

  [[nodiscard]] sys::Result<void> remove_driver_devices(
      std::uint32_t driver_id, std::span<const std::uint32_t> local_device_ids) const noexcept {
    if (driver_id == 0) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    while (!local_device_ids.empty()) {
      std::size_t batch = std::min(local_device_ids.size(), MAX_REGISTER_BATCH);
      RemoveDriverDevicesReq req{
          .driver_id = driver_id,
          .count = static_cast<std::uint32_t>(batch),
      };
      std::ranges::copy(local_device_ids.first(batch), req.local_device_ids.begin());

      if (auto res = rpc::call_void(m_ep, std::to_underlying(MgrOp::RemoveDriverDevices), req);
          !res) [[unlikely]] {
        return res;
      }

      local_device_ids = local_device_ids.subspan(batch);
    }

    return {};
  }
};
}  // namespace user::rt::blk
