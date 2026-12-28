module erebus.svc.orbis;

import erebus.crypto;
import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.sys;
import erebus.vfs_server;
import std;

namespace user::orbis_srv {
using rt::rpc::Reply;

namespace {
[[nodiscard]] constexpr bool is_valid_compression(orbis::CompressionCodec codec) noexcept {
  return codec == orbis::CompressionCodec::None || codec == orbis::CompressionCodec::Lz4;
}

[[nodiscard]] constexpr bool is_valid_device_state(orbis::DeviceState state) noexcept {
  return std::to_underlying(state) <= std::to_underlying(orbis::DeviceState::Offline);
}

[[nodiscard]] constexpr bool is_valid_memory_pressure(orbis::MemoryPressure level) noexcept {
  return std::to_underlying(level) <= std::to_underlying(orbis::MemoryPressure::Critical);
}

[[nodiscard]] constexpr bool is_valid_alloc_stream(orbis::AllocStream stream) noexcept {
  return std::to_underlying(stream) < orbis::ALLOC_STREAM_COUNT;
}
}  // namespace

Reply OrbisDispatcher::open_snapshot_mount_locked(std::uint32_t snap_id) noexcept {
  if (snap_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  // Acquire the snapshot pin under m_gate before spawning the read-only FS worker.
  {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    if (auto ref = m_backend.open_snapshot_ref(snap_id); !ref) {
      return Reply::error(ref.error());
    }
  }

  // Reject duplicate active mounts for the same snap_id.
  {
    rt::LockGuard lock{m_snap_mounts_lock};
    SnapshotMountEntry* existing = m_snap_mounts.lower_bound(
        snap_id,
        [](const SnapshotMountEntry& e, std::uint32_t id) noexcept { return e.snap_id < id; });
    if (existing != nullptr && existing->snap_id == snap_id) {
      PriorityGate::Guard guard{m_gate, /*high=*/false};
      m_backend.close_snapshot_ref(snap_id);
      return Reply::error(sys::Error::InvalidState);
    }
  }

  auto ep = sys::cap::create_endpoint();
  if (!ep) {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    m_backend.close_snapshot_ref(snap_id);
    return Reply::error(ep.error());
  }

  auto* entry = new SnapshotMountEntry{};
  if (entry == nullptr) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *ep);
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    m_backend.close_snapshot_ref(snap_id);
    return Reply::error(sys::Error::OutOfMemory);
  }

  entry->snap_id = snap_id;
  entry->ep = *ep;
  entry->dispatcher = this;
  entry->backend.emplace(m_backend, snap_id);
  entry->server.emplace(*entry->backend, sys::NULL_CAP, rt::vfs::MountFlags::ReadOnly);

  constexpr auto CLIENT_RIGHTS =
      sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint;
  auto client_ep = sys::cap::copy(sys::NULL_CAP, *ep, sys::NULL_CAP, CLIENT_RIGHTS);
  if (!client_ep) {
    delete entry;
    (void)sys::cap::remove(sys::NULL_CAP, *ep);
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    m_backend.close_snapshot_ref(snap_id);
    return Reply::error(client_ep.error());
  }

