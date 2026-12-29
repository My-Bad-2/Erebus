export module erebus.host.disk;

import std;
export import erebus.crypto;
export import erebus.orbis;

export namespace host {
constexpr std::uint32_t DEFAULT_SECTOR_SIZE = 512;

// In-memory multi-device BlockTransport with durable/volatile split and deterministic fault
// injection for fuzzing Orbis crash recovery, TxGuard rollback, and hostile disk images.
class MemDisk {
 public:
  struct DeviceBuf {
    std::vector<std::byte> volatile_img{};
    std::vector<std::byte> durable_img{};
    std::uint64_t total_secs{0};
    std::uint32_t sec_sz{DEFAULT_SECTOR_SIZE};
    bool online{true};
    bool read_only{false};
  };

  static constexpr std::size_t MAX_DEVICES = 4;

 private:
  std::array<DeviceBuf, MAX_DEVICES> m_devs{};
  std::uint64_t m_fail_write_after{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t m_fail_read_after{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t m_fail_flush_after{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t m_read_ops{0};
  std::uint64_t m_write_ops{0};
  std::uint64_t m_flush_ops{0};
  std::uint64_t m_discard_ops{0};
  bool m_fdp_enabled{false};
  std::uint64_t m_zns_zone_secs{0};

  [[nodiscard]] DeviceBuf* dev_ptr(std::uint16_t id) noexcept {
    return id < MAX_DEVICES ? &m_devs[id] : nullptr;
  }

  [[nodiscard]] const DeviceBuf* dev_ptr(std::uint16_t id) const noexcept {
    return id < MAX_DEVICES ? &m_devs[id] : nullptr;
  }

 public:
  explicit MemDisk(std::uint64_t blocks = 256,
                   std::uint32_t sec_sz = DEFAULT_SECTOR_SIZE) noexcept {
    init_device(0, blocks, sec_sz);
  }

  void init_device(std::uint16_t id, std::uint64_t blocks,
                   std::uint32_t sec_sz = DEFAULT_SECTOR_SIZE) noexcept {
    if (id >= MAX_DEVICES || sec_sz == 0) {
      return;
    }

    auto& d = m_devs[id];
    d.sec_sz = sec_sz;
    d.total_secs = blocks * (orbis::BLOCK_SIZE / sec_sz);
    std::size_t bytes = static_cast<std::size_t>(d.total_secs) * sec_sz;
    d.volatile_img.assign(bytes, std::byte{0});
    d.durable_img.assign(bytes, std::byte{0});
    d.online = true;
    d.read_only = false;
  }

  void set_online(std::uint16_t id, bool online) noexcept {
    if (auto* d = dev_ptr(id)) {
      d->online = online;
    }
  }

  void set_read_only(std::uint16_t id, bool ro) noexcept {
    if (auto* d = dev_ptr(id)) {
      d->read_only = ro;
    }
  }

  void set_fdp_enabled(bool enabled) noexcept { m_fdp_enabled = enabled; }
  void set_zns_zone_sectors(std::uint64_t secs) noexcept { m_zns_zone_secs = secs; }

  void fail_writes_after(std::uint64_t n) noexcept {
    m_write_ops = 0;
    m_fail_write_after = n;
  }

  void fail_reads_after(std::uint64_t n) noexcept {
    m_read_ops = 0;
    m_fail_read_after = n;
  }

  void fail_flushes_after(std::uint64_t n) noexcept {
    m_flush_ops = 0;
    m_fail_flush_after = n;
  }

  void clear_faults() noexcept {
    m_fail_write_after = std::numeric_limits<std::uint64_t>::max();
    m_fail_read_after = std::numeric_limits<std::uint64_t>::max();
    m_fail_flush_after = std::numeric_limits<std::uint64_t>::max();
  }

  [[nodiscard]] std::uint64_t read_ops() const noexcept { return m_read_ops; }
  [[nodiscard]] std::uint64_t write_ops() const noexcept { return m_write_ops; }
  [[nodiscard]] std::uint64_t flush_ops() const noexcept { return m_flush_ops; }
  [[nodiscard]] std::uint64_t discard_ops() const noexcept { return m_discard_ops; }

  // BlockTransport (primary device 0)
  [[nodiscard]] std::uint32_t sector_size() const noexcept { return m_devs[0].sec_sz; }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return m_devs[0].total_secs; }

  [[nodiscard]] orbis::Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                                 std::span<std::byte> out) noexcept {
    return read_device_sectors(0, lba, count, out);
  }

  [[nodiscard]] orbis::Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<const std::byte> in,
                                                  bool fua) noexcept {
    return write_device_sectors(0, lba, count, in, fua);
  }

