export module erebus.orbis:volume_policy;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
namespace detail {
inline constexpr PolicyFieldMask ALL_POLICY_FIELDS =
    PolicyFieldMask::Profile | PolicyFieldMask::Compression | PolicyFieldMask::Stream |
    PolicyFieldMask::Tier | PolicyFieldMask::Redundancy | PolicyFieldMask::DedupOptIn |
    PolicyFieldMask::StrictConfidential;

[[nodiscard]] constexpr bool validate_storage_policy(const StoragePolicyVal& policy) noexcept {
  if (policy.version != 1 || (policy.mask & ~ALL_POLICY_FIELDS) != PolicyFieldMask::None ||
      policy.reserved0 != 0 || policy.dedup_opt_in > 1 || policy.strict_confidential > 1) {
    return false;
  }

  if (std::to_underlying(policy.profile) > std::to_underlying(WorkloadProfile::ArchiveImmutable)) {
    return false;
  }

  if (policy.compression != CompressionCodec::None && policy.compression != CompressionCodec::Lz4) {
    return false;
  }

  if (std::to_underlying(policy.preferred_stream) >= ALLOC_STREAM_COUNT) {
    return false;
  }

  if (std::to_underlying(policy.target_tier) > std::to_underlying(DeviceTier::ObjectS3)) {
    return false;
  }

  if (std::to_underlying(policy.redundancy) > std::to_underlying(RedundancyProfile::EcRs)) {
    return false;
  }

  return true;
}

[[nodiscard]] constexpr bool validate_device_descriptor(const DeviceDescriptor& desc) noexcept {
  if (desc.total_blocks == 0 || desc.sector_size == 0 || desc.sector_size > BLOCK_SIZE ||
      !ulib::maths::is_pow2(desc.sector_size)) {
    return false;
  }

  if (std::to_underlying(desc.tier) > std::to_underlying(DeviceTier::ObjectS3)) {
    return false;
  }

  if (std::to_underlying(desc.state) > std::to_underlying(DeviceState::Offline)) {
    return false;
  }

  return true;
}
}  // namespace detail

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::refresh_device_caches() noexcept {
  m_fdp_ruhs = {0, 1, 2};
  std::optional<std::uint16_t> first_online{};
  std::array<bool, 4> found{};
  m_tier_device_cache = {0, 0, 0, 0};

  m_devices.range(0, std::numeric_limits<std::uint16_t>::max(),
                  [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
                    if (id == 0) {
                      m_fdp_ruhs[static_cast<std::size_t>(AllocStream::Hot)] = desc.fdp_ruh_hot;
                      m_fdp_ruhs[static_cast<std::size_t>(AllocStream::Warm)] = desc.fdp_ruh_warm;
                      m_fdp_ruhs[static_cast<std::size_t>(AllocStream::Cold)] = desc.fdp_ruh_cold;
                    }

                    if (desc.state != DeviceState::Online) {
                      return true;
                    }

                    if (!first_online) {
                      first_online = id;
                    }

                    std::size_t t = std::to_underlying(desc.tier);
                    if (t < m_tier_device_cache.size() && !found[t]) {
                      m_tier_device_cache[t] = id;
                      found[t] = true;
                    }

                    return true;
                  });

  DeviceDescriptor dev0{};
  bool dev0_online = m_devices.get(0, dev0) && dev0.state == DeviceState::Online;
  std::uint16_t fallback = dev0_online ? std::uint16_t{0} : first_online.value_or(0);
  for (std::size_t t = 0; t < m_tier_device_cache.size(); ++t) {
    if (!found[t]) {
      m_tier_device_cache[t] = fallback;
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::init_primary_device_descriptor() noexcept {
  DeviceDescriptor dev0{};
  dev0.device_id = 0;
  dev0.tier = DeviceTier::NvmeFast;
  dev0.state = DeviceState::Online;
  dev0.caps = DeviceCapFlags::Trim;
  dev0.total_blocks = m_total_blocks;
  dev0.sector_size = m_dev.sector_size();
  dev0.dev_uuid = m_sb.uuid;

  if constexpr (FdpBlockTransport<Dev>) {
    if (m_dev.fdp_enabled()) {
      dev0.caps |= DeviceCapFlags::Fdp;
    }
  }

  if constexpr (ZnsBlockTransport<Dev>) {
    std::uint64_t zsecs = m_dev.zns_zone_sectors();
    if (zsecs > 0) {
      dev0.tier = DeviceTier::ZnsZone;
      dev0.caps |= DeviceCapFlags::Zns;
      if (auto spb = sectors_per_block(); spb && *spb > 0) {
        dev0.zone_blocks = static_cast<std::uint32_t>(zsecs / *spb);
      }
    }
  }

  (void)m_devices.insert(0, dev0);
  refresh_device_caches();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<TreePtr> Volume<Dev, Cache, Rt>::build_device_table_tree(std::uint64_t next_gen) noexcept {
  TreeAllocator alloc{*this, AllocClass::Reclaim, false, /*snapshot_aware=*/false};
  return m_tree.bulk_load_sorted(
      [&](auto&& add_item) noexcept -> Result<void> {
        Result<void> err{};
        m_devices.range(
            0, std::numeric_limits<std::uint16_t>::max(),
            [&](const std::uint16_t& id, const DeviceDescriptor& desc) noexcept {
              if (auto r = add_item(device_desc_key(id), std::as_bytes(std::span{&desc, 1})); !r) {
                err = r;
                return false;
              }

              return true;
            });
        return err;
      },
      next_gen, alloc);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::load_device_table() noexcept {
  m_devices.clear();
  if (m_sb.device_table_ptr.empty()) {
    init_primary_device_descriptor();
    return {};
  }

  FsError load_err = FsError::Ok;
  Key lo = device_desc_key(0);
  Key hi = device_desc_key(std::numeric_limits<std::uint16_t>::max());
  auto r = m_tree.scan_range(
      m_sb.device_table_ptr, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
        if (raw.size() != sizeof(DeviceDescriptor)) {
          load_err = FsError::CorruptNode;
          return false;
        }

        DeviceDescriptor desc{};
        std::memcpy(&desc, raw.data(), sizeof(desc));
        if (desc.device_id != k.offset_or_hash || !detail::validate_device_descriptor(desc)) {
          load_err = FsError::CorruptNode;
          return false;
        }

        if (!m_devices.insert(desc.device_id, desc)) {
          load_err = FsError::OutOfMemory;
          return false;
        }

        return true;
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (load_err != FsError::Ok) {
    return std::unexpected(load_err);
  }

  DeviceDescriptor dev0{};
  if (!m_devices.get(0, dev0)) {
    init_primary_device_descriptor();
  } else {
    refresh_device_caches();
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::register_device(const DeviceDescriptor& desc) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!detail::validate_device_descriptor(desc)) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (desc.device_id == 0 && desc.state == DeviceState::Offline) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (!m_devices.insert(desc.device_id, desc)) {
    return std::unexpected(FsError::OutOfMemory);
  }

  if (desc.device_id != 0) {
    if (auto slot = get_or_create_sec_alloc(desc.device_id); !slot) {
      return std::unexpected(slot.error());
    }
  }

  refresh_device_caches();
  m_devices_dirty = true;
  m_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_device_state(std::uint16_t device_id,
                                                      DeviceState state) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (std::to_underlying(state) > std::to_underlying(DeviceState::Offline)) {
    return std::unexpected(FsError::InvalidArgument);
  }

  if (device_id == 0 && state == DeviceState::Offline) {
    return std::unexpected(FsError::InvalidArgument);
  }

  DeviceDescriptor desc{};
  if (!m_devices.get(device_id, desc)) {
    return std::unexpected(FsError::NotFound);
  }

  desc.state = state;
  if (!m_devices.insert(device_id, desc)) {
    return std::unexpected(FsError::OutOfMemory);
  }

  refresh_device_caches();
  m_devices_dirty = true;
  m_dirty = true;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<DeviceDescriptor> Volume<Dev, Cache, Rt>::device_descriptor(
    std::uint16_t device_id) const noexcept {
  DeviceDescriptor desc{};
  if (!m_devices.get(device_id, desc)) {
    return std::unexpected(FsError::NotFound);
  }

  return desc;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::uint16_t Volume<Dev, Cache, Rt>::select_device_for_tier(DeviceTier tier) const noexcept {
  std::size_t t = std::to_underlying(tier);
  if (t < m_tier_device_cache.size()) {
    return m_tier_device_cache[t];
  }

  return 0;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
void Volume<Dev, Cache, Rt>::apply_stream_hint_from_policy(
    std::uint64_t ino, const StoragePolicyVal& policy) noexcept {
  if (erebus::has_flag(policy.mask, PolicyFieldMask::Stream)) {
    (void)m_inode_stream_hint.insert(ino, policy.preferred_stream);
  } else if (erebus::has_flag(policy.mask, PolicyFieldMask::Profile)) {
    if (policy.profile == WorkloadProfile::LowLatencyOltp) {
      (void)m_inode_stream_hint.insert(ino, AllocStream::Hot);
    } else if (policy.profile == WorkloadProfile::SequentialBulk ||
               policy.profile == WorkloadProfile::ArchiveImmutable) {
      (void)m_inode_stream_hint.insert(ino, AllocStream::Cold);
    }
  }
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<StoragePolicyVal>> Volume<Dev, Cache, Rt>::read_storage_policy(
    std::uint64_t ino) noexcept {
  std::array<std::byte, sizeof(StoragePolicyVal)> raw{};
  auto r = get_main_record(storage_policy_key(ino), raw);
  if (!r) {
    if (r.error() == FsError::NotFound) {
      return std::nullopt;
    }

    return std::unexpected(r.error());
  }

  if (r->second != sizeof(StoragePolicyVal)) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  StoragePolicyVal pol{};
  std::memcpy(&pol, raw.data(), sizeof(pol));
  if (!detail::validate_storage_policy(pol)) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  return pol;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::inherit_parent_policy(std::uint64_t parent_ino,
                                                           std::uint64_t child_ino,
                                                           std::uint64_t gen,
                                                           AllocClass cls) noexcept {
  auto pol = read_storage_policy(parent_ino);
  if (!pol) {
    return std::unexpected(pol.error());
  }

  if (!*pol) {
    return {};
  }

  if (auto r = put_main_record(storage_policy_key(child_ino), std::as_bytes(std::span{&(**pol), 1}),
                               gen, cls);
      !r) {
    return r;
  }

  apply_stream_hint_from_policy(child_ino, **pol);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_storage_policy(std::uint64_t ino,
                                                        const StoragePolicyVal& policy) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (!detail::validate_storage_policy(policy)) [[unlikely]] {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = put_main_record(storage_policy_key(ino), std::as_bytes(std::span{&policy, 1}), gen,
                               AllocClass::User);
      !r) {
    return r;
  }

  m_dirty = true;
  if (auto c = tx.commit(); !c) {
    return c;
  }

  apply_stream_hint_from_policy(ino, policy);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<StoragePolicyVal>> Volume<Dev, Cache, Rt>::get_storage_policy(
    std::uint64_t ino) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  return read_storage_policy(ino);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::clear_storage_policy(std::uint64_t ino) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (auto m = check_mutable(*inode); !m) {
    return m;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = erase_main_record(storage_policy_key(ino), gen, AllocClass::Reclaim);
      !r && r.error() != FsError::NotFound) {
    return r;
  }

  m_dirty = true;
  if (auto c = tx.commit(); !c) {
    return c;
  }

  clear_inode_stream_hint(ino);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::optional<QuotaVal>> Volume<Dev, Cache, Rt>::get_quota(std::uint64_t quota_id) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  std::array<std::byte, sizeof(QuotaVal)> raw{};
  auto r = get_main_record(quota_key(quota_id), raw);
  if (!r) {
    if (r.error() == FsError::NotFound) {
      return std::nullopt;
    }

    return std::unexpected(r.error());
  }

  if (r->second != sizeof(QuotaVal)) [[unlikely]] {
    return std::unexpected(FsError::CorruptNode);
  }

  QuotaVal q{};
  std::memcpy(&q, raw.data(), sizeof(q));
  return q;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<QuotaVal> Volume<Dev, Cache, Rt>::recompute_quota(std::uint64_t quota_id) noexcept {
  if (!m_mounted) {
    return std::unexpected(FsError::InvalidArgument);
  }

  QuotaVal q{};
  if (auto cur = get_quota(quota_id); cur && *cur) {
    q = **cur;
  }

  q.exclusive_bytes = 0;
  q.shared_bytes = 0;
  q.inode_count = 0;

  Key lo{};
  lo.object_id = FIRST_USER_INODE_ID;
  lo.record_type = RecordType::Inode;
  Key hi{};
  hi.object_id = std::numeric_limits<std::uint64_t>::max();
  hi.offset_or_hash = std::numeric_limits<std::uint64_t>::max();
  hi.disambiguator = std::numeric_limits<std::uint16_t>::max();
  hi.snapshot_id = std::numeric_limits<std::uint32_t>::max();
  hi.record_type = static_cast<RecordType>(0xFF);

  std::uint64_t cur_ino = 0;
  bool cur_matches = false;
  FsError scan_err = FsError::Ok;

  auto r = m_tree.scan_range(
      m_sb.main_root, lo, hi, [&](const Key& k, std::span<const std::byte> raw) noexcept {
        auto dec = decode_val(raw);
        if (!dec) {
          scan_err = FsError::CorruptNode;
          return false;
        }

        if (k.record_type == RecordType::Inode) {
          if (dec->second.size() != sizeof(InodeVal)) {
            scan_err = FsError::CorruptNode;
            return false;
          }

          InodeVal ino{};
          std::memcpy(&ino, dec->second.data(), sizeof(ino));
          cur_ino = k.object_id;
          cur_matches = (quota_id == VOLUME_QUOTA_ID) || (ino.uid == quota_id);
          if (cur_matches) {
            ++q.inode_count;
            if (ino.blocks == 0 && ino.size > 0) {
              q.exclusive_bytes += ino.size;
            }
          }
        } else if (k.record_type == RecordType::Extent && k.object_id == cur_ino && cur_matches) {
          if (dec->second.size() != sizeof(ExtentPtr)) {
            scan_err = FsError::CorruptNode;
            return false;
          }

          if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
            return true;
          }

          ExtentPtr ext{};
          std::memcpy(&ext, dec->second.data(), sizeof(ext));
          if (ext.physical_len == 0) {
            return true;
          }

          RefcountVal rc{};
          bool shared =
              ext.device_id == 0 && m_refcounts.get(ext.physical_lba, rc) && rc.refcount > 1;
          if (shared) {
            q.shared_bytes += ext.physical_len;
          } else {
            q.exclusive_bytes += ext.physical_len;
          }
        }

        return true;
      });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (scan_err != FsError::Ok) {
    return std::unexpected(scan_err);
  }

  return q;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::set_quota(std::uint64_t quota_id,
                                               std::uint64_t soft_limit_bytes,
                                               std::uint64_t hard_limit_bytes,
                                               std::uint64_t inode_limit) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  if (hard_limit_bytes > 0 && soft_limit_bytes > hard_limit_bytes) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto computed = recompute_quota(quota_id);
  if (!computed) {
    return std::unexpected(computed.error());
  }

  QuotaVal q = *computed;
  q.soft_limit_bytes = soft_limit_bytes;
  q.hard_limit_bytes = hard_limit_bytes;
  q.inode_limit = inode_limit;

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  m_sb.ro_compat_flags |= static_cast<std::uint64_t>(RoCompatFlags::Quotas);
  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = put_main_record(quota_key(quota_id), std::as_bytes(std::span{&q, 1}), gen,
                               AllocClass::User);
      !r) {
    return r;
  }

  m_dirty = true;
  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::clear_quota(std::uint64_t quota_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return r;
  }

  std::uint64_t gen = m_sb.generation + 1;
  if (auto r = erase_main_record(quota_key(quota_id), gen, AllocClass::Reclaim);
      !r && r.error() != FsError::NotFound) {
    return r;
  }

  m_dirty = true;
  return tx.commit();
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::quota_check_and_bill_bytes(std::uint32_t uid,
                                                                std::int64_t excl_delta,
                                                                std::int64_t shared_delta,
                                                                std::uint64_t gen,
                                                                AllocClass cls) noexcept {
  if (!quotas_enabled() || (excl_delta == 0 && shared_delta == 0)) {
    return {};
  }

  auto apply_one = [&](std::uint64_t qid) noexcept -> Result<void> {
    auto existing = get_quota(qid);
    if (!existing) {
      return std::unexpected(existing.error());
    }

    if (!*existing) {
      return {};
    }

    QuotaVal q = **existing;
    auto apply_signed = [](std::uint64_t cur,
                           std::int64_t delta) noexcept -> std::optional<std::uint64_t> {
      if (delta >= 0) {
        return ulib::maths::checked_add(cur, static_cast<std::uint64_t>(delta));
      }

      std::uint64_t sub = static_cast<std::uint64_t>(-delta);
      return cur > sub ? cur - sub : 0;
    };

    auto next_excl = apply_signed(q.exclusive_bytes, excl_delta);
    auto next_shared = apply_signed(q.shared_bytes, shared_delta);
    auto next_total = (next_excl && next_shared)
                          ? ulib::maths::checked_add(*next_excl, *next_shared)
                          : std::nullopt;
    if (!next_excl || !next_shared || !next_total) [[unlikely]] {
      return std::unexpected(FsError::QuotaExceeded);
    }

    std::int64_t net_delta = excl_delta + shared_delta;
    if (cls != AllocClass::Reclaim && net_delta > 0 && q.hard_limit_bytes > 0 &&
        *next_total > q.hard_limit_bytes) {
      return std::unexpected(FsError::QuotaExceeded);
    }

    q.exclusive_bytes = *next_excl;
    q.shared_bytes = *next_shared;
    return put_main_record(quota_key(qid), std::as_bytes(std::span{&q, 1}), gen, cls);
  };

  if (auto r = apply_one(VOLUME_QUOTA_ID); !r) {
    return r;
  }

  if (uid != 0) {
    return apply_one(uid);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::quota_check_and_bill_inode(std::uint32_t uid,
                                                                std::int64_t delta,
                                                                std::uint64_t gen,
                                                                AllocClass cls) noexcept {
  if (!quotas_enabled() || delta == 0) {
    return {};
  }

  auto apply_one = [&](std::uint64_t qid) noexcept -> Result<void> {
    auto existing = get_quota(qid);
    if (!existing) {
      return std::unexpected(existing.error());
    }

    if (!*existing) {
      return {};
    }

    QuotaVal q = **existing;
    if (delta > 0) {
      auto next_cnt = ulib::maths::checked_add(q.inode_count, static_cast<std::uint64_t>(delta));
      if (!next_cnt ||
          (cls != AllocClass::Reclaim && q.inode_limit > 0 && *next_cnt > q.inode_limit)) {
        return std::unexpected(FsError::QuotaExceeded);
      }

      q.inode_count = *next_cnt;
    } else {
      std::uint64_t sub = static_cast<std::uint64_t>(-delta);
      q.inode_count = q.inode_count > sub ? q.inode_count - sub : 0;
    }

    return put_main_record(quota_key(qid), std::as_bytes(std::span{&q, 1}), gen, cls);
  };

  if (auto r = apply_one(VOLUME_QUOTA_ID); !r) {
    return r;
  }

  if (uid != 0) {
    return apply_one(uid);
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::quota_free_extent(std::uint32_t owner_uid,
                                                       const ExtentPtr& ext,
                                                       std::uint64_t gen) noexcept {
  if (ext.physical_len == 0 || ext.physical_lba == 0) {
    return {};
  }

  RefcountVal before_rc{};
  bool was_shared = quotas_enabled() && ext.device_id == 0 &&
                    m_refcounts.get(ext.physical_lba, before_rc) && before_rc.refcount > 1;
  if (auto r = free_blocks_on(ext.device_id, ext.physical_lba, extent_stored_blocks(ext),
                              ext.generation);
      !r) {
    return r;
  }

  if (!quotas_enabled()) {
    return {};
  }

  auto len = static_cast<std::int64_t>(ext.physical_len);
  if (auto q = quota_check_and_bill_bytes(owner_uid, was_shared ? 0 : -len, was_shared ? -len : 0,
                                          gen, AllocClass::Reclaim);
      !q) {
    return q;
  }

  // If refcount just dropped 2 -> 1, transition the single surviving owner shared -> exclusive.
  if (was_shared) {
    RefcountVal after_rc{};
    if (!m_refcounts.get(ext.physical_lba, after_rc) || after_rc.refcount <= 1) {
      std::optional<std::uint64_t> survivor_ino{};
      RmapKey lo{ext.physical_lba, 0, 0, 0};
      RmapKey hi{ext.physical_lba, std::numeric_limits<std::uint64_t>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 std::numeric_limits<std::uint16_t>::max()};
      m_rmap.range(lo, hi, [&](const RmapKey& rk, const std::uint32_t&) noexcept {
        survivor_ino = rk.object_id;
        return false;
      });
      if (survivor_ino) {
        if (auto surv = read_inode(*survivor_ino); surv) {
          return quota_check_and_bill_bytes(surv->uid, len, -len, gen, AllocClass::Reclaim);
        }
      }
    }
  }

  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::quota_transfer_inode(const InodeVal& inode,
                                                          std::uint32_t new_uid,
                                                          std::uint64_t gen) noexcept {
  if (!quotas_enabled() || inode.uid == new_uid) {
    return {};
  }

  std::int64_t excl_bytes = 0;
  std::int64_t shared_bytes = 0;

  if (inode.blocks == 0) {
    excl_bytes = static_cast<std::int64_t>(inode.size);
  } else {
    Key lo = extent_key(inode.object_id, 0, 0);
    Key hi = extent_key(inode.object_id, std::numeric_limits<std::uint64_t>::max(),
                        std::numeric_limits<std::uint16_t>::max());
    FsError scan_err = FsError::Ok;
    if (auto sc =
            m_tree.scan_range(m_sb.main_root, lo, hi,
                              [&](const Key&, std::span<const std::byte> raw) noexcept {
                                auto dec = decode_val(raw);
                                if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
                                  scan_err = FsError::CorruptNode;
                                  return false;
                                }

                                if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten)) {
                                  return true;
                                }

                                ExtentPtr ext{};
                                std::memcpy(&ext, dec->second.data(), sizeof(ext));
                                if (ext.physical_len == 0) {
                                  return true;
                                }

                                RefcountVal rc{};
                                if (m_refcounts.get(ext.physical_lba, rc) && rc.refcount > 1) {
                                  shared_bytes += static_cast<std::int64_t>(ext.physical_len);
                                } else {
                                  excl_bytes += static_cast<std::int64_t>(ext.physical_len);
                                }

                                return true;
                              });
        !sc) {
      return sc;
    }

    if (scan_err != FsError::Ok) {
      return std::unexpected(scan_err);
    }
  }

  // Only update individual UID records; VOLUME_QUOTA_ID totals remain unchanged.
  auto update_uid = [&](std::uint32_t uid, std::int64_t ino_d, std::int64_t ex_d, std::int64_t sh_d,
                        bool enforce) noexcept -> Result<void> {
    if (uid == 0) {
      return {};
    }

    auto existing = get_quota(uid);
    if (!existing) {
      return std::unexpected(existing.error());
    }

    if (!*existing) {
      return {};
    }

    QuotaVal q = **existing;
    auto apply_signed = [](std::uint64_t cur,
                           std::int64_t delta) noexcept -> std::optional<std::uint64_t> {
      if (delta >= 0) {
        return ulib::maths::checked_add(cur, static_cast<std::uint64_t>(delta));
      }

      std::uint64_t sub = static_cast<std::uint64_t>(-delta);
      return cur > sub ? cur - sub : 0;
    };

    auto next_ino = apply_signed(q.inode_count, ino_d);
    auto next_ex = apply_signed(q.exclusive_bytes, ex_d);
    auto next_sh = apply_signed(q.shared_bytes, sh_d);
    auto next_tot =
        (next_ex && next_sh) ? ulib::maths::checked_add(*next_ex, *next_sh) : std::nullopt;
    if (!next_ino || !next_ex || !next_sh || !next_tot) {
      return std::unexpected(FsError::QuotaExceeded);
    }

    if (enforce) {
      if (q.inode_limit > 0 && *next_ino > q.inode_limit) {
        return std::unexpected(FsError::QuotaExceeded);
      }

      if (q.hard_limit_bytes > 0 && *next_tot > q.hard_limit_bytes) {
        return std::unexpected(FsError::QuotaExceeded);
      }
    }

    q.inode_count = *next_ino;
    q.exclusive_bytes = *next_ex;
    q.shared_bytes = *next_sh;
    return put_main_record(quota_key(uid), std::as_bytes(std::span{&q, 1}), gen,
                           enforce ? AllocClass::User : AllocClass::Reclaim);
  };

  // Charge destination UID first so hard-limit failure leaves source UID untouched.
  if (auto r = update_uid(new_uid, 1, excl_bytes, shared_bytes, /*enforce=*/true); !r) {
    return r;
  }

  return update_uid(inode.uid, -1, -excl_bytes, -shared_bytes, /*enforce=*/false);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<DedupStats> Volume<Dev, Cache, Rt>::dedup_inode(std::uint64_t ino,
                                                       std::uint32_t max_extents) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  if (is_encrypted() && !m_unlocked) {
    return std::unexpected(FsError::Locked);
  }

  auto inode = read_inode(ino);
  if (!inode) {
    return std::unexpected(inode.error());
  }

  if (!inode->is_reg() || inode->is_immutable() || inode->blocks == 0) {
    return DedupStats{};
  }

  // Never cross-dedup encrypted volumes (preserves per-inode key/AAD isolation).
  if (is_encrypted()) {
    return DedupStats{};
  }

  struct ExtRec {
    Key key{};
    ExtentPtr ptr{};
    ValFlags flags{ValFlags::None};
  };

  std::uint32_t limit = max_extents == 0 ? 64 : max_extents;
  AlignedPage<Cache> list_page{m_cache, static_cast<std::size_t>(limit) * sizeof(ExtRec)};
  if (!list_page.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  auto* recs = reinterpret_cast<ExtRec*>(list_page.data());
  std::uint32_t rec_count = 0;
  std::size_t max_log_len = 0;

  Key lo = extent_key(ino, 0, 0);
  Key hi = extent_key(ino, std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint16_t>::max());
  if (auto sc = m_tree.scan_range(
          m_sb.main_root, lo, hi,
          [&](const Key& k, std::span<const std::byte> raw) noexcept {
            if (rec_count >= limit) {
              return false;
            }

            auto dec = decode_val(raw);
            if (!dec || dec->second.size() != sizeof(ExtentPtr)) {
              return true;
            }

            if (erebus::has_flag(dec->first.val_flags, ValFlags::Unwritten) ||
                erebus::has_flag(dec->first.val_flags, ValFlags::Encrypted)) {
              return true;
            }

            ExtentPtr ext{};
            std::memcpy(&ext, dec->second.data(), sizeof(ext));
            if (ext.device_id != 0 || ext.physical_len == 0 || ext.logical_len == 0 ||
                ext.logical_len > MAX_EXTENT_BYTES || extent_encryption(ext) != EncAlgo::None) {
              return true;
            }

            if (ext.logical_len > max_log_len) {
              max_log_len = static_cast<std::size_t>(ext.logical_len);
            }

            recs[rec_count++] = ExtRec{k, ext, dec->first.val_flags};
            return true;
          });
      !sc) {
    return std::unexpected(sc.error());
  }

  if (rec_count == 0) {
    return DedupStats{};
  }

  // Size scratch buffers to the largest candidate extent instead of always reserving 2x64 KiB.
  std::size_t buf_bytes = (max_log_len + BLOCK_SIZE - 1) & ~std::size_t{BLOCK_SIZE - 1};
  AlignedPage<Cache> plain_a{m_cache, buf_bytes};
  AlignedPage<Cache> plain_b{m_cache, buf_bytes};
  if (!plain_a.valid() || !plain_b.valid()) {
    return std::unexpected(FsError::OutOfMemory);
  }

  TxGuard tx{*this};
  if (auto r = tx.begin(); !r) {
    return std::unexpected(r.error());
  }

  m_sb.ro_compat_flags |= static_cast<std::uint64_t>(RoCompatFlags::DedupHints);
  std::uint64_t gen = m_sb.generation + 1;
  DedupStats stats{};

  for (std::uint32_t i = 0; i < rec_count; ++i) {
    const ExtRec& er = recs[i];
    ++stats.extents_scanned;

    auto cur_plain = plain_a.span().first(er.ptr.logical_len);
    if (auto rd = read_and_verify_extent_range(ino, er.key.offset_or_hash, er.ptr, er.flags, 0,
                                               cur_plain);
        !rd) {
      return std::unexpected(rd.error());
    }

    Checksum128 hash = ulib::crypto::Blake3::hash<16>(cur_plain);
    std::uint64_t prefix = ulib::endian::load_le64(std::span{hash}.first<8>());

    constexpr std::uint16_t MAX_DEDUP_SLOTS = 16;
    std::array<std::pair<std::uint16_t, DedupHintVal>, MAX_DEDUP_SLOTS> bucket{};
    std::array<bool, MAX_DEDUP_SLOTS> slot_used{};
    std::size_t bucket_count = 0;

    // Fetch the entire hash bucket in one B+tree range scan instead of 16 point lookups.
    if (auto bs = m_tree.scan_range(m_sb.main_root, dedup_hint_key(prefix, 0),
                                    dedup_hint_key(prefix, MAX_DEDUP_SLOTS - 1),
                                    [&](const Key& hk, std::span<const std::byte> hraw) noexcept {
                                      if (hk.disambiguator >= MAX_DEDUP_SLOTS) {
                                        return true;
                                      }

                                      auto dec = decode_val(hraw);
                                      if (!dec || dec->second.size() != sizeof(DedupHintVal)) {
                                        return true;
                                      }

                                      DedupHintVal h{};
                                      std::memcpy(&h, dec->second.data(), sizeof(h));
                                      slot_used[hk.disambiguator] = true;
                                      if (bucket_count < MAX_DEDUP_SLOTS) {
                                        bucket[bucket_count++] = std::pair{hk.disambiguator, h};
                                      }

                                      return true;
                                    });
        !bs) {
      return std::unexpected(bs.error());
    }

    std::optional<std::uint16_t> first_free_slot{};
    for (std::uint16_t s = 0; s < MAX_DEDUP_SLOTS; ++s) {
      if (!slot_used[s]) {
        first_free_slot = s;
        break;
      }
    }

    std::optional<std::uint16_t> first_reusable_slot{};
    std::optional<std::uint16_t> same_hash_slot{};
    bool deduped = false;

    for (std::size_t bi = 0; bi < bucket_count; ++bi) {
      std::uint16_t slot = bucket[bi].first;
      const DedupHintVal& hint = bucket[bi].second;

      std::uint64_t cand_ino = 0;
      std::uint64_t cand_off = 0;
      bool cand_live = false;
      if (hint.physical_lba != 0 && hint.physical_len != 0) {
        RmapKey rk_lo{hint.physical_lba, 0, 0, 0};
        RmapKey rk_hi{hint.physical_lba, std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint64_t>::max(),
                      std::numeric_limits<std::uint16_t>::max()};
        m_rmap.range(rk_lo, rk_hi, [&](const RmapKey& rk, std::uint32_t) noexcept {
          cand_ino = rk.object_id;
          cand_off = rk.logical_offset;
          cand_live = true;
          return false;
        });
      }

      if (!cand_live) {
        if (!first_reusable_slot) {
          first_reusable_slot = slot;
        }

        continue;
      }

      if (hint.content_hash != hash || hint.logical_len != er.ptr.logical_len) {
        continue;
      }

      if (!same_hash_slot) {
        same_hash_slot = slot;
      }

      if (hint.physical_lba == er.ptr.physical_lba || hint.device_id != er.ptr.device_id) {
        continue;
      }

      auto cov = find_covering_extent(cand_ino, cand_off);
      if (!cov || !*cov || (*cov)->start_off != cand_off ||
          (*cov)->ptr.physical_lba != hint.physical_lba ||
          (*cov)->ptr.logical_len != er.ptr.logical_len ||
          (*cov)->ptr.device_id != er.ptr.device_id ||
          erebus::has_flag((*cov)->flags, ValFlags::Encrypted) ||
          extent_encryption((*cov)->ptr) != EncAlgo::None) {
        continue;
      }

      ExtentPtr cand_ptr = (*cov)->ptr;

      // Shadow-extent guard: lowering generation must never expose an older base extent.
      bool safe_gen = (er.key.disambiguator == 0 && er.ptr.generation <= cand_ptr.generation);
      if (!safe_gen) {
        safe_gen = true;
        std::uint64_t scan_lo = er.key.offset_or_hash >= MAX_EXTENT_BYTES
                                    ? (er.key.offset_or_hash - MAX_EXTENT_BYTES + BLOCK_SIZE)
                                    : 0;
        Key ov_lo = extent_key(ino, scan_lo, 0);
        Key ov_hi = extent_key(ino, er.key.offset_or_hash + er.ptr.logical_len - 1,
                               std::numeric_limits<std::uint16_t>::max());
        (void)m_tree.scan_range(
            m_sb.main_root, ov_lo, ov_hi,
            [&](const Key& ok, std::span<const std::byte> oraw) noexcept {
              if (ok == er.key) {
                return true;
              }

              auto odec = decode_val(oraw);
              if (!odec || odec->second.size() != sizeof(ExtentPtr)) {
                safe_gen = false;
                return false;
              }

              ExtentPtr oext{};
              std::memcpy(&oext, odec->second.data(), sizeof(oext));
              if (ok.offset_or_hash < er.key.offset_or_hash + er.ptr.logical_len &&
                  ok.offset_or_hash + oext.logical_len > er.key.offset_or_hash &&
                  oext.generation >= cand_ptr.generation) {
                safe_gen = false;
                return false;
              }

              return true;
            });
      }

      if (!safe_gen) {
        continue;
      }

      auto cand_plain = plain_b.span().first(cand_ptr.logical_len);
      if (auto cr = read_and_verify_extent_range(cand_ino, cand_off, cand_ptr, (*cov)->flags, 0,
                                                 cand_plain);
          !cr || std::memcmp(cur_plain.data(), cand_plain.data(), cur_plain.size()) != 0) {
        continue;
      }

      RefcountVal cand_rc{};
      bool cand_was_excl =
          !m_refcounts.get(cand_ptr.physical_lba, cand_rc) || cand_rc.refcount <= 1;

      std::uint32_t cand_blks = extent_stored_blocks(cand_ptr);
      if (auto b = inc_extent_refcount(cand_ptr.physical_lba, cand_blks); !b) {
        return std::unexpected(b.error());
      }

      ValFlags new_flags = (*cov)->flags;
      if (auto p = put_main_record(er.key, std::as_bytes(std::span{&cand_ptr, 1}), gen,
                                   AllocClass::User, new_flags);
          !p) {
        return std::unexpected(p.error());
      }

      std::uint32_t old_blks = extent_stored_blocks(er.ptr);
      if (quotas_enabled()) {
        auto cand_len = static_cast<std::int64_t>(cand_ptr.physical_len);
        if (cand_was_excl) {
          auto cand_owner = read_inode(cand_ino);
          if (!cand_owner) {
            return std::unexpected(cand_owner.error());
          }

          if (auto q = quota_check_and_bill_bytes(cand_owner->uid, -cand_len, cand_len, gen,
                                                  AllocClass::Reclaim);
              !q) {
            return std::unexpected(q.error());
          }
        }

        if (auto q = quota_check_and_bill_bytes(inode->uid, 0, cand_len, gen, AllocClass::Reclaim);
            !q) {
          return std::unexpected(q.error());
        }

        if (auto f = quota_free_extent(inode->uid, er.ptr, gen); !f) {
          return std::unexpected(f.error());
        }
      } else {
        if (auto f = free_extent_blocks(er.ptr.physical_lba, old_blks, er.ptr.generation); !f) {
          return std::unexpected(f.error());
        }
      }

      ++stats.extents_deduped;
      stats.blocks_saved += old_blks;
      deduped = true;
      break;
    }

    if (deduped) {
      continue;
    }

    std::uint16_t target_slot =
        same_hash_slot.value_or(first_reusable_slot.value_or(first_free_slot.value_or(0)));

    DedupHintVal new_hint{};
    new_hint.physical_lba = er.ptr.physical_lba;
    new_hint.physical_len = er.ptr.physical_len;
    new_hint.logical_len = static_cast<std::uint32_t>(er.ptr.logical_len);
    new_hint.generation = er.ptr.generation;
    new_hint.device_id = er.ptr.device_id;
    new_hint.tier_and_profile = er.ptr.tier_and_profile;
    new_hint.codec_and_crypto = er.ptr.codec_and_crypto;
    new_hint.content_hash = hash;

    if (auto p = put_main_record(dedup_hint_key(prefix, target_slot),
                                 std::as_bytes(std::span{&new_hint, 1}), gen, AllocClass::User);
        !p) {
      return std::unexpected(p.error());
    }

    ++stats.hints_recorded;
  }

  m_dirty = true;
  if (auto c = tx.commit(); !c) {
    return std::unexpected(c.error());
  }

  return stats;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<DedupStats> Volume<Dev, Cache, Rt>::dedup_scan_and_merge(
    std::uint32_t max_extents) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  DedupStats total{};
  std::uint32_t remaining = max_extents == 0 ? 64 : max_extents;
  std::uint64_t cursor_ino = FIRST_USER_INODE_ID;

  while (remaining > 0) {
    std::array<std::uint64_t, 64> opt_in_inodes{};
    std::size_t opt_in_count = 0;
    bool hit_batch_limit = false;

    Key lo{};
    lo.object_id = cursor_ino;
    lo.record_type = RecordType::Policy;
    Key hi{};
    hi.object_id = std::numeric_limits<std::uint64_t>::max();
    hi.offset_or_hash = std::numeric_limits<std::uint64_t>::max();
    hi.record_type = RecordType::Policy;

    if (auto sc = m_tree.scan_range(m_sb.main_root, lo, hi,
                                    [&](const Key& k, std::span<const std::byte> raw) noexcept {
                                      if (k.record_type != RecordType::Policy ||
                                          k.offset_or_hash != STORAGE_POLICY_OFFSET) {
                                        return true;
                                      }

                                      auto dec = decode_val(raw);
                                      if (!dec || dec->second.size() != sizeof(StoragePolicyVal)) {
                                        return true;
                                      }

                                      StoragePolicyVal pol{};
                                      std::memcpy(&pol, dec->second.data(), sizeof(pol));
                                      if (erebus::has_flag(pol.mask, PolicyFieldMask::DedupOptIn) &&
                                          pol.dedup_opt_in != 0) {
                                        if (opt_in_count >= opt_in_inodes.size()) {
                                          hit_batch_limit = true;
                                          return false;
                                        }

                                        opt_in_inodes[opt_in_count++] = k.object_id;
                                      }

                                      return true;
                                    });
        !sc) {
      return std::unexpected(sc.error());
    }

    if (opt_in_count == 0) {
      break;
    }

    for (std::size_t i = 0; i < opt_in_count && remaining > 0; ++i) {
      auto st = dedup_inode(opt_in_inodes[i], remaining);
      if (!st) {
        return std::unexpected(st.error());
      }

      total.extents_scanned += st->extents_scanned;
      total.extents_deduped += st->extents_deduped;
      total.blocks_saved += st->blocks_saved;
      total.hints_recorded += st->hints_recorded;
      remaining = remaining > st->extents_scanned
                      ? static_cast<std::uint32_t>(remaining - st->extents_scanned)
                      : 0;
    }

    if (!hit_batch_limit ||
        opt_in_inodes[opt_in_count - 1] == std::numeric_limits<std::uint64_t>::max()) {
      break;
    }

    cursor_ino = opt_in_inodes[opt_in_count - 1] + 1;
  }

  return total;
}
}  // namespace orbis
