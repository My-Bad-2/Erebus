// End-to-end userspace Orbis server tests: PageCache pooling/alignment/ceiling,
// BlkTransport FUA/RO/blank-partition checks, VFS mount/CRUD/VMO/IoRing/persistence,
// capability/ShareMode isolation, orphan directories, and ReleaseOwner cleanup.
#include <cstring>
#include <macros/ktest.hpp>
#include <macros/support.hpp>

import std;
import erebus.format;
import erebus.sys;
import erebus.rt;
import erebus.blk_server;
import erebus.vfs_server;
import erebus.orbis;
import erebus.svc.orbis;
import erebus.svc.ramdisk;
import erebus.svc.vfs;
import erebus.utest.support;

namespace user::testing {
namespace {
class ReadOnlyDisk final : public blk_server::BlockBackend {
  blk_server::BlockBackend& m_inner;

 public:
  explicit ReadOnlyDisk(blk_server::BlockBackend& inner) noexcept : m_inner(inner) {}

  [[nodiscard]] rt::blk::DeviceInfo info() const noexcept override {
    rt::blk::DeviceInfo inf = m_inner.info();
    inf.flags = inf.flags | rt::blk::DeviceFlags::ReadOnly;
    return inf;
  }

  [[nodiscard]] sys::Result<std::uint32_t> execute(
      const blk_server::IoRequest& req) noexcept override {
    if (req.op == rt::blk::IoOp::Write || req.op == rt::blk::IoOp::Discard) {
      return std::unexpected(sys::Error::AccessDenied);
    }

    return m_inner.execute(req);
  }
};

struct BlkHarness {
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId bell{sys::NULL_CAP};
  blk_server::BlockDriverServer server;
  std::uint32_t dev_id{0};
  rt::blk::DeviceInfo info{};
  rt::Thread thread{};

  BlkHarness(sys::CapId endpoint, sys::CapId doorbell) noexcept
      : ep(endpoint), bell(doorbell), server(doorbell) {}

  [[nodiscard]] static sys::Result<BlkHarness*> start(blk_server::BlockBackend& backend,
                                                      const char* name) noexcept {
    auto ep = sys::cap::create_endpoint();
    if (!ep) {
      return std::unexpected(ep.error());
    }

    auto bell = sys::cap::create_notification();
    if (!bell) {
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(bell.error());
    }

    auto* h = new BlkHarness(*ep, *bell);
    if (h == nullptr) {
      (void)sys::cap::remove(sys::NULL_CAP, *bell);
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto dev_id = h->server.add_backend(backend);
    if (!dev_id) {
      delete h;
      (void)sys::cap::remove(sys::NULL_CAP, *bell);
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(dev_id.error());
    }

    h->dev_id = *dev_id;
    h->info = backend.info();
    h->info.device_id = *dev_id;

    auto th = rt::Thread::spawn(
        name,
        [](void* raw) noexcept {
          auto* self = static_cast<BlkHarness*>(raw);
          rt::rpc::Server rpc_srv{self->ep, self->bell};
          (void)rpc_srv.run(
              [self](const rt::rpc::Request& req) noexcept { return self->server.handle_rpc(req); },
              [self](std::uint64_t bits) noexcept { self->server.handle_doorbell(bits); });
        },
        h);
    if (!th) {
      delete h;
      (void)sys::cap::remove(sys::NULL_CAP, *bell);
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(th.error());
    }

    h->thread = std::move(*th);
    return h;
  }

  [[nodiscard]] sys::Result<orbis_srv::BlkTransport> open_transport(
      std::size_t io_window = orbis_srv::BlkTransport::DEFAULT_IO_WINDOW_BYTES) const noexcept {
    auto client_ep =
        sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP,
                       sys::CapRights::ClientCall | sys::CapRights::Grant, /*badge=*/42);
    if (!client_ep) {
      return std::unexpected(client_ep.error());
    }

    return orbis_srv::BlkTransport::open(
        rt::blk::OpenedDevice{
            .driver_ep = *client_ep,
            .local_device_id = dev_id,
            .info = info,
        },
        io_window);
  }

  ~BlkHarness() noexcept {
    if (!ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, ep);
      (void)sys::cap::remove(sys::NULL_CAP, ep);
      ep = sys::NULL_CAP;
    }

    if (!bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, bell);
      bell = sys::NULL_CAP;
    }

    if (thread.joinable()) {
      (void)thread.join();
    }
  }
};

struct OrbisServerHarness {
  orbis_srv::BlkTransport transport;
  orbis_srv::PageCache cache{};
  orbis_srv::Runtime runtime{};
  orbis_srv::Backend backend;
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId bell{sys::NULL_CAP};
  vfs_server::FsServer* server{nullptr};
  rt::Thread thread{};

  OrbisServerHarness(orbis_srv::BlkTransport&& t, sys::CapId endpoint, sys::CapId doorbell,
                     rt::vfs::MountFlags mount_flags) noexcept
      : transport(std::move(t)),
        backend(transport, cache, runtime),
        ep(endpoint),
        bell(doorbell),
        server(new vfs_server::FsServer(backend, doorbell, mount_flags)) {}

  [[nodiscard]] static sys::Result<OrbisServerHarness*> start(
      BlkHarness& blk, bool format_fresh,
      rt::vfs::MountFlags mount_flags = rt::vfs::MountFlags::None) noexcept {
    auto t = blk.open_transport();
    if (!t) {
      return std::unexpected(t.error());
    }

    auto ep = sys::cap::create_endpoint();
    if (!ep) {
      return std::unexpected(ep.error());
    }

    auto bell = sys::cap::create_notification();
    if (!bell) {
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(bell.error());
    }

    auto* h = new OrbisServerHarness(std::move(*t), *ep, *bell, mount_flags);
    if (h == nullptr || h->server == nullptr) {
      delete h;
      (void)sys::cap::remove(sys::NULL_CAP, *bell);
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    if (format_fresh) {
      if (!h->backend.format(orbis::FormatOptions{.label = "orbis-srv-test"})) {
        delete h;
        return std::unexpected(sys::Error::HardwareError);
      }
    }

    if (!h->backend.mount()) {
      delete h;
      return std::unexpected(sys::Error::HardwareError);
    }

    auto th = rt::Thread::spawn(
        "orbis-srv-test",
        [](void* raw) noexcept {
          auto* self = static_cast<OrbisServerHarness*>(raw);
          rt::rpc::Server rpc_srv{self->ep, self->bell};
          (void)rpc_srv.run(
              [self](const rt::rpc::Request& req) noexcept {
                return self->server->handle_rpc(req);
              },
              [self](std::uint64_t bits) noexcept { self->server->handle_doorbell(bits); });
        },
        h);
    if (!th) {
      delete h;
      return std::unexpected(th.error());
    }

    h->thread = std::move(*th);
    return h;
  }

  void stop_and_sync() noexcept {
    if (!ep.is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, ep);
      (void)sys::cap::remove(sys::NULL_CAP, ep);
      ep = sys::NULL_CAP;
    }

    if (thread.joinable()) {
      (void)thread.join();
    }

    delete server;
    server = nullptr;

    (void)backend.shutdown_sync();

    if (!bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, bell);
      bell = sys::NULL_CAP;
    }
  }

  ~OrbisServerHarness() noexcept { stop_and_sync(); }
};

template <typename T>
struct DeleteGuard {
  T* ptr{nullptr};
  ~DeleteGuard() noexcept { delete ptr; }
};

void fill_seq(std::span<std::byte> buf, std::uint8_t seed) noexcept {
  for (std::size_t i = 0; i < buf.size(); ++i) {
    buf[i] = static_cast<std::byte>((i * 29u + seed) & 0xFFu);
  }
}

[[nodiscard]] sys::Result<rt::UniqueCap> mint_client(
    sys::CapId ep, std::uint64_t owner,
    rt::vfs::MountFlags flags = rt::vfs::MountFlags::None) noexcept {
  auto minted = sys::cap::mint(sys::NULL_CAP, ep, sys::NULL_CAP,
                               sys::CapRights::ClientCall | sys::CapRights::Grant,
                               rt::vfs::pack_mount_badge(owner, flags));
  if (!minted) {
    return std::unexpected(minted.error());
  }

  return rt::UniqueCap{*minted};
}
}  // namespace

KTEST(OrbisServer, page_cache_alignment_pooling_and_oom_ceiling) {
  constexpr std::size_t CEILING = 3 * sys::PAGE_SIZE;
  orbis_srv::PageCache cache{CEILING};

  // Small allocations are 64-byte aligned and tracked.
  std::byte* s1 = cache.alloc_aligned(128);
  KREQUIRE(s1 != nullptr);
  KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(s1) % orbis_srv::PageCache::SMALL_ALIGN, 0u);
  KEXPECT_EQ(cache.allocated_bytes(), 128u);
  KEXPECT_EQ(cache.allocation_count(), 1u);
  cache.free_aligned(s1, 128);
  KEXPECT_EQ(cache.allocated_bytes(), 0u);
  KEXPECT_EQ(cache.allocation_count(), 0u);

  // 4 KiB page pooling reuses freed pages with zero unmap/alloc churn.
  std::byte* p1 = cache.alloc_aligned(sys::PAGE_SIZE);
  KREQUIRE(p1 != nullptr);
  KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(p1) % sys::PAGE_SIZE, 0u);
  cache.free_aligned(p1, sys::PAGE_SIZE);
  KEXPECT_EQ(cache.allocated_bytes(), 0u);
  KEXPECT_EQ(cache.pooled_pages(), 1u);
  std::byte* p1_reused = cache.alloc_aligned(sys::PAGE_SIZE);
  KREQUIRE(p1_reused != nullptr);
  KEXPECT_EQ(p1_reused, p1);
  KEXPECT_EQ(cache.pooled_pages(), 0u);

  // Ceiling returns nullptr instead of aborting.
  std::byte* p2 = cache.alloc_aligned(sys::PAGE_SIZE);
  std::byte* p3 = cache.alloc_aligned(sys::PAGE_SIZE);
  KREQUIRE(p2 != nullptr && p3 != nullptr);
  KEXPECT(cache.alloc_aligned(sys::PAGE_SIZE) == nullptr);
  KEXPECT(cache.alloc_aligned(64) == nullptr);

  cache.free_aligned(p1_reused, sys::PAGE_SIZE);
  cache.free_aligned(p2, sys::PAGE_SIZE);
  cache.free_aligned(p3, sys::PAGE_SIZE);
  KEXPECT_EQ(cache.allocated_bytes(), 0u);
  KEXPECT_EQ(cache.pooled_pages(), 3u);

  // Larger allocation evicts pooled 4 KiB pages to stay within ceiling.
  std::byte* big = cache.alloc_aligned(2 * sys::PAGE_SIZE);
  KREQUIRE(big != nullptr);
  KEXPECT(cache.allocated_bytes() + cache.pooled_bytes() <= CEILING);
  cache.free_aligned(big, 2 * sys::PAGE_SIZE);

  cache.purge_pool();
  KEXPECT_EQ(cache.pooled_pages(), 0u);
  KEXPECT_EQ(cache.pooled_bytes(), 0u);
  KEXPECT_EQ(cache.allocated_bytes(), 0u);
}

KTEST(OrbisServer, transport_rw_fua_ro_and_blank_partition_detection) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_t", 512, 2048);
  KREQUIRE_OK(ram);

  // Partition discovery validation.
  rt::blk::DeviceInfo info = ram->info();
  KEXPECT(!orbis_srv::is_orbis_partition(info));
  info.is_gpt = 1;
  info.type_guid = orbis::ORBIS_GPT_TYPE_GUID;
  KEXPECT(orbis_srv::is_orbis_partition(info));
  info.block_size = 768;  // non-power-of-two
  KEXPECT(!orbis_srv::is_orbis_partition(info));
  info.block_size = 512;
  info.block_count = (orbis::MIN_VOLUME_BLOCKS - 1) * (orbis::BLOCK_SIZE / 512);
  KEXPECT(!orbis_srv::is_orbis_partition(info));

  auto blk_res = BlkHarness::start(*ram, "orbis-blk-t");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  {
    auto t = (*blk_res)->open_transport();
    KREQUIRE_OK(t);
    KEXPECT(!t->is_read_only());

    // Fresh ramdisk is blank.
    auto blank0 = orbis_srv::is_blank_partition(*t);
    KREQUIRE(blank0.has_value());
    KEXPECT(*blank0);

    // Read/write/FUA/flush/discard roundtrip.
    std::array<std::byte, orbis::BLOCK_SIZE> wr{};
    std::array<std::byte, orbis::BLOCK_SIZE> rd{};
    fill_seq(wr, 17);
    std::uint64_t sb0_sec = orbis::SB_SLOT0_LBA * (orbis::BLOCK_SIZE / 512);
    KREQUIRE(t->write_sectors(sb0_sec, 8, wr, true).has_value());
    KREQUIRE(t->flush().has_value());
    KREQUIRE(t->read_sectors(sb0_sec, 8, rd).has_value());
    KEXPECT_EQ(std::memcmp(wr.data(), rd.data(), wr.size()), 0);

    // Non-zero bytes in superblock slot must prevent blank detection (no silent wipe).
    auto blank1 = orbis_srv::is_blank_partition(*t);
    KREQUIRE(blank1.has_value());
    KEXPECT(!*blank1);

    KEXPECT(t->discard(sb0_sec, 8).has_value());
  }

  // Read-only device rejects writes, flush, and discard with ReadOnlyVolume.
  ReadOnlyDisk ro_disk{*ram};
  auto ro_blk = BlkHarness::start(ro_disk, "orbis-ro-blk");
  KREQUIRE_OK(ro_blk);
  DeleteGuard<BlkHarness> ro_blk_guard{*ro_blk};

  auto ro_t = (*ro_blk)->open_transport();
  KREQUIRE_OK(ro_t);
  KEXPECT(ro_t->is_read_only());
  std::array<std::byte, orbis::BLOCK_SIZE> buf{};
  KEXPECT_EQ(ro_t->write_sectors(0, 8, buf, false).error(), orbis::FsError::ReadOnlyVolume);
  KEXPECT_EQ(ro_t->flush().error(), orbis::FsError::ReadOnlyVolume);
  KEXPECT_EQ(ro_t->discard(0, 8).error(), orbis::FsError::ReadOnlyVolume);
  KEXPECT(ro_t->read_sectors(0, 8, buf).has_value());
}

