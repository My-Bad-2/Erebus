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
}  // namespace orbis
