export module erebus.orbis:registry;

import std;
export import erebus.base;
export import :concepts;
export import :format;

export namespace orbis {
// Single-point descriptor table for redundancy geometry, naming, parsing, and validation.
struct RedundancySpec {
  RedundancyProfile profile;
  std::string_view name;
  std::uint8_t extra_stripes;
  std::uint32_t (*physical_blocks_fn)(std::uint32_t data_blocks) noexcept;
};

namespace detail {
[[nodiscard]] constexpr std::uint32_t phys_identity(std::uint32_t n) noexcept { return n; }
[[nodiscard]] constexpr std::uint32_t phys_mirror2(std::uint32_t n) noexcept { return n * 2; }
[[nodiscard]] constexpr std::uint32_t phys_mirror3(std::uint32_t n) noexcept { return n * 3; }
[[nodiscard]] constexpr std::uint32_t phys_ecrs(std::uint32_t n) noexcept { return n + 1; }

inline constexpr std::array<RedundancySpec, 5> REDUNDANCY_SPECS = {{
    {RedundancyProfile::Single, "single", 0, phys_identity},
    {RedundancyProfile::DupMeta, "dup-meta", 0, phys_identity},
    {RedundancyProfile::Mirror2, "mirror2", 1, phys_mirror2},
    {RedundancyProfile::Mirror3, "mirror3", 2, phys_mirror3},
    {RedundancyProfile::EcRs, "ec-rs", 1, phys_ecrs},
}};

[[nodiscard]] constexpr const RedundancySpec* find_redundancy_spec(
    RedundancyProfile profile) noexcept {
  for (const auto& spec : REDUNDANCY_SPECS) {
    if (spec.profile == profile) {
      return &spec;
    }
  }

  return nullptr;
}
}  // namespace detail

[[nodiscard]] constexpr bool is_valid_redundancy_profile(RedundancyProfile profile) noexcept {
  return detail::find_redundancy_spec(profile) != nullptr;
}

[[nodiscard]] constexpr std::uint8_t redundancy_extra_stripes(RedundancyProfile profile) noexcept {
  const auto* spec = detail::find_redundancy_spec(profile);
  return spec != nullptr ? spec->extra_stripes : 0;
}

[[nodiscard]] constexpr std::uint32_t redundancy_physical_blocks(
    std::uint32_t data_blocks, RedundancyProfile profile) noexcept {
  const auto* spec = detail::find_redundancy_spec(profile);
  return spec != nullptr ? spec->physical_blocks_fn(data_blocks) : data_blocks;
}

[[nodiscard]] constexpr std::string_view redundancy_name(RedundancyProfile profile) noexcept {
  const auto* spec = detail::find_redundancy_spec(profile);
  return spec != nullptr ? spec->name : "unknown";
}

[[nodiscard]] constexpr std::optional<RedundancyProfile> parse_redundancy_profile(
    std::string_view s) noexcept {
  for (const auto& spec : detail::REDUNDANCY_SPECS) {
    if (spec.name == s) {
      return spec.profile;
    }
  }

  return std::nullopt;
}

[[nodiscard]] constexpr std::uint32_t extent_stored_blocks(const ExtentPtr& ext) noexcept {
  if (ext.physical_len == 0 || (ext.physical_len % BLOCK_SIZE) != 0) {
    return 0;
  }

  return redundancy_physical_blocks(ext.physical_len / BLOCK_SIZE, extent_redundancy(ext));
}

[[nodiscard]] constexpr std::uint32_t DecodedExtent::primary_stored_blocks() const noexcept {
  return is_cross_device() ? data_blocks() : extent_stored_blocks(ext);
}

[[nodiscard]] constexpr bool is_valid_alloc_stream(AllocStream stream) noexcept {
  return std::to_underlying(stream) < ALLOC_STREAM_COUNT;
}

[[nodiscard]] constexpr std::string_view alloc_stream_name(AllocStream stream) noexcept {
  constexpr std::array<std::string_view, ALLOC_STREAM_COUNT> NAMES = {"hot", "warm", "cold"};
  auto idx = std::to_underlying(stream);
  return idx < NAMES.size() ? NAMES[idx] : "unknown";
}

[[nodiscard]] constexpr std::optional<AllocStream> parse_alloc_stream(std::string_view s) noexcept {
  if (s == "hot") return AllocStream::Hot;
  if (s == "warm") return AllocStream::Warm;
  if (s == "cold") return AllocStream::Cold;
  return std::nullopt;
}

[[nodiscard]] constexpr bool is_valid_device_tier(DeviceTier tier) noexcept {
  return std::to_underlying(tier) <= std::to_underlying(DeviceTier::ObjectS3);
}

[[nodiscard]] constexpr std::string_view device_tier_name(DeviceTier tier) noexcept {
  constexpr std::array<std::string_view, 4> NAMES = {"nvme", "zns", "hdd", "s3"};
  auto idx = std::to_underlying(tier);
  return idx < NAMES.size() ? NAMES[idx] : "unknown";
}

[[nodiscard]] constexpr std::optional<DeviceTier> parse_device_tier(std::string_view s) noexcept {
  if (s == "nvme") return DeviceTier::NvmeFast;
  if (s == "zns") return DeviceTier::ZnsZone;
  if (s == "hdd") return DeviceTier::CapacityHdd;
  if (s == "s3") return DeviceTier::ObjectS3;
  return std::nullopt;
}

[[nodiscard]] constexpr bool is_valid_device_state(DeviceState state) noexcept {
  return std::to_underlying(state) <= std::to_underlying(DeviceState::Offline);
}

[[nodiscard]] constexpr std::string_view device_state_name(DeviceState state) noexcept {
  constexpr std::array<std::string_view, 4> NAMES = {"online", "degraded", "draining", "offline"};
  auto idx = std::to_underlying(state);
  return idx < NAMES.size() ? NAMES[idx] : "unknown";
}

[[nodiscard]] constexpr bool is_valid_workload_profile(WorkloadProfile profile) noexcept {
  return std::to_underlying(profile) <= std::to_underlying(WorkloadProfile::ArchiveImmutable);
}

[[nodiscard]] constexpr std::string_view workload_profile_name(WorkloadProfile profile) noexcept {
  constexpr std::array<std::string_view, 4> NAMES = {"balanced", "oltp", "bulk", "archive"};
  auto idx = std::to_underlying(profile);
  return idx < NAMES.size() ? NAMES[idx] : "unknown";
}

[[nodiscard]] constexpr std::optional<WorkloadProfile> parse_workload_profile(
    std::string_view s) noexcept {
  if (s == "balanced") return WorkloadProfile::DefaultBalanced;
  if (s == "oltp") return WorkloadProfile::LowLatencyOltp;
  if (s == "bulk") return WorkloadProfile::SequentialBulk;
  if (s == "archive") return WorkloadProfile::ArchiveImmutable;
  return std::nullopt;
}

[[nodiscard]] constexpr bool is_valid_memory_pressure(MemoryPressure level) noexcept {
  return std::to_underlying(level) <= std::to_underlying(MemoryPressure::Critical);
}

[[nodiscard]] constexpr bool is_supported_csum_algo(CsumAlgo algo) noexcept {
  return algo == CsumAlgo::Blake3;
}

[[nodiscard]] constexpr std::string_view csum_algo_name(CsumAlgo algo) noexcept {
  switch (algo) {
    case CsumAlgo::Crc32c:
      return "crc32c";
    case CsumAlgo::XxHash3_128:
      return "xxhash3-128";
    case CsumAlgo::Blake3:
      return "blake3";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view file_type_name(FileType ft) noexcept {
  switch (ft) {
    case FileType::Regular:
      return "file";
    case FileType::Directory:
      return "dir";
    case FileType::Symlink:
      return "symlink";
    case FileType::Unknown:
      return "unknown";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view acl_tag_name(AclTag tag) noexcept {
  switch (tag) {
    case AclTag::Owner:
      return "owner";
    case AclTag::Group:
      return "group";
    case AclTag::Everyone:
      return "everyone";
    case AclTag::User:
      return "user";
    case AclTag::GroupId:
      return "group_id";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view acl_type_name(AclType type) noexcept {
  switch (type) {
    case AclType::Allow:
      return "allow";
    case AclType::Deny:
      return "deny";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view fs_error_name(FsError err) noexcept {
  switch (err) {
    case FsError::Ok:
      return "ok";
    case FsError::IoError:
      return "io_error";
    case FsError::CorruptSuperblock:
      return "corrupt_superblock";
    case FsError::CorruptNode:
      return "corrupt_node";
    case FsError::CorruptWal:
      return "corrupt_wal";
    case FsError::ChecksumMismatch:
      return "checksum_mismatch";
    case FsError::IncompatibleFeature:
      return "incompatible_feature";
    case FsError::ReadOnlyVolume:
      return "read_only_volume";
    case FsError::Immutable:
      return "immutable";
    case FsError::NotFound:
      return "not_found";
    case FsError::AlreadyExists:
      return "already_exists";
    case FsError::NotDirectory:
      return "not_directory";
    case FsError::IsDirectory:
      return "is_directory";
    case FsError::DirectoryNotEmpty:
      return "directory_not_empty";
    case FsError::NoSpace:
      return "no_space";
    case FsError::OutOfMemory:
      return "out_of_memory";
    case FsError::InvalidArgument:
      return "invalid_argument";
    case FsError::NameTooLong:
      return "name_too_long";
    case FsError::OutOfBounds:
      return "out_of_bounds";
    case FsError::Unsupported:
      return "unsupported";
    case FsError::Locked:
      return "locked";
    case FsError::AuthFailed:
      return "auth_failed";
    case FsError::QuotaExceeded:
      return "quota_exceeded";
  }

  return "unknown_error";
}

[[nodiscard]] constexpr bool validate_device_descriptor(const DeviceDescriptor& desc) noexcept {
  if (desc.total_blocks == 0 || desc.sector_size == 0 || desc.sector_size > BLOCK_SIZE ||
      !ulib::maths::is_pow2(desc.sector_size)) {
    return false;
  }

  return is_valid_device_tier(desc.tier) && is_valid_device_state(desc.state);
}
}  // namespace orbis