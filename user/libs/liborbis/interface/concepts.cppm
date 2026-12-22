export module erebus.orbis:concepts;

import std;

export namespace orbis {
enum class FsError : std::uint8_t {
  Ok = 0,
  IoError,
  CorruptSuperblock,
  CorruptNode,
  CorruptWal,
  ChecksumMismatch,
  IncompatibleFeature,
  ReadOnlyVolume,
  Immutable,
  NotFound,
  AlreadyExists,
  NotDirectory,
  IsDirectory,
  DirectoryNotEmpty,
  NoSpace,
  OutOfMemory,
  InvalidArgument,
  NameTooLong,
  OutOfBounds,
  Unsupported,
  Locked,
  AuthFailed,
  QuotaExceeded,
};

enum class MemoryPressure : std::uint8_t {
  None = 0,
  Low = 1,
  Medium = 2,
  Critical = 3,
};

template <typename T>
using Result = std::expected<T, FsError>;

template <typename T>
concept BlockTransport =
    requires(T& dev, const T& cdev, std::uint64_t lba, std::uint32_t count,
             std::span<std::byte> out, std::span<const std::byte> in, bool fua) {
      { cdev.sector_size() } noexcept -> std::same_as<std::uint32_t>;
      { cdev.total_sectors() } noexcept -> std::same_as<std::uint64_t>;
      { dev.read_sectors(lba, count, out) } noexcept -> std::same_as<Result<void>>;
      { dev.write_sectors(lba, count, in, fua) } noexcept -> std::same_as<Result<void>>;
      { dev.flush() } noexcept -> std::same_as<Result<void>>;
      { dev.discard(lba, count) } noexcept -> std::same_as<Result<void>>;
    };

template <typename T>
concept PageCacheBackend = requires(T& cache, std::size_t bytes, std::byte* ptr) {
  { cache.alloc_aligned(bytes) } noexcept -> std::same_as<std::byte*>;
  { cache.free_aligned(ptr, bytes) } noexcept -> std::same_as<void>;
};

template <typename T>
concept PlatformRuntime = requires(T& rt, std::span<std::byte> out) {
  { rt.now_ns() } noexcept -> std::same_as<std::uint64_t>;
  { rt.fill_random(out) } noexcept -> std::same_as<void>;
};

template <typename T>
concept MemoryPressureRuntime = PlatformRuntime<T> && requires(const T& rt) {
  { rt.memory_pressure() } noexcept -> std::same_as<MemoryPressure>;
};

// Optional NVMe 2.0+ Flexible Data Placement (FDP) write-stream hints.
template <typename T>
concept FdpBlockTransport =
    BlockTransport<T> &&
    requires(T& dev, const T& cdev, std::uint64_t lba, std::uint32_t count,
             std::span<const std::byte> in, bool fua, std::uint16_t placement_handle) {
      { cdev.fdp_enabled() } noexcept -> std::same_as<bool>;
      {
        dev.write_sectors_hinted(lba, count, in, fua, placement_handle)
      } noexcept -> std::same_as<Result<void>>;
    };

// Optional NVMe Zoned Namespaces (ZNS) zone geometry & reset hooks.
template <typename T>
concept ZnsBlockTransport =
    BlockTransport<T> && requires(T& dev, const T& cdev, std::uint64_t zone_start_lba) {
      { cdev.zns_zone_sectors() } noexcept -> std::same_as<std::uint64_t>;
      { dev.zone_reset(zone_start_lba) } noexcept -> std::same_as<Result<void>>;
    };

// Optional multi-device physical transport routing by device_id (0 = primary).
template <typename T>
concept MultiDeviceTransport =
    BlockTransport<T> &&
    requires(T& dev, const T& cdev, std::uint16_t device_id, std::uint64_t lba, std::uint32_t count,
             std::span<std::byte> out, std::span<const std::byte> in, bool fua) {
      { cdev.device_sector_size(device_id) } noexcept -> std::same_as<std::uint32_t>;
      { cdev.device_total_sectors(device_id) } noexcept -> std::same_as<std::uint64_t>;
      {
        dev.read_device_sectors(device_id, lba, count, out)
      } noexcept -> std::same_as<Result<void>>;
      {
        dev.write_device_sectors(device_id, lba, count, in, fua)
      } noexcept -> std::same_as<Result<void>>;
      { dev.flush_device(device_id) } noexcept -> std::same_as<Result<void>>;
      { dev.discard_device(device_id, lba, count) } noexcept -> std::same_as<Result<void>>;
    };
}  // namespace orbis