  [[nodiscard]] orbis::Result<void> flush() noexcept { return flush_device(0); }

  [[nodiscard]] orbis::Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    return discard_device(0, lba, count);
  }

  // FdpBlockTransport
  [[nodiscard]] bool fdp_enabled() const noexcept { return m_fdp_enabled; }
  [[nodiscard]] orbis::Result<void> write_sectors_hinted(std::uint64_t lba, std::uint32_t count,
                                                         std::span<const std::byte> in, bool fua,
                                                         std::uint16_t) noexcept {
    return write_sectors(lba, count, in, fua);
  }

  // ZnsBlockTransport
  [[nodiscard]] std::uint64_t zns_zone_sectors() const noexcept { return m_zns_zone_secs; }
  [[nodiscard]] orbis::Result<void> zone_reset(std::uint64_t) noexcept { return {}; }

  // MultiDeviceTransport
  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t id) const noexcept {
    const auto* d = dev_ptr(id);
    return (d != nullptr && d->online) ? d->sec_sz : 0;
  }

  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t id) const noexcept {
    const auto* d = dev_ptr(id);
    return (d != nullptr && d->online) ? d->total_secs : 0;
  }

  [[nodiscard]] orbis::Result<void> read_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                        std::uint32_t count,
                                                        std::span<std::byte> out) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr || !d->online) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (m_read_ops >= m_fail_read_after) {
      return std::unexpected(orbis::FsError::IoError);
    }

    std::size_t byte_len = static_cast<std::size_t>(count) * d->sec_sz;
    if (lba > d->total_secs || count > d->total_secs - lba || byte_len > out.size()) {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

    ++m_read_ops;
    if (byte_len > 0) {
      std::memcpy(out.data(), d->volatile_img.data() + lba * d->sec_sz, byte_len);
    }

    return {};
  }

  [[nodiscard]] orbis::Result<void> write_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                         std::uint32_t count,
                                                         std::span<const std::byte> in,
                                                         bool fua) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr || !d->online) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (d->read_only) {
      return std::unexpected(orbis::FsError::ReadOnlyVolume);
    }

    if (m_write_ops >= m_fail_write_after) {
      return std::unexpected(orbis::FsError::IoError);
    }

    std::size_t byte_len = static_cast<std::size_t>(count) * d->sec_sz;
    if (lba > d->total_secs || count > d->total_secs - lba || byte_len > in.size()) {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

    ++m_write_ops;
    if (byte_len > 0) {
      std::memcpy(d->volatile_img.data() + lba * d->sec_sz, in.data(), byte_len);
      if (fua) {
        std::memcpy(d->durable_img.data() + lba * d->sec_sz, in.data(), byte_len);
      }
    }

    return {};
  }

  [[nodiscard]] orbis::Result<void> flush_device(std::uint16_t id) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr || !d->online) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (m_flush_ops >= m_fail_flush_after) {
      return std::unexpected(orbis::FsError::IoError);
    }

    ++m_flush_ops;
    d->durable_img = d->volatile_img;
    return {};
  }

  [[nodiscard]] orbis::Result<void> discard_device(std::uint16_t id, std::uint64_t lba,
                                                   std::uint32_t count) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr || !d->online) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (d->read_only) {
      return std::unexpected(orbis::FsError::ReadOnlyVolume);
    }

    if (lba > d->total_secs || count > d->total_secs - lba) {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

    ++m_discard_ops;
    std::size_t byte_len = static_cast<std::size_t>(count) * d->sec_sz;
    if (byte_len > 0) {
      std::memset(d->volatile_img.data() + lba * d->sec_sz, 0, byte_len);
    }

    return {};
  }

  // Raw image access & manipulation helpers for hostile-disk fuzzing.
  [[nodiscard]] std::uint64_t total_blocks(std::uint16_t id = 0) const noexcept {
    const auto* d = dev_ptr(id);
    return (d != nullptr && d->sec_sz != 0) ? (d->total_secs * d->sec_sz) / orbis::BLOCK_SIZE : 0;
  }

  [[nodiscard]] std::span<std::byte> raw_bytes(std::uint16_t id = 0) noexcept {
    auto* d = dev_ptr(id);
    return d != nullptr ? std::span<std::byte>{d->volatile_img} : std::span<std::byte>{};
  }

  [[nodiscard]] std::span<const std::byte> raw_bytes(std::uint16_t id = 0) const noexcept {
    const auto* d = dev_ptr(id);
    return d != nullptr ? std::span<const std::byte>{d->volatile_img}
                        : std::span<const std::byte>{};
  }

  void load_image(std::span<const std::byte> img, std::uint16_t id = 0) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr) {
      return;
    }

    std::memset(d->volatile_img.data(), 0, d->volatile_img.size());
    std::size_t copy_n = std::min(img.size(), d->volatile_img.size());
    if (copy_n > 0) {
      std::memcpy(d->volatile_img.data(), img.data(), copy_n);
    }

    d->durable_img = d->volatile_img;
  }

  void sync_durable() noexcept {
    for (auto& d : m_devs) {
      d.durable_img = d.volatile_img;
    }
  }

  void simulate_power_loss() noexcept {
    for (auto& d : m_devs) {
      d.volatile_img = d.durable_img;
    }
  }

  void resize_blocks(std::uint64_t new_blocks, std::uint16_t id = 0) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr || d->sec_sz == 0) {
      return;
    }

    d->total_secs = new_blocks * (orbis::BLOCK_SIZE / d->sec_sz);
    std::size_t bytes = static_cast<std::size_t>(d->total_secs) * d->sec_sz;
    if (bytes > d->volatile_img.size()) {
      d->volatile_img.resize(bytes, std::byte{0});
      d->durable_img.resize(bytes, std::byte{0});
    }
  }

  void flip_bit(std::uint64_t block_lba, std::size_t byte_off, std::uint8_t mask = 0x01,
                std::uint16_t id = 0) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr) {
      return;
    }

    std::size_t off = static_cast<std::size_t>(block_lba) * orbis::BLOCK_SIZE + byte_off;
    if (off < d->volatile_img.size()) {
      d->volatile_img[off] ^= std::byte{mask};
      d->durable_img[off] ^= std::byte{mask};
    }
  }

  template <typename T>
  [[nodiscard]] T read_struct(std::uint64_t block_lba, std::uint16_t id = 0) const noexcept {
    T obj{};
    const auto* d = dev_ptr(id);
    if (d == nullptr) {
      return obj;
    }

    std::size_t off = static_cast<std::size_t>(block_lba) * orbis::BLOCK_SIZE;
    if (off + sizeof(T) <= d->volatile_img.size()) {
      std::memcpy(&obj, d->volatile_img.data() + off, sizeof(T));
    }

    return obj;
  }

  template <typename T>
  void write_struct_durable(std::uint64_t block_lba, const T& obj, std::uint16_t id = 0) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr) {
      return;
    }

    std::size_t off = static_cast<std::size_t>(block_lba) * orbis::BLOCK_SIZE;
    if (off + sizeof(T) <= d->volatile_img.size()) {
      std::memcpy(d->volatile_img.data() + off, &obj, sizeof(T));
      std::memcpy(d->durable_img.data() + off, &obj, sizeof(T));
    }
  }

  void fixup_superblock_checksum(std::uint64_t slot_lba, std::uint16_t id = 0) noexcept {
    auto sb = read_struct<orbis::SuperBlock>(slot_lba, id);
    sb.sb_checksum = orbis::compute_superblock_checksum(sb);
    write_struct_durable(slot_lba, sb, id);
  }

  [[nodiscard]] orbis::Checksum128 block_hash128(std::uint64_t block_lba,
                                                 std::uint16_t id = 0) const noexcept {
    const auto* d = dev_ptr(id);
    if (d == nullptr) {
      return {};
    }

    std::size_t off = static_cast<std::size_t>(block_lba) * orbis::BLOCK_SIZE;
    if (off + orbis::BLOCK_SIZE > d->volatile_img.size()) {
      return {};
    }

    return ulib::crypto::Blake3::hash<16>(
        std::span<const std::byte>{d->volatile_img.data() + off, orbis::BLOCK_SIZE});
  }
};

