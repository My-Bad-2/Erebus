export module erebus.svc.orbis:admin_protocol;

export import erebus.crypto;
export import erebus.orbis;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::orbis_srv {
inline constexpr std::string_view ADMIN_SERVICE_NAME = "orbis_admin";
inline constexpr rt::registry::ProtocolId ADMIN_PROTOCOL_ID =
    rt::registry::protocol_id("erebus.orbis.admin.v1");

inline constexpr std::string_view PAGER_SERVICE_NAME = "orbis_pager";
inline constexpr rt::registry::ProtocolId PAGER_PROTOCOL_ID =
    rt::registry::protocol_id("erebus.orbis.pager.v1");

struct MaintenanceStats {
  std::uint64_t ticks{0};
  std::uint64_t pressure_polls{0};
  std::uint64_t checkpoints{0};
  std::uint64_t gc_runs{0};
  std::uint64_t dedup_runs{0};
  std::uint64_t scrub_runs{0};
  std::uint64_t tier_migrate_runs{0};
  std::uint64_t hotplug_events{0};
};

struct DispatcherStats {
  std::uint64_t general_ops{0};
  std::uint64_t pager_ops{0};
  std::uint64_t admin_ops{0};
  std::uint64_t doorbell_ops{0};
  std::uint64_t high_priority_grants{0};
  std::uint64_t general_lane_ios{0};
  std::uint64_t pager_lane_ios{0};
  std::uint64_t backing_vmo_shootdowns{0};
  MaintenanceStats maint{};
};

struct MaintenanceConfig {
  std::uint64_t tick_ns{1'000'000'000};           // 1 s wake cadence
  std::uint64_t sleep_slice_ns{250'000'000};      // 250 ms interruptible slice
  std::uint64_t checkpoint_interval_ticks{5};     // 5 s idle dirty-epoch flush
  std::uint64_t gc_interval_ticks{15};            // 15 s incremental GC
  std::uint64_t dedup_interval_ticks{30};         // 30 s incremental dedup
  std::uint64_t scrub_interval_ticks{60};         // 60 s incremental scrub
  std::uint64_t tier_migrate_interval_ticks{20};  // 20 s incremental hot/cold tier migration
  std::uint32_t gc_max_relocate_blocks{64};
  std::uint32_t dedup_max_extents{32};
  std::uint64_t scrub_max_extents{64};
  std::uint32_t tier_migrate_max_extents{16};
  std::uint32_t tier_migrate_max_blocks{128};
  bool auto_mem_pressure{false};  // Poll sys::mem::info() when enabled in production
};

enum class AdminOp : std::uint32_t {
  SetStoragePolicy = 1,
  GetStoragePolicy = 2,
  ClearStoragePolicy = 3,
  SetQuota = 4,
  GetQuota = 5,
  ClearQuota = 6,
  RecomputeQuota = 7,
  EnableVerity = 8,
  MeasureVerity = 9,
  VerifyVerity = 10,
  DedupInode = 11,
  DedupScan = 12,
  GcSegments = 13,
  ShrinkVolume = 14,
  Fsck = 15,
  Scrub = 16,
  RegisterDevice = 17,
  SetDeviceState = 18,
  GetDeviceInfo = 19,
  DeviceCount = 20,
  UnlockVolume = 21,
  LockVolume = 22,
  SetVolumeCompression = 23,
  SetStrictConfidential = 24,
  MemoryPressure = 25,
  GetStats = 26,
  ReadVerityDescriptor = 27,
  CompactFile = 28,
  ExtentCount = 29,
  SetStreamHint = 30,
  ClearStreamHint = 31,
  SegmentLiveBlocks = 32,
  EvacuateSegment = 33,
  GetAllocStats = 34,
  GetCacheStats = 35,
  DropCaches = 36,
  SetDirtyThrottle = 37,
  GetDirtyThrottle = 38,
  GetVolumeInfo = 39,
  AttachDevice = 40,
  DetachDevice = 41,
  ConfigureTransport = 42,
  OpenSnapshotMount = 43,
  CloseSnapshotMount = 44,
  EvacuateDevice = 45,
  RemoveDevice = 46,
  MigrateTiers = 47,
  GrowVolume = 48,
  RotateKek = 49,
};

struct InodeReq {
  std::uint64_t ino{0};
};
static_assert(rt::rpc::Payload<InodeReq>);

struct SetStoragePolicyReq {
  std::uint64_t ino{0};
  orbis::StoragePolicyVal policy{};
};
static_assert(rt::rpc::Payload<SetStoragePolicyReq>);

struct StoragePolicyReply {
  std::uint8_t present{0};
  std::array<std::uint8_t, 7> reserved{};
  orbis::StoragePolicyVal policy{};
};
static_assert(rt::rpc::Payload<StoragePolicyReply>);

struct SetQuotaReq {
  std::uint64_t quota_id{0};
  std::uint64_t soft_limit_bytes{0};
  std::uint64_t hard_limit_bytes{0};
  std::uint64_t inode_limit{0};
};
static_assert(rt::rpc::Payload<SetQuotaReq>);

struct QuotaIdReq {
  std::uint64_t quota_id{0};
};
static_assert(rt::rpc::Payload<QuotaIdReq>);

struct QuotaReply {
  std::uint8_t present{0};
  std::array<std::uint8_t, 7> reserved{};
  orbis::QuotaVal quota{};
};
static_assert(rt::rpc::Payload<QuotaReply>);

struct VerityDigestReply {
  orbis::Checksum256 digest{};
};
static_assert(rt::rpc::Payload<VerityDigestReply>);

struct VerityDescriptorReply {
  orbis::FsVerityDescriptor desc{};
};
static_assert(rt::rpc::Payload<VerityDescriptorReply>);

struct CountReply {
  std::uint64_t count{0};
};
static_assert(rt::rpc::Payload<CountReply>);

struct SetStreamHintReq {
  std::uint64_t ino{0};
  orbis::AllocStream stream{orbis::AllocStream::Warm};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rt::rpc::Payload<SetStreamHintReq>);

struct SegmentIdReq {
  std::uint64_t seg_id{0};
};
static_assert(rt::rpc::Payload<SegmentIdReq>);

struct EvacuateSegmentReq {
  std::uint64_t seg_id{0};
  std::uint8_t relocate_metadata{1};
  std::uint8_t checkpoint{1};
  std::array<std::uint8_t, 6> reserved{};
};
static_assert(rt::rpc::Payload<EvacuateSegmentReq>);

struct DedupReq {
  std::uint64_t ino{0};
  std::uint32_t max_extents{64};
  std::uint32_t reserved{0};
};
static_assert(rt::rpc::Payload<DedupReq>);

struct DedupReply {
  orbis::DedupStats stats{};
};
static_assert(rt::rpc::Payload<DedupReply>);

struct GcReq {
  std::uint32_t max_segments{1};
  std::uint32_t max_relocate_blocks{256};
  std::uint8_t min_free_percent{25};
  std::uint8_t relocate_metadata{1};
  std::uint8_t checkpoint{1};
  std::uint8_t reserved{0};
  std::uint16_t device_id{0};
  std::array<std::uint8_t, 6> reserved1{};
};
static_assert(rt::rpc::Payload<GcReq>);

struct EvacuateDeviceReq {
  std::uint16_t device_id{0};
  std::array<std::uint8_t, 6> reserved{};
  std::uint64_t max_blocks{0};
};
static_assert(rt::rpc::Payload<EvacuateDeviceReq>);

struct EvacuateDeviceReply {
  orbis::DeviceEvacuateStats stats{};
};
static_assert(rt::rpc::Payload<EvacuateDeviceReply>);

struct MigrateTiersReq {
  std::uint32_t max_extents{32};
  std::uint32_t max_blocks{256};
  std::uint8_t checkpoint{1};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rt::rpc::Payload<MigrateTiersReq>);

struct MigrateTiersReply {
  orbis::TierMigrateStats stats{};
};
static_assert(rt::rpc::Payload<MigrateTiersReply>);

struct GrowReq {
  std::uint64_t new_total_blocks{0};
};
static_assert(rt::rpc::Payload<GrowReq>);

struct GrowReply {
  orbis::GrowStats stats{};
};
static_assert(rt::rpc::Payload<GrowReply>);

struct RotateKekReq {
  orbis::VolumeKey old_kek{};
  orbis::VolumeKey new_kek{};
};
static_assert(rt::rpc::Payload<RotateKekReq>);

struct GcReply {
  orbis::GcStats stats{};
};
static_assert(rt::rpc::Payload<GcReply>);

struct ShrinkReq {
  std::uint64_t new_total_blocks{0};
};
static_assert(rt::rpc::Payload<ShrinkReq>);

struct ShrinkReply {
  orbis::ShrinkStats stats{};
};
static_assert(rt::rpc::Payload<ShrinkReply>);

struct ScrubReq {
  std::uint64_t max_extents{0};
  std::uint8_t verify_data_checksums{1};
  std::uint8_t verify_snapshots{1};
  std::uint8_t bypass_cache{1};
  std::array<std::uint8_t, 5> reserved{};
};
static_assert(rt::rpc::Payload<ScrubReq>);

struct ScrubReply {
  orbis::ScrubStats stats{};
};
static_assert(rt::rpc::Payload<ScrubReply>);

struct RegisterDeviceReq {
  orbis::DeviceDescriptor desc{};
};
static_assert(rt::rpc::Payload<RegisterDeviceReq>);

struct SetDeviceStateReq {
  std::uint16_t device_id{0};
  orbis::DeviceState state{orbis::DeviceState::Online};
  std::array<std::uint8_t, 5> reserved{};
};
static_assert(rt::rpc::Payload<SetDeviceStateReq>);

struct DeviceIdReq {
  std::uint16_t device_id{0};
  std::array<std::uint8_t, 6> reserved{};
};
static_assert(rt::rpc::Payload<DeviceIdReq>);

struct DeviceInfoReply {
  orbis::DeviceDescriptor desc{};
};
static_assert(rt::rpc::Payload<DeviceInfoReply>);

using DeviceCountReply = CountReply;

struct AttachDeviceReq {
  std::uint16_t device_id{0};
  std::array<std::uint8_t, 2> reserved0{};
  std::uint32_t local_device_id{0};
  std::uint64_t io_window_bytes{0};
  rt::blk::DeviceInfo info{};
};
static_assert(rt::rpc::Payload<AttachDeviceReq>);

struct ConfigureTransportReq {
  std::uint16_t device_id{0};
  std::uint8_t set_fdp{0};
  std::uint8_t fdp_enabled{0};
  std::uint8_t set_zns{0};
  std::array<std::uint8_t, 3> reserved{};
  std::uint64_t zns_zone_sectors{0};
};
static_assert(rt::rpc::Payload<ConfigureTransportReq>);

struct UnlockVolumeReq {
  orbis::VolumeKey kek{};
};
static_assert(rt::rpc::Payload<UnlockVolumeReq>);

struct SetCompressionReq {
  orbis::CompressionCodec codec{orbis::CompressionCodec::None};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rt::rpc::Payload<SetCompressionReq>);

struct SetBoolReq {
  std::uint8_t enabled{0};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rt::rpc::Payload<SetBoolReq>);

struct PressureReq {
  orbis::MemoryPressure level{orbis::MemoryPressure::None};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rt::rpc::Payload<PressureReq>);

struct PressureReply {
  std::uint64_t flushed_dirty_pages{0};
  std::uint64_t reclaimed_clean_pages{0};
  std::uint8_t synced_epoch{0};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rt::rpc::Payload<PressureReply>);

struct AllocStatsReply {
  orbis::SegmentAllocStats stats{};
};
static_assert(rt::rpc::Payload<AllocStatsReply>);

struct CacheStatsReply {
  orbis::BlockCacheStats stats{};
};
static_assert(rt::rpc::Payload<CacheStatsReply>);

struct DirtyThrottleMsg {
  std::uint64_t max_epoch_age_ns{5'000'000'000};
  std::uint8_t soft_dirty_percent{50};
  std::uint8_t hard_dirty_percent{75};
  std::uint8_t enabled{0};
  std::uint8_t auto_checkpoint{0};
  std::array<std::uint8_t, 4> reserved{};
};
static_assert(rt::rpc::Payload<DirtyThrottleMsg>);

struct VolumeInfoReply {
  std::uint64_t total_blocks{0};
  std::uint64_t free_blocks{0};
  std::uint64_t user_free_blocks{0};
  std::uint64_t reserved_blocks{0};
  std::uint64_t generation{0};
  std::uint64_t incompat_flags{0};
  std::uint64_t ro_compat_flags{0};
  std::uint64_t compat_flags{0};
  std::uint32_t policy_flags{0};
  orbis::EncAlgo enc_algo{orbis::EncAlgo::None};
  orbis::CompressionCodec default_compression{orbis::CompressionCodec::None};
  std::uint8_t read_only{0};
  std::uint8_t encrypted{0};
  std::uint8_t unlocked{0};
  std::uint8_t dup_meta{0};
  std::uint8_t rmap_loaded_from_disk{0};
  std::array<std::uint8_t, 3> reserved{};
  std::array<char, 64> label{};
};
static_assert(rt::rpc::Payload<VolumeInfoReply>);

struct SnapshotMountReq {
  std::uint32_t snap_id{0};
};
static_assert(rt::rpc::Payload<SnapshotMountReq>);

struct SnapshotMountReply {
  std::uint32_t snap_id{0};
};
static_assert(rt::rpc::Payload<SnapshotMountReply>);

struct OpenedSnapshotMount {
  std::uint32_t snap_id{0};
  sys::CapId endpoint{sys::NULL_CAP};
};

struct AdminStatsReply {
  orbis::WritebackStats writeback{};
  std::uint64_t meta_self_heals{0};
  std::uint64_t data_self_heals{0};
  std::uint64_t rmap_entries{0};
  std::uint64_t device_count{0};
  DispatcherStats dispatcher{};
};
static_assert(rt::rpc::Payload<AdminStatsReply>);

class AdminClient {
  sys::CapId m_ep{sys::NULL_CAP};

 public:
  constexpr explicit AdminClient(sys::CapId ep) noexcept : m_ep{ep} {}

  [[nodiscard]] sys::Result<void> set_storage_policy(
      std::uint64_t ino, const orbis::StoragePolicyVal& policy) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::SetStoragePolicy),
                              SetStoragePolicyReq{.ino = ino, .policy = policy});
  }

  [[nodiscard]] sys::Result<StoragePolicyReply> get_storage_policy(
      std::uint64_t ino) const noexcept {
    return rt::rpc::call<StoragePolicyReply>(m_ep, std::to_underlying(AdminOp::GetStoragePolicy),
                                             InodeReq{.ino = ino});
  }

  [[nodiscard]] sys::Result<void> clear_storage_policy(std::uint64_t ino) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::ClearStoragePolicy),
                              InodeReq{.ino = ino});
  }

  [[nodiscard]] sys::Result<void> set_quota(const SetQuotaReq& req) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::SetQuota), req);
  }

  [[nodiscard]] sys::Result<QuotaReply> get_quota(std::uint64_t quota_id) const noexcept {
    return rt::rpc::call<QuotaReply>(m_ep, std::to_underlying(AdminOp::GetQuota),
                                     QuotaIdReq{.quota_id = quota_id});
  }

  [[nodiscard]] sys::Result<void> clear_quota(std::uint64_t quota_id) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::ClearQuota),
                              QuotaIdReq{.quota_id = quota_id});
  }

  [[nodiscard]] sys::Result<orbis::QuotaVal> recompute_quota(
      std::uint64_t quota_id) const noexcept {
    return rt::rpc::call<QuotaReply>(m_ep, std::to_underlying(AdminOp::RecomputeQuota),
                                     QuotaIdReq{.quota_id = quota_id})
        .transform([](const QuotaReply& r) { return r.quota; });
  }

  [[nodiscard]] sys::Result<orbis::Checksum256> enable_verity(std::uint64_t ino) const noexcept {
    return rt::rpc::call<VerityDigestReply>(m_ep, std::to_underlying(AdminOp::EnableVerity),
                                            InodeReq{.ino = ino})
        .transform([](const VerityDigestReply& r) { return r.digest; });
  }

  [[nodiscard]] sys::Result<orbis::Checksum256> measure_verity(std::uint64_t ino) const noexcept {
    return rt::rpc::call<VerityDigestReply>(m_ep, std::to_underlying(AdminOp::MeasureVerity),
                                            InodeReq{.ino = ino})
        .transform([](const VerityDigestReply& r) { return r.digest; });
  }

  [[nodiscard]] sys::Result<void> verify_verity(std::uint64_t ino) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::VerifyVerity),
                              InodeReq{.ino = ino});
  }

  [[nodiscard]] sys::Result<orbis::FsVerityDescriptor> read_verity_descriptor(
      std::uint64_t ino) const noexcept {
    return rt::rpc::call<VerityDescriptorReply>(
               m_ep, std::to_underlying(AdminOp::ReadVerityDescriptor), InodeReq{.ino = ino})
        .transform([](const VerityDescriptorReply& r) { return r.desc; });
  }

  [[nodiscard]] sys::Result<std::uint64_t> compact_file(std::uint64_t ino) const noexcept {
    return rt::rpc::call<CountReply>(m_ep, std::to_underlying(AdminOp::CompactFile),
                                     InodeReq{.ino = ino})
        .transform([](const CountReply& r) { return r.count; });
  }

  [[nodiscard]] sys::Result<std::uint64_t> extent_count(std::uint64_t ino) const noexcept {
    return rt::rpc::call<CountReply>(m_ep, std::to_underlying(AdminOp::ExtentCount),
                                     InodeReq{.ino = ino})
        .transform([](const CountReply& r) { return r.count; });
  }

  [[nodiscard]] sys::Result<void> set_stream_hint(std::uint64_t ino,
                                                  orbis::AllocStream stream) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::SetStreamHint),
                              SetStreamHintReq{.ino = ino, .stream = stream});
  }

  [[nodiscard]] sys::Result<void> clear_stream_hint(std::uint64_t ino) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::ClearStreamHint),
                              InodeReq{.ino = ino});
  }

  [[nodiscard]] sys::Result<std::uint64_t> segment_live_blocks(
      std::uint64_t seg_id) const noexcept {
    return rt::rpc::call<CountReply>(m_ep, std::to_underlying(AdminOp::SegmentLiveBlocks),
                                     SegmentIdReq{.seg_id = seg_id})
        .transform([](const CountReply& r) { return r.count; });
  }

  [[nodiscard]] sys::Result<orbis::GcStats> evacuate_segment(
      std::uint64_t seg_id, bool relocate_metadata = true, bool checkpoint = true) const noexcept {
    return rt::rpc::call<GcReply>(
               m_ep, std::to_underlying(AdminOp::EvacuateSegment),
               EvacuateSegmentReq{.seg_id = seg_id,
                                  .relocate_metadata = static_cast<std::uint8_t>(relocate_metadata),
                                  .checkpoint = static_cast<std::uint8_t>(checkpoint)})
        .transform([](const GcReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<orbis::DedupStats> dedup_inode(
      std::uint64_t ino, std::uint32_t max_extents = 64) const noexcept {
    return rt::rpc::call<DedupReply>(m_ep, std::to_underlying(AdminOp::DedupInode),
                                     DedupReq{.ino = ino, .max_extents = max_extents})
        .transform([](const DedupReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<orbis::DedupStats> dedup_scan(
      std::uint32_t max_extents = 64) const noexcept {
    return rt::rpc::call<DedupReply>(m_ep, std::to_underlying(AdminOp::DedupScan),
                                     DedupReq{.ino = 0, .max_extents = max_extents})
        .transform([](const DedupReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<orbis::GcStats> gc_segments(const GcReq& req = {}) const noexcept {
    return rt::rpc::call<GcReply>(m_ep, std::to_underlying(AdminOp::GcSegments), req)
        .transform([](const GcReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<orbis::ShrinkStats> shrink_volume(
      std::uint64_t new_total_blocks) const noexcept {
    return rt::rpc::call<ShrinkReply>(m_ep, std::to_underlying(AdminOp::ShrinkVolume),
                                      ShrinkReq{.new_total_blocks = new_total_blocks})
        .transform([](const ShrinkReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<void> fsck() const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::Fsck));
  }

  [[nodiscard]] sys::Result<orbis::ScrubStats> scrub(const ScrubReq& req = {}) const noexcept {
    return rt::rpc::call<ScrubReply>(m_ep, std::to_underlying(AdminOp::Scrub), req)
        .transform([](const ScrubReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<void> register_device(
      const orbis::DeviceDescriptor& desc) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::RegisterDevice),
                              RegisterDeviceReq{.desc = desc});
  }

  [[nodiscard]] sys::Result<void> set_device_state(std::uint16_t device_id,
                                                   orbis::DeviceState state) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::SetDeviceState),
                              SetDeviceStateReq{.device_id = device_id, .state = state});
  }

  [[nodiscard]] sys::Result<orbis::DeviceDescriptor> get_device_info(
      std::uint16_t device_id) const noexcept {
    return rt::rpc::call<DeviceInfoReply>(m_ep, std::to_underlying(AdminOp::GetDeviceInfo),
                                          DeviceIdReq{.device_id = device_id})
        .transform([](const DeviceInfoReply& r) { return r.desc; });
  }

  [[nodiscard]] sys::Result<std::uint64_t> device_count() const noexcept {
    return rt::rpc::call<DeviceCountReply>(m_ep, std::to_underlying(AdminOp::DeviceCount))
        .transform([](const DeviceCountReply& r) { return r.count; });
  }

  [[nodiscard]] sys::Result<void> attach_device(std::uint16_t device_id,
                                                const rt::blk::OpenedDevice& opened,
                                                std::uint64_t io_window_bytes = 0) const noexcept {
    if (device_id == 0 || opened.driver_ep.is_null()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    AttachDeviceReq req{
        .device_id = device_id,
        .local_device_id = opened.local_device_id,
        .io_window_bytes = io_window_bytes,
        .info = opened.info,
    };
    std::array<sys::CapTransfer, 1> caps{
        sys::CapTransfer{
            .src_cap = opened.driver_ep,
            .rights_mask = sys::CapRights::ClientCall | sys::CapRights::Grant,
        },
    };
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::AttachDevice), req, caps);
  }

  [[nodiscard]] sys::Result<void> detach_device(std::uint16_t device_id) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::DetachDevice),
                              DeviceIdReq{.device_id = device_id});
  }

  [[nodiscard]] sys::Result<void> configure_transport(
      const ConfigureTransportReq& req) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::ConfigureTransport), req);
  }

  [[nodiscard]] sys::Result<void> unlock_volume(const orbis::VolumeKey& kek) const noexcept {
    UnlockVolumeReq req{.kek = kek};
    auto r = rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::UnlockVolume), req);
    ulib::crypto::secure_zero(req.kek);
    if (auto* buf = sys::ipc::default_buffer(); buf != nullptr) {
      ulib::crypto::secure_zero(std::as_writable_bytes(std::span{buf->overflow_words}));
    }

    return r;
  }

  [[nodiscard]] sys::Result<void> lock_volume() const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::LockVolume));
  }

  [[nodiscard]] sys::Result<void> set_volume_compression(
      orbis::CompressionCodec codec) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::SetVolumeCompression),
                              SetCompressionReq{.codec = codec});
  }

  [[nodiscard]] sys::Result<void> set_strict_confidential(bool enabled) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::SetStrictConfidential),
                              SetBoolReq{.enabled = static_cast<std::uint8_t>(enabled ? 1 : 0)});
  }

  [[nodiscard]] sys::Result<PressureReply> memory_pressure(
      orbis::MemoryPressure level) const noexcept {
    return rt::rpc::call<PressureReply>(m_ep, std::to_underlying(AdminOp::MemoryPressure),
                                        PressureReq{.level = level});
  }

  [[nodiscard]] sys::Result<orbis::SegmentAllocStats> get_alloc_stats() const noexcept {
    return rt::rpc::call<AllocStatsReply>(m_ep, std::to_underlying(AdminOp::GetAllocStats))
        .transform([](const AllocStatsReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<orbis::BlockCacheStats> get_cache_stats() const noexcept {
    return rt::rpc::call<CacheStatsReply>(m_ep, std::to_underlying(AdminOp::GetCacheStats))
        .transform([](const CacheStatsReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<void> drop_caches() const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::DropCaches));
  }

  [[nodiscard]] sys::Result<void> set_dirty_throttle(
      const orbis::DirtyThrottlePolicy& policy) const noexcept {
    return rt::rpc::call_void(
        m_ep, std::to_underlying(AdminOp::SetDirtyThrottle),
        DirtyThrottleMsg{
            .max_epoch_age_ns = policy.max_epoch_age_ns,
            .soft_dirty_percent = policy.soft_dirty_percent,
            .hard_dirty_percent = policy.hard_dirty_percent,
            .enabled = static_cast<std::uint8_t>(policy.enabled ? 1 : 0),
            .auto_checkpoint = static_cast<std::uint8_t>(policy.auto_checkpoint ? 1 : 0),
        });
  }

  [[nodiscard]] sys::Result<orbis::DirtyThrottlePolicy> get_dirty_throttle() const noexcept {
    return rt::rpc::call<DirtyThrottleMsg>(m_ep, std::to_underlying(AdminOp::GetDirtyThrottle))
        .transform([](const DirtyThrottleMsg& m) {
          return orbis::DirtyThrottlePolicy{
              .soft_dirty_percent = m.soft_dirty_percent,
              .hard_dirty_percent = m.hard_dirty_percent,
              .max_epoch_age_ns = m.max_epoch_age_ns,
              .enabled = m.enabled != 0,
              .auto_checkpoint = m.auto_checkpoint != 0,
          };
        });
  }

  [[nodiscard]] sys::Result<VolumeInfoReply> get_volume_info() const noexcept {
    return rt::rpc::call<VolumeInfoReply>(m_ep, std::to_underlying(AdminOp::GetVolumeInfo));
  }

  [[nodiscard]] sys::Result<OpenedSnapshotMount> open_snapshot_mount(
      std::uint32_t snap_id) const noexcept {
    auto reader = rt::rpc::call_raw(m_ep, std::to_underlying(AdminOp::OpenSnapshotMount),
                                    SnapshotMountReq{.snap_id = snap_id});
    if (!reader) [[unlikely]] {
      return std::unexpected(reader.error());
    }

    auto body = reader->read<SnapshotMountReply>();
    sys::CapId ep = reader->cap(0);
    if (!body || ep.is_null() || body->snap_id == 0) [[unlikely]] {
      reader->release_caps(0);
      return std::unexpected(body ? sys::Error::InvalidState : body.error());
    }

    reader->release_caps(1);
    return OpenedSnapshotMount{.snap_id = body->snap_id, .endpoint = ep};
  }

  [[nodiscard]] sys::Result<void> close_snapshot_mount(std::uint32_t snap_id) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::CloseSnapshotMount),
                              SnapshotMountReq{.snap_id = snap_id});
  }

  [[nodiscard]] sys::Result<orbis::DeviceEvacuateStats> evacuate_device(
      std::uint16_t device_id, std::uint64_t max_blocks = 0) const noexcept {
    return rt::rpc::call<EvacuateDeviceReply>(
               m_ep, std::to_underlying(AdminOp::EvacuateDevice),
               EvacuateDeviceReq{.device_id = device_id, .max_blocks = max_blocks})
        .transform([](const EvacuateDeviceReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<void> remove_device(std::uint16_t device_id) const noexcept {
    return rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::RemoveDevice),
                              DeviceIdReq{.device_id = device_id});
  }

  [[nodiscard]] sys::Result<orbis::TierMigrateStats> migrate_tiers(
      const MigrateTiersReq& req = {}) const noexcept {
    return rt::rpc::call<MigrateTiersReply>(m_ep, std::to_underlying(AdminOp::MigrateTiers), req)
        .transform([](const MigrateTiersReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<orbis::GrowStats> grow_volume(
      std::uint64_t new_total_blocks = 0) const noexcept {
    return rt::rpc::call<GrowReply>(m_ep, std::to_underlying(AdminOp::GrowVolume),
                                    GrowReq{.new_total_blocks = new_total_blocks})
        .transform([](const GrowReply& r) { return r.stats; });
  }

  [[nodiscard]] sys::Result<void> rotate_kek(const orbis::VolumeKey& old_kek,
                                             const orbis::VolumeKey& new_kek) const noexcept {
    RotateKekReq req{.old_kek = old_kek, .new_kek = new_kek};
    auto r = rt::rpc::call_void(m_ep, std::to_underlying(AdminOp::RotateKek), req);
    ulib::crypto::secure_zero(req.old_kek);
    ulib::crypto::secure_zero(req.new_kek);
    if (auto* buf = sys::ipc::default_buffer(); buf != nullptr) {
      ulib::crypto::secure_zero(std::as_writable_bytes(std::span{buf->overflow_words}));
    }

    return r;
  }

  [[nodiscard]] sys::Result<AdminStatsReply> get_stats() const noexcept {
    return rt::rpc::call<AdminStatsReply>(m_ep, std::to_underlying(AdminOp::GetStats));
  }
};
}  // namespace user::orbis_srv
