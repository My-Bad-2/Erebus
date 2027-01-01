module erebus.svc.root;

import erebus.containers;
import erebus.libc;
import erebus.proc;
import erebus.rt;
import erebus.sys;
import std;

namespace user::root {
namespace {
using namespace ulib::literals;

inline constexpr std::string_view DATA_MOUNT_POINT = "/data";
inline constexpr std::string_view DISK_SERVICES_DIR = "/services";
inline constexpr std::uint32_t DISK_WAIT_ATTEMPTS = 100;
inline constexpr std::uint64_t DISK_WAIT_POLL_NS = (50_ms).to_ns();
inline constexpr std::uint64_t MAX_DISK_ELF_BYTES = 64ul * 1024ul * 1024ul;

struct TrackerTarget {
  std::uint64_t owner_badge{0};
  std::uint32_t release_owner_op{0};
  sys::CapId endpoint{sys::NULL_CAP};
};

struct DiskElfName {
  std::array<char, rt::vfs::MAX_NAME> buf{};
  std::uint8_t len{0};

  [[nodiscard]] std::string_view view() const noexcept { return {buf.data(), len}; }
};

void drop_spawned_caps(const rt::elf::Spawned& spawned) noexcept {
  (void)sys::cap::remove(sys::NULL_CAP, spawned.thread);
  (void)sys::cap::remove(sys::NULL_CAP, spawned.process);
}

[[nodiscard]] bool is_safe_disk_elf_name(std::string_view name) noexcept {
  if (name.size() <= 4 || !name.ends_with(".elf") || name == "." || name == "..") {
    return false;
  }

  for (char ch : name) {
    if (ch == '/' || ch == '\0') {
      return false;
    }
  }

  return true;
}

[[nodiscard]] bool read_full_file(const rt::vfs::File& file, std::span<std::byte> dst) noexcept {
  std::size_t off = 0;
  while (off < dst.size()) {
    auto n = file.read_at(off, dst.subspan(off));
    if (!n || *n == 0) {
      return false;
    }

    off += *n;
  }

  return true;
}
}  // namespace

ProcessManager::~ProcessManager() noexcept {
  while (ChildNode* node = m_by_pid.first()) {
    m_by_pid.erase(*node);
    m_by_badge.erase(*node);
    drop_spawned_caps(node->spawned);
    delete node;
  }
}

ProcessManager::ChildNode* ProcessManager::find_child_by_pid(sys::ProcessId pid) noexcept {
  ChildNode* candidate = m_by_pid.lower_bound(
      pid, [](const ChildNode& item, sys::ProcessId key) noexcept { return item.pid < key; });
  if (candidate != nullptr && candidate->pid == pid) {
    return candidate;
  }

  return nullptr;
}

ProcessManager::ChildNode* ProcessManager::find_child_by_badge(std::uint64_t badge) noexcept {
  ChildNode* candidate = m_by_badge.lower_bound(
      badge, [](const ChildNode& item, std::uint64_t key) noexcept { return item.badge < key; });
  if (candidate != nullptr && candidate->badge == badge) {
    return candidate;
  }

  return nullptr;
}

bool ProcessManager::spawn_elf(std::string_view name, std::span<const std::byte> elf_bytes,
                               const sys::BootInfo& bi, const Supervisors& sup,
                               ServiceContext& ctx) noexcept {
  if (name.empty()) {
    return false;
  }

  if (name == "fb" && !bi.has_framebuffer()) {
    return false;
  }

  if (ctx.was_launched(name)) {
    rt::log::warn("skipping duplicate '{}' binary", name);
    return false;
  }

  auto* node = new ChildNode{};
  ctx.record_launched(name);

  std::uint64_t badge = m_next_badge++;
  if (m_next_badge <= 1) {
    m_next_badge = 2;
  }

  auto spawned = rt::ProcessBuilder::create(name, elf_bytes).and_then([&](rt::ProcessBuilder&& b) {
    configure_child_caps(b, name, badge, bi, sup, ctx);
    return std::move(b).spawn();
  });

  if (!spawned) [[unlikely]] {
    delete node;
    rt::log::error("failed to launch '{}': {}", name, sys::to_string(spawned.error()));
    return false;
  }

  auto pid = sys::proc::id(spawned->process);
  if (!pid || *pid == 0 || find_child_by_pid(*pid) != nullptr) [[unlikely]] {
    delete node;
    rt::log::error("failed to query pid for '{}', terminating child", name);
    (void)sys::proc::exit(-1, spawned->process);
    drop_spawned_caps(*spawned);
    return false;
  }

  node->pid = *pid;
  node->badge = badge;
  node->spawned = *spawned;
  m_by_pid.insert(*node);
  m_by_badge.insert(*node);
  if (name == "orbis") {
    m_orbis_pid = *pid;
  }

  rt::log::info("launched '{}' (pid {}, entry {:#x})", name, *pid, spawned->entry);
  return true;
}

void ProcessManager::launch_initrd(const sys::BootInfo& bi, const Supervisors& sup,
                                   ServiceContext& ctx) noexcept {
  if (bi.initrd.is_null() || bi.initrd_size == 0) {
    rt::log::warn("no initrd present");
    return;
  }

  auto mapped = sys::mem::map_object(bi.initrd, sys::AccessFlags::Read);
  if (!mapped) [[unlikely]] {
    rt::log::error("failed to map initrd: {}", sys::to_string(mapped.error()));
    return;
  }

  rt::MappedRegion unmap_initrd{*mapped};
  std::span archive{static_cast<const std::byte*>(*mapped), bi.initrd_size};

  auto parsed = rt::tar::for_each(archive, [&](const rt::tar::Entry& entry) {
    if (!entry.is_regular_file() || !entry.is_safe_path() || !entry.name.ends_with(".elf")) {
      return true;
    }

    std::string_view name = entry.basename();
    name.remove_suffix(4);
    (void)spawn_elf(name, entry.data, bi, sup, ctx);
    return true;
  });

  if (!parsed) {
    rt::log::error("initrd parse error: {}", sys::to_string(parsed.error()));
  }

  ctx.drop_ephemeral();
}

void ProcessManager::launch_disk_services(const sys::BootInfo& bi, const Supervisors& sup,
                                          ServiceContext& ctx) noexcept {
  if (!ctx.was_launched("orbis") || m_orbis_pid == 0) {
    return;
  }

  rt::UniqueCap data_ep{};
  for (std::uint32_t attempt = 0; attempt < DISK_WAIT_ATTEMPTS; ++attempt) {
    int orbis_status = 0;
    auto probe = sys::proc::wait(m_orbis_pid, &orbis_status, 1);
    if (probe) {
      rt::log::info("orbis exited before mounting {} (status {})", DATA_MOUNT_POINT, orbis_status);
      cleanup_pid(m_orbis_pid, sup.registry_ep);
      m_orbis_pid = 0;
      return;
    }

    auto vfs = rt::vfs::VfsClient::try_connect(sup.registry_ep);
    if (vfs) {
      auto resolved = vfs->resolve_mount(DATA_MOUNT_POINT);
      if (resolved) {
        if (resolved->rel_path_view() == "/") {
          data_ep = rt::UniqueCap{resolved->fs_endpoint, /*owned=*/true};
          break;
        }

        (void)sys::cap::remove(sys::NULL_CAP, resolved->fs_endpoint);
      }
    }

    (void)sys::time::sleep_for(DISK_WAIT_POLL_NS);
  }

  if (!data_ep.valid()) {
    rt::log::info("{} not mounted; skipping disk services", DATA_MOUNT_POINT);
    return;
  }

  rt::vfs::FsClient fs{data_ep.get()};
  auto dir_open = fs.open(DISK_SERVICES_DIR, rt::vfs::Rights::Read | rt::vfs::Rights::Stat,
                          rt::vfs::OpenDisposition::OpenExisting);
  if (!dir_open) {
    if (dir_open.error() != sys::Error::NotFound) {
      rt::log::warn("failed to open {}{}: {}", DATA_MOUNT_POINT, DISK_SERVICES_DIR,
                    sys::to_string(dir_open.error()));
    }

    return;
  }

  if (dir_open->status != rt::vfs::OpenStatus::Opened) {
    if (!dir_open->cap.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, dir_open->cap);
    }

    return;
  }

