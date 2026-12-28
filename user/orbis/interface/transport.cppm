export module erebus.svc.orbis:transport;

export import erebus.containers;
export import erebus.crypto;
export import erebus.orbis;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::orbis_srv {
enum class IoLane : std::uint8_t {
  General = 0,
  Pager = 1,
};

class BlkTransport {
 public:
  static constexpr std::size_t DEFAULT_IO_WINDOW_BYTES = 256 * 1024;  // 64 x 4 KiB DMA window
  static constexpr std::size_t PAGER_IO_WINDOW_BYTES = 64 * 1024;     // Dedicated pager lane window
  static constexpr std::size_t MAX_PIPELINE_SLOTS = 16;

  class ScopedLane {
    IoLane m_prev{IoLane::General};

   public:
    explicit ScopedLane(IoLane lane) noexcept : m_prev(BlkTransport::set_current_lane(lane)) {}
    ScopedLane(const ScopedLane&) = delete;
    ScopedLane& operator=(const ScopedLane&) = delete;
    ~ScopedLane() noexcept { (void)BlkTransport::set_current_lane(m_prev); }
  };

 private:
  struct IoLaneState {
    rt::Mutex lock{};
    rt::blk::QueueSession queue{};
    rt::UniqueCap io_vmo{};
    std::byte* io_buf{nullptr};
    std::size_t io_buf_bytes{0};
    std::uint32_t buf_id{0};
    std::uint64_t next_tag{1};

    [[nodiscard]] bool is_open() const noexcept { return queue.is_open() && io_buf != nullptr; }
    void close(sys::CapId driver_ep) noexcept;
  };

  struct DeviceChannel : ulib::AvlNode {
    std::uint16_t device_id{0};
    rt::UniqueCap driver_ep{};
    rt::blk::DeviceInfo info{};
    std::array<IoLaneState, 2> lanes{};
    bool has_pager_queue{false};
    bool fdp_on{false};
    std::uint64_t zns_zone_secs{0};

    [[nodiscard]] bool is_open() const noexcept { return lanes[0].is_open(); }
    [[nodiscard]] bool is_read_only() const noexcept {
      return rt::blk::has_flag(info.flags, rt::blk::DeviceFlags::ReadOnly);
    }

    void close() noexcept;
  };

  struct ChannelTraits {
    [[nodiscard]] static bool less(const DeviceChannel& a, const DeviceChannel& b) noexcept {
      return a.device_id < b.device_id;
    }
  };

  using ChannelTree = ulib::AvlTree<DeviceChannel, ChannelTraits>;

  DeviceChannel* m_primary{nullptr};
  ChannelTree m_secondary{};
  std::size_t m_device_count{0};
  std::atomic<std::uint64_t> m_general_ios{0};
  std::atomic<std::uint64_t> m_pager_ios{0};

  [[nodiscard]] IoLaneState& select_lane(DeviceChannel& ch) noexcept;
  [[nodiscard]] static sys::Result<void> open_lane(IoLaneState& lane, sys::CapId driver_ep,
                                                   std::uint32_t local_device_id,
                                                   std::size_t io_window_bytes) noexcept;

  [[nodiscard]] DeviceChannel* find_channel(std::uint16_t device_id) noexcept;
  [[nodiscard]] const DeviceChannel* find_channel(std::uint16_t device_id) const noexcept;

  [[nodiscard]] static sys::Result<DeviceChannel*> open_channel(
      std::uint16_t device_id, rt::blk::OpenedDevice opened, std::size_t io_window_bytes) noexcept;
  [[nodiscard]] static orbis::Result<void> submit_and_verify(
      IoLaneState& lane, const rt::blk::SqEntry& sqe, std::uint32_t expected_blocks) noexcept;

  [[nodiscard]] orbis::Result<void> transfer_channel(
      DeviceChannel& ch, IoLaneState& lane, bool is_write, std::uint64_t lba, std::uint32_t count,
      std::span<std::byte> read_out, std::span<const std::byte> write_in, rt::blk::IoFlags io_flags,
      std::uint16_t placement_handle) noexcept;
  [[nodiscard]] orbis::Result<void> read_channel(DeviceChannel& ch, std::uint64_t lba,
                                                 std::uint32_t count,
                                                 std::span<std::byte> out) noexcept;
  [[nodiscard]] orbis::Result<void> write_channel(DeviceChannel& ch, std::uint64_t lba,
                                                  std::uint32_t count,
                                                  std::span<const std::byte> in, bool fua,
                                                  std::uint16_t placement_handle) noexcept;
  [[nodiscard]] orbis::Result<void> flush_channel(DeviceChannel& ch) noexcept;
  [[nodiscard]] orbis::Result<void> discard_channel(DeviceChannel& ch, std::uint64_t lba,
                                                    std::uint32_t count) noexcept;
  [[nodiscard]] orbis::Result<void> zone_reset_channel(DeviceChannel& ch,
                                                       std::uint64_t zone_start_lba) noexcept;

 public:
  [[nodiscard]] static IoLane current_lane() noexcept;
  static IoLane set_current_lane(IoLane lane) noexcept;

  [[nodiscard]] bool has_dedicated_pager_queue(std::uint16_t device_id = 0) const noexcept {
    const DeviceChannel* ch = find_channel(device_id);
    return ch != nullptr && ch->has_pager_queue;
  }

  [[nodiscard]] std::uint64_t general_lane_ios() const noexcept {
    return m_general_ios.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint64_t pager_lane_ios() const noexcept {
    return m_pager_ios.load(std::memory_order_relaxed);
  }
  BlkTransport() noexcept = default;
  BlkTransport(const BlkTransport&) = delete;
  BlkTransport& operator=(const BlkTransport&) = delete;

  BlkTransport(BlkTransport&& other) noexcept;
  BlkTransport& operator=(BlkTransport&& other) noexcept;
  ~BlkTransport() noexcept { close(); }

  [[nodiscard]] static sys::Result<BlkTransport> open(
      rt::blk::OpenedDevice opened, std::size_t io_window_bytes = DEFAULT_IO_WINDOW_BYTES) noexcept;

  [[nodiscard]] sys::Result<void> attach_device(
      std::uint16_t device_id, rt::blk::OpenedDevice opened,
      std::size_t io_window_bytes = DEFAULT_IO_WINDOW_BYTES) noexcept;
  void detach_device(std::uint16_t device_id) noexcept;
  void close() noexcept;

  [[nodiscard]] bool is_open() const noexcept {
    return m_primary != nullptr && m_primary->is_open();
  }

  [[nodiscard]] bool is_device_open(std::uint16_t device_id) const noexcept {
    const DeviceChannel* ch = find_channel(device_id);
    return ch != nullptr && ch->is_open();
  }

  [[nodiscard]] std::size_t attached_device_count() const noexcept { return m_device_count; }
  [[nodiscard]] bool is_read_only() const noexcept {
    return m_primary != nullptr && m_primary->is_read_only();
  }

  [[nodiscard]] const rt::blk::DeviceInfo& device_info(std::uint16_t device_id = 0) const noexcept {
    static constexpr rt::blk::DeviceInfo EMPTY{};
    const DeviceChannel* ch = find_channel(device_id);
    return ch != nullptr ? ch->info : EMPTY;
  }

  void set_fdp_enabled(bool enabled, std::uint16_t device_id = 0) noexcept {
    if (DeviceChannel* ch = find_channel(device_id); ch != nullptr) {
      ch->fdp_on = enabled;
    }
  }

  void set_zns_zone_sectors(std::uint64_t zone_sectors, std::uint16_t device_id = 0) noexcept {
    if (DeviceChannel* ch = find_channel(device_id); ch != nullptr) {
      ch->zns_zone_secs = zone_sectors;
    }
  }

  // BlockTransport (primary device 0)
  [[nodiscard]] std::uint32_t sector_size() const noexcept {
    return m_primary != nullptr ? m_primary->info.block_size : 0;
  }

  [[nodiscard]] std::uint64_t total_sectors() const noexcept {
    return m_primary != nullptr ? m_primary->info.block_count : 0;
  }

  [[nodiscard]] orbis::Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                                 std::span<std::byte> out) noexcept;
  [[nodiscard]] orbis::Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<const std::byte> in, bool fua) noexcept;
  [[nodiscard]] orbis::Result<void> flush() noexcept;
  [[nodiscard]] orbis::Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept;

  // FdpBlockTransport
  [[nodiscard]] bool fdp_enabled(std::uint16_t device_id = 0) const noexcept {
    const DeviceChannel* ch = find_channel(device_id);
    return ch != nullptr && ch->fdp_on;
  }

  [[nodiscard]] orbis::Result<void> write_sectors_hinted(std::uint64_t lba, std::uint32_t count,
                                                         std::span<const std::byte> in, bool fua,
                                                         std::uint16_t placement_handle) noexcept;
  [[nodiscard]] orbis::Result<void> write_device_sectors_hinted(
      std::uint16_t device_id, std::uint64_t lba, std::uint32_t count,
      std::span<const std::byte> in, bool fua, std::uint16_t placement_handle) noexcept;

  // ZnsBlockTransport
  [[nodiscard]] std::uint64_t zns_zone_sectors(std::uint16_t device_id = 0) const noexcept {
    const DeviceChannel* ch = find_channel(device_id);
    return ch != nullptr ? ch->zns_zone_secs : 0;
  }

  [[nodiscard]] orbis::Result<void> zone_reset(std::uint64_t zone_start_lba) noexcept;
  [[nodiscard]] orbis::Result<void> zone_reset_device(std::uint16_t device_id,
                                                      std::uint64_t zone_start_lba) noexcept;

  // MultiDeviceTransport (arbitrary device_id 0..65535)
  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t device_id) const noexcept;
  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t device_id) const noexcept;
  [[nodiscard]] orbis::Result<void> read_device_sectors(std::uint16_t device_id, std::uint64_t lba,
                                                        std::uint32_t count,
                                                        std::span<std::byte> out) noexcept;
  [[nodiscard]] orbis::Result<void> write_device_sectors(std::uint16_t device_id, std::uint64_t lba,
                                                         std::uint32_t count,
                                                         std::span<const std::byte> in,
                                                         bool fua) noexcept;
  [[nodiscard]] orbis::Result<void> flush_device(std::uint16_t device_id) noexcept;
  [[nodiscard]] orbis::Result<void> discard_device(std::uint16_t device_id, std::uint64_t lba,
                                                   std::uint32_t count) noexcept;
};
static_assert(orbis::BlockTransport<BlkTransport>);
static_assert(orbis::MultiDeviceTransport<BlkTransport>);
static_assert(orbis::FdpBlockTransport<BlkTransport>);
static_assert(orbis::ZnsBlockTransport<BlkTransport>);