class TrackingCache {
 public:
  std::size_t live_allocs{0};
  std::size_t live_bytes{0};
  std::size_t total_allocs{0};
  std::size_t fail_after{std::numeric_limits<std::size_t>::max()};

  void reset_fault() noexcept {
    total_allocs = 0;
    fail_after = std::numeric_limits<std::size_t>::max();
  }

  void fail_after_allocs(std::size_t n) noexcept {
    total_allocs = 0;
    fail_after = n;
  }

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept {
    if (bytes == 0 || total_allocs >= fail_after) {
      return nullptr;
    }

    // Cap single allocation so hostile metadata lengths cannot trigger spurious ASan OOM aborts.
    if (bytes > 16ull * 1024 * 1024) {
      return nullptr;
    }

    auto* p = new (std::align_val_t{orbis::BLOCK_SIZE}, std::nothrow) std::byte[bytes];
    if (p != nullptr) {
      ++live_allocs;
      ++total_allocs;
      live_bytes += bytes;
    }

    return p;
  }

  void free_aligned(std::byte* ptr, std::size_t bytes) noexcept {
    if (ptr != nullptr) {
      --live_allocs;
      live_bytes -= bytes;
      operator delete[](ptr, std::align_val_t{orbis::BLOCK_SIZE});
    }
  }
};

