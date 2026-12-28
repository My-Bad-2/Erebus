export module erebus.svc.orbis:dispatcher;

export import erebus.containers;
export import erebus.orbis;
export import erebus.rt;
export import erebus.sys;
export import erebus.vfs_server;
export import :admin_protocol;
export import :backend;
export import :transport;
import std;

export namespace user::orbis_srv {
// Starvation-free two-priority gate: normal/background workers strictly yield
// while any high-priority Pager/Fault request is waiting.
class alignas(64) PriorityGate {
  rt::Mutex m_mutex{};
  rt::CondVar m_high_cv{};
  rt::CondVar m_normal_cv{};
  std::uint32_t m_high_waiting{0};
  bool m_busy{false};
  alignas(64) std::atomic<std::uint32_t> m_high_waiting_atomic{0};

 public:
  class Guard {
    PriorityGate& m_gate;

   public:
    Guard(PriorityGate& gate, bool high) noexcept : m_gate{gate} {
      if (high) {
        m_gate.lock_high();
      } else {
        m_gate.lock_normal();
      }
    }

    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    ~Guard() noexcept { m_gate.unlock(); }
  };

  constexpr PriorityGate() noexcept = default;
  PriorityGate(const PriorityGate&) = delete;
  PriorityGate& operator=(const PriorityGate&) = delete;

  void lock_high() noexcept {
    m_high_waiting_atomic.fetch_add(1, std::memory_order_relaxed);
    rt::LockGuard guard{m_mutex};
    ++m_high_waiting;
    m_high_cv.wait(m_mutex, [&]() noexcept { return !m_busy; });
    --m_high_waiting;
    m_high_waiting_atomic.fetch_sub(1, std::memory_order_relaxed);
    m_busy = true;
  }

  void lock_normal() noexcept {
    rt::LockGuard guard{m_mutex};
    m_normal_cv.wait(m_mutex, [&]() noexcept { return !m_busy && m_high_waiting == 0; });
    m_busy = true;
  }

  void unlock() noexcept {
    rt::LockGuard guard{m_mutex};
    m_busy = false;
    if (m_high_waiting > 0) {
      m_high_cv.notify_one();
    } else {
      m_normal_cv.notify_one();
    }
  }

  [[nodiscard]] bool has_high_waiters() const noexcept {
    return m_high_waiting_atomic.load(std::memory_order_relaxed) != 0;
  }
};

// Multi-worker dispatcher coordinating general VFS workers, preemptible IoRing doorbell handling,
// memory-pressure reclamation, read-only snapshot mounts, admin RPCs, and the isolated Pager lane.
class OrbisDispatcher {
  struct SnapshotMountEntry : ulib::AvlNode {
    std::uint32_t snap_id{0};
    sys::CapId ep{sys::NULL_CAP};
    std::optional<SnapshotBackend> backend{};
    std::optional<vfs_server::FsServer> server{};
    rt::Thread thread{};
    OrbisDispatcher* dispatcher{nullptr};
  };

  struct SnapshotMountTraits {
    [[nodiscard]] static bool less(const SnapshotMountEntry& a,
                                   const SnapshotMountEntry& b) noexcept {
      return a.snap_id < b.snap_id;
    }
  };

  using SnapshotMountTree = ulib::AvlTree<SnapshotMountEntry, SnapshotMountTraits>;

  vfs_server::FsServer& m_server;
  Backend& m_backend;
  PageCache& m_cache;
  Runtime& m_runtime;
  MaintenanceConfig m_maint_cfg{};

  alignas(64) PriorityGate m_gate{};

  alignas(64) std::atomic<std::uint64_t> m_general_ops{0};
  std::atomic<std::uint64_t> m_pager_ops{0};
  std::atomic<std::uint64_t> m_doorbell_ops{0};
  std::atomic<std::uint64_t> m_high_priority_grants{0};
  std::atomic<std::uint64_t> m_admin_ops{0};

  alignas(64) std::atomic<bool> m_stop_maint{false};
  std::atomic<std::uint64_t> m_maint_ticks{0};
  std::atomic<std::uint64_t> m_maint_pressure_polls{0};
  std::atomic<std::uint64_t> m_maint_checkpoints{0};
  std::atomic<std::uint64_t> m_maint_gc_runs{0};
  std::atomic<std::uint64_t> m_maint_dedup_runs{0};
  std::atomic<std::uint64_t> m_maint_scrub_runs{0};
  std::atomic<std::uint64_t> m_maint_tier_runs{0};
  std::atomic<std::uint64_t> m_maint_hotplug_events{0};

  sys::CapId m_blk_mgr_ep{sys::NULL_CAP};
  rt::blk::DeviceInfo m_primary_info{};
  sys::CapId m_hotplug_notif{sys::NULL_CAP};

  // Lock ordering: NEVER hold m_snap_mounts_lock while acquiring m_gate or joining a thread.
  alignas(64) rt::Mutex m_snap_mounts_lock{};
  SnapshotMountTree m_snap_mounts{};

