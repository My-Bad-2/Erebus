module erebus.svc.orbis;

import erebus.orbis;
import erebus.rt;
import erebus.sys;
import erebus.vfs_server;
import std;

namespace user::orbis_srv {
using rt::rpc::Reply;

bool OrbisDispatcher::is_pager_open_allowed(const rt::rpc::Request& req) noexcept {
  auto body = req.read<rt::vfs::OpenReq>();
  if (!body || body->disposition != rt::vfs::OpenDisposition::OpenExisting) [[unlikely]] {
    return false;
  }

  constexpr rt::vfs::Rights FORBIDDEN =
      rt::vfs::Rights::Write | rt::vfs::Rights::ModifyDir | rt::vfs::Rights::Admin;
  return (body->rights & FORBIDDEN) == rt::vfs::Rights::None;
}

Reply OrbisDispatcher::handle_general_rpc(const rt::rpc::Request& req) noexcept {
  bool high = is_high_priority_op(req.label());
  PriorityGate::Guard guard{m_gate, high};
  if (high) {
    m_high_priority_grants.fetch_add(1, std::memory_order_relaxed);
  }

  m_general_ops.fetch_add(1, std::memory_order_relaxed);
  return m_server.handle_rpc(req);
}

// Isolated Pager/Fault lane: rejects mutating ops and always preempts normal workers.
Reply OrbisDispatcher::handle_pager_rpc(const rt::rpc::Request& req) noexcept {
  auto op = static_cast<rt::vfs::FsOp>(req.label());
  if (!is_pager_allowed_op(req.label()) ||
      (op == rt::vfs::FsOp::Open && !is_pager_open_allowed(req)) ||
      (op == rt::vfs::FsOp::ReleaseOwner && req.badge() != 0)) [[unlikely]] {
    req.release_caps(0);
    return Reply::error(sys::Error::PermissionDenied);
  }

  PriorityGate::Guard guard{m_gate, /*high=*/true};
  m_high_priority_grants.fetch_add(1, std::memory_order_relaxed);
  m_pager_ops.fetch_add(1, std::memory_order_relaxed);
  return m_server.handle_rpc(req);
}

void OrbisDispatcher::handle_doorbell(std::uint64_t bits) noexcept {
  {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    m_server.handle_doorbell(bits, [this]() noexcept { return m_gate.has_high_waiters(); });
  }

  m_doorbell_ops.fetch_add(1, std::memory_order_relaxed);
}

orbis::Result<orbis::PressureReclaimStats> OrbisDispatcher::handle_memory_pressure(
    orbis::MemoryPressure level) noexcept {
  bool high = (level == orbis::MemoryPressure::Critical);
  PriorityGate::Guard guard{m_gate, high};
  auto res = m_backend.volume().handle_memory_pressure(level);
  if (level != orbis::MemoryPressure::None) {
    m_cache.purge_pool();
  }

  if (level == orbis::MemoryPressure::Critical) {
    m_backend.reclaim_backing_vmos();
  }

  return res;
}

void OrbisDispatcher::run_maintenance_tick() noexcept {
  std::uint64_t tick = m_maint_ticks.fetch_add(1, std::memory_order_relaxed) + 1;

  // 1. Memory pressure poll every tick (optionally reading sys::mem::info() in production).
  {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    auto& vol = m_backend.volume();
    if (!vol.is_mounted()) {
      return;
    }

    m_maint_pressure_polls.fetch_add(1, std::memory_order_relaxed);
    orbis::MemoryPressure level = m_runtime.memory_pressure();
    if (m_maint_cfg.auto_mem_pressure && level == orbis::MemoryPressure::None) {
      if (auto mi = sys::mem::info(); mi && mi->quota_limit > 0) {
        std::uint64_t avail_pct = (mi->quota_available * 100ull) / mi->quota_limit;
        if (avail_pct <= 5) {
          level = orbis::MemoryPressure::Critical;
        } else if (avail_pct <= 15) {
          level = orbis::MemoryPressure::Medium;
        } else if (avail_pct <= 25) {
          level = orbis::MemoryPressure::Low;
        }
      }
    }

    if (level != orbis::MemoryPressure::None) {
      (void)vol.handle_memory_pressure(level);
      m_cache.purge_pool();
      if (level == orbis::MemoryPressure::Critical) {
        m_backend.reclaim_backing_vmos();
      }
    }
  }

  // 2. Idle dirty-epoch checkpoint.
  if (m_stop_maint.load(std::memory_order_acquire)) {
    return;
  }

  if (m_maint_cfg.checkpoint_interval_ticks > 0 &&
      (tick % m_maint_cfg.checkpoint_interval_ticks) == 0) {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    auto& vol = m_backend.volume();
    if (vol.is_mounted() && !vol.is_read_only()) {
      auto wb = vol.writeback_stats();
      auto pol = vol.dirty_throttle_policy();
      if (wb.dirty_since_ns != 0 &&
          m_runtime.now_ns() - wb.dirty_since_ns >= pol.max_epoch_age_ns) {
        if (vol.sync()) {
          m_maint_checkpoints.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }
  }

  // 3. Incremental segment GC (yields to waiting Pager/Fault requests).
  if (!m_stop_maint.load(std::memory_order_acquire) && !m_gate.has_high_waiters() &&
      m_maint_cfg.gc_interval_ticks > 0 && (tick % m_maint_cfg.gc_interval_ticks) == 0) {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    auto& vol = m_backend.volume();
    if (vol.is_mounted() && !vol.is_read_only()) {
      orbis::GcOptions opts{
          .max_segments = 1,
          .max_relocate_blocks = m_maint_cfg.gc_max_relocate_blocks,
          .min_free_percent = 25,
          .relocate_metadata = true,
          .checkpoint = true,
      };
      if (vol.gc_segments(opts)) {
        m_maint_gc_runs.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  // 4. Incremental opt-in deduplication (yields to waiting Pager/Fault requests).
  if (!m_stop_maint.load(std::memory_order_acquire) && !m_gate.has_high_waiters() &&
      m_maint_cfg.dedup_interval_ticks > 0 && (tick % m_maint_cfg.dedup_interval_ticks) == 0) {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    auto& vol = m_backend.volume();
    if (vol.is_mounted() && !vol.is_read_only()) {
      if (vol.dedup_scan_and_merge(m_maint_cfg.dedup_max_extents)) {
        m_maint_dedup_runs.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

  // 5. Incremental online scrub (safe on read-only mounts; yields to waiting Pager/Fault requests).
  if (!m_stop_maint.load(std::memory_order_acquire) && !m_gate.has_high_waiters() &&
      m_maint_cfg.scrub_interval_ticks > 0 && (tick % m_maint_cfg.scrub_interval_ticks) == 0) {
    PriorityGate::Guard guard{m_gate, /*high=*/false};
    auto& vol = m_backend.volume();
    if (vol.is_mounted()) {
      orbis::ScrubOptions opts{
          .max_extents = m_maint_cfg.scrub_max_extents,
          .verify_data_checksums = true,
          .verify_snapshots = false,
          .bypass_cache = true,
      };
      if (vol.scrub(opts)) {
        m_maint_scrub_runs.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
}

void OrbisDispatcher::run_maintenance_loop() noexcept {
  std::uint64_t slice = std::max<std::uint64_t>(m_maint_cfg.sleep_slice_ns, 10'000'000);
  while (!m_stop_maint.load(std::memory_order_acquire)) {
    std::uint64_t waited = 0;
    while (waited < m_maint_cfg.tick_ns && !m_stop_maint.load(std::memory_order_acquire)) {
      std::uint64_t step = std::min(slice, m_maint_cfg.tick_ns - waited);
      (void)sys::time::sleep_for(step);
      waited += step;
    }

    if (m_stop_maint.load(std::memory_order_acquire)) {
      break;
    }

    run_maintenance_tick();
  }
}

void OrbisDispatcher::close_all_snapshot_mounts() noexcept {
  while (true) {
    SnapshotMountEntry* entry = nullptr;
    {
      rt::LockGuard lock{m_snap_mounts_lock};
      entry = m_snap_mounts.first();
      if (entry != nullptr) {
        m_snap_mounts.erase(*entry);
      }
    }

    if (entry == nullptr) {
      break;
    }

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
    {
      PriorityGate::Guard guard{m_gate, /*high=*/false};
      m_backend.close_snapshot_ref(entry->snap_id);
    }

    delete entry;
  }
}

DispatcherStats OrbisDispatcher::stats() const noexcept {
  return DispatcherStats{
      .general_ops = m_general_ops.load(std::memory_order_relaxed),
      .pager_ops = m_pager_ops.load(std::memory_order_relaxed),
      .admin_ops = m_admin_ops.load(std::memory_order_relaxed),
      .doorbell_ops = m_doorbell_ops.load(std::memory_order_relaxed),
      .high_priority_grants = m_high_priority_grants.load(std::memory_order_relaxed),
      .maint =
          MaintenanceStats{
              .ticks = m_maint_ticks.load(std::memory_order_relaxed),
              .pressure_polls = m_maint_pressure_polls.load(std::memory_order_relaxed),
              .checkpoints = m_maint_checkpoints.load(std::memory_order_relaxed),
              .gc_runs = m_maint_gc_runs.load(std::memory_order_relaxed),
              .dedup_runs = m_maint_dedup_runs.load(std::memory_order_relaxed),
              .scrub_runs = m_maint_scrub_runs.load(std::memory_order_relaxed),
          },
  };
}
}  // namespace user::orbis_srv