  rt::vfs::File dir{data_ep.get(), dir_open->handle_id, /*owns_ep=*/false};
  ulib::Vector<DiskElfName> names{};
  std::uint64_t cursor = 0;
  while (true) {
    auto batch = dir.readdir(cursor);
    if (!batch) {
      rt::log::warn("readdir {}{} failed: {}", DATA_MOUNT_POINT, DISK_SERVICES_DIR,
                    sys::to_string(batch.error()));
      return;
    }

    for (std::uint32_t i = 0; i < batch->count; ++i) {
      const auto& ent = batch->entries[i];
      if (ent.kind != rt::vfs::NodeKind::Regular) {
        continue;
      }

      std::string_view fname = ent.name_view();
      if (!is_safe_disk_elf_name(fname)) {
        continue;
      }

      DiskElfName item{};
      item.len = static_cast<std::uint8_t>(fname.size());
      std::memcpy(item.buf.data(), fname.data(), fname.size());
      if (!names.push_back(item)) {
        rt::log::warn("out of memory listing disk services");
        return;
      }
    }

    if (batch->eof != 0 || batch->count == 0) {
      break;
    }

    cursor = batch->next_cursor;
  }

  for (std::size_t i = 1; i < names.size(); ++i) {
    DiskElfName key = names[i];
    std::size_t j = i;
    while (j > 0 && names[j - 1].view() > key.view()) {
      names[j] = names[j - 1];
      --j;
    }

    names[j] = key;
  }