  auto th = rt::Thread::spawn(
      "orbis-snap",
      [](void* raw) noexcept {
        auto* e = static_cast<SnapshotMountEntry*>(raw);
        rt::rpc::Server srv{e->ep};
        (void)srv.run([e](const rt::rpc::Request& rq) noexcept {
          constexpr rt::vfs::FsOp ALLOWED_RO[] = {
              rt::vfs::FsOp::Open,
              rt::vfs::FsOp::Close,
              rt::vfs::FsOp::StatHandle,
              rt::vfs::FsOp::StatPath,
              rt::vfs::FsOp::ReadInline,
              rt::vfs::FsOp::RegisterBuffer,
              rt::vfs::FsOp::UnregisterBuffer,
              rt::vfs::FsOp::ReadVmo,
              rt::vfs::FsOp::ReadDir,
              rt::vfs::FsOp::GetBackingVmo,
              rt::vfs::FsOp::FsInfo,
              rt::vfs::FsOp::ReleaseOwner,
              rt::vfs::FsOp::Readlink,
              rt::vfs::FsOp::GetXattr,
              rt::vfs::FsOp::ListXattr,
              rt::vfs::FsOp::GetAcl,
          };

          auto op = static_cast<rt::vfs::FsOp>(rq.label());
          bool ok = false;
          for (auto allowed : ALLOWED_RO) {
            if (op == allowed) {
              ok = true;
              break;
            }
          }

          if (!ok) [[unlikely]] {
            rq.release_caps(0);
            return Reply::error(sys::Error::AccessDenied);
          }

          PriorityGate::Guard guard{e->dispatcher->m_gate, /*high=*/false};
          return e->server->handle_rpc(rq);
        });
      },
      entry);

  if (!th) {
    (void)sys::cap::remove(sys::NULL_CAP, *client_ep);
    (void)sys::cap::remove(sys::NULL_CAP, *ep);

    delete entry;
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    m_backend.close_snapshot_ref(snap_id);
    return Reply::error(th.error());
  }

  entry->thread = std::move(*th);
  {
    rt::LockGuard lock{m_snap_mounts_lock};
    m_snap_mounts.insert(*entry);
  }

  std::array caps{
      sys::CapTransfer{.src_cap = *client_ep, .rights_mask = CLIENT_RIGHTS, .move = 1},
  };
  return Reply::ok(SnapshotMountReply{.snap_id = snap_id}, caps);
}

Reply OrbisDispatcher::close_snapshot_mount(std::uint32_t snap_id) noexcept {
  if (snap_id == 0) [[unlikely]] {
    return Reply::error(sys::Error::InvalidArgument);
  }

  SnapshotMountEntry* entry = nullptr;
  {
    rt::LockGuard lock{m_snap_mounts_lock};
    entry = m_snap_mounts.lower_bound(
        snap_id,
        [](const SnapshotMountEntry& e, std::uint32_t id) noexcept { return e.snap_id < id; });
    if (entry == nullptr || entry->snap_id != snap_id) {
      return Reply::error(sys::Error::NotFound);
    }

    m_snap_mounts.erase(*entry);
  }

  // Revoke and join outside m_snap_mounts_lock and m_gate to avoid deadlock with the snap worker.
  if (!entry->ep.is_null()) {
    (void)sys::cap::revoke(sys::NULL_CAP, entry->ep);
    (void)sys::cap::remove(sys::NULL_CAP, entry->ep);
    entry->ep = sys::NULL_CAP;
  }

  if (entry->thread.joinable()) {
    (void)entry->thread.join();
  }

  entry->server.reset();
  entry->backend.reset();
  delete entry;

  PriorityGate::Guard guard{m_gate, /*high=*/false};
  m_backend.close_snapshot_ref(snap_id);
  return Reply::ok();
}

Reply OrbisDispatcher::handle_attach_device(const rt::rpc::Request& req) noexcept {
  auto body = req.read<AttachDeviceReq>();
  sys::CapId driver_ep = req.cap(0);
  if (!body || body->device_id == 0 || driver_ep.is_null()) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::InvalidArgument);
  }

  req.release_caps(1);
  rt::blk::OpenedDevice opened{
      .driver_ep = driver_ep,
      .local_device_id = body->local_device_id,
      .info = body->info,
  };
  std::size_t window = body->io_window_bytes != 0 ? static_cast<std::size_t>(body->io_window_bytes)
                                                  : BlkTransport::DEFAULT_IO_WINDOW_BYTES;

  PriorityGate::Guard guard{m_gate, /*high=*/false};
  auto r = m_backend.transport().attach_device(body->device_id, opened, window);
  return r ? Reply::ok() : Reply::error(r.error());
}