// PageCache with an intrusive singly-linked free-page stack (no fixed pool cap; bounded solely
// by `m_max_bytes`).
class PageCache {
 public:
  static constexpr std::size_t DEFAULT_MAX_BYTES = std::numeric_limits<std::size_t>::max();
  static constexpr std::size_t SMALL_ALIGN =
      std::max<std::size_t>(std::hardware_destructive_interference_size, alignof(std::max_align_t));

 private:
  struct PooledPage {
    PooledPage* next{nullptr};
  };

  std::size_t m_max_bytes{DEFAULT_MAX_BYTES};
  std::size_t m_allocated_bytes{0};
  std::size_t m_pooled_bytes{0};
  std::size_t m_allocation_count{0};
  PooledPage* m_pool_head{nullptr};
  std::size_t m_pool_count{0};

  void evict_pool_for(std::size_t needed) noexcept;

 public:
  explicit constexpr PageCache(std::size_t max_bytes = DEFAULT_MAX_BYTES) noexcept
      : m_max_bytes(max_bytes) {}

  PageCache(const PageCache&) = delete;
  PageCache& operator=(const PageCache&) = delete;
  ~PageCache() noexcept { purge_pool_secure(); }

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept;
  void free_aligned(std::byte* ptr, std::size_t bytes) noexcept;
  void purge_pool() noexcept;
  void purge_pool_secure() noexcept;