class DetRuntime {
 public:
  std::uint64_t clock_ns{1'000'000};
  std::uint64_t rng_state{0x9E3779B97F4A7C15ull};
  orbis::MemoryPressure pressure{orbis::MemoryPressure::None};

  explicit DetRuntime(std::uint64_t seed = 0x9E3779B97F4A7C15ull) noexcept : rng_state(seed) {}

  [[nodiscard]] std::uint64_t now_ns() noexcept { return clock_ns += 1000; }

  void fill_random(std::span<std::byte> out) noexcept {
    for (std::byte& b : out) {
      rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
      b = static_cast<std::byte>(rng_state >> 56);
    }
  }

  [[nodiscard]] orbis::MemoryPressure memory_pressure() const noexcept { return pressure; }
};

static_assert(orbis::BlockTransport<MemDisk>);
static_assert(orbis::MultiDeviceTransport<MemDisk>);
static_assert(orbis::FdpBlockTransport<MemDisk>);
static_assert(orbis::ZnsBlockTransport<MemDisk>);
static_assert(orbis::PageCacheBackend<TrackingCache>);
static_assert(orbis::MemoryPressureRuntime<DetRuntime>);

using HostVolume = orbis::Volume<MemDisk, TrackingCache, DetRuntime>;
}  // namespace host
