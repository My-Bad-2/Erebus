export module erebus.svc.orbis;

export import erebus.crypto;
export import erebus.orbis;
export import erebus.rt;
export import erebus.sys;
export import erebus.vfs_server;
import std;

export namespace user::orbis_srv {
class BlkTransport {
 private:
  rt::UniqueCap m_driver_ep{};
  rt::blk::DeviceInfo m_info{};
  rt::blk::QueueSession m_queue{};
  rt::UniqueCap m_io_vmo{};
  std::byte* m_io_buf{nullptr};
  std::size_t m_io_buf_bytes{0};
  std::uint32_t m_buf_id{0};
  std::uint64_t m_next_tag{1};

  BlkTransport(rt::UniqueCap driver_ep, rt::blk::DeviceInfo info, rt::blk::QueueSession queue,
               rt::UniqueCap io_vmo, std::byte* io_buf, std::size_t io_buf_bytes,
               std::uint32_t buf_id) noexcept
      : m_driver_ep(std::move(driver_ep)),
        m_info(info),
        m_queue(std::move(queue)),
        m_io_vmo(std::move(io_vmo)),
        m_io_buf(io_buf),
        m_io_buf_bytes(io_buf_bytes),
        m_buf_id(buf_id) {}

  [[nodiscard]] orbis::Result<void> submit_and_verify(const rt::blk::SqEntry& sqe,
                                                      std::uint32_t expected_blocks) noexcept;

 public:
  static constexpr std::size_t DEFAULT_IO_WINDOW_BYTES = 256 * 1024;  // 64 x 4 KiB DMA window

  BlkTransport() noexcept = default;
  BlkTransport(const BlkTransport&) = delete;
  BlkTransport& operator=(const BlkTransport&) = delete;

  BlkTransport(BlkTransport&& other) noexcept;
  BlkTransport& operator=(BlkTransport&& other) noexcept;
  ~BlkTransport() noexcept { close(); }

  [[nodiscard]] static sys::Result<BlkTransport> open(
      rt::blk::OpenedDevice opened, std::size_t io_window_bytes = DEFAULT_IO_WINDOW_BYTES) noexcept;

  void close() noexcept;

  [[nodiscard]] bool is_open() const noexcept { return m_queue.is_open() && m_io_buf != nullptr; }
  [[nodiscard]] bool is_read_only() const noexcept {
    return rt::blk::has_flag(m_info.flags, rt::blk::DeviceFlags::ReadOnly);
  }

  [[nodiscard]] const rt::blk::DeviceInfo& device_info() const noexcept { return m_info; }

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return m_info.block_size; }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return m_info.block_count; }

  [[nodiscard]] orbis::Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                                 std::span<std::byte> out) noexcept;
  [[nodiscard]] orbis::Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<const std::byte> in, bool fua) noexcept;
  [[nodiscard]] orbis::Result<void> flush() noexcept;
  [[nodiscard]] orbis::Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept;
};
static_assert(orbis::BlockTransport<BlkTransport>);

class PageCache {
 public:
  static constexpr std::size_t DEFAULT_MAX_BYTES = std::numeric_limits<std::size_t>::max();
  static constexpr std::size_t SMALL_ALIGN =
      std::max<std::size_t>(std::hardware_destructive_interference_size, alignof(std::max_align_t));
  static constexpr std::size_t PAGE_POOL_CAPACITY = 16;

 private:
  std::size_t m_max_bytes{DEFAULT_MAX_BYTES};
  std::size_t m_allocated_bytes{0};
  std::size_t m_pooled_bytes{0};
  std::size_t m_allocation_count{0};
  std::array<std::byte*, PAGE_POOL_CAPACITY> m_page_pool{};
  std::size_t m_pool_count{0};

  void evict_pool_for(std::size_t needed) noexcept;

 public:
  explicit constexpr PageCache(std::size_t max_bytes = DEFAULT_MAX_BYTES) noexcept
      : m_max_bytes(max_bytes) {}

  PageCache(const PageCache&) = delete;
  PageCache& operator=(const PageCache&) = delete;
  ~PageCache() noexcept { purge_pool(); }

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept;
  void free_aligned(std::byte* ptr, std::size_t bytes) noexcept;
  void purge_pool() noexcept;