  for (const auto& entry : names) {
    std::array<char, rt::vfs::MAX_PATH> path_buf{};
    std::string_view fname = entry.view();
    std::size_t full_len = DISK_SERVICES_DIR.size() + 1 + fname.size();
    if (full_len > path_buf.size()) {
      continue;
    }

    std::memcpy(path_buf.data(), DISK_SERVICES_DIR.data(), DISK_SERVICES_DIR.size());
    path_buf[DISK_SERVICES_DIR.size()] = '/';
    std::memcpy(path_buf.data() + DISK_SERVICES_DIR.size() + 1, fname.data(), fname.size());
    std::string_view rel_path{path_buf.data(), full_len};

    auto fopen = fs.open(rel_path, rt::vfs::Rights::Read | rt::vfs::Rights::Stat,
                         rt::vfs::OpenDisposition::OpenExisting);
    if (!fopen || fopen->status != rt::vfs::OpenStatus::Opened) {
      if (fopen && !fopen->cap.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, fopen->cap);
      }

      rt::log::warn("failed to open {}{}", DATA_MOUNT_POINT, rel_path);
      continue;
    }

    rt::vfs::File file{data_ep.get(), fopen->handle_id, /*owns_ep=*/false};
    auto st = file.stat();
    if (!st || st->kind != rt::vfs::NodeKind::Regular || st->size == 0 ||
        st->size > MAX_DISK_ELF_BYTES) {
      rt::log::warn("skipping invalid disk ELF {}{}", DATA_MOUNT_POINT, rel_path);
      continue;
    }

    ulib::Vector<std::byte> elf{};
    if (!elf.resize(static_cast<std::size_t>(st->size))) {
      rt::log::error("out of memory loading {}{}", DATA_MOUNT_POINT, rel_path);
      continue;
    }

    std::span<std::byte> elf_span{elf.data(), elf.size()};
    if (!read_full_file(file, elf_span)) {
      rt::log::warn("failed to read {}{}", DATA_MOUNT_POINT, rel_path);
      continue;
    }

    std::string_view name = fname;
    name.remove_suffix(4);
    if (spawn_elf(name, elf_span, bi, sup, ctx)) {
      rt::log::info("loaded '{}' from {}{}", name, DATA_MOUNT_POINT, rel_path);
    }
  }
}

void ProcessManager::cleanup_pid(sys::ProcessId target_pid, sys::CapId registry_ep) noexcept {
  ulib::Vector<sys::ProcessId> worklist;
  if (!worklist.push_back(target_pid)) [[unlikely]] {
    return;
  }

  for (std::size_t idx = 0; idx < worklist.size(); ++idx) {
    sys::ProcessId pid = worklist[idx];
    ChildNode* node = find_child_by_pid(pid);
    if (node == nullptr) {
      continue;
    }

    std::uint64_t badge = node->badge;
    rt::elf::Spawned spawned = node->spawned;
    m_by_pid.erase(*node);
    m_by_badge.erase(*node);
    delete node;

    (void)rt::registry::unpublish_owner(badge, registry_ep);

    // Snapshot all active owner-tracking services before dispatching ReleaseOwner RPCs.
    ulib::Vector<TrackerTarget> trackers;
    std::uint32_t cursor = 0;
    while (true) {
      auto batch = rt::registry::query_trackers(cursor, registry_ep);
      if (!batch || batch->count == 0) {
        break;
      }

      for (std::uint32_t i = 0; i < batch->count; ++i) {
        TrackerTarget target{
            .owner_badge = batch->entries[i].owner_badge,
            .release_owner_op = batch->entries[i].release_owner_op,
            .endpoint = batch->endpoints[i],
        };

        if (!target.endpoint.is_null()) {
          if (!trackers.push_back(target)) {
            (void)sys::cap::remove(sys::NULL_CAP, target.endpoint);
          }
        }
      }

      cursor += batch->count;
      if (cursor >= batch->total) {
        break;
      }
    }

    for (const TrackerTarget& t : trackers) {
      if (ChildNode* svc = find_child_by_badge(t.owner_badge)) {
        // Non-blocking liveness probe avoids an infinite RPC send if the service died just
        // before this child was reaped.
        int svc_status = 0;
        auto probe = sys::proc::wait(svc->pid, &svc_status, 1);
        if (!probe && probe.error() == sys::Error::Timeout) {
          (void)rt::rpc::call_void(t.endpoint, t.release_owner_op,
                                   rt::rpc::OwnerReq{.owner_badge = badge});
        } else {
          if (probe) {
            rt::log::info("child pid {} exited with status {}", *probe, svc_status);
          }

          (void)worklist.push_back(svc->pid);
        }
      }

      (void)sys::cap::remove(sys::NULL_CAP, t.endpoint);
    }

    drop_spawned_caps(spawned);
  }
}

void ProcessManager::reap_all(sys::CapId registry_ep) noexcept {
  while (!m_by_pid.empty()) {
    int status = 0;
    auto pid = sys::proc::wait(sys::ANY_CHILD, &status);
    if (!pid) {
      if (pid.error() != sys::Error::NotFound) {
        rt::log::error("wait error: {}", sys::to_string(pid.error()));
      }

      break;
    }

    rt::log::info("child pid {} exited with status {}", *pid, status);
    cleanup_pid(*pid, registry_ep);
  }

  while (ChildNode* node = m_by_pid.first()) {
    m_by_pid.erase(*node);
    m_by_badge.erase(*node);
    drop_spawned_caps(node->spawned);
    delete node;
  }
}
}  // namespace user::root