  [[nodiscard]] constexpr std::size_t allocated_bytes() const noexcept { return m_allocated_bytes; }
  [[nodiscard]] constexpr std::size_t pooled_bytes() const noexcept { return m_pooled_bytes; }
  [[nodiscard]] constexpr std::size_t pooled_pages() const noexcept { return m_pool_count; }
  [[nodiscard]] constexpr std::size_t allocation_count() const noexcept {
    return m_allocation_count;
  }
};
static_assert(orbis::PageCacheBackend<PageCache>);

class Runtime {
 private:
  rt::SpinLock m_rng_lock{};
  ulib::crypto::ChaChaRng m_rng{};
  std::atomic<orbis::MemoryPressure> m_pressure{orbis::MemoryPressure::None};

 public:
  Runtime() noexcept;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  [[nodiscard]] std::uint64_t now_ns() noexcept;
  void fill_random(std::span<std::byte> out) noexcept;

  [[nodiscard]] orbis::MemoryPressure memory_pressure() const noexcept {
    return m_pressure.load(std::memory_order_acquire);
  }

  void set_memory_pressure(orbis::MemoryPressure level) noexcept {
    m_pressure.store(level, std::memory_order_release);
  }
};
static_assert(orbis::MemoryPressureRuntime<Runtime>);

[[nodiscard]] bool is_orbis_partition(const rt::blk::DeviceInfo& info) noexcept;
[[nodiscard]] orbis::Result<bool> is_blank_partition(BlkTransport& transport) noexcept;
}  // namespace user::orbis_srv