  [[nodiscard]] constexpr std::size_t allocated_bytes() const noexcept { return m_allocated_bytes; }
  [[nodiscard]] constexpr std::size_t pooled_bytes() const noexcept { return m_pooled_bytes; }
  [[nodiscard]] constexpr std::size_t pooled_pages() const noexcept { return m_pool_count; }
  [[nodiscard]] constexpr std::size_t allocation_count() const noexcept {
    return m_allocation_count;
  }
};
static_assert(orbis::PageCacheBackend<PageCache>);

class Runtime {
 private:
  ulib::crypto::ChaChaRng m_rng{};
  std::atomic<orbis::MemoryPressure> m_pressure{orbis::MemoryPressure::None};

 public:
  Runtime() noexcept;
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  [[nodiscard]] std::uint64_t now_ns() noexcept;
  void fill_random(std::span<std::byte> out) noexcept;

  [[nodiscard]] orbis::MemoryPressure memory_pressure() const noexcept {
    return m_pressure.load(std::memory_order_acquire);
  }

  void set_memory_pressure(orbis::MemoryPressure level) noexcept {
    m_pressure.store(level, std::memory_order_release);
  }
};
static_assert(orbis::MemoryPressureRuntime<Runtime>);

[[nodiscard]] bool is_orbis_partition(const rt::blk::DeviceInfo& info) noexcept;
[[nodiscard]] orbis::Result<bool> is_blank_partition(BlkTransport& transport) noexcept;
}  // namespace user::orbis_srv

export namespace user::orbis_srv {
class Backend final : public vfs_server::FsBackend {
 public:
  static constexpr std::size_t DEFAULT_CACHE_PAGES = 256;

  using VolumeType = orbis::Volume<BlkTransport, PageCache, Runtime>;

  Backend(BlkTransport& dev, PageCache& cache, Runtime& rt,
          std::size_t cache_pages = DEFAULT_CACHE_PAGES) noexcept
      : m_vol(dev, cache, rt, cache_pages) {}

  Backend(const Backend&) = delete;
  Backend& operator=(const Backend&) = delete;

  ~Backend() noexcept override { clear_backing_vmos(); }

  [[nodiscard]] orbis::Result<void> mount() noexcept {
    auto r = m_vol.mount();
    if (r) {
      orbis::DirtyThrottlePolicy policy{};
      policy.enabled = true;
      policy.auto_checkpoint = true;
      m_vol.set_dirty_throttle_policy(policy);
    }

    return r;
  }

  [[nodiscard]] orbis::Result<void> format(const orbis::FormatOptions& opts = {}) noexcept {
    return m_vol.format(opts);
  }

  [[nodiscard]] orbis::Result<void> shutdown_sync() noexcept {
    return m_vol.is_mounted() && !m_vol.is_read_only() ? m_vol.sync() : orbis::Result<void>{};
  }

  [[nodiscard]] bool is_mounted() const noexcept { return m_vol.is_mounted(); }
  [[nodiscard]] bool is_read_only() const noexcept { return m_vol.is_read_only(); }
  [[nodiscard]] std::string_view label() const noexcept { return m_vol.label(); }
  [[nodiscard]] const VolumeType& volume() const noexcept { return m_vol; }
  [[nodiscard]] VolumeType& volume() noexcept { return m_vol; }
  void reclaim_backing_vmos() noexcept { clear_backing_vmos(); }

  // vfs_server::FsBackend
  [[nodiscard]] rt::vfs::FsInfoReply info() const noexcept override;
  void release_owner(std::uint64_t owner_badge) noexcept override {
    m_vol.tx_rollback_owner(owner_badge);
  }