  [[nodiscard]] static constexpr bool is_high_priority_op(std::uint32_t label) noexcept {
    return static_cast<rt::vfs::FsOp>(label) == rt::vfs::FsOp::GetBackingVmo;
  }

  [[nodiscard]] static constexpr bool is_pager_allowed_op(std::uint32_t label) noexcept {
    switch (static_cast<rt::vfs::FsOp>(label)) {
      case rt::vfs::FsOp::Open:
      case rt::vfs::FsOp::Close:
      case rt::vfs::FsOp::StatHandle:
      case rt::vfs::FsOp::StatPath:
      case rt::vfs::FsOp::ReadInline:
      case rt::vfs::FsOp::RegisterBuffer:
      case rt::vfs::FsOp::UnregisterBuffer:
      case rt::vfs::FsOp::ReadVmo:
      case rt::vfs::FsOp::GetBackingVmo:
      case rt::vfs::FsOp::FsInfo:
      case rt::vfs::FsOp::ReleaseOwner:
      case rt::vfs::FsOp::Readlink:
      case rt::vfs::FsOp::SnapshotStat:
      case rt::vfs::FsOp::SnapshotList:
      case rt::vfs::FsOp::SnapshotStatPath:
      case rt::vfs::FsOp::SnapshotRead:
      case rt::vfs::FsOp::SnapshotOpen:
        return true;
      default:
        return false;
    }
  }

  [[nodiscard]] static bool is_pager_open_allowed(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply open_snapshot_mount_locked(std::uint32_t snap_id) noexcept;
  [[nodiscard]] rt::rpc::Reply close_snapshot_mount(std::uint32_t snap_id) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_attach_device(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] std::optional<rt::rpc::Reply> handle_policy_quota_admin(
      AdminOp op, const rt::rpc::Request& req) noexcept;
  [[nodiscard]] std::optional<rt::rpc::Reply> handle_verity_extent_admin(
      AdminOp op, const rt::rpc::Request& req) noexcept;
  [[nodiscard]] std::optional<rt::rpc::Reply> handle_maintenance_gc_admin(
      AdminOp op, const rt::rpc::Request& req) noexcept;
  [[nodiscard]] std::optional<rt::rpc::Reply> handle_device_transport_admin(
      AdminOp op, const rt::rpc::Request& req) noexcept;
  [[nodiscard]] std::optional<rt::rpc::Reply> handle_crypto_config_admin(
      AdminOp op, const rt::rpc::Request& req) noexcept;
  void poll_memory_pressure_tick() noexcept;
  void maybe_checkpoint_dirty_epoch() noexcept;
  void run_background_maintenance_passes(std::uint64_t tick) noexcept;
  [[nodiscard]] bool wait_for_tick_or_hotplug(std::uint64_t slice) noexcept;

 public:
  OrbisDispatcher(vfs_server::FsServer& server, Backend& backend, PageCache& cache,
                  Runtime& runtime, MaintenanceConfig maint_cfg = {}) noexcept
      : m_server(server),
        m_backend(backend),
        m_cache(cache),
        m_runtime(runtime),
        m_maint_cfg(maint_cfg) {}

  OrbisDispatcher(const OrbisDispatcher&) = delete;
  OrbisDispatcher& operator=(const OrbisDispatcher&) = delete;
  ~OrbisDispatcher() noexcept { close_all_snapshot_mounts(); }

  [[nodiscard]] rt::rpc::Reply handle_general_rpc(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_pager_rpc(const rt::rpc::Request& req) noexcept;
  void handle_doorbell(std::uint64_t bits) noexcept;

  [[nodiscard]] orbis::Result<orbis::PressureReclaimStats> handle_memory_pressure(
      orbis::MemoryPressure level) noexcept;

  [[nodiscard]] rt::rpc::Reply handle_admin_rpc(const rt::rpc::Request& req) noexcept;
  void run_maintenance_tick() noexcept;
  void run_maintenance_loop() noexcept;
  void close_all_snapshot_mounts() noexcept;

  void stop_maintenance() noexcept {
    m_stop_maint.store(true, std::memory_order_release);
    if (!m_hotplug_notif.is_null()) {
      (void)sys::ipc::signal(m_hotplug_notif);
    }
  }

  void set_hotplug_source(sys::CapId blk_mgr_ep, const rt::blk::DeviceInfo& primary_info,
                          sys::CapId hotplug_notif) noexcept {
    m_blk_mgr_ep = blk_mgr_ep;
    m_primary_info = primary_info;
    m_hotplug_notif = hotplug_notif;
  }

  void handle_hotplug_event() noexcept;
  [[nodiscard]] bool has_high_waiters() const noexcept { return m_gate.has_high_waiters(); }
  [[nodiscard]] DispatcherStats stats() const noexcept;
};
}  // namespace user::orbis_srv
