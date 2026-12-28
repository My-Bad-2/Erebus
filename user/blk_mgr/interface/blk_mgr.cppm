export module erebus.svc.blk_mgr;

export import erebus.containers;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::blk_mgr {
struct GptHeaderInfo {
  std::uint64_t partition_entry_lba{0};
  std::uint32_t num_partition_entries{0};
  std::uint32_t size_of_partition_entry{0};
  std::uint64_t entry_array_bytes{0};
  std::uint64_t entry_array_sectors{0};
};

struct PartitionDesc {
  std::uint32_t index{0};
  bool is_gpt{false};
  std::uint8_t mbr_type{0};
  std::uint64_t start_lba{0};
  std::uint64_t block_count{0};
  std::array<std::uint8_t, 16> type_guid{};
  std::array<std::uint8_t, 16> unique_guid{};
};

// Pure CRC32 (IEEE 802.3) used for GPT header and entry array validation.
[[nodiscard]] std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept;

// Returns true if LBA 0 holds a valid MBR signature with a protective GPT (0xEE) entry.
[[nodiscard]] bool has_protective_mbr(std::span<const std::byte> prefix_bytes,
                                      std::uint32_t block_size) noexcept;

// Validates a single GPT header sector and returns checked entry-array geometry.
[[nodiscard]] std::optional<GptHeaderInfo> inspect_gpt_header(std::span<const std::byte> hdr_sector,
                                                              std::uint64_t expected_hdr_lba,
                                                              std::uint32_t block_size,
                                                              std::uint64_t total_blocks) noexcept;

// Validates a GPT header sector and entry array bytes, appending all valid non-zero entries.
[[nodiscard]] bool parse_gpt_entries(std::span<const std::byte> hdr_sector,
                                     std::uint64_t expected_hdr_lba,
                                     std::span<const std::byte> entry_bytes,
                                     std::uint32_t block_size, std::uint64_t total_blocks,
                                     ulib::Vector<PartitionDesc>& out) noexcept;

// Parses GPT (preferred) or legacy MBR from raw disk prefix bytes starting at LBA 0.
[[nodiscard]] ulib::Vector<PartitionDesc> parse_partitions(std::span<const std::byte> prefix_bytes,
                                                           std::uint32_t block_size,
                                                           std::uint64_t total_blocks) noexcept;

// Parses the backup GPT at the tail of the disk (ending at total_blocks - 1).
[[nodiscard]] ulib::Vector<PartitionDesc> parse_backup_gpt(std::span<const std::byte> suffix_bytes,
                                                           std::uint64_t suffix_start_lba,
                                                           std::uint32_t block_size,
                                                           std::uint64_t total_blocks) noexcept;
}  // namespace user::blk_mgr

export namespace user::blk_mgr {
class BlockManagerService {
  struct DriverEntry : ulib::AvlNode {
    std::uint32_t driver_id{0};
    std::uint64_t owner_badge{0};
    sys::CapId endpoint{sys::NULL_CAP};
  };

  struct DriverTraits {
    [[nodiscard]] static bool less(const DriverEntry& a, const DriverEntry& b) noexcept {
      return a.driver_id < b.driver_id;
    }
  };

  struct DeviceEntry {
    ulib::AvlNode global_node{};
    ulib::AvlNode driver_node{};
    std::uint32_t global_id{0};
    std::uint32_t driver_id{0};
    std::uint32_t local_id{0};
    rt::blk::DeviceInfo info{};
    bool needs_probe{false};
  };
  static_assert(std::is_standard_layout_v<DeviceEntry>);

  struct DeviceGlobalTraits : ulib::AvlMember<DeviceEntry, &DeviceEntry::global_node> {
    [[nodiscard]] static bool less(const DeviceEntry& a, const DeviceEntry& b) noexcept {
      return a.global_id < b.global_id;
    }
  };

  struct DeviceDriverTraits : ulib::AvlMember<DeviceEntry, &DeviceEntry::driver_node> {
    [[nodiscard]] static bool less(const DeviceEntry& a, const DeviceEntry& b) noexcept {
      return a.driver_id != b.driver_id ? a.driver_id < b.driver_id : a.global_id < b.global_id;
    }
  };

  struct WatchEntry : ulib::AvlNode {
    std::uint32_t watch_id{0};
    std::uint64_t owner_badge{0};
    sys::CapId notif{sys::NULL_CAP};
  };

  struct WatchTraits {
    [[nodiscard]] static bool less(const WatchEntry& a, const WatchEntry& b) noexcept {
      return a.watch_id < b.watch_id;
    }
  };

  using DriverTree = ulib::AvlTree<DriverEntry, DriverTraits>;
  using DeviceGlobalTree = ulib::AvlTree<DeviceEntry, DeviceGlobalTraits>;
  using DeviceDriverTree = ulib::AvlTree<DeviceEntry, DeviceDriverTraits>;
  using WatchTree = ulib::AvlTree<WatchEntry, WatchTraits>;

  sys::CapId m_probe_notif{sys::NULL_CAP};
  rt::Mutex m_lock{};
  std::uint32_t m_next_driver_id{1};
  std::uint32_t m_next_global_id{1};
  std::uint32_t m_next_watch_id{1};
  DriverTree m_drivers{};
  DeviceGlobalTree m_devices{};
  DeviceDriverTree m_devices_by_driver{};
  WatchTree m_watchers{};

  [[nodiscard]] DriverEntry* find_driver(std::uint32_t driver_id) noexcept;
  [[nodiscard]] DeviceEntry* find_device(std::uint32_t global_id) noexcept;
  [[nodiscard]] WatchEntry* find_watcher(std::uint32_t watch_id) noexcept;
  void erase_device(DeviceEntry* dev) noexcept;
  void erase_driver(DriverEntry* drv) noexcept;
  void erase_watcher(WatchEntry* w) noexcept;
  void notify_watchers() noexcept;

 public:
  explicit BlockManagerService(sys::CapId probe_notif) noexcept;
  ~BlockManagerService() noexcept;

  BlockManagerService(const BlockManagerService&) = delete;
  BlockManagerService& operator=(const BlockManagerService&) = delete;

  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;

  // Probes any newly registered disks out-of-process and calls CreateSlice on their drivers.
  // Run from a background worker thread (or synchronously in unit tests) to avoid circular RPC
  // deadlocks with single-threaded drivers during RegisterDriver.
  void probe_pending_disks() noexcept;
};
}  // namespace user::blk_mgr