  [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open(
      std::uint64_t dir_node_id, std::string_view rel_path, rt::vfs::Rights rights,
      rt::vfs::OpenDisposition disposition, std::uint32_t mode) noexcept override;

  void close(std::uint64_t node_id) noexcept override;

  [[nodiscard]] sys::Result<std::uint64_t> lookup_node(std::uint64_t dir_node_id,
                                                       std::string_view rel_path) noexcept override;

  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_node(std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_path(std::uint64_t dir_node_id,
                                                     std::string_view rel_path) noexcept override;

  [[nodiscard]] sys::Result<std::size_t> read(std::uint64_t node_id, std::uint64_t offset,
                                              std::span<std::byte> out) noexcept override;

  [[nodiscard]] sys::Result<std::size_t> write(std::uint64_t node_id, std::uint64_t offset,
                                               std::span<const std::byte> in,
                                               rt::vfs::IoFlags flags) noexcept override;

  [[nodiscard]] sys::Result<void> truncate(std::uint64_t node_id,
                                           std::uint64_t new_size) noexcept override;

  [[nodiscard]] sys::Result<vfs_server::ReadDirBatch> readdir(
      std::uint64_t dir_node_id, std::uint64_t cursor,
      std::span<rt::vfs::DirEntry> out) noexcept override;

  [[nodiscard]] sys::Result<void> mkdir(std::uint64_t dir_node_id, std::string_view rel_path,
                                        std::uint32_t mode) noexcept override;

  [[nodiscard]] sys::Result<void> unlink(std::uint64_t dir_node_id,
                                         std::string_view rel_path) noexcept override;

  [[nodiscard]] sys::Result<void> rename(std::uint64_t old_dir_node_id, std::string_view old_path,
                                         std::uint64_t new_dir_node_id,
                                         std::string_view new_path) noexcept override;

  [[nodiscard]] sys::Result<void> sync(std::uint64_t node_id) noexcept override;

  [[nodiscard]] sys::Result<rt::vfs::BackingVmo> get_backing_vmo(
      std::uint64_t node_id, rt::vfs::Rights rights) noexcept override;

  [[nodiscard]] sys::Result<void> set_attr(std::uint64_t node_id,
                                           const rt::vfs::SetAttrReq& attr) noexcept override;
  [[nodiscard]] sys::Result<void> link(std::uint64_t old_dir_node_id, std::string_view old_path,
                                       std::uint64_t new_dir_node_id,
                                       std::string_view new_path) noexcept override;
  [[nodiscard]] sys::Result<void> symlink(std::uint64_t dir_node_id, std::string_view rel_path,
                                          std::string_view target) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> readlink(std::uint64_t dir_node_id,
                                                  std::string_view rel_path,
                                                  std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<void> fallocate(std::uint64_t node_id, std::uint64_t offset,
                                            std::uint64_t len,
                                            std::uint32_t mode) noexcept override;
  [[nodiscard]] sys::Result<void> reflink(std::uint64_t src_node_id,
                                          std::uint64_t dst_node_id) noexcept override;
  [[nodiscard]] sys::Result<void> set_xattr(std::uint64_t node_id, std::string_view name,
                                            std::span<const std::byte> value,
                                            std::uint32_t flags) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_xattr(std::uint64_t node_id, std::string_view name,
                                                   std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<void> remove_xattr(std::uint64_t node_id,
                                               std::string_view name) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::XattrListBatch> list_xattr(
      std::uint64_t node_id, std::uint32_t cursor, std::span<char> out) noexcept override;
  [[nodiscard]] sys::Result<void> set_acl(
      std::uint64_t node_id, std::span<const rt::vfs::AclEntry> entries) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> get_acl(
      std::uint64_t node_id, std::span<rt::vfs::AclEntry> out) noexcept override;
  [[nodiscard]] sys::Result<void> remove_acl(std::uint64_t node_id) noexcept override;
  [[nodiscard]] sys::Result<std::uint32_t> create_snapshot(
      std::string_view name, std::uint32_t parent_snap_id) noexcept override;
  [[nodiscard]] sys::Result<void> delete_snapshot(std::uint32_t snap_id) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::SnapshotInfo> stat_snapshot(
      std::uint32_t snap_id) noexcept override;
  [[nodiscard]] sys::Result<vfs_server::SnapshotListBatch> list_snapshots(
      std::uint32_t start_snap_id, std::span<rt::vfs::SnapshotInfo> out) noexcept override;
  [[nodiscard]] sys::Result<rt::vfs::Stat> stat_in_snapshot(
      std::uint32_t snap_id, std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<std::size_t> read_in_snapshot(
      std::uint32_t snap_id, std::uint64_t node_id, std::uint64_t offset,
      std::span<std::byte> out) noexcept override;
  [[nodiscard]] sys::Result<std::uint64_t> tx_begin(std::uint64_t owner_badge) noexcept override;
  [[nodiscard]] sys::Result<void> tx_stage_write(std::uint64_t owner_badge, std::uint64_t tx_id,
                                                 std::uint64_t node_id, std::uint64_t offset,
                                                 std::span<const std::byte> data) noexcept override;
  [[nodiscard]] sys::Result<void> tx_stage_rename(std::uint64_t owner_badge, std::uint64_t tx_id,
                                                  std::uint64_t old_dir_node_id,
                                                  std::string_view old_path,
                                                  std::uint64_t new_dir_node_id,
                                                  std::string_view new_path) noexcept override;
  [[nodiscard]] sys::Result<void> tx_stage_unlink(std::uint64_t owner_badge, std::uint64_t tx_id,
                                                  std::uint64_t dir_node_id,
                                                  std::string_view rel_path) noexcept override;
  [[nodiscard]] sys::Result<void> tx_commit(std::uint64_t owner_badge,
                                            std::uint64_t tx_id) noexcept override;
  [[nodiscard]] sys::Result<void> tx_abort(std::uint64_t owner_badge,
                                           std::uint64_t tx_id) noexcept override;

 private:
  static constexpr std::uint32_t MAX_SYMLINK_DEPTH = 40;

  struct BackingVmoEntry : ulib::AvlNode {
    std::uint64_t ino{0};
    sys::CapId vmo{sys::NULL_CAP};
    std::uint64_t file_size{0};
    std::size_t vmo_pages{0};
  };

  struct BackingVmoTraits {
    [[nodiscard]] static bool less(const BackingVmoEntry& a, const BackingVmoEntry& b) noexcept {
      return a.ino < b.ino;
    }
  };

  using BackingVmoTree = ulib::AvlTree<BackingVmoEntry, BackingVmoTraits>;

  [[nodiscard]] static constexpr std::uint64_t to_ino(std::uint64_t node_id) noexcept {
    return node_id == 0 ? orbis::ROOT_INODE_ID : node_id;
  }

  [[nodiscard]] static constexpr sys::Error to_sys_error(orbis::FsError err) noexcept;
  [[nodiscard]] static constexpr rt::vfs::NodeKind to_node_kind(orbis::FileType ft) noexcept;
  [[nodiscard]] static constexpr rt::vfs::Stat make_stat(const orbis::InodeVal& ino) noexcept;

  [[nodiscard]] sys::Result<std::uint64_t> resolve_path(std::uint64_t dir_node_id,
                                                        std::string_view rel_path) noexcept;
  [[nodiscard]] sys::Result<std::pair<std::uint64_t, std::string_view>> resolve_parent(
      std::uint64_t dir_node_id, std::string_view rel_path) noexcept;

  [[nodiscard]] BackingVmoEntry* find_backing_vmo(std::uint64_t ino) noexcept;
  void invalidate_backing_vmo(std::uint64_t ino) noexcept;
  void clear_backing_vmos() noexcept;

  [[nodiscard]] sys::Result<std::uint64_t> resolve_path_depth(std::uint64_t dir_node_id,
                                                              std::string_view rel_path,
                                                              bool follow_last,
                                                              std::uint32_t depth) noexcept;

  VolumeType m_vol;
  BackingVmoTree m_backing_vmos{};
};

// Starvation-free two-priority gate: normal/background workers strictly yield
// while any high-priority Pager/Fault request is waiting.
class alignas(64) PriorityGate {
  rt::Mutex m_mutex{};
  rt::CondVar m_high_cv{};
  rt::CondVar m_normal_cv{};
  std::uint32_t m_high_waiting{0};
  bool m_busy{false};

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
    rt::LockGuard guard{m_mutex};
    ++m_high_waiting;
    m_high_cv.wait(m_mutex, [&]() noexcept { return !m_busy; });
    --m_high_waiting;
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
};

struct DispatcherStats {
  std::uint64_t general_ops{0};
  std::uint64_t pager_ops{0};
  std::uint64_t doorbell_ops{0};
  std::uint64_t high_priority_grants{0};
};

// Multi-worker dispatcher coordinating general VFS workers, IoRing doorbell handling,
// memory-pressure reclamation, and an isolated high-priority Pager/Fault lane.
class OrbisDispatcher {
  vfs_server::FsServer& m_server;
  Backend& m_backend;
  PageCache& m_cache;
  alignas(64) PriorityGate m_gate{};
  alignas(64) std::atomic<std::uint64_t> m_general_ops{0};
  std::atomic<std::uint64_t> m_pager_ops{0};
  std::atomic<std::uint64_t> m_doorbell_ops{0};
  std::atomic<std::uint64_t> m_high_priority_grants{0};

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
      case rt::vfs::FsOp::ReadVmo:
      case rt::vfs::FsOp::GetBackingVmo:
      case rt::vfs::FsOp::FsInfo:
        return true;
      default:
        return false;
    }
  }

  [[nodiscard]] static bool is_pager_open_allowed(const rt::rpc::Request& req) noexcept {
    auto body = req.read<rt::vfs::OpenReq>();
    if (!body || body->disposition != rt::vfs::OpenDisposition::OpenExisting) [[unlikely]] {
      return false;
    }

    constexpr rt::vfs::Rights FORBIDDEN =
        rt::vfs::Rights::Write | rt::vfs::Rights::ModifyDir | rt::vfs::Rights::Admin;
    return (body->rights & FORBIDDEN) == rt::vfs::Rights::None;
  }

 public:
  OrbisDispatcher(vfs_server::FsServer& server, Backend& backend, PageCache& cache) noexcept
      : m_server(server), m_backend(backend), m_cache(cache) {}

  OrbisDispatcher(const OrbisDispatcher&) = delete;
  OrbisDispatcher& operator=(const OrbisDispatcher&) = delete;

  [[nodiscard]] rt::rpc::Reply handle_general_rpc(const rt::rpc::Request& req) noexcept {
    bool high = is_high_priority_op(req.label());
    PriorityGate::Guard guard{m_gate, high};
    if (high) {
      m_high_priority_grants.fetch_add(1, std::memory_order_relaxed);
    }

    m_general_ops.fetch_add(1, std::memory_order_relaxed);
    return m_server.handle_rpc(req);
  }

  // Isolated Pager/Fault lane: rejects mutating ops and always preempts normal workers.
  [[nodiscard]] rt::rpc::Reply handle_pager_rpc(const rt::rpc::Request& req) noexcept {
    if (!is_pager_allowed_op(req.label()) ||
        (static_cast<rt::vfs::FsOp>(req.label()) == rt::vfs::FsOp::Open &&
         !is_pager_open_allowed(req))) [[unlikely]] {
      req.release_caps(0);
      return rt::rpc::Reply::error(sys::Error::PermissionDenied);
    }

    PriorityGate::Guard guard{m_gate, /*high=*/true};
    m_high_priority_grants.fetch_add(1, std::memory_order_relaxed);
    m_pager_ops.fetch_add(1, std::memory_order_relaxed);
    return m_server.handle_rpc(req);
  }

  void handle_doorbell(std::uint64_t bits) noexcept {
    {
      PriorityGate::Guard guard{m_gate, /*high=*/false};
      m_server.handle_doorbell(bits);
    }

    m_doorbell_ops.fetch_add(1, std::memory_order_relaxed);
  }

  [[nodiscard]] orbis::Result<orbis::PressureReclaimStats> handle_memory_pressure(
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

  [[nodiscard]] DispatcherStats stats() const noexcept {
    return DispatcherStats{
        .general_ops = m_general_ops.load(std::memory_order_relaxed),
        .pager_ops = m_pager_ops.load(std::memory_order_relaxed),
        .doorbell_ops = m_doorbell_ops.load(std::memory_order_relaxed),
        .high_priority_grants = m_high_priority_grants.load(std::memory_order_relaxed),
    };
  }
};
}  // namespace user::orbis_srv