KTEST(OrbisServer, vfs_mount_crud_vmo_ioring_and_persistence) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_fs", 512, 4096);  // 2 MiB
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-p");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  constexpr std::size_t VMO_BYTES = 16 * 1024;
  std::array<std::byte, VMO_BYTES> vmo_pattern{};
  fill_seq(vmo_pattern, 73);
  std::string_view inline_msg = "hello-orbis-inline!";

  {
    auto srv_res = OrbisServerHarness::start(**blk_res, /*format_fresh=*/true);
    KREQUIRE_OK(srv_res);
    DeleteGuard<OrbisServerHarness> srv_guard{*srv_res};

    vfs::VfsService vfs_svc{};
    constexpr auto MOUNT_RIGHTS =
        sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint;
    auto mount_cap = sys::cap::copy(sys::NULL_CAP, (*srv_res)->ep, sys::NULL_CAP, MOUNT_RIGHTS);
    KREQUIRE_OK(mount_cap);
    auto mount_id = vfs_svc.mount_internal("/data", *mount_cap);
    KREQUIRE_OK(mount_id);

    auto cli_cap = mint_client((*srv_res)->ep, 100);
    KREQUIRE_OK(cli_cap);
    rt::vfs::FsClient cli{cli_cap->get()};

    auto info = cli.fs_info();
    KREQUIRE_OK(info);
    KEXPECT_EQ(info->block_size, orbis::BLOCK_SIZE);
    KEXPECT(rt::vfs::has_flag(info->caps, rt::vfs::FsCaps::IoRing));
    KEXPECT(rt::vfs::has_flag(info->caps, rt::vfs::FsCaps::Sync));
    KEXPECT(rt::vfs::has_flag(info->caps, rt::vfs::FsCaps::Rename));

    // Inline write + Append + Sync.
    KREQUIRE_OK(cli.mkdir("/sub"));
    auto f_in =
        cli.open("/sub/note.txt", rt::vfs::Rights::ReadWrite, rt::vfs::OpenDisposition::CreateNew);
    KREQUIRE_OK(f_in);
    KREQUIRE_EQ(cli.write_inline(f_in->handle_id, 0, std::as_bytes(std::span{inline_msg})).value(),
                inline_msg.size());
    std::string_view bang = "!";
    KREQUIRE_EQ(cli.write_inline(f_in->handle_id, 0, std::as_bytes(std::span{bang}),
                                 rt::vfs::IoFlags::Append | rt::vfs::IoFlags::Sync)
                    .value(),
                bang.size());
    KREQUIRE_OK(cli.close(f_in->handle_id));

    // VMO SharedBuffer I/O.
    auto f_big =
        cli.open("/big.bin", rt::vfs::Rights::ReadWrite, rt::vfs::OpenDisposition::CreateNew);
    KREQUIRE_OK(f_big);
    auto shbuf = rt::vfs::SharedBuffer::create(cli_cap->get(), VMO_BYTES, /*writable=*/true);
    KREQUIRE_OK(shbuf);
    std::memcpy(shbuf->bytes().data(), vmo_pattern.data(), VMO_BYTES);
    KREQUIRE_EQ(cli.write_vmo(f_big->handle_id, shbuf->buf_id(), 0, 0, VMO_BYTES).value(),
                VMO_BYTES);

    // IoRing async write + sync + read back.
    auto ring = rt::vfs::RingSession::open(cli_cap->get());
    KREQUIRE_OK(ring);
    std::memset(shbuf->bytes().data(), 0, 4096);
    std::array<std::byte, 4096> ring_pat{};
    fill_seq(ring_pat, 205);
    std::memcpy(shbuf->bytes().data(), ring_pat.data(), ring_pat.size());
    auto cqe1 = ring->submit_sync(rt::vfs::FsSqe{
        .user_data = 1,
        .file_offset = 4096,
        .buf_offset = 0,
        .len = ring_pat.size(),
        .handle_id = f_big->handle_id,
        .buf_id = shbuf->buf_id(),
        .op = rt::vfs::RingOp::Write,
    });
    KREQUIRE_OK(cqe1);
    KEXPECT_EQ(cqe1->user_data, 1u);
    KEXPECT_EQ(cqe1->status, sys::Error::Success);
    KEXPECT_EQ(cqe1->bytes_transferred, ring_pat.size());
    std::memcpy(vmo_pattern.data() + 4096, ring_pat.data(), ring_pat.size());

    auto cqe2 = ring->submit_sync(rt::vfs::FsSqe{
        .user_data = 2,
        .handle_id = f_big->handle_id,
        .op = rt::vfs::RingOp::Sync,
    });
    KREQUIRE_OK(cqe2);
    KEXPECT_EQ(cqe2->user_data, 2u);
    KEXPECT_EQ(cqe2->status, sys::Error::Success);

    ring->close();
    shbuf->close();
    KREQUIRE_OK(cli.close(f_big->handle_id));

    // Paginated readdir + rename + unlink + rmdir.
    KREQUIRE_OK(cli.mkdir("/many"));
    for (int i = 0; i < 10; ++i) {
      char path_buf[32]{};
      ulib::StringBuffer sb{path_buf, sizeof(path_buf)};
      ulib::format_to(sb, "/many/f{:02}", i);
      auto f = cli.open(sb.view(), rt::vfs::Rights::Write, rt::vfs::OpenDisposition::CreateNew);
      KREQUIRE_OK(f);
      KREQUIRE_OK(cli.close(f->handle_id));
    }

    auto d = cli.open("/many", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
    KREQUIRE_OK(d);
    std::size_t seen = 0;
    std::uint64_t cursor = 0;
    while (true) {
      auto batch = cli.readdir(d->handle_id, cursor, 4);
      KREQUIRE_OK(batch);
      seen += batch->count;
      if (batch->eof) {
        break;
      }
      cursor = batch->next_cursor;
    }
    KEXPECT_EQ(seen, 10u);
    KREQUIRE_OK(cli.close(d->handle_id));

    KREQUIRE_OK(cli.rename("/sub/note.txt", "/note_moved.txt"));
    KREQUIRE_OK(cli.unlink("/sub"));  // Empty dir unlinks via rmdir.
    KREQUIRE_OK(cli.sync(0));
    (*srv_res)->stop_and_sync();
    vfs_svc.unmount_all();
  }

  // Remount fresh server on the same ramdisk and verify persistence + fsck.
  {
    auto srv_res = OrbisServerHarness::start(**blk_res, /*format_fresh=*/false);
    KREQUIRE_OK(srv_res);
    DeleteGuard<OrbisServerHarness> srv_guard{*srv_res};

    auto cli_cap = mint_client((*srv_res)->ep, 100);
    KREQUIRE_OK(cli_cap);
    rt::vfs::FsClient cli{cli_cap->get()};

    auto f_note = cli.open("/note_moved.txt", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
    KREQUIRE_OK(f_note);
    std::array<std::byte, 64> rbuf{};
    auto n = cli.read_inline(f_note->handle_id, 0, rbuf);
    KREQUIRE_OK(n);
    KEXPECT_EQ(*n, inline_msg.size() + 1);
    KEXPECT_EQ(std::memcmp(rbuf.data(), inline_msg.data(), inline_msg.size()), 0);
    KEXPECT_EQ(rbuf[inline_msg.size()], std::byte{'!'});
    KREQUIRE_OK(cli.close(f_note->handle_id));

    auto f_big = cli.open("/big.bin", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
    KREQUIRE_OK(f_big);
    auto shbuf = rt::vfs::SharedBuffer::create(cli_cap->get(), VMO_BYTES, /*writable=*/true);
    KREQUIRE_OK(shbuf);
    KREQUIRE_EQ(cli.read_vmo(f_big->handle_id, shbuf->buf_id(), 0, 0, VMO_BYTES).value(),
                VMO_BYTES);
    KEXPECT_EQ(std::memcmp(shbuf->bytes().data(), vmo_pattern.data(), VMO_BYTES), 0);
    shbuf->close();
    KREQUIRE_OK(cli.close(f_big->handle_id));

    (*srv_res)->stop_and_sync();
    KEXPECT((*srv_res)->backend.volume().fsck().has_value());
  }
}

KTEST(OrbisServer, security_share_modes_orphans_and_client_disconnect) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_sec", 512, 4096);  // 2 MiB
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-s");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  auto srv_res = OrbisServerHarness::start(**blk_res, /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<OrbisServerHarness> srv_guard{*srv_res};

  auto cap_a = mint_client((*srv_res)->ep, 10);
  auto cap_b = mint_client((*srv_res)->ep, 20);
  auto cap_ro = mint_client((*srv_res)->ep, 10, rt::vfs::MountFlags::ReadOnly);
  KREQUIRE_OK(cap_a);
  KREQUIRE_OK(cap_b);
  KREQUIRE_OK(cap_ro);

  rt::vfs::FsClient cli_a{cap_a->get()};
  rt::vfs::FsClient cli_b{cap_b->get()};
  rt::vfs::FsClient cli_ro{cap_ro->get()};

  // Read-only badge blocks writes, creates, and global sync(0).
  KEXPECT_ERROR(cli_ro.open("/denied", rt::vfs::Rights::Read, rt::vfs::OpenDisposition::CreateNew),
                sys::Error::AccessDenied);
  KEXPECT_ERROR(cli_ro.sync(0), sys::Error::AccessDenied);

  // Cross-client handle isolation + ShareMode::Read conflict.
  auto fa = cli_a.open("/shared.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                       rt::vfs::OpenDisposition::CreateNew, rt::vfs::ShareMode::Read);
  KREQUIRE_OK(fa);
  std::array<std::byte, 4096> data{};
  fill_seq(data, 99);
  KREQUIRE_EQ(cli_a.write_inline(fa->handle_id, 0, std::span{data}.first(256)).value(), 256u);

  KEXPECT_ERROR(cli_b.stat_handle(fa->handle_id), sys::Error::NotFound);
  KEXPECT_ERROR(cli_b.close(fa->handle_id), sys::Error::NotFound);
  KEXPECT_ERROR(cli_b.open("/shared.bin", rt::vfs::Rights::Write,
                           rt::vfs::OpenDisposition::OpenExisting, rt::vfs::ShareMode::All),
                sys::Error::WouldBlock);
  KEXPECT_ERROR(cli_b.unlink("/shared.bin"), sys::Error::WouldBlock);
  KREQUIRE_OK(cli_a.close(fa->handle_id));

  // Unlinked-while-open directory stays orphaned until close; mutations inside fail.
  KREQUIRE_OK(cli_a.mkdir("/odir"));
  auto od = cli_a.open("/odir", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat);
  KREQUIRE_OK(od);
  KREQUIRE_OK(cli_a.unlink("/odir"));
  KEXPECT_ERROR(cli_a.stat_path("/odir"), sys::Error::NotFound);
  KEXPECT_EQ(cli_a.stat_handle(od->handle_id).value().nlink, 0u);
  KEXPECT_ERROR(
      cli_a.open("/inside", rt::vfs::Rights::ReadWrite, rt::vfs::OpenDisposition::CreateNew,
                 rt::vfs::ShareMode::All, od->handle_id),
      sys::Error::NotFound);
  KREQUIRE_OK(cli_a.close(od->handle_id));
  KREQUIRE_OK(cli_a.sync(0));

  // Unlinked-while-open file is reclaimed automatically on abrupt client ReleaseOwner.
  auto free_before = cli_a.fs_info().value().free_blocks;
  auto orphan_f = cli_b.open("/orphan.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                             rt::vfs::OpenDisposition::CreateNew, rt::vfs::ShareMode::All);
  KREQUIRE_OK(orphan_f);
  auto shbuf = rt::vfs::SharedBuffer::create(cap_b->get(), 16 * 1024, /*writable=*/true);
  KREQUIRE_OK(shbuf);
  KREQUIRE_EQ(cli_b.write_vmo(orphan_f->handle_id, shbuf->buf_id(), 0, 0, 16 * 1024).value(),
              16 * 1024);
  KREQUIRE_OK(cli_a.unlink("/orphan.bin"));
  KREQUIRE_OK(cli_b.stat_handle(orphan_f->handle_id));  // Still alive while client B holds it.
  shbuf->close();

  // Simulate root_task supervisor notifying ReleaseOwner for client B (badge 20).
  KREQUIRE_OK(rt::rpc::call_void((*srv_res)->ep, std::to_underlying(rt::vfs::FsOp::ReleaseOwner),
                                 rt::rpc::OwnerReq{.owner_badge = 20}));
  KREQUIRE_OK(cli_a.sync(0));
  auto free_after = cli_a.fs_info().value().free_blocks;
  KEXPECT(free_after + 4 >= free_before);

  // Symlink read/write/truncate rejected via Backend.
  auto lnk = (*srv_res)->backend.volume().symlink(orbis::ROOT_INODE_ID, "sym", "/target");
  KREQUIRE(lnk.has_value());
  std::array<std::byte, 8> tiny{};
  KEXPECT_ERROR((*srv_res)->backend.read(*lnk, 0, tiny), sys::Error::InvalidArgument);
  KEXPECT_ERROR((*srv_res)->backend.write(*lnk, 0, tiny, rt::vfs::IoFlags::None),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR((*srv_res)->backend.truncate(*lnk, 0), sys::Error::InvalidArgument);

  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}

KTEST(OrbisServer, metadata_links_xattr_acl_and_backing_vmo) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_r4a", 512, 8192);  // 4 MiB
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-r4a");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  auto srv_res = OrbisServerHarness::start(**blk_res, /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<OrbisServerHarness> srv_guard{*srv_res};

  auto cap = mint_client((*srv_res)->ep, 42);
  KREQUIRE_OK(cap);
  rt::vfs::FsClient cli{cap->get()};

  // Verify advertised FsCaps.
  auto info = cli.fs_info();
  KREQUIRE_OK(info);
  const auto expected_caps =
      rt::vfs::FsCaps::BackingVmo | rt::vfs::FsCaps::Symlink | rt::vfs::FsCaps::HardLink |
      rt::vfs::FsCaps::Xattr | rt::vfs::FsCaps::Acl | rt::vfs::FsCaps::Fallocate |
      rt::vfs::FsCaps::Reflink | rt::vfs::FsCaps::Snapshot | rt::vfs::FsCaps::Transaction;
  KEXPECT(ulib::has_all_flags(info->caps, expected_caps));

  // Create file, write data, test get_backing_vmo + invalidation on write/truncate.
  auto f = cli.open("/file.bin",
                    rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat | rt::vfs::Rights::Execute,
                    rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(f);
  std::array<std::byte, 4096> pat{};
  fill_seq(pat, 11);
  KREQUIRE_EQ(cli.write_inline(f->handle_id, 0, std::span{pat}.first(256)).value(), 256u);

  // Writable backing VMO is rejected; Read|Execute succeeds and reflects exact bytes.
  KEXPECT_ERROR(cli.get_backing_vmo(f->handle_id, rt::vfs::Rights::Read | rt::vfs::Rights::Write),
                sys::Error::NotImplemented);
  auto vmo1 = cli.get_backing_vmo(f->handle_id, rt::vfs::Rights::Read | rt::vfs::Rights::Execute);
  KREQUIRE_OK(vmo1);
  rt::UniqueCap vmo1_guard{vmo1->vmo};
  KEXPECT_EQ(vmo1->file_size, 256u);
  auto map1 = sys::mem::map_object(vmo1->vmo, sys::AccessFlags::Read, 0, vmo1->vmo_pages);
  KREQUIRE_OK(map1);
  KEXPECT_EQ(std::memcmp(*map1, pat.data(), 256), 0);
  (void)sys::mem::unmap(*map1);

  // Overwrite invalidates cached backing VMO; next get_backing_vmo sees new data.
  std::array<std::byte, 128> pat2{};
  fill_seq(pat2, 77);
  KREQUIRE_EQ(cli.write_inline(f->handle_id, 0, pat2).value(), 128u);
  auto vmo2 = cli.get_backing_vmo(f->handle_id, rt::vfs::Rights::Read);
  KREQUIRE_OK(vmo2);
  rt::UniqueCap vmo2_guard{vmo2->vmo};
  auto map2 = sys::mem::map_object(vmo2->vmo, sys::AccessFlags::Read, 0, vmo2->vmo_pages);
  KREQUIRE_OK(map2);
  KEXPECT_EQ(std::memcmp(*map2, pat2.data(), 128), 0);
  (void)sys::mem::unmap(*map2);

  // SetAttr: chmod, chown, utimens, and Immutable enforcement.
  KREQUIRE_OK(cli.set_attr(rt::vfs::SetAttrReq{
      .handle_id = f->handle_id,
      .mask = rt::vfs::SetAttrMask::Mode | rt::vfs::SetAttrMask::Uid | rt::vfs::SetAttrMask::Gid |
              rt::vfs::SetAttrMask::Atime | rt::vfs::SetAttrMask::Mtime,
      .mode = 0640,
      .uid = 1000,
      .gid = 1000,
      .atime_ns = 123456789,
      .mtime_ns = 987654321,
  }));
  auto st = cli.stat_handle(f->handle_id);
  KREQUIRE_OK(st);
  KEXPECT_EQ(st->mode, 0640u);
  KEXPECT_EQ(st->atime_ns, 123456789u);
  KEXPECT_EQ(st->mtime_ns, 987654321u);

  KREQUIRE_OK(cli.set_attr(rt::vfs::SetAttrReq{
      .handle_id = f->handle_id,
      .mask = rt::vfs::SetAttrMask::Flags,
      .inode_flags = std::to_underlying(orbis::InodeFlags::Immutable),
  }));
  KEXPECT_ERROR(cli.write_inline(f->handle_id, 0, pat2), sys::Error::AccessDenied);
  KREQUIRE_OK(cli.set_attr(rt::vfs::SetAttrReq{
      .handle_id = f->handle_id,
      .mask = rt::vfs::SetAttrMask::Flags,
      .inode_flags = 0,
  }));

  // Hard link + Symlink + Readlink + traversal + loop detection.
  KREQUIRE_OK(cli.link("/file.bin", "/file.hard"));
  KEXPECT_EQ(cli.stat_path("/file.hard").value().nlink, 2u);
  KREQUIRE_OK(cli.symlink("/file.sym", "/file.bin"));
  auto rl = cli.readlink("/file.sym");
  KREQUIRE_OK(rl);
  KEXPECT_EQ(rl->target_view(), "/file.bin");
  KEXPECT_EQ(cli.stat_path("/file.sym").value().node_id, st->node_id);

  KREQUIRE_OK(cli.symlink("/loop_a", "/loop_b"));
  KREQUIRE_OK(cli.symlink("/loop_b", "/loop_a"));
  KEXPECT_ERROR(cli.stat_path("/loop_a"), sys::Error::InvalidState);

  // Xattr: inline + large VMO (> 472 B) + list + remove.
  const std::string_view xval_small = "hello-xattr";
  KREQUIRE_OK(cli.set_xattr_inline(
      f->handle_id, "user.small",
      std::span<const std::byte>{reinterpret_cast<const std::byte*>(xval_small.data()),
                                 xval_small.size()}));
  auto gx = cli.get_xattr(f->handle_id, "user.small", 64);
  KREQUIRE_OK(gx);
  KEXPECT_EQ(gx->val_len, xval_small.size());
  KEXPECT_EQ(std::memcmp(gx->inline_val.data(), xval_small.data(), xval_small.size()), 0);

  auto shbuf = rt::vfs::SharedBuffer::create(cap->get(), 4096, /*writable=*/true);
  KREQUIRE_OK(shbuf);
  constexpr std::size_t LARGE_XATTR = 1024;
  fill_seq(shbuf->bytes().first(LARGE_XATTR), 33);
  KREQUIRE_OK(cli.set_xattr_vmo(f->handle_id, "user.large", shbuf->buf_id(), 0, LARGE_XATTR));
  std::memset(shbuf->bytes().data() + LARGE_XATTR, 0, LARGE_XATTR);
  auto gxv = cli.get_xattr(f->handle_id, "user.large", LARGE_XATTR, shbuf->buf_id(), LARGE_XATTR);
  KREQUIRE_OK(gxv);
  KEXPECT_EQ(gxv->val_len, LARGE_XATTR);
  KEXPECT_EQ(std::memcmp(shbuf->bytes().data(), shbuf->bytes().data() + LARGE_XATTR, LARGE_XATTR),
             0);

  auto lx = cli.list_xattr(f->handle_id, 0);
  KREQUIRE_OK(lx);
  KEXPECT_EQ(lx->count, 2u);
  KREQUIRE_OK(cli.remove_xattr(f->handle_id, "user.small"));
  KEXPECT_ERROR(cli.get_xattr(f->handle_id, "user.small", 64), sys::Error::NotFound);

  // ACL: inline + VMO (> 30 entries) + POSIX mode degradation + remove.
  std::array<rt::vfs::AclEntry, 3> small_acl{{
      {.tag = std::to_underlying(orbis::AclTag::Owner),
       .type = std::to_underlying(orbis::AclType::Allow),
       .perms = std::to_underlying(orbis::AclPerm::Read | orbis::AclPerm::Write)},
      {.tag = std::to_underlying(orbis::AclTag::Group),
       .type = std::to_underlying(orbis::AclType::Allow),
       .perms = std::to_underlying(orbis::AclPerm::Read)},
      {.tag = std::to_underlying(orbis::AclTag::Everyone),
       .type = std::to_underlying(orbis::AclType::Allow),
       .perms = std::to_underlying(orbis::AclPerm::Execute)},
  }};
  KREQUIRE_OK(cli.set_acl_inline(f->handle_id, small_acl));
  KEXPECT_EQ(cli.stat_handle(f->handle_id).value().mode, 0641u);
  auto ga = cli.get_acl(f->handle_id, 16);
  KREQUIRE_OK(ga);
  KEXPECT_EQ(ga->entry_count, 3u);

  constexpr std::uint32_t BIG_ACL_N = 40;
  std::array<rt::vfs::AclEntry, BIG_ACL_N> big_acl{};
  for (std::uint32_t i = 0; i < BIG_ACL_N; ++i) {
    big_acl[i] = rt::vfs::AclEntry{
        .tag = std::to_underlying(orbis::AclTag::User),
        .type = std::to_underlying(orbis::AclType::Allow),
        .perms = std::to_underlying(orbis::AclPerm::Read),
        .principal_id = 2000 + i,
    };
  }
  std::memcpy(shbuf->bytes().data(), big_acl.data(), sizeof(big_acl));
  KREQUIRE_OK(cli.set_acl_vmo(f->handle_id, shbuf->buf_id(), 0, BIG_ACL_N));
  auto gav = cli.get_acl(f->handle_id, BIG_ACL_N, shbuf->buf_id(), 2048);
  KREQUIRE_OK(gav);
  KEXPECT_EQ(gav->entry_count, BIG_ACL_N);
  KEXPECT_EQ(std::memcmp(shbuf->bytes().data() + 2048, big_acl.data(), sizeof(big_acl)), 0);
  KREQUIRE_OK(cli.remove_acl(f->handle_id));

  shbuf->close();
  KREQUIRE_OK(cli.close(f->handle_id));
  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}

KTEST(OrbisServer, fallocate_reflink_snapshots_and_session_tx) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_r4b", 512, 8192);  // 4 MiB
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-r4b");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  auto srv_res = OrbisServerHarness::start(**blk_res, /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<OrbisServerHarness> srv_guard{*srv_res};

  auto cap_a = mint_client((*srv_res)->ep, 100);
  auto cap_b = mint_client((*srv_res)->ep, 200);
  KREQUIRE_OK(cap_a);
  KREQUIRE_OK(cap_b);
  rt::vfs::FsClient cli_a{cap_a->get()};
  rt::vfs::FsClient cli_b{cap_b->get()};

  auto shbuf = rt::vfs::SharedBuffer::create(cap_a->get(), 16 * 1024, /*writable=*/true);
  KREQUIRE_OK(shbuf);

  // Fallocate + write + O(1) reflink + CoW divergence.
  auto src = cli_a.open("/src.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                        rt::vfs::OpenDisposition::CreateNew);
  auto dst = cli_a.open("/dst.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                        rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(src);
  KREQUIRE_OK(dst);
  KREQUIRE_OK(cli_a.fallocate(src->handle_id, 0, 8192));
  fill_seq(shbuf->bytes().first(8192), 55);
  KREQUIRE_EQ(cli_a.write_vmo(src->handle_id, shbuf->buf_id(), 0, 0, 8192).value(), 8192u);
  KREQUIRE_OK(cli_a.reflink(src->handle_id, dst->handle_id));

  std::memset(shbuf->bytes().data() + 8192, 0, 8192);
  KREQUIRE_EQ(cli_a.read_vmo(dst->handle_id, shbuf->buf_id(), 0, 8192, 8192).value(), 8192u);
  KEXPECT_EQ(std::memcmp(shbuf->bytes().data(), shbuf->bytes().data() + 8192, 8192), 0);

  // Snapshot create, mutate live, read old data from snapshot, list, delete.
  auto snap_id = cli_a.create_snapshot("v1");
  KREQUIRE_OK(snap_id);
  auto snap_info = cli_a.stat_snapshot(*snap_id);
  KREQUIRE_OK(snap_info);
  KEXPECT_EQ(snap_info->name_view(), "v1");

  std::array<std::byte, 64> mutated{};
  std::memset(mutated.data(), 0xEE, mutated.size());
  KREQUIRE_EQ(cli_a.write_inline(src->handle_id, 0, mutated).value(), mutated.size());

  auto snap_st = cli_a.stat_in_snapshot(*snap_id, "/src.bin");
  KREQUIRE_OK(snap_st);
  std::memset(shbuf->bytes().data() + 8192, 0, 8192);
  KREQUIRE_EQ(
      cli_a.read_in_snapshot(*snap_id, snap_st->node_id, 0, shbuf->buf_id(), 8192, 8192).value(),
      8192u);
  KEXPECT_EQ(std::memcmp(shbuf->bytes().data(), shbuf->bytes().data() + 8192, 8192), 0);

  auto snap_list = cli_a.list_snapshots(0);
  KREQUIRE_OK(snap_list);
  KEXPECT_EQ(snap_list->count, 1u);
  KREQUIRE_OK(cli_a.delete_snapshot(*snap_id));
  KEXPECT_ERROR(cli_a.stat_snapshot(*snap_id), sys::Error::NotFound);

  // Session transaction: commit atomically applies write + rename + unlink.
  auto tx_file = cli_a.open("/tx_a", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                            rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(tx_file);
  auto tx1 = cli_a.tx_begin();
  KREQUIRE_OK(tx1);
  KREQUIRE_OK(cli_a.tx_stage_write_inline(*tx1, tx_file->handle_id, 0, mutated));
  KREQUIRE_OK(cli_a.tx_stage_rename(*tx1, "/tx_a", "/tx_committed"));
  KREQUIRE_OK(cli_a.tx_stage_unlink(*tx1, "/dst.bin"));
  KREQUIRE_OK(cli_a.tx_commit(*tx1));
  KREQUIRE_OK(cli_a.stat_path("/tx_committed"));
  KEXPECT_ERROR(cli_a.stat_path("/tx_a"), sys::Error::NotFound);
  KEXPECT_ERROR(cli_a.stat_path("/dst.bin"), sys::Error::NotFound);

  // Client B disconnect (ReleaseOwner) rolls back uncommitted session tx with zero disk impact.
  auto tx_b_f = cli_b.open("/tx_b", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                           rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(tx_b_f);
  auto tx_b = cli_b.tx_begin();
  KREQUIRE_OK(tx_b);
  KREQUIRE_OK(cli_b.tx_stage_write_inline(*tx_b, tx_b_f->handle_id, 0, mutated));
  KREQUIRE_OK(cli_b.tx_stage_unlink(*tx_b, "/tx_committed"));
  KREQUIRE_OK(rt::rpc::call_void((*srv_res)->ep, std::to_underlying(rt::vfs::FsOp::ReleaseOwner),
                                 rt::rpc::OwnerReq{.owner_badge = 200}));
  KREQUIRE_OK(cli_a.stat_path("/tx_committed"));
  KEXPECT_EQ(cli_a.stat_path("/tx_b").value().size, 0u);

  shbuf->close();
  KREQUIRE_OK(cli_a.close(tx_file->handle_id));
  KREQUIRE_OK(cli_a.close(src->handle_id));
  KREQUIRE_OK(cli_a.close(dst->handle_id));
  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}

KTEST(OrbisServer, priority_gate_and_isolated_pager_lane) {
  // 1. PriorityGate preemption: waiting high-priority thread must acquire before normal thread.
  {
    struct GateCtx {
      orbis_srv::PriorityGate gate{};
      std::atomic<int> normal_started{0};
      std::atomic<int> high_started{0};
      std::atomic<int> first_winner{0};
      std::atomic<int> done{0};
    } ctx{};

    ctx.gate.lock_normal();

    auto normal_fn = [](void* raw) noexcept {
      auto* c = static_cast<GateCtx*>(raw);
      c->normal_started.store(1, std::memory_order_release);
      c->gate.lock_normal();
      int expected = 0;
      (void)c->first_winner.compare_exchange_strong(expected, 1, std::memory_order_acq_rel);
      c->gate.unlock();
      c->done.fetch_add(1, std::memory_order_release);
    };
    auto high_fn = [](void* raw) noexcept {
      auto* c = static_cast<GateCtx*>(raw);
      c->high_started.store(1, std::memory_order_release);
      c->gate.lock_high();
      int expected = 0;
      (void)c->first_winner.compare_exchange_strong(expected, 2, std::memory_order_acq_rel);
      c->gate.unlock();
      c->done.fetch_add(1, std::memory_order_release);
    };

    auto tn = rt::Thread::spawn("pg-normal", normal_fn, &ctx);
    KREQUIRE(tn.has_value());
    while (ctx.normal_started.load(std::memory_order_acquire) == 0) {
      sys::thread::yield();
    }
    for (int i = 0; i < 16; ++i) {
      sys::thread::yield();
    }

    auto th = rt::Thread::spawn("pg-high", high_fn, &ctx);
    KREQUIRE(th.has_value());
    while (ctx.high_started.load(std::memory_order_acquire) == 0) {
      sys::thread::yield();
    }
    for (int i = 0; i < 16; ++i) {
      sys::thread::yield();
    }

    ctx.gate.unlock();
    (void)tn->join();
    (void)th->join();
    KEXPECT_EQ(ctx.done.load(std::memory_order_acquire), 2);
    KEXPECT_EQ(ctx.first_winner.load(std::memory_order_acquire), 2);
  }

  // OrbisDispatcher isolated pager lane: allows RO Open/Stat/Read, rejects mutating ops.
  auto disk_res = ramdisk::RamDiskBackend::create("orbis-pager-test", 512, 4096);  // 2 MiB
  KREQUIRE_OK(disk_res);
  auto blk_res = BlkHarness::start(*disk_res, "blk-pager-test");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};
  auto t_res = (*blk_res)->open_transport();
  KREQUIRE_OK(t_res);

  orbis_srv::PageCache cache{};
  orbis_srv::Runtime runtime{};
  orbis_srv::Backend backend{*t_res, cache, runtime};
  KREQUIRE(backend.format(orbis::FormatOptions{.label = "pager-vol"}).has_value());
  KREQUIRE(backend.mount().has_value());

  auto ep = sys::cap::create_endpoint();
  auto pager_ep = sys::cap::create_endpoint();
  auto bell = sys::cap::create_notification();
  KREQUIRE_OK(ep);
  KREQUIRE_OK(pager_ep);
  KREQUIRE_OK(bell);

  {
    vfs_server::FsServer fs_server{backend, *bell, rt::vfs::MountFlags::None};
    orbis_srv::OrbisDispatcher dispatcher{fs_server, backend, cache, runtime};

    struct PagerCtx {
      sys::CapId ep{sys::NULL_CAP};
      orbis_srv::OrbisDispatcher* disp{nullptr};
    } pctx{.ep = *pager_ep, .disp = &dispatcher};

    auto pt = rt::Thread::spawn(
        "pager-lane-test",
        [](void* raw) noexcept {
          auto* c = static_cast<PagerCtx*>(raw);
          rt::rpc::Server srv{c->ep, sys::NULL_CAP};
          (void)srv.run(
              [c](const rt::rpc::Request& req) noexcept { return c->disp->handle_pager_rpc(req); },
              [](std::uint64_t) noexcept {});
        },
        &pctx);
    KREQUIRE(pt.has_value());

    rt::vfs::FsClient pager_cli{*pager_ep};
    // Disallowed mutating RPCs must fail with PermissionDenied on the pager lane.
    KEXPECT_EQ(pager_cli.mkdir("/denied").error(), sys::Error::PermissionDenied);
    KEXPECT_EQ(pager_cli
                   .open("/create_denied", rt::vfs::Rights::ReadWrite,
                         rt::vfs::OpenDisposition::OpenOrCreate)
                   .error(),
               sys::Error::PermissionDenied);
    KEXPECT_EQ(pager_cli
                   .open("/write_denied", rt::vfs::Rights::ReadWrite,
                         rt::vfs::OpenDisposition::OpenExisting)
                   .error(),
               sys::Error::PermissionDenied);

    // Create a file directly via Backend, then open RO + read it through the pager lane.
    auto created = backend.open(0, "/boot.bin", rt::vfs::Rights::ReadWrite,
                                rt::vfs::OpenDisposition::CreateNew, 0644);
    KREQUIRE_OK(created);
    const std::array<std::byte, 4> payload{
        std::byte{'P'},
        std::byte{'A'},
        std::byte{'G'},
        std::byte{'E'},
    };
    KREQUIRE_OK(backend.write(created->node_id, 0, payload, rt::vfs::IoFlags::None));
    backend.close(created->node_id);

    auto ro_open = pager_cli.open("/boot.bin", rt::vfs::Rights::ReadOnly,
                                  rt::vfs::OpenDisposition::OpenExisting);
    KREQUIRE_OK(ro_open);
    std::array<std::byte, 4> out{};
    auto nread = pager_cli.read_inline(ro_open->handle_id, 0, out);
    KREQUIRE_OK(nread);
    KEXPECT_EQ(*nread, 4u);
    KEXPECT_EQ(std::memcmp(out.data(), "PAGE", 4), 0);
    KREQUIRE_OK(pager_cli.close(ro_open->handle_id));

    // Critical pressure through dispatcher reclaims cleanly.
    auto crit = dispatcher.handle_memory_pressure(orbis::MemoryPressure::Critical);
    KREQUIRE(crit.has_value());

    (void)sys::cap::revoke(sys::NULL_CAP, *pager_ep);
    (void)sys::cap::remove(sys::NULL_CAP, *pager_ep);
    (void)pt->join();
    KEXPECT(dispatcher.stats().pager_ops >= 3u);
    KEXPECT(dispatcher.stats().high_priority_grants >= 3u);
  }

  (void)backend.shutdown_sync();
  (void)sys::cap::remove(sys::NULL_CAP, *ep);
  (void)sys::cap::remove(sys::NULL_CAP, *bell);
  t_res->close();
}

struct FullServerHarness {
  orbis_srv::BlkTransport transport;
  orbis_srv::PageCache cache{};
  orbis_srv::Runtime runtime{};
  orbis_srv::Backend backend;
  sys::CapId fs_ep{sys::NULL_CAP};
  sys::CapId pager_ep{sys::NULL_CAP};
  sys::CapId admin_ep{sys::NULL_CAP};
  sys::CapId bell{sys::NULL_CAP};
  vfs_server::FsServer* fs_server{nullptr};
  orbis_srv::OrbisDispatcher* dispatcher{nullptr};
  rt::Thread w0{};
  rt::Thread w1{};
  rt::Thread wp{};
  rt::Thread wa{};

  FullServerHarness(orbis_srv::BlkTransport&& t, sys::CapId fep, sys::CapId pep, sys::CapId aep,
                    sys::CapId bl) noexcept
      : transport(std::move(t)),
        backend(transport, cache, runtime),
        fs_ep(fep),
        pager_ep(pep),
        admin_ep(aep),
        bell(bl) {}

  [[nodiscard]] static sys::Result<FullServerHarness*> start(
      BlkHarness& blk, const orbis::FormatOptions& fmt_opts, bool format_fresh,
      orbis_srv::MaintenanceConfig mcfg = {}) noexcept {
    auto t = blk.open_transport();
    if (!t) {
      return std::unexpected(t.error());
    }

    auto fep = sys::cap::create_endpoint();
    auto pep = sys::cap::create_endpoint();
    auto aep = sys::cap::create_endpoint();
    auto bl = sys::cap::create_notification();
    if (!fep || !pep || !aep || !bl) {
      for (auto c : {fep.value_or(sys::NULL_CAP), pep.value_or(sys::NULL_CAP),
                     aep.value_or(sys::NULL_CAP), bl.value_or(sys::NULL_CAP)}) {
        if (!c.is_null()) {
          (void)sys::cap::remove(sys::NULL_CAP, c);
        }
      }

      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto* h = new (std::nothrow_t{}) FullServerHarness(std::move(*t), *fep, *pep, *aep, *bl);
    if (h == nullptr) {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    if (format_fresh) {
      if (!h->backend.format(fmt_opts)) {
        delete h;
        return std::unexpected(sys::Error::HardwareError);
      }
    }

    if (!h->backend.mount()) {
      delete h;
      return std::unexpected(sys::Error::HardwareError);
    }

    h->fs_server = new (std::nothrow_t{}) vfs_server::FsServer(h->backend, h->bell);
    h->dispatcher = new (std::nothrow_t{})
        orbis_srv::OrbisDispatcher(*h->fs_server, h->backend, h->cache, h->runtime, mcfg);
    if (h->fs_server == nullptr || h->dispatcher == nullptr) {
      delete h;
      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto gen0 = rt::Thread::spawn(
        "ofs-g0",
        [](void* raw) noexcept {
          auto* s = static_cast<FullServerHarness*>(raw);
          rt::rpc::Server srv{s->fs_ep, s->bell};
          (void)srv.run(
              [s](const rt::rpc::Request& r) noexcept {
                return s->dispatcher->handle_general_rpc(r);
              },
              [s](std::uint64_t b) noexcept { s->dispatcher->handle_doorbell(b); });
        },
        h);
    auto gen1 = rt::Thread::spawn(
        "ofs-g1",
        [](void* raw) noexcept {
          auto* s = static_cast<FullServerHarness*>(raw);
          rt::rpc::Server srv{s->fs_ep, sys::NULL_CAP};
          (void)srv.run(
              [s](const rt::rpc::Request& r) noexcept {
                return s->dispatcher->handle_general_rpc(r);
              },
              [](std::uint64_t) noexcept {});
        },
        h);
    auto pag = rt::Thread::spawn(
        "ofs-pg",
        [](void* raw) noexcept {
          auto* s = static_cast<FullServerHarness*>(raw);
          rt::rpc::Server srv{s->pager_ep, sys::NULL_CAP};
          (void)srv.run(
              [s](const rt::rpc::Request& r) noexcept {
                return s->dispatcher->handle_pager_rpc(r);
              },
              [](std::uint64_t) noexcept {});
        },
        h);
    auto adm = rt::Thread::spawn(
        "ofs-ad",
        [](void* raw) noexcept {
          auto* s = static_cast<FullServerHarness*>(raw);
          rt::rpc::Server srv{s->admin_ep, sys::NULL_CAP};
          (void)srv.run(
              [s](const rt::rpc::Request& r) noexcept {
                return s->dispatcher->handle_admin_rpc(r);
              },
              [](std::uint64_t) noexcept {});
        },
        h);
    if (!gen0 || !gen1 || !pag || !adm) {
      delete h;
      return std::unexpected(sys::Error::OutOfMemory);
    }

    h->w0 = std::move(*gen0);
    h->w1 = std::move(*gen1);
    h->wp = std::move(*pag);
    h->wa = std::move(*adm);
    return h;
  }

  void stop_and_sync() noexcept {
    if (dispatcher != nullptr) {
      dispatcher->stop_maintenance();
      dispatcher->close_all_snapshot_mounts();
    }

    for (sys::CapId* c : {&fs_ep, &pager_ep, &admin_ep}) {
      if (!c->is_null()) {
        (void)sys::cap::revoke(sys::NULL_CAP, *c);
        (void)sys::cap::remove(sys::NULL_CAP, *c);
        *c = sys::NULL_CAP;
      }
    }

    for (rt::Thread* th : {&w0, &w1, &wp, &wa}) {
      if (th->joinable()) {
        (void)th->join();
      }
    }

    delete dispatcher;
    dispatcher = nullptr;
    delete fs_server;
    fs_server = nullptr;
    (void)backend.shutdown_sync();
    if (!bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, bell);
      bell = sys::NULL_CAP;
    }
  }

  ~FullServerHarness() noexcept { stop_and_sync(); }
};

KTEST(OrbisServer, admin_policies_quotas_verity_compression_dedup_gc_and_shrink) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_adm", 512, 8192);  // 4 MiB (1024 blocks)
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-adm");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  {
    orbis::FormatOptions fmt{
        .label = "orbis-adm",
        .segment_bytes = orbis::MIN_SEGMENT_BYTES,
        .compression = orbis::CompressionCodec::Lz4,
        .meta_redundancy = orbis::RedundancyProfile::DupMeta,
    };
    auto srv_res = FullServerHarness::start(**blk_res, fmt, /*format_fresh=*/true);
    KREQUIRE_OK(srv_res);
    DeleteGuard<FullServerHarness> srv_guard{*srv_res};

    auto cli_cap = mint_client((*srv_res)->fs_ep, 50);
    KREQUIRE_OK(cli_cap);
    rt::vfs::FsClient cli{cli_cap->get()};
    orbis_srv::AdminClient adm{(*srv_res)->admin_ep};

    auto vi = adm.get_volume_info();
    KREQUIRE_OK(vi);
    KEXPECT_EQ(vi->total_blocks, 1024u);
    KEXPECT_EQ(vi->default_compression, orbis::CompressionCodec::Lz4);
    KEXPECT_EQ(vi->dup_meta, 1u);
    KEXPECT_EQ(vi->encrypted, 0u);

    // Storage policy set/get/inherit/clear + stream hint.
    KREQUIRE_OK(cli.mkdir("/cold"));
    auto cold_dir = cli.open("/cold", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
    KREQUIRE_OK(cold_dir);
    std::uint64_t cold_ino = cold_dir->stat.node_id;
    KREQUIRE_OK(cli.close(cold_dir->handle_id));

    orbis::StoragePolicyVal pol{};
    pol.mask = orbis::PolicyFieldMask::Stream | orbis::PolicyFieldMask::DedupOptIn |
               orbis::PolicyFieldMask::Compression;
    pol.preferred_stream = orbis::AllocStream::Cold;
    pol.compression = orbis::CompressionCodec::Lz4;
    pol.dedup_opt_in = 1;
    KREQUIRE_OK(adm.set_storage_policy(cold_ino, pol));
    auto gp = adm.get_storage_policy(cold_ino);
    KREQUIRE_OK(gp);
    KEXPECT_EQ(gp->present, 1u);
    KEXPECT_EQ(gp->policy.preferred_stream, orbis::AllocStream::Cold);
    KEXPECT_EQ(gp->policy.dedup_opt_in, 1u);

    // Inherit into child file + write compressible data.
    auto f1 = cli.open("/cold/a.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                       rt::vfs::OpenDisposition::CreateNew);
    auto f2 = cli.open("/cold/b.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                       rt::vfs::OpenDisposition::CreateNew);
    KREQUIRE_OK(f1);
    KREQUIRE_OK(f2);
    auto child_pol = adm.get_storage_policy(f1->stat.node_id);
    KREQUIRE_OK(child_pol);
    KEXPECT_EQ(child_pol->present, 1u);
    KEXPECT_EQ(child_pol->policy.dedup_opt_in, 1u);

    auto shbuf = rt::vfs::SharedBuffer::create(cli_cap->get(), 64 * 1024, /*writable=*/true);
    KREQUIRE_OK(shbuf);
    std::memset(shbuf->bytes().data(), 0x42, 64 * 1024);
    KREQUIRE_EQ(cli.write_vmo(f1->handle_id, shbuf->buf_id(), 0, 0, 64 * 1024).value(), 64 * 1024);
    KREQUIRE_EQ(cli.write_vmo(f2->handle_id, shbuf->buf_id(), 0, 0, 64 * 1024).value(), 64 * 1024);
    KREQUIRE_OK(adm.set_stream_hint(f1->stat.node_id, orbis::AllocStream::Cold));
    adm.clear_stream_hint(f1->stat.node_id).value();

    // Extent count, compact, dedup scan & inode.
    auto ec = adm.extent_count(f1->stat.node_id);
    KREQUIRE_OK(ec);
    KEXPECT(*ec >= 1u);
    auto comp = adm.compact_file(f1->stat.node_id);
    KREQUIRE_OK(comp);
    auto di = adm.dedup_inode(f1->stat.node_id, 64);
    KREQUIRE_OK(di);
    auto ds = adm.dedup_scan(64);
    KREQUIRE_OK(ds);
    KEXPECT(ds->extents_scanned >= 1u);

    // Quota set/get/recompute/enforcement/clear.
    KREQUIRE_OK(adm.set_quota(orbis_srv::SetQuotaReq{
        .quota_id = 0,
        .soft_limit_bytes = 0,
        .hard_limit_bytes = 0,
        .inode_limit = 0,
    }));
    auto qr = adm.recompute_quota(0);
    KREQUIRE_OK(qr);
    KEXPECT(qr->inode_count >= 3u);
    auto gq = adm.get_quota(0);
    KREQUIRE_OK(gq);
    KEXPECT_EQ(gq->present, 1u);

    // Tighten quota hard limit to 1 byte -> new writes fail with QuotaExceeded.
    KREQUIRE_OK(adm.set_quota(orbis_srv::SetQuotaReq{
        .quota_id = 0,
        .soft_limit_bytes = 1,
        .hard_limit_bytes = 1,
        .inode_limit = 0,
    }));
    auto fq = cli.open("/cold/q.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                       rt::vfs::OpenDisposition::CreateNew);
    KREQUIRE_OK(fq);
    KEXPECT_ERROR(cli.write_vmo(fq->handle_id, shbuf->buf_id(), 0, 0, 8192),
                  sys::Error::QuotaExceeded);
    KREQUIRE_OK(cli.close(fq->handle_id));
    KREQUIRE_OK(adm.clear_quota(0));
    KREQUIRE_OK(adm.clear_storage_policy(cold_ino));

    // FsVerity: enable, measure, verify, read descriptor, Stat::flags, GetBackingVmo check.
    auto vf =
        cli.open("/verity.bin",
                 rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat | rt::vfs::Rights::Execute,
                 rt::vfs::OpenDisposition::CreateNew);
    KREQUIRE_OK(vf);
    std::array<std::byte, 4096> vpat{};
    fill_seq(vpat, 123);
    std::memcpy(shbuf->bytes().data(), vpat.data(), vpat.size());
    KREQUIRE_EQ(cli.write_vmo(vf->handle_id, shbuf->buf_id(), 0, 0, vpat.size()).value(),
                vpat.size());
    auto digest = adm.enable_verity(vf->stat.node_id);
    KREQUIRE_OK(digest);
    auto measured = adm.measure_verity(vf->stat.node_id);
    KREQUIRE_OK(measured);
    KEXPECT_EQ(*digest, *measured);
    KREQUIRE_OK(adm.verify_verity(vf->stat.node_id));
    auto vdesc = adm.read_verity_descriptor(vf->stat.node_id);
    KREQUIRE_OK(vdesc);
    KEXPECT_EQ(vdesc->file_size, vpat.size());

    auto vst = cli.stat_handle(vf->handle_id);
    KREQUIRE_OK(vst);
    KEXPECT((vst->flags & std::to_underlying(orbis::InodeFlags::FsVerity)) != 0);
    KEXPECT((vst->flags & std::to_underlying(orbis::InodeFlags::Immutable)) != 0);

    auto bv = cli.get_backing_vmo(vf->handle_id, rt::vfs::Rights::Read | rt::vfs::Rights::Execute);
    KREQUIRE_OK(bv);
    (void)sys::cap::remove(sys::NULL_CAP, bv->vmo);

    // Dirty throttle, alloc stats, cache stats, drop caches, compression toggle.
    KREQUIRE_OK(adm.set_dirty_throttle(orbis::DirtyThrottlePolicy{
        .soft_dirty_percent = 40,
        .hard_dirty_percent = 80,
        .max_epoch_age_ns = 3'000'000'000,
        .enabled = true,
        .auto_checkpoint = true,
    }));
    auto dt = adm.get_dirty_throttle();
    KREQUIRE_OK(dt);
    KEXPECT_EQ(dt->soft_dirty_percent, 40u);
    KEXPECT_EQ(dt->hard_dirty_percent, 80u);
    KEXPECT(adm.get_alloc_stats().has_value());
    KEXPECT(adm.get_cache_stats().has_value());
    KREQUIRE_OK(adm.drop_caches());
    KREQUIRE_OK(adm.set_volume_compression(orbis::CompressionCodec::None));
    KREQUIRE_OK(adm.set_volume_compression(orbis::CompressionCodec::Lz4));

    // GC, segment_live_blocks, evacuate_segment, fsck, scrub, shrink_volume.
    KREQUIRE_OK(cli.close(f1->handle_id));
    KREQUIRE_OK(cli.close(f2->handle_id));
    KREQUIRE_OK(cli.close(vf->handle_id));
    shbuf->close();

    KREQUIRE_OK(cli.sync(0));
    KEXPECT(adm.segment_live_blocks(0).has_value());
    auto gc = adm.gc_segments(orbis_srv::GcReq{
        .max_segments = 2,
        .max_relocate_blocks = 128,
        .min_free_percent = 0,
        .relocate_metadata = 1,
        .checkpoint = 1,
    });
    KREQUIRE_OK(gc);
    KEXPECT(adm.fsck().has_value());
    auto sc = adm.scrub(orbis_srv::ScrubReq{
        .max_extents = 0,
        .verify_data_checksums = 1,
        .verify_snapshots = 1,
        .bypass_cache = 1,
    });
    KREQUIRE_OK(sc);
    KEXPECT_EQ(sc->checksum_errors, 0u);

    auto shr = adm.shrink_volume(512);
    KREQUIRE_OK(shr);
    KEXPECT_EQ(shr->new_total_blocks, 512u);

    auto stats = adm.get_stats();
    KREQUIRE_OK(stats);
    KEXPECT(stats->dispatcher.admin_ops >= 15u);
    (*srv_res)->stop_and_sync();
  }

  // Remount shrunk 512-block volume on the original 1024-block device.
  {
    auto srv_res = FullServerHarness::start(**blk_res, {}, /*format_fresh=*/false);
    KREQUIRE_OK(srv_res);
    DeleteGuard<FullServerHarness> srv_guard{*srv_res};
    orbis_srv::AdminClient adm{(*srv_res)->admin_ep};
    auto vi = adm.get_volume_info();
    KREQUIRE_OK(vi);
    KEXPECT_EQ(vi->total_blocks, 512u);
    KEXPECT(adm.fsck().has_value());
    (*srv_res)->stop_and_sync();
  }
}

KTEST(OrbisServer, encryption_strict_confidential_lock_and_zero_knowledge_ops) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_enc", 512, 8192);
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-enc");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  orbis::VolumeKey good_kek{};
  orbis::VolumeKey bad_kek{};
  for (std::size_t i = 0; i < good_kek.size(); ++i) {
    good_kek[i] = static_cast<std::byte>(0xA5u ^ i);
    bad_kek[i] = static_cast<std::byte>(0x5Au ^ i);
  }

  std::uint32_t snap_id = 0;
  std::array<std::byte, 4096> secret{};
  fill_seq(secret, 201);

  {
    orbis::FormatOptions fmt{
        .label = "orbis-enc",
        .enc_algo = orbis::EncAlgo::XChaCha20Poly1305,
        .compression = orbis::CompressionCodec::Lz4,
        .kek = good_kek,
    };
    auto srv_res = FullServerHarness::start(**blk_res, fmt, /*format_fresh=*/true);
    KREQUIRE_OK(srv_res);
    DeleteGuard<FullServerHarness> srv_guard{*srv_res};

    auto cli_cap = mint_client((*srv_res)->fs_ep, 77);
    KREQUIRE_OK(cli_cap);
    rt::vfs::FsClient cli{cli_cap->get()};
    orbis_srv::AdminClient adm{(*srv_res)->admin_ep};

    // Mount starts locked for encrypted volumes.
    auto vi0 = adm.get_volume_info();
    KREQUIRE_OK(vi0);
    KEXPECT_EQ(vi0->encrypted, 1u);
    KEXPECT_EQ(vi0->unlocked, 0u);

    // Wrong KEK fails; right KEK unlocks.
    KEXPECT_ERROR(adm.unlock_volume(bad_kek), sys::Error::IoError);
    KREQUIRE_OK(adm.unlock_volume(good_kek));
    auto vi1 = adm.get_volume_info();
    KREQUIRE_OK(vi1);
    KEXPECT_EQ(vi1->unlocked, 1u);

    // Enable StrictConfidential.
    KREQUIRE_OK(adm.set_strict_confidential(true));

    auto f = cli.open("/secret.bin",
                      rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat | rt::vfs::Rights::Execute,
                      rt::vfs::OpenDisposition::CreateNew);
    KREQUIRE_OK(f);
    auto shbuf = rt::vfs::SharedBuffer::create(cli_cap->get(), 4096, /*writable=*/true);
    KREQUIRE_OK(shbuf);
    std::memcpy(shbuf->bytes().data(), secret.data(), secret.size());
    KREQUIRE_EQ(cli.write_vmo(f->handle_id, shbuf->buf_id(), 0, 0, secret.size()).value(),
                secret.size());
    KREQUIRE_OK(cli.sync(0));
    auto sid = cli.create_snapshot("enc-snap");
    KREQUIRE_OK(sid);
    snap_id = *sid;

    auto vmo = cli.get_backing_vmo(f->handle_id, rt::vfs::Rights::Read);
    KREQUIRE_OK(vmo);
    (void)sys::cap::remove(sys::NULL_CAP, vmo->vmo);

    // Lock volume: scrubs cached backing VMOs & blocks data I/O, while zero-knowledge ops succeed.
    KREQUIRE_OK(adm.lock_volume());
    auto vi2 = adm.get_volume_info();
    KREQUIRE_OK(vi2);
    KEXPECT_EQ(vi2->unlocked, 0u);
    KEXPECT_ERROR(cli.read_vmo(f->handle_id, shbuf->buf_id(), 0, 0, 4096),
                  sys::Error::PermissionDenied);
    KEXPECT_ERROR(cli.get_backing_vmo(f->handle_id, rt::vfs::Rights::Read),
                  sys::Error::PermissionDenied);

    KEXPECT(adm.fsck().has_value());
    auto sc = adm.scrub();
    KREQUIRE_OK(sc);
    KEXPECT_EQ(sc->checksum_errors, 0u);
    KEXPECT(adm.gc_segments().has_value());
    KREQUIRE_OK(cli.delete_snapshot(snap_id));

    shbuf->close();
    KREQUIRE_OK(cli.close(f->handle_id));
    (*srv_res)->stop_and_sync();
  }
}

KTEST(OrbisServer, snapshot_open_handles_ro_mount_busy_guard_and_symlink_open) {
  auto ram = ramdisk::RamDiskBackend::create("orbis_snap", 512, 8192);
  KREQUIRE_OK(ram);
  auto blk_res = BlkHarness::start(*ram, "orbis-blk-snap");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  auto srv_res = FullServerHarness::start(**blk_res, {}, /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<FullServerHarness> srv_guard{*srv_res};

  auto cli_cap = mint_client((*srv_res)->fs_ep, 88);
  KREQUIRE_OK(cli_cap);
  rt::vfs::FsClient cli{cli_cap->get()};
  orbis_srv::AdminClient adm{(*srv_res)->admin_ep};

  // Symlink following on open() + symlink unlink ShareMode isolation.
  auto tgt = cli.open("/real.txt", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                      rt::vfs::OpenDisposition::CreateNew,
                      rt::vfs::ShareMode::Read | rt::vfs::ShareMode::Write);
  KREQUIRE_OK(tgt);
  std::string_view v1 = "snapshot-v1-data";
  KREQUIRE_EQ(cli.write_inline(tgt->handle_id, 0, std::as_bytes(std::span{v1})).value(), v1.size());
  KREQUIRE_OK(cli.symlink("/real.lnk", "/real.txt"));
  // Opening via symlink resolves to /real.txt.
  auto via_sym = cli.open("/real.lnk", rt::vfs::Rights::Read | rt::vfs::Rights::Stat,
                          rt::vfs::OpenDisposition::OpenExisting);
  KREQUIRE_OK(via_sym);
  KEXPECT_EQ(via_sym->stat.node_id, tgt->stat.node_id);
  KREQUIRE_OK(cli.close(via_sym->handle_id));
  // Unlinking symlink succeeds even though target denies Delete.
  KREQUIRE_OK(cli.unlink("/real.lnk"));
  KREQUIRE_OK(cli.close(tgt->handle_id));

  // Xattr Create/Replace flags.
  auto xf = cli.open("/meta.txt", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                     rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(xf);
  const std::string_view xv1 = "one";
  const std::string_view xv2 = "two";
  KEXPECT_ERROR(cli.set_xattr_inline(xf->handle_id, "user.k", std::as_bytes(std::span{xv1}),
                                     std::to_underlying(rt::vfs::XattrFlags::Replace)),
                sys::Error::NotFound);
  KREQUIRE_OK(cli.set_xattr_inline(xf->handle_id, "user.k", std::as_bytes(std::span{xv1}),
                                   std::to_underlying(rt::vfs::XattrFlags::Create)));
  KEXPECT_ERROR(cli.set_xattr_inline(xf->handle_id, "user.k", std::as_bytes(std::span{xv2}),
                                     std::to_underlying(rt::vfs::XattrFlags::Create)),
                sys::Error::InvalidState);
  KREQUIRE_OK(cli.set_xattr_inline(xf->handle_id, "user.k", std::as_bytes(std::span{xv2}),
                                   std::to_underlying(rt::vfs::XattrFlags::Replace)));
  KREQUIRE_OK(cli.close(xf->handle_id));

  // Create snapshot, mutate live file, open via FsOp::SnapshotOpen.
  auto snap_id = cli.create_snapshot("s1");
  KREQUIRE_OK(snap_id);
  auto live = cli.open("/real.txt", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat);
  KREQUIRE_OK(live);
  std::string_view v2 = "mutated-live-now";
  KREQUIRE_EQ(cli.write_inline(live->handle_id, 0, std::as_bytes(std::span{v2})).value(),
              v2.size());
  KREQUIRE_OK(cli.close(live->handle_id));

  auto sfile = cli.open_in_snapshot(
      *snap_id, "/real.txt",
      rt::vfs::Rights::Read | rt::vfs::Rights::Stat | rt::vfs::Rights::Execute);
  KREQUIRE_OK(sfile);
  std::array<std::byte, 32> sbuf{};
  auto n = cli.read_inline(sfile->handle_id, 0, sbuf);
  KREQUIRE_OK(n);
  KEXPECT_EQ(*n, v1.size());
  KEXPECT_EQ(std::memcmp(sbuf.data(), v1.data(), v1.size()), 0);
  // Mutations on snapshot handle are rejected.
  KEXPECT_ERROR(cli.write_inline(sfile->handle_id, 0, std::as_bytes(std::span{v2})),
                sys::Error::AccessDenied);
  KEXPECT_ERROR(cli.truncate(sfile->handle_id, 0), sys::Error::AccessDenied);
  // Backing VMO works on snapshot handle.
  auto sbv = cli.get_backing_vmo(sfile->handle_id, rt::vfs::Rights::Read);
  KREQUIRE_OK(sbv);
  (void)sys::cap::remove(sys::NULL_CAP, sbv->vmo);

  // Busy guard prevents deleting snapshot while open.
  KEXPECT_ERROR(cli.delete_snapshot(*snap_id), sys::Error::InvalidState);
  KREQUIRE_OK(cli.close(sfile->handle_id));

  // Read-only snapshot mount via AdminOp::OpenSnapshotMount.
  auto sm = adm.open_snapshot_mount(*snap_id);
  KREQUIRE_OK(sm);
  rt::UniqueCap sm_ep{sm->endpoint};
  vfs::VfsService vfs_svc{};
  KREQUIRE_OK(vfs_svc.mount_internal("/snap", sm->endpoint, rt::vfs::MountFlags::ReadOnly));
  rt::vfs::FsClient scli{sm->endpoint};
  auto mroot = scli.open("/", rt::vfs::Rights::ReadOnly);
  KREQUIRE_OK(mroot);
  auto rd = scli.readdir(mroot->handle_id, 0);
  KREQUIRE_OK(rd);
  KEXPECT(rd->count >= 2u);
  KREQUIRE_OK(scli.close(mroot->handle_id));
  KEXPECT_ERROR(scli.mkdir("/nope"), sys::Error::AccessDenied);
  KEXPECT_ERROR(cli.delete_snapshot(*snap_id), sys::Error::InvalidState);
  vfs_svc.unmount_all();
  (void)sm_ep.release();
  KREQUIRE_OK(adm.close_snapshot_mount(*snap_id));
  KREQUIRE_OK(cli.delete_snapshot(*snap_id));

  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}

KTEST(OrbisServer, unbounded_pool_high_device_ids_and_untrusted_ipc) {
  // 1. PageCache intrusive pool holds > 32 pages (past old PAGE_POOL_CAPACITY = 16).
  {
    orbis_srv::PageCache cache{};
    std::array<std::byte*, 40> pages{};
    for (auto& p : pages) {
      p = cache.alloc_aligned(sys::PAGE_SIZE);
      KREQUIRE(p != nullptr);
    }
    for (auto* p : pages) {
      cache.free_aligned(p, sys::PAGE_SIZE);
    }
    KEXPECT_EQ(cache.pooled_pages(), 40u);
    cache.purge_pool_secure();
    KEXPECT_EQ(cache.pooled_pages(), 0u);
    KEXPECT_EQ(cache.pooled_bytes(), 0u);
  }

  // 2. Attach & register secondary device with id > 16 (past old MAX_DEVICES = 16),
  // configure FDP/ZNS, detach offline, and verify untrusted admin IPC rejections.
  auto ram0 = ramdisk::RamDiskBackend::create("orbis_p0", 512, 4096);
  auto ram1 = ramdisk::RamDiskBackend::create("orbis_p1", 512, 2048);
  KREQUIRE_OK(ram0);
  KREQUIRE_OK(ram1);
  auto blk0 = BlkHarness::start(*ram0, "orbis-blk-p0");
  auto blk1 = BlkHarness::start(*ram1, "orbis-blk-p1");
  KREQUIRE_OK(blk0);
  KREQUIRE_OK(blk1);
  DeleteGuard<BlkHarness> g0{*blk0};
  DeleteGuard<BlkHarness> g1{*blk1};

  auto srv_res = FullServerHarness::start(**blk0, {}, /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<FullServerHarness> srv_guard{*srv_res};
  orbis_srv::AdminClient adm{(*srv_res)->admin_ep};

  auto sec_ep = sys::cap::mint(sys::NULL_CAP, (*blk1)->ep, sys::NULL_CAP,
                               sys::CapRights::ClientCall | sys::CapRights::Grant, 99);
  KREQUIRE_OK(sec_ep);
  rt::blk::OpenedDevice sec_open{
      .driver_ep = *sec_ep,
      .local_device_id = (*blk1)->dev_id,
      .info = (*blk1)->info,
  };
  constexpr std::uint16_t HIGH_ID = 42;
  KREQUIRE_OK(adm.attach_device(HIGH_ID, sec_open));
  (void)sys::cap::remove(sys::NULL_CAP, *sec_ep);

  KREQUIRE_OK(adm.configure_transport(orbis_srv::ConfigureTransportReq{
      .device_id = HIGH_ID,
      .set_fdp = 1,
      .fdp_enabled = 1,
      .set_zns = 1,
      .zns_zone_sectors = 64,
  }));

  orbis::DeviceDescriptor desc{};
  desc.device_id = HIGH_ID;
  desc.tier = orbis::DeviceTier::CapacityHdd;
  desc.state = orbis::DeviceState::Online;
  desc.sector_size = (*blk1)->info.block_size;
  desc.total_blocks = (*blk1)->info.block_count / (orbis::BLOCK_SIZE / desc.sector_size);
  KREQUIRE_OK(adm.register_device(desc));
  auto got_desc = adm.get_device_info(HIGH_ID);
  KREQUIRE_OK(got_desc);
  KEXPECT(erebus::has_flag(got_desc->caps, orbis::DeviceCapFlags::Fdp));
  KEXPECT(erebus::has_flag(got_desc->caps, orbis::DeviceCapFlags::Zns));
  KEXPECT_EQ(adm.device_count().value(), 2u);

  // Cannot detach an Online device.
  KEXPECT_ERROR(adm.detach_device(HIGH_ID), sys::Error::InvalidState);
  KREQUIRE_OK(adm.set_device_state(HIGH_ID, orbis::DeviceState::Offline));
  KREQUIRE_OK(adm.detach_device(HIGH_ID));

  // Untrusted admin IPC rejection checks.
  KEXPECT_ERROR(rt::rpc::call_void((*srv_res)->admin_ep, 9999u), sys::Error::NotImplemented);
  KEXPECT_ERROR(adm.set_volume_compression(static_cast<orbis::CompressionCodec>(99)),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR(adm.memory_pressure(static_cast<orbis::MemoryPressure>(99)),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR(adm.set_stream_hint(1, static_cast<orbis::AllocStream>(99)),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR(adm.gc_segments(orbis_srv::GcReq{.min_free_percent = 101}),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR(adm.shrink_volume(16), sys::Error::InvalidArgument);

  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}

KTEST(OrbisServer, secondary_pool_uuid_binding_and_offline_handling) {
  auto make_guid = [](std::uint8_t tag) noexcept {
    std::array<std::uint8_t, 16> g{};
    g[0] = 0xAA;
    g[1] = 0x55;
    g[15] = tag;
    return g;
  };

  auto open_from = [](BlkHarness& blk) noexcept -> sys::Result<rt::blk::OpenedDevice> {
    auto ep = sys::cap::mint(sys::NULL_CAP, blk.ep, sys::NULL_CAP,
                             sys::CapRights::ClientCall | sys::CapRights::Grant, 77);
    if (!ep) {
      return std::unexpected(ep.error());
    }

    return rt::blk::OpenedDevice{
        .driver_ep = *ep,
        .local_device_id = blk.dev_id,
        .info = blk.info,
    };
  };

  auto ram0 = ramdisk::RamDiskBackend::create("uuid_p0", 512, 4096);
  auto ramA = ramdisk::RamDiskBackend::create("uuid_pA", 512, 2048);
  auto ramB = ramdisk::RamDiskBackend::create("uuid_pB", 512, 2048);
  auto ramC = ramdisk::RamDiskBackend::create("uuid_pC", 512, 2048);
  KREQUIRE_OK(ram0);
  KREQUIRE_OK(ramA);
  KREQUIRE_OK(ramB);
  KREQUIRE_OK(ramC);

  auto blk0 = BlkHarness::start(*ram0, "orbis-uuid-p0");
  auto blkA = BlkHarness::start(*ramA, "orbis-uuid-pA");
  auto blkB = BlkHarness::start(*ramB, "orbis-uuid-pB");
  auto blkC = BlkHarness::start(*ramC, "orbis-uuid-pC");
  KREQUIRE_OK(blk0);
  KREQUIRE_OK(blkA);
  KREQUIRE_OK(blkB);
  KREQUIRE_OK(blkC);
  DeleteGuard<BlkHarness> g0{*blk0};
  DeleteGuard<BlkHarness> gA{*blkA};
  DeleteGuard<BlkHarness> gB{*blkB};
  DeleteGuard<BlkHarness> gC{*blkC};

  rt::blk::DeviceInfo info0 = (*blk0)->info;
  info0.unique_guid = make_guid(0x10);
  rt::blk::DeviceInfo infoA = (*blkA)->info;
  infoA.unique_guid = make_guid(0xA1);
  rt::blk::DeviceInfo infoB = (*blkB)->info;
  infoB.unique_guid = make_guid(0xB2);
  rt::blk::DeviceInfo infoC = (*blkC)->info;
  infoC.unique_guid = make_guid(0xC3);

  auto dispatch_open = [&](std::uint32_t blk_id) noexcept -> sys::Result<rt::blk::OpenedDevice> {
    if (blk_id == infoA.device_id) return open_from(**blkA);
    if (blk_id == infoB.device_id) return open_from(**blkB);
    if (blk_id == infoC.device_id) return open_from(**blkC);
    return std::unexpected(sys::Error::NotFound);
  };
  infoA.device_id = 101;
  infoB.device_id = 102;
  infoC.device_id = 103;

  // Boot 1: format primary, register [A, B] -> pool IDs 1 and 2.
  std::array<std::byte, 4096> payload{};
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<std::byte>(i & 0xFFu);
  }
  std::uint64_t cold_ino = 0;
  {
    auto t0 = (*blk0)->open_transport();
    KREQUIRE_OK(t0);
    orbis_srv::PageCache cache{};
    orbis_srv::Runtime rt{};
    orbis_srv::Backend backend{*t0, cache, rt};
    KREQUIRE(backend.format().has_value());
    KREQUIRE(backend.mount().has_value());

    std::array<rt::blk::DeviceInfo, 2> secs{infoA, infoB};
    auto res = orbis_srv::bind_secondary_pool_devices(backend, info0, secs, dispatch_open);
    KEXPECT_EQ(res.attached_existing, 0u);
    KEXPECT_EQ(res.registered_new, 2u);
    KEXPECT_EQ(res.marked_offline, 0u);
    KEXPECT(res.synced);

    auto d1 = backend.volume().device_descriptor(1);
    auto d2 = backend.volume().device_descriptor(2);
    KREQUIRE(d1.has_value() && d2.has_value());
    KEXPECT(d1->dev_uuid == std::bit_cast<orbis::Uuid>(infoA.unique_guid));
    KEXPECT(d2->dev_uuid == std::bit_cast<orbis::Uuid>(infoB.unique_guid));

    auto f = backend.volume().create_file(orbis::ROOT_INODE_ID, "sec_data.bin", 0644);
    KREQUIRE(f.has_value());
    cold_ino = *f;
    orbis::StoragePolicyVal pol{};
    pol.mask = orbis::PolicyFieldMask::Tier;
    pol.target_tier = orbis::DeviceTier::CapacityHdd;
    KREQUIRE(backend.volume().set_storage_policy(cold_ino, pol).has_value());
    KREQUIRE_EQ(*backend.volume().write(cold_ino, 0, payload), payload.size());
    KREQUIRE(backend.shutdown_sync().has_value());
  }

  // Boot 2: reverse enumeration order [B, A]; UUID matching must preserve pool IDs 1=A, 2=B.
  {
    auto t0 = (*blk0)->open_transport();
    KREQUIRE_OK(t0);
    orbis_srv::PageCache cache{};
    orbis_srv::Runtime rt{};
    orbis_srv::Backend backend{*t0, cache, rt};
    KREQUIRE(backend.mount().has_value());

    std::array<rt::blk::DeviceInfo, 2> secs{infoB, infoA};
    auto res = orbis_srv::bind_secondary_pool_devices(backend, info0, secs, dispatch_open);
    KEXPECT_EQ(res.attached_existing, 2u);
    KEXPECT_EQ(res.registered_new, 0u);
    KEXPECT_EQ(res.marked_offline, 0u);

    auto d1 = backend.volume().device_descriptor(1);
    auto d2 = backend.volume().device_descriptor(2);
    KREQUIRE(d1.has_value() && d2.has_value());
    KEXPECT(d1->dev_uuid == std::bit_cast<orbis::Uuid>(infoA.unique_guid));
    KEXPECT(d2->dev_uuid == std::bit_cast<orbis::Uuid>(infoB.unique_guid));

    std::array<std::byte, 4096> out{};
    KREQUIRE_EQ(*backend.volume().read(cold_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(payload.data(), out.data(), payload.size()), 0);
    KREQUIRE(backend.shutdown_sync().has_value());
  }

  // Boot 3: detach A, keep B, add C -> A marked Offline, B re-bound to 2, C gets fresh id 3.
  {
    auto t0 = (*blk0)->open_transport();
    KREQUIRE_OK(t0);
    orbis_srv::PageCache cache{};
    orbis_srv::Runtime rt{};
    orbis_srv::Backend backend{*t0, cache, rt};
    KREQUIRE(backend.mount().has_value());

    std::array<rt::blk::DeviceInfo, 2> secs{infoB, infoC};
    auto res = orbis_srv::bind_secondary_pool_devices(backend, info0, secs, dispatch_open);
    KEXPECT_EQ(res.attached_existing, 1u);
    KEXPECT_EQ(res.registered_new, 1u);
    KEXPECT_EQ(res.marked_offline, 1u);
    KEXPECT(res.synced);

    auto d1 = backend.volume().device_descriptor(1);
    auto d2 = backend.volume().device_descriptor(2);
    auto d3 = backend.volume().device_descriptor(3);
    KREQUIRE(d1.has_value() && d2.has_value() && d3.has_value());
    KEXPECT_EQ(d1->state, orbis::DeviceState::Offline);
    KEXPECT_EQ(d2->state, orbis::DeviceState::Online);
    KEXPECT_EQ(d3->state, orbis::DeviceState::Online);
    KEXPECT(d3->dev_uuid == std::bit_cast<orbis::Uuid>(infoC.unique_guid));
    KREQUIRE(backend.shutdown_sync().has_value());
  }
}

KTEST(OrbisServer, fdp_placement_hints_and_secondary_zns_reset) {
  class RecordingDisk final : public blk_server::BlockBackend {
    blk_server::BlockBackend& m_inner;

   public:
    std::uint32_t hinted_writes{0};
    std::uint32_t unhinted_writes{0};
    std::uint16_t last_handle{0};
    std::uint32_t discards{0};
    std::uint64_t last_discard_lba{0};
    std::uint32_t last_discard_count{0};

    explicit RecordingDisk(blk_server::BlockBackend& inner) noexcept : m_inner(inner) {}

    [[nodiscard]] rt::blk::DeviceInfo info() const noexcept override {
      rt::blk::DeviceInfo inf = m_inner.info();
      inf.flags =
          inf.flags | rt::blk::DeviceFlags::SupportsFdp | rt::blk::DeviceFlags::SupportsDiscard;
      return inf;
    }

    [[nodiscard]] sys::Result<std::uint32_t> execute(
        const blk_server::IoRequest& req) noexcept override {
      if (req.op == rt::blk::IoOp::Write) {
        if (rt::blk::has_flag(req.flags, rt::blk::IoFlags::PlacementHint)) {
          ++hinted_writes;
          last_handle = req.placement_handle;
        } else {
          ++unhinted_writes;
          last_handle = 0;
        }
      } else if (req.op == rt::blk::IoOp::Discard) {
        ++discards;
        last_discard_lba = req.lba;
        last_discard_count = req.block_count;
        return req.block_count;
      }

      return m_inner.execute(req);
    }
  };

  auto ram0 = ramdisk::RamDiskBackend::create("fdp_p0", 512, 1024);
  auto ram1 = ramdisk::RamDiskBackend::create("fdp_p1", 512, 1024);
  KREQUIRE_OK(ram0);
  KREQUIRE_OK(ram1);
  RecordingDisk rec0{*ram0};
  RecordingDisk rec1{*ram1};

  auto blk0 = BlkHarness::start(rec0, "orbis-fdp-0");
  auto blk1 = BlkHarness::start(rec1, "orbis-fdp-1");
  KREQUIRE_OK(blk0);
  KREQUIRE_OK(blk1);
  DeleteGuard<BlkHarness> g0{*blk0};
  DeleteGuard<BlkHarness> g1{*blk1};

  auto t = (*blk0)->open_transport();
  KREQUIRE_OK(t);
  KEXPECT(t->fdp_enabled(0));

  std::array<std::byte, 4096> buf{};
  buf.fill(std::byte{0x5A});

  KREQUIRE(t->write_sectors_hinted(0, 8, buf, false, 0x0042).has_value());
  KEXPECT_EQ(rec0.hinted_writes, 1u);
  KEXPECT_EQ(rec0.last_handle, 0x0042u);

  t->set_fdp_enabled(false, 0);
  KREQUIRE(t->write_sectors_hinted(0, 8, buf, false, 0x0099).has_value());
  KEXPECT_EQ(rec0.unhinted_writes, 1u);
  KEXPECT_EQ(rec0.last_handle, 0u);

  // Attach secondary device 1, test FDP hint propagation and ZNS zone reset routing.
  auto sec_ep = sys::cap::mint(sys::NULL_CAP, (*blk1)->ep, sys::NULL_CAP,
                               sys::CapRights::ClientCall | sys::CapRights::Grant, 88);
  KREQUIRE_OK(sec_ep);
  KREQUIRE_OK(t->attach_device(1, rt::blk::OpenedDevice{
                                      .driver_ep = *sec_ep,
                                      .local_device_id = (*blk1)->dev_id,
                                      .info = (*blk1)->info,
                                  }));
  KEXPECT(t->fdp_enabled(1));
  KREQUIRE(t->write_device_sectors_hinted(1, 0, 8, buf, false, 0x0123).has_value());
  KEXPECT_EQ(rec1.hinted_writes, 1u);
  KEXPECT_EQ(rec1.last_handle, 0x0123u);

  t->set_zns_zone_sectors(64, 1);
  KREQUIRE(t->zone_reset_device(1, 128).has_value());
  KEXPECT_EQ(rec1.discards, 1u);
  KEXPECT_EQ(rec1.last_discard_lba, 128u);
  KEXPECT_EQ(rec1.last_discard_count, 64u);

  KEXPECT_EQ(t->zone_reset_device(1, 100).error(), orbis::FsError::InvalidArgument);
  KEXPECT_EQ(t->zone_reset_device(1, 1024).error(), orbis::FsError::InvalidArgument);
  KEXPECT_EQ(t->zone_reset_device(9, 0).error(), orbis::FsError::NotFound);
}

KTEST(OrbisServer, dual_queue_parallel_io_and_hotplug_reconcile) {
  auto make_guid = [](std::uint8_t tag) noexcept {
    std::array<std::uint8_t, 16> g{};
    g[0] = 0x55;
    g[1] = 0xAA;
    g[15] = tag;
    return g;
  };

  auto ram0 = ramdisk::RamDiskBackend::create("dq_p0", 512, 4096);
  auto ram1 = ramdisk::RamDiskBackend::create("dq_p1", 512, 2048);
  KREQUIRE_OK(ram0);
  KREQUIRE_OK(ram1);
  auto blk0 = BlkHarness::start(*ram0, "orbis-dq-0");
  auto blk1 = BlkHarness::start(*ram1, "orbis-dq-1");
  KREQUIRE_OK(blk0);
  KREQUIRE_OK(blk1);
  DeleteGuard<BlkHarness> g0{*blk0};
  DeleteGuard<BlkHarness> g1{*blk1};

  auto t0 = (*blk0)->open_transport();
  KREQUIRE_OK(t0);
  KEXPECT(t0->has_dedicated_pager_queue(0));

  // Populate blocks via General lane, then read concurrently from General + Pager lanes.
  std::array<std::byte, 4096> pat{};
  for (std::size_t i = 0; i < pat.size(); ++i) {
    pat[i] = static_cast<std::byte>((i * 7 + 3) & 0xFFu);
  }
  KREQUIRE(t0->write_sectors(0, 8, pat, true).has_value());

  struct IoTask {
    orbis_srv::BlkTransport* t;
    const std::array<std::byte, 4096>* expected;
    orbis_srv::IoLane lane;
    bool ok{true};
  };
  IoTask task_g{&*t0, &pat, orbis_srv::IoLane::General};
  IoTask task_p{&*t0, &pat, orbis_srv::IoLane::Pager};
  auto run_io = [](void* raw) noexcept {
    auto* task = static_cast<IoTask*>(raw);
    orbis_srv::BlkTransport::ScopedLane guard{task->lane};
    std::array<std::byte, 4096> out{};
    for (int i = 0; i < 64; ++i) {
      if (!task->t->read_sectors(0, 8, out) ||
          std::memcmp(out.data(), task->expected->data(), out.size()) != 0) {
        task->ok = false;
        return;
      }
    }
  };
  auto th_g = rt::Thread::spawn("orbis-dq-gen", run_io, &task_g);
  auto th_p = rt::Thread::spawn("orbis-dq-pgr", run_io, &task_p);
  KREQUIRE_OK(th_g);
  KREQUIRE_OK(th_p);
  KEXPECT_OK(th_g->join());
  KEXPECT_OK(th_p->join());
  KEXPECT(task_g.ok);
  KEXPECT(task_p.ok);
  KEXPECT(t0->general_lane_ios() >= 64u);
  KEXPECT(t0->pager_lane_ios() >= 64u);

  // Hotplug reconcile: arrival -> removal (Offline + detach) -> re-arrival (Online).
  orbis_srv::PageCache cache{};
  orbis_srv::Runtime rt{};
  orbis_srv::Backend backend{*t0, cache, rt};
  KREQUIRE(backend.format().has_value());
  KREQUIRE(backend.mount().has_value());

  rt::blk::DeviceInfo info0 = (*blk0)->info;
  info0.unique_guid = make_guid(0x01);
  rt::blk::DeviceInfo info1 = (*blk1)->info;
  info1.unique_guid = make_guid(0x11);
  info1.device_id = 201;

  auto opener = [&](std::uint32_t id) noexcept -> sys::Result<rt::blk::OpenedDevice> {
    if (id != info1.device_id) {
      return std::unexpected(sys::Error::NotFound);
    }

    auto ep = sys::cap::mint(sys::NULL_CAP, (*blk1)->ep, sys::NULL_CAP,
                             sys::CapRights::ClientCall | sys::CapRights::Grant, 55);
    if (!ep) {
      return std::unexpected(ep.error());
    }

    return rt::blk::OpenedDevice{
        .driver_ep = *ep,
        .local_device_id = (*blk1)->dev_id,
        .info = (*blk1)->info,
    };
  };

  std::array<rt::blk::DeviceInfo, 1> present{info1};
  auto r_add = orbis_srv::reconcile_secondary_pool_devices(backend, info0, present, opener);
  KEXPECT_EQ(r_add.registered_new, 1u);
  KEXPECT(t0->is_device_open(1));
  KEXPECT_EQ(backend.volume().device_descriptor(1)->state, orbis::DeviceState::Online);

  auto r_rm = orbis_srv::reconcile_secondary_pool_devices(backend, info0, {}, opener);
  KEXPECT_EQ(r_rm.detached_missing, 1u);
  KEXPECT_EQ(r_rm.marked_offline, 1u);
  KEXPECT(!t0->is_device_open(1));
  KEXPECT_EQ(backend.volume().device_descriptor(1)->state, orbis::DeviceState::Offline);

  auto r_re = orbis_srv::reconcile_secondary_pool_devices(backend, info0, present, opener);
  KEXPECT_EQ(r_re.attached_existing, 1u);
  KEXPECT_EQ(r_re.reonline_existing, 1u);
  KEXPECT(t0->is_device_open(1));
  KEXPECT_EQ(backend.volume().device_descriptor(1)->state, orbis::DeviceState::Online);
  KREQUIRE(backend.shutdown_sync().has_value());
}

KTEST(OrbisServer, admin_evacuate_remove_grow_and_rotate_kek) {
  auto ram0 = ramdisk::RamDiskBackend::create("adm_p0", 512, 4096);
  auto ram1 = ramdisk::RamDiskBackend::create("adm_p1", 512, 2048);
  KREQUIRE_OK(ram0);
  KREQUIRE_OK(ram1);
  auto blk0 = BlkHarness::start(*ram0, "orbis-adm-0");
  auto blk1 = BlkHarness::start(*ram1, "orbis-adm-1");
  KREQUIRE_OK(blk0);
  KREQUIRE_OK(blk1);
  DeleteGuard<BlkHarness> g0{*blk0};
  DeleteGuard<BlkHarness> g1{*blk1};

  orbis::VolumeKey kek1{}, kek2{};
  kek1.fill(std::byte{0x12});
  kek2.fill(std::byte{0x34});

  auto srv_res = FullServerHarness::start(**blk0,
                                          orbis::FormatOptions{
                                              .label = "orbis-adm-enc",
                                              .enc_algo = orbis::EncAlgo::XChaCha20Poly1305,
                                              .kek = kek1,
                                          },
                                          /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<FullServerHarness> srv_guard{*srv_res};
  orbis_srv::AdminClient adm{(*srv_res)->admin_ep};

  // Rotate KEK without re-encrypting extents.
  KREQUIRE_OK(adm.unlock_volume(kek1));
  KREQUIRE_OK(adm.rotate_kek(kek1, kek2));
  KREQUIRE_OK(adm.lock_volume());
  KEXPECT_ERROR(adm.unlock_volume(kek1), sys::Error::IoError);
  KREQUIRE_OK(adm.unlock_volume(kek2));

  // Attach, register, evacuate, and remove secondary device via admin RPCs.
  auto sec_ep = sys::cap::mint(sys::NULL_CAP, (*blk1)->ep, sys::NULL_CAP,
                               sys::CapRights::ClientCall | sys::CapRights::Grant, 66);
  KREQUIRE_OK(sec_ep);
  KREQUIRE_OK(adm.attach_device(1, rt::blk::OpenedDevice{
                                       .driver_ep = *sec_ep,
                                       .local_device_id = (*blk1)->dev_id,
                                       .info = (*blk1)->info,
                                   }));
  (void)sys::cap::remove(sys::NULL_CAP, *sec_ep);

  orbis::DeviceDescriptor desc{};
  desc.device_id = 1;
  desc.tier = orbis::DeviceTier::CapacityHdd;
  desc.state = orbis::DeviceState::Online;
  desc.sector_size = (*blk1)->info.block_size;
  desc.total_blocks = (*blk1)->info.block_count / (orbis::BLOCK_SIZE / desc.sector_size);
  KREQUIRE_OK(adm.register_device(desc));

  auto ev = adm.evacuate_device(1);
  KREQUIRE_OK(ev);
  KEXPECT(ev->completed);
  KREQUIRE_OK(adm.remove_device(1));
  KEXPECT_EQ(adm.device_count().value(), 1u);

  auto ms = adm.migrate_tiers();
  KREQUIRE_OK(ms);

  // Grow volume check rejects non-growing size cleanly.
  KEXPECT_ERROR(adm.grow_volume(128), sys::Error::InvalidArgument);

  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}

KTEST(OrbisServer, backing_vmo_pager_lease_shootdown_coherence) {
  auto disk_res = ramdisk::RamDiskBackend::create("orbis-vmo-coh", 512, 4096);
  KREQUIRE_OK(disk_res);
  auto blk_res = BlkHarness::start(*disk_res, "blk-vmo-coh");
  KREQUIRE_OK(blk_res);
  DeleteGuard<BlkHarness> blk_guard{*blk_res};

  auto srv_res = FullServerHarness::start(**blk_res, orbis::FormatOptions{.label = "vmo-coh"},
                                          /*format_fresh=*/true);
  KREQUIRE_OK(srv_res);
  DeleteGuard<FullServerHarness> srv_guard{*srv_res};

  rt::vfs::FsClient cli{(*srv_res)->fs_ep};
  orbis_srv::AdminClient adm{(*srv_res)->admin_ep};

  auto f = cli.open("/coh.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                    rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(f);
  auto src = cli.open("/src.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                      rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(src);

  // Populate 2 full pages with pattern A.
  constexpr std::size_t PG = sys::PAGE_SIZE;
  std::array<std::byte, 2 * PG> buf{};
  buf.fill(std::byte{0x41});
  for (std::size_t off = 0; off < buf.size(); off += 256) {
    std::size_t chunk = std::min<std::size_t>(256, buf.size() - off);
    KREQUIRE_EQ(cli.write_inline(f->handle_id, off, std::span{buf}.subspan(off, chunk)).value(),
                chunk);
  }

  // Client maps backing VMO read-only and keeps mapping live across mutations.
  auto bv = cli.get_backing_vmo(f->handle_id, rt::vfs::Rights::Read);
  KREQUIRE_OK(bv);
  rt::UniqueCap bv_guard{bv->vmo};
  KREQUIRE_EQ(bv->vmo_pages, 2u);
  auto mapped = sys::mem::map_object(bv->vmo, sys::AccessFlags::Read, 0, bv->vmo_pages);
  KREQUIRE_OK(mapped);
  const volatile auto* view = static_cast<const volatile std::byte*>(*mapped);
  KEXPECT_EQ(view[0], std::byte{0x41});
  KEXPECT_EQ(view[PG], std::byte{0x41});

  // Direct write refreshes affected pages and shoots down client PTEs.
  std::array<std::byte, 64> pat_b{};
  pat_b.fill(std::byte{0x52});
  KREQUIRE_EQ(cli.write_inline(f->handle_id, 0, pat_b).value(), pat_b.size());
  KEXPECT_EQ(view[0], std::byte{0x52});
  KEXPECT_EQ(view[63], std::byte{0x52});
  KEXPECT_EQ(view[64], std::byte{0x41});

  std::array<std::byte, 64> pat_c{};
  pat_c.fill(std::byte{0x63});
  KREQUIRE_EQ(cli.write_inline(f->handle_id, PG, pat_c).value(), pat_c.size());
  KEXPECT_EQ(view[PG], std::byte{0x63});

  // Truncate shrink to partial page 0 (128 bytes): zeroes tail of page 0 and discards page 1.
  KREQUIRE_OK(cli.truncate(f->handle_id, 128));
  KEXPECT_EQ(view[0], std::byte{0x52});
  KEXPECT_EQ(view[127], std::byte{0x41});
  KEXPECT_EQ(view[128], std::byte{0x00});
  KEXPECT_EQ(view[PG], std::byte{0x00});

  // Reflink updates the mapped file coherently.
  std::array<std::byte, 128> pat_r{};
  pat_r.fill(std::byte{0x74});
  KREQUIRE_EQ(cli.write_inline(src->handle_id, 0, pat_r).value(), pat_r.size());
  KREQUIRE_OK(cli.reflink(src->handle_id, f->handle_id));
  KEXPECT_EQ(view[0], std::byte{0x74});
  KEXPECT_EQ(view[127], std::byte{0x74});

  // Transactional write + commit refreshes and shoots down mapped client view.
  std::array<std::byte, 64> pat_tx{};
  pat_tx.fill(std::byte{0x85});
  auto tx = cli.tx_begin();
  KREQUIRE_OK(tx);
  KREQUIRE_OK(cli.tx_stage_write_inline(*tx, f->handle_id, 0, pat_tx));
  KREQUIRE_OK(cli.tx_commit(*tx));
  KEXPECT_EQ(view[0], std::byte{0x85});
  KEXPECT_EQ(view[63], std::byte{0x85});
  KEXPECT_EQ(view[64], std::byte{0x74});

  auto stats = adm.get_stats();
  KREQUIRE_OK(stats);
  KEXPECT(stats->dispatcher.backing_vmo_shootdowns > 0u);

  (void)sys::mem::unmap(*mapped);
  KREQUIRE_OK(cli.close(src->handle_id));
  KREQUIRE_OK(cli.close(f->handle_id));
  (*srv_res)->stop_and_sync();
  KEXPECT((*srv_res)->backend.volume().fsck().has_value());
}
}  // namespace user::testing