namespace {
void zero_ipc_overflow() noexcept {
  if (auto* buf = sys::ipc::default_buffer(); buf != nullptr) {
    ulib::crypto::secure_zero(std::as_writable_bytes(std::span{buf->overflow_words}));
  }
}

[[nodiscard]] Reply reply_void(const orbis::Result<void>& r) noexcept {
  return r ? Reply::ok() : Reply::error(Backend::to_sys_error(r.error()));
}
}  // namespace

std::optional<Reply> OrbisDispatcher::handle_policy_quota_admin(
    AdminOp op, const rt::rpc::Request& req) noexcept {
  auto& vol = m_backend.volume();
  switch (op) {
    case AdminOp::SetStoragePolicy: {
      auto body = req.read<SetStoragePolicyReq>();
      return body ? reply_void(vol.set_storage_policy(body->ino, body->policy))
                  : Reply::error(body.error());
    }
    case AdminOp::GetStoragePolicy: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.get_storage_policy(body->ino);
      if (!r) {
        return Reply::error(Backend::to_sys_error(r.error()));
      }

      StoragePolicyReply rep{};
      if (*r) {
        rep.present = 1;
        rep.policy = **r;
      }

      return Reply::ok(rep);
    }
    case AdminOp::ClearStoragePolicy: {
      auto body = req.read<InodeReq>();
      return body ? reply_void(vol.clear_storage_policy(body->ino)) : Reply::error(body.error());
    }
    case AdminOp::SetQuota: {
      auto body = req.read<SetQuotaReq>();
      return body ? reply_void(vol.set_quota(body->quota_id, body->soft_limit_bytes,
                                             body->hard_limit_bytes, body->inode_limit))
                  : Reply::error(body.error());
    }
    case AdminOp::GetQuota: {
      auto body = req.read<QuotaIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.get_quota(body->quota_id);
      if (!r) {
        return Reply::error(Backend::to_sys_error(r.error()));
      }

      QuotaReply rep{};
      if (*r) {
        rep.present = 1;
        rep.quota = **r;
      }

      return Reply::ok(rep);
    }
    case AdminOp::ClearQuota: {
      auto body = req.read<QuotaIdReq>();
      return body ? reply_void(vol.clear_quota(body->quota_id)) : Reply::error(body.error());
    }
    case AdminOp::RecomputeQuota: {
      auto body = req.read<QuotaIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.recompute_quota(body->quota_id);
      return r ? Reply::ok(QuotaReply{.present = 1, .quota = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    default:
      return std::nullopt;
  }
}

std::optional<Reply> OrbisDispatcher::handle_verity_extent_admin(
    AdminOp op, const rt::rpc::Request& req) noexcept {
  auto& vol = m_backend.volume();
  switch (op) {
    case AdminOp::EnableVerity: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.enable_verity(body->ino);
      if (!r) {
        return Reply::error(Backend::to_sys_error(r.error()));
      }

      m_backend.invalidate_backing_vmo_for(body->ino);
      return Reply::ok(VerityDigestReply{.digest = *r});
    }
    case AdminOp::MeasureVerity: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.measure_verity(body->ino);
      return r ? Reply::ok(VerityDigestReply{.digest = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::VerifyVerity: {
      auto body = req.read<InodeReq>();
      return body ? reply_void(vol.verify_verity(body->ino)) : Reply::error(body.error());
    }
    case AdminOp::ReadVerityDescriptor: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.read_verity_descriptor(body->ino);
      return r ? Reply::ok(VerityDescriptorReply{.desc = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::CompactFile: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.compact_file(body->ino);
      return r ? Reply::ok(CountReply{.count = static_cast<std::uint64_t>(*r)})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::ExtentCount: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.extent_count(body->ino);
      return r ? Reply::ok(CountReply{.count = static_cast<std::uint64_t>(*r)})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::SetStreamHint: {
      auto body = req.read<SetStreamHintReq>();
      if (!body || !is_valid_alloc_stream(body->stream)) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      return reply_void(vol.set_inode_stream_hint(body->ino, body->stream));
    }
    case AdminOp::ClearStreamHint: {
      auto body = req.read<InodeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      vol.clear_inode_stream_hint(body->ino);
      return Reply::ok();
    }
    default:
      return std::nullopt;
  }
}

std::optional<Reply> OrbisDispatcher::handle_maintenance_gc_admin(
    AdminOp op, const rt::rpc::Request& req) noexcept {
  auto& vol = m_backend.volume();
  switch (op) {
    case AdminOp::SegmentLiveBlocks: {
      auto body = req.read<SegmentIdReq>();
      return body ? Reply::ok(CountReply{.count = vol.segment_live_blocks(body->seg_id)})
                  : Reply::error(body.error());
    }
    case AdminOp::EvacuateSegment: {
      auto body = req.read<EvacuateSegmentReq>();
      if (!body || body->relocate_metadata > 1 || body->checkpoint > 1) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto r =
          vol.evacuate_segment(body->seg_id, body->relocate_metadata != 0, body->checkpoint != 0);
      return r ? Reply::ok(GcReply{.stats = *r}) : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::DedupInode: {
      auto body = req.read<DedupReq>();
      if (!body || body->max_extents == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto r = vol.dedup_inode(body->ino, body->max_extents);
      return r ? Reply::ok(DedupReply{.stats = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::DedupScan: {
      auto body = req.read<DedupReq>();
      if (!body || body->max_extents == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto r = vol.dedup_scan_and_merge(body->max_extents);
      return r ? Reply::ok(DedupReply{.stats = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::GcSegments: {
      auto body = req.read<GcReq>();
      if (!body || body->min_free_percent > 100 || body->relocate_metadata > 1 ||
          body->checkpoint > 1) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      orbis::GcOptions opts{
          .max_segments = body->max_segments,
          .max_relocate_blocks = body->max_relocate_blocks,
          .min_free_percent = body->min_free_percent,
          .relocate_metadata = body->relocate_metadata != 0,
          .checkpoint = body->checkpoint != 0,
          .device_id = body->device_id,
      };
      auto r = vol.gc_segments(opts);
      return r ? Reply::ok(GcReply{.stats = *r}) : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::ShrinkVolume: {
      auto body = req.read<ShrinkReq>();
      if (!body || body->new_total_blocks < orbis::MIN_VOLUME_BLOCKS) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto r = vol.shrink_volume(body->new_total_blocks);
      return r ? Reply::ok(ShrinkReply{.stats = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::GrowVolume: {
      auto body = req.read<GrowReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.grow_volume(body->new_total_blocks);
      return r ? Reply::ok(GrowReply{.stats = *r}) : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::MigrateTiers: {
      auto body = req.read<MigrateTiersReq>();
      if (!body || body->checkpoint > 1) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      orbis::TierMigrateOptions opts{
          .max_extents = body->max_extents,
          .max_blocks = body->max_blocks,
          .checkpoint = body->checkpoint != 0,
      };
      auto r = vol.migrate_tiers(opts);
      return r ? Reply::ok(MigrateTiersReply{.stats = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::Fsck:
      return reply_void(vol.fsck());
    case AdminOp::Scrub: {
      auto body = req.read<ScrubReq>();
      if (!body || body->verify_data_checksums > 1 || body->verify_snapshots > 1 ||
          body->bypass_cache > 1) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      orbis::ScrubOptions opts{
          .max_extents = body->max_extents,
          .verify_data_checksums = body->verify_data_checksums != 0,
          .verify_snapshots = body->verify_snapshots != 0,
          .bypass_cache = body->bypass_cache != 0,
      };
      auto r = vol.scrub(opts);
      return r ? Reply::ok(ScrubReply{.stats = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    default:
      return std::nullopt;
  }
}

std::optional<Reply> OrbisDispatcher::handle_device_transport_admin(
    AdminOp op, const rt::rpc::Request& req) noexcept {
  auto& vol = m_backend.volume();
  auto& transport = m_backend.transport();

  switch (op) {
    case AdminOp::RegisterDevice: {
      auto body = req.read<RegisterDeviceReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      orbis::DeviceDescriptor desc = body->desc;
      bool needs_live =
          (desc.state == orbis::DeviceState::Online || desc.state == orbis::DeviceState::Degraded);
      if (!needs_live) {
        return reply_void(vol.register_device(desc));
      }

      if (!transport.is_device_open(desc.device_id)) [[unlikely]] {
        return Reply::error(sys::Error::NotFound);
      }

      std::uint32_t sec_sz = transport.device_sector_size(desc.device_id);
      if (sec_sz == 0 || desc.sector_size != sec_sz) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      std::uint64_t spb = orbis::BLOCK_SIZE / sec_sz;
      std::uint64_t max_blocks = transport.device_total_sectors(desc.device_id) / spb;
      if (desc.total_blocks > max_blocks) [[unlikely]] {
        return Reply::error(sys::Error::OutOfBounds);
      }

      if (transport.fdp_enabled(desc.device_id)) {
        desc.caps = desc.caps | orbis::DeviceCapFlags::Fdp;
      }

      std::uint64_t zsecs = transport.zns_zone_sectors(desc.device_id);
      if (zsecs > 0) {
        desc.caps = desc.caps | orbis::DeviceCapFlags::Zns;
        desc.zone_blocks = static_cast<std::uint32_t>(zsecs / spb);
      }

      return reply_void(vol.register_device(desc));
    }
    case AdminOp::SetDeviceState: {
      auto body = req.read<SetDeviceStateReq>();
      if (!body || !is_valid_device_state(body->state)) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      return reply_void(vol.set_device_state(body->device_id, body->state));
    }
    case AdminOp::GetDeviceInfo: {
      auto body = req.read<DeviceIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.device_descriptor(body->device_id);
      return r ? Reply::ok(DeviceInfoReply{.desc = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::DeviceCount:
      return Reply::ok(DeviceCountReply{.count = vol.device_count()});
    case AdminOp::DetachDevice: {
      auto body = req.read<DeviceIdReq>();
      if (!body || body->device_id == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto desc = vol.device_descriptor(body->device_id);
      if (desc && desc->state != orbis::DeviceState::Offline) {
        return Reply::error(sys::Error::InvalidState);
      }

      transport.detach_device(body->device_id);
      return Reply::ok();
    }
    case AdminOp::EvacuateDevice: {
      auto body = req.read<EvacuateDeviceReq>();
      if (!body || body->device_id == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto r = vol.evacuate_device(body->device_id, body->max_blocks);
      return r ? Reply::ok(EvacuateDeviceReply{.stats = *r})
               : Reply::error(Backend::to_sys_error(r.error()));
    }
    case AdminOp::RemoveDevice: {
      auto body = req.read<DeviceIdReq>();
      if (!body || body->device_id == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      auto r = vol.remove_device(body->device_id);
      if (!r) {
        return Reply::error(Backend::to_sys_error(r.error()));
      }

      transport.detach_device(body->device_id);
      return Reply::ok();
    }
    case AdminOp::ConfigureTransport: {
      auto body = req.read<ConfigureTransportReq>();
      if (!body || body->set_fdp > 1 || body->fdp_enabled > 1 || body->set_zns > 1) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      if (!transport.is_device_open(body->device_id)) [[unlikely]] {
        return Reply::error(sys::Error::NotFound);
      }

      if (body->set_fdp != 0) {
        transport.set_fdp_enabled(body->fdp_enabled != 0, body->device_id);
      }

      if (body->set_zns == 0) {
        return Reply::ok();
      }

      if (body->zns_zone_sectors != 0) {
        std::uint32_t sec_sz = transport.device_sector_size(body->device_id);
        std::uint64_t total_secs = transport.device_total_sectors(body->device_id);
        std::uint64_t spb = sec_sz > 0 ? (orbis::BLOCK_SIZE / sec_sz) : 0;
        if (spb == 0 || (body->zns_zone_sectors % spb) != 0 ||
            body->zns_zone_sectors > total_secs ||
            body->zns_zone_sectors > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
          return Reply::error(sys::Error::InvalidArgument);
        }
      }

      transport.set_zns_zone_sectors(body->zns_zone_sectors, body->device_id);
      return Reply::ok();
    }
    default:
      return std::nullopt;
  }
}

std::optional<Reply> OrbisDispatcher::handle_crypto_config_admin(
    AdminOp op, const rt::rpc::Request& req) noexcept {
  auto& vol = m_backend.volume();
  switch (op) {
    case AdminOp::UnlockVolume: {
      auto body = req.read<UnlockVolumeReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.unlock_volume(body->kek);
      ulib::crypto::secure_zero(body->kek);
      zero_ipc_overflow();
      return reply_void(r);
    }
    case AdminOp::LockVolume:
      m_backend.lock_volume_and_scrub_caches();
      return Reply::ok();
    case AdminOp::RotateKek: {
      auto body = req.read<RotateKekReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      auto r = vol.rotate_kek(body->old_kek, body->new_kek);
      ulib::crypto::secure_zero(body->old_kek);
      ulib::crypto::secure_zero(body->new_kek);
      zero_ipc_overflow();
      return reply_void(r);
    }
    case AdminOp::SetVolumeCompression: {
      auto body = req.read<SetCompressionReq>();
      if (!body || !is_valid_compression(body->codec)) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      return reply_void(vol.set_volume_compression(body->codec));
    }
    case AdminOp::SetStrictConfidential: {
      auto body = req.read<SetBoolReq>();
      if (!body || body->enabled > 1) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      return reply_void(vol.set_strict_confidential(body->enabled != 0));
    }
    case AdminOp::GetAllocStats:
      return Reply::ok(AllocStatsReply{.stats = vol.alloc_stats()});
    case AdminOp::GetCacheStats:
      return Reply::ok(CacheStatsReply{.stats = vol.cache_stats()});
    case AdminOp::DropCaches:
      vol.drop_caches();
      m_cache.purge_pool();
      m_backend.reclaim_backing_vmos();
      return Reply::ok();
    case AdminOp::SetDirtyThrottle: {
      auto body = req.read<DirtyThrottleMsg>();
      if (!body || body->enabled > 1 || body->auto_checkpoint > 1 ||
          body->soft_dirty_percent == 0 || body->soft_dirty_percent > 100 ||
          body->hard_dirty_percent < body->soft_dirty_percent || body->hard_dirty_percent > 100)
          [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      vol.set_dirty_throttle_policy(orbis::DirtyThrottlePolicy{
          .soft_dirty_percent = body->soft_dirty_percent,
          .hard_dirty_percent = body->hard_dirty_percent,
          .max_epoch_age_ns = body->max_epoch_age_ns,
          .enabled = body->enabled != 0,
          .auto_checkpoint = body->auto_checkpoint != 0,
      });
      return Reply::ok();
    }
    case AdminOp::GetDirtyThrottle: {
      const auto& p = vol.dirty_throttle_policy();
      return Reply::ok(DirtyThrottleMsg{
          .max_epoch_age_ns = p.max_epoch_age_ns,
          .soft_dirty_percent = p.soft_dirty_percent,
          .hard_dirty_percent = p.hard_dirty_percent,
          .enabled = static_cast<std::uint8_t>(p.enabled ? 1 : 0),
          .auto_checkpoint = static_cast<std::uint8_t>(p.auto_checkpoint ? 1 : 0),
      });
    }
    case AdminOp::GetVolumeInfo: {
      VolumeInfoReply rep{};
      const auto& sb = vol.superblock();
      rep.incompat_flags = sb.incompat_flags;
      rep.ro_compat_flags = sb.ro_compat_flags;
      rep.compat_flags = sb.compat_flags;
      rep.policy_flags = std::to_underlying(vol.policy_flags());
      rep.enc_algo = sb.default_enc_algo;
      rep.default_compression = vol.default_compression();
      rep.read_only = static_cast<std::uint8_t>(vol.is_read_only() ? 1 : 0);
      rep.encrypted = static_cast<std::uint8_t>(vol.is_encrypted() ? 1 : 0);
      rep.unlocked = static_cast<std::uint8_t>(vol.is_unlocked() ? 1 : 0);
      rep.dup_meta = static_cast<std::uint8_t>(vol.dup_meta_enabled() ? 1 : 0);
      rep.rmap_loaded_from_disk = static_cast<std::uint8_t>(vol.rmap_loaded_from_disk() ? 1 : 0);
      std::string_view lbl = vol.label();
      std::size_t lbl_len = std::min(lbl.size(), rep.label.size() - 1);
      if (lbl_len > 0) {
        std::memcpy(rep.label.data(), lbl.data(), lbl_len);
      }

      if (auto sf = vol.statfs()) {
        rep.total_blocks = sf->total_blocks;
        rep.free_blocks = sf->free_blocks;
        rep.user_free_blocks = sf->user_free_blocks;
        rep.reserved_blocks = sf->reserved_blocks;
        rep.generation = sf->generation;
      }

      return Reply::ok(rep);
    }
    case AdminOp::GetStats:
      return Reply::ok(AdminStatsReply{
          .writeback = vol.writeback_stats(),
          .meta_self_heals = vol.meta_self_heal_count(),
          .data_self_heals = vol.data_self_heal_count(),
          .rmap_entries = vol.rmap_entry_count(),
          .device_count = vol.device_count(),
          .dispatcher = stats(),
      });
    default:
      return std::nullopt;
  }
}

Reply OrbisDispatcher::handle_admin_rpc(const rt::rpc::Request& req) noexcept {
  auto op = static_cast<AdminOp>(req.label());
  m_admin_ops.fetch_add(1, std::memory_order_relaxed);

  // Ops that manage capabilities or thread lifetimes outside m_gate.
  switch (op) {
    case AdminOp::AttachDevice:
      return handle_attach_device(req);
    case AdminOp::OpenSnapshotMount: {
      req.release_caps(0);
      auto body = req.read<SnapshotMountReq>();
      return body ? open_snapshot_mount_locked(body->snap_id) : Reply::error(body.error());
    }
    case AdminOp::CloseSnapshotMount: {
      req.release_caps(0);
      auto body = req.read<SnapshotMountReq>();
      return body ? close_snapshot_mount(body->snap_id) : Reply::error(body.error());
    }
    case AdminOp::MemoryPressure: {
      req.release_caps(0);
      auto body = req.read<PressureReq>();
      if (!body || !is_valid_memory_pressure(body->level)) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      m_runtime.set_memory_pressure(body->level);
      auto r = handle_memory_pressure(body->level);
      if (!r) {
        return Reply::error(Backend::to_sys_error(r.error()));
      }

      return Reply::ok(PressureReply{
          .flushed_dirty_pages = r->flushed_dirty_pages,
          .reclaimed_clean_pages = r->reclaimed_clean_pages,
          .synced_epoch = static_cast<std::uint8_t>(r->synced_epoch ? 1 : 0),
      });
    }
    default:
      break;
  }

  req.release_caps(0);
  PriorityGate::Guard guard{m_gate, /*high=*/false};

  if (auto rep = handle_policy_quota_admin(op, req)) {
    return std::move(*rep);
  }

  if (auto rep = handle_verity_extent_admin(op, req)) {
    return std::move(*rep);
  }

  if (auto rep = handle_maintenance_gc_admin(op, req)) {
    return std::move(*rep);
  }

  if (auto rep = handle_device_transport_admin(op, req)) {
    return std::move(*rep);
  }

  if (auto rep = handle_crypto_config_admin(op, req)) {
    return std::move(*rep);
  }

  return Reply::error(sys::Error::NotImplemented);
}
}  // namespace user::orbis_srv
