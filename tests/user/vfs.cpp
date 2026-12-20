// VFS subsystem tests: path canonicalization, TmpFs, DevTmpFs, FsServer capability/share/IoRing
// enforcement, VfsService mount/reparse/device/owner-cleanup lifecycle, and Namespace client.
#include "rt/vfs.hpp"

#include <array>
#include <containers/vector.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format/kformat.hpp>
#include <span>
#include <string_view>
#include <utility>

#include "ktest.hpp"
#include "rt/cap.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/abi.hpp"
#include "sys/syscalls.hpp"
#include "vfs/devtmpfs.hpp"
#include "vfs/service.hpp"
#include "vfs/tmpfs.hpp"
#include "vfs_server/server.hpp"

namespace user::testing {
namespace {

struct FsHarness {
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId bell{sys::NULL_CAP};
  vfs_server::FsServer server;
  rt::Thread thread{};

  explicit FsHarness(vfs_server::FsBackend& backend, sys::CapId endpoint, sys::CapId doorbell,
                     rt::vfs::MountFlags flags = rt::vfs::MountFlags::None) noexcept
      : ep(endpoint), bell(doorbell), server(backend, doorbell, flags) {}

  [[nodiscard]] static sys::Result<FsHarness*> start(
      vfs_server::FsBackend& backend, const char* name, bool with_ring = true,
      rt::vfs::MountFlags flags = rt::vfs::MountFlags::None) noexcept {
    const auto ep = sys::cap::create_endpoint();
    if (!ep) {
      return std::unexpected(ep.error());
    }
    sys::CapId bell = sys::NULL_CAP;
    if (with_ring) {
      const auto created_bell = sys::cap::create_notification();
      if (!created_bell) {
        (void)sys::cap::remove(sys::NULL_CAP, *ep);
        return std::unexpected(created_bell.error());
      }
      bell = *created_bell;
    }

    auto* h = new (std::nothrow_t{}) FsHarness(backend, *ep, bell, flags);
    if (h == nullptr) {
      if (!bell.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, bell);
      }
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    auto th = rt::Thread::spawn(
        name,
        [](void* raw) noexcept {
          auto* self = static_cast<FsHarness*>(raw);
          rt::rpc::Server rpc_srv{self->ep, self->bell};
          (void)rpc_srv.run(
              [self](const rt::rpc::Request& req) noexcept { return self->server.handle_rpc(req); },
              [self](std::uint64_t bits) noexcept { self->server.handle_doorbell(bits); });
        },
        h);
    if (!th) {
      delete h;
      if (!bell.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, bell);
      }
      (void)sys::cap::remove(sys::NULL_CAP, *ep);
      return std::unexpected(th.error());
    }
    h->thread = std::move(*th);
    return h;
  }

  ~FsHarness() noexcept {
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

constexpr bool check_constexpr_path() noexcept {
  std::array<char, rt::vfs::MAX_PATH> buf{};
  const auto len = rt::vfs::canonicalize_path("/a/./b/../c//d/", buf);
  if (!len) {
    return false;
  }
  const std::string_view sv{buf.data(), *len};
  return sv == "/a/c/d" && rt::vfs::is_canonical_path(sv) &&
         !rt::vfs::is_canonical_path("/a/c/d/") && rt::vfs::split_parent_leaf(sv).first == "/a/c" &&
         rt::vfs::split_parent_leaf(sv).second == "d" && rt::vfs::prefix_matches(sv, "/a") &&
         rt::vfs::strip_prefix(sv, "/a") == "/c/d";
}
static_assert(check_constexpr_path());
}  // namespace

KTEST(VfsPath, canonicalize_validate_and_prefix_helpers) {
  std::array<char, rt::vfs::MAX_PATH> buf{};

  auto len = rt::vfs::canonicalize_path("/../../..", buf);
  KREQUIRE_OK(len);
  KEXPECT_EQ((std::string_view{buf.data(), *len}), "/");

  len = rt::vfs::canonicalize_path("/dev//block/../null/", buf);
  KREQUIRE_OK(len);
  KEXPECT_EQ((std::string_view{buf.data(), *len}), "/dev/null");

  KEXPECT_ERROR(rt::vfs::canonicalize_path("", buf), sys::Error::InvalidArgument);
  KEXPECT_ERROR(rt::vfs::canonicalize_path("relative/path", buf), sys::Error::InvalidArgument);
  KEXPECT_ERROR(rt::vfs::canonicalize_path(std::string_view{"/a\0b", 4}, buf),
                sys::Error::InvalidArgument);

  std::array<char, rt::vfs::MAX_NAME + 3> long_name{};
  long_name[0] = '/';
  std::memset(long_name.data() + 1, 'x', rt::vfs::MAX_NAME + 1);
  KEXPECT_ERROR(rt::vfs::canonicalize_path({long_name.data(), rt::vfs::MAX_NAME + 2}, buf),
                sys::Error::InvalidArgument);

  KEXPECT(rt::vfs::is_canonical_path("/"));
  KEXPECT(rt::vfs::is_canonical_path("/a/b"));
  KEXPECT(!rt::vfs::is_canonical_path(""));
  KEXPECT(!rt::vfs::is_canonical_path("a/b"));
  KEXPECT(!rt::vfs::is_canonical_path("/a/"));
  KEXPECT(!rt::vfs::is_canonical_path("/a//b"));
  KEXPECT(!rt::vfs::is_canonical_path("/a/./b"));
  KEXPECT(!rt::vfs::is_canonical_path("/a/../b"));
  KEXPECT(!rt::vfs::prefix_matches("/dev2/x", "/dev"));
  KEXPECT(rt::vfs::prefix_matches("/dev/null", "/dev"));
  KEXPECT_EQ(rt::vfs::strip_prefix("/dev", "/dev"), "/");
  KEXPECT_EQ(rt::vfs::strip_prefix("/dev/null", "/dev"), "/null");
}

KTEST(TmpFs, crud_truncate_backing_vmo_readdir_and_atomic_rename) {
  vfs::TmpFs fs{/*max_total_pages=*/32};
  KREQUIRE(fs.valid());

  KEXPECT_OK(fs.mkdir(0, "/dir", 0755));
  KEXPECT_ERROR(fs.mkdir(0, "/dir", 0755), sys::Error::InvalidState);

  const auto f = fs.open(0, "/dir/hello.txt", rt::vfs::Rights::ReadWrite,
                         rt::vfs::OpenDisposition::CreateNew, 0644);
  KREQUIRE_OK(f);
  const std::uint64_t nid = f->node_id;

  const std::string_view msg = "ErebusVFS";
  const auto wr = fs.write(nid, 4, std::as_bytes(std::span{msg}), rt::vfs::IoFlags::None);
  KREQUIRE_OK(wr);
  KEXPECT_EQ(*wr, msg.size());

  // Sparse gap [0, 4) must read as zero.
  std::array<std::byte, 16> rbuf{};
  const auto rd = fs.read(nid, 0, std::span{rbuf}.first(4 + msg.size()));
  KREQUIRE_OK(rd);
  KEXPECT_EQ(*rd, 4 + msg.size());
  for (std::size_t i = 0; i < 4; ++i) {
    KEXPECT_EQ(rbuf[i], std::byte{0});
  }
  KEXPECT_EQ(std::memcmp(rbuf.data() + 4, msg.data(), msg.size()), 0);

  // Append writes at EOF.
  const std::string_view tail = "!";
  const auto app = fs.write(nid, 0, std::as_bytes(std::span{tail}), rt::vfs::IoFlags::Append);
  KREQUIRE_OK(app);
  const auto st = fs.stat_node(nid);
  KREQUIRE_OK(st);
  KEXPECT_EQ(st->size, 4 + msg.size() + 1);

  // Shrink then grow back must not expose stale bytes.
  KEXPECT_OK(fs.truncate(nid, 6));
  KEXPECT_OK(fs.truncate(nid, 14));
  std::array<std::byte, 8> post_trunc{};
  KREQUIRE_OK(fs.read(nid, 6, post_trunc));
  for (const std::byte b : post_trunc) {
    KEXPECT_EQ(b, std::byte{0});
  }

  // BackingVmo derives exact page count for file_size and maps contents.
  const auto bvmo = fs.get_backing_vmo(nid, rt::vfs::Rights::Read);
  KREQUIRE_OK(bvmo);
  KEXPECT_EQ(bvmo->file_size, 14u);
  KEXPECT_EQ(bvmo->vmo_pages, 1u);
  const auto mapped = sys::mem::map_object(bvmo->vmo, sys::AccessFlags::Read, 0, bvmo->vmo_pages);
  KREQUIRE_OK(mapped);
  const auto* bytes = static_cast<const char*>(*mapped);
  KEXPECT_EQ(bytes[4], 'E');
  KEXPECT_EQ(bytes[5], 'r');
  KEXPECT_EQ(bytes[6], '\0');
  (void)sys::mem::unmap(*mapped);
  (void)sys::cap::remove(sys::NULL_CAP, bvmo->vmo);

  // Quota check: writing beyond 32-page budget fails with QuotaExceeded without corrupting file.
  std::array<std::byte, 4096> page{};
  for (std::uint64_t off = 0; off < 40; ++off) {
    const auto wres = fs.write(nid, off * 4096, page, rt::vfs::IoFlags::None);
    if (!wres) {
      KEXPECT_EQ(wres.error(), sys::Error::QuotaExceeded);
      break;
    }
  }
  KEXPECT_OK(fs.truncate(nid, 0));
  KEXPECT_EQ(fs.info().total_blocks, 0u);
  KEXPECT_EQ(fs.info().free_blocks, 32u);
  fs.close(nid);

  // Paginated readdir over 15 files using O(log N) cursor seek.
  KEXPECT_OK(fs.mkdir(0, "/many", 0755));
  for (int i = 0; i < 15; ++i) {
    char p[32]{};
    ulib::StringBuffer sb{p, sizeof(p)};
    ulib::format_to(sb, "/many/f{:02}", i);
    const auto cf =
        fs.open(0, sb.view(), rt::vfs::Rights::Write, rt::vfs::OpenDisposition::CreateNew, 0644);
    KREQUIRE_OK(cf);
    fs.close(cf->node_id);
  }

  std::size_t total_seen = 0;
  std::uint64_t cursor = 0;
  std::array<rt::vfs::DirEntry, 4> batch_entries{};
  while (true) {
    const auto batch = fs.readdir(fs.lookup_node(0, "/many").value(), cursor, batch_entries);
    KREQUIRE_OK(batch);
    total_seen += batch->count;
    if (batch->eof) {
      break;
    }
    cursor = batch->next_cursor;
  }
  KEXPECT_EQ(total_seen, 15u);

  // Rename invariants: cycle rejection, type-mismatch rejection, atomic overwrite, self-rename.
  KEXPECT_OK(fs.mkdir(0, "/dir/sub", 0755));
  KEXPECT_ERROR(fs.rename(0, "/dir", 0, "/dir/sub/moved"), sys::Error::InvalidArgument);
  KEXPECT_ERROR(fs.rename(0, "/dir/hello.txt", 0, "/dir/sub"), sys::Error::InvalidArgument);
  KEXPECT_ERROR(fs.rename(0, "/dir/sub", 0, "/dir/hello.txt"), sys::Error::InvalidArgument);
  KEXPECT_OK(fs.rename(0, "/dir/hello.txt", 0, "/dir/hello.txt"));

  const auto f2 = fs.open(0, "/dir/other.txt", rt::vfs::Rights::ReadWrite,
                          rt::vfs::OpenDisposition::CreateNew, 0644);
  KREQUIRE_OK(f2);
  fs.close(f2->node_id);
  KEXPECT_OK(fs.rename(0, "/dir/hello.txt", 0, "/dir/other.txt"));
  KEXPECT_ERROR(fs.stat_path(0, "/dir/hello.txt"), sys::Error::NotFound);
  KEXPECT_OK(fs.stat_path(0, "/dir/other.txt"));
}

KTEST(DevTmpFs, builtins_device_lifecycle_rollback_and_owner_cleanup) {
  vfs::DevTmpFs devfs{};
  KREQUIRE(devfs.valid());

  // Builtin /null and /zero I/O.
  const auto null_f =
      devfs.open(0, "/null", rt::vfs::Rights::ReadWrite, rt::vfs::OpenDisposition::OpenExisting, 0);
  KREQUIRE_OK(null_f);
  std::array<std::byte, 8> buf{std::byte{0xAA}, std::byte{0xBB}};
  KEXPECT_EQ(devfs.read(null_f->node_id, 0, buf).value(), 0u);
  KEXPECT_EQ(devfs.write(null_f->node_id, 0, buf, rt::vfs::IoFlags::None).value(), buf.size());
  devfs.close(null_f->node_id);

  const auto zero_f =
      devfs.open(0, "/zero", rt::vfs::Rights::ReadWrite, rt::vfs::OpenDisposition::OpenExisting, 0);
  KREQUIRE_OK(zero_f);
  KEXPECT_EQ(devfs.read(zero_f->node_id, 0, buf).value(), buf.size());
  KEXPECT_EQ(buf[0], std::byte{0});
  KEXPECT_EQ(buf[1], std::byte{0});
  devfs.close(zero_f->node_id);

  const auto ep1 = sys::cap::create_endpoint();
  const auto ep2 = sys::cap::create_endpoint();
  KREQUIRE_OK(ep1);
  KREQUIRE_OK(ep2);
  rt::UniqueCap ep1_del{*ep1};
  rt::UniqueCap ep2_del{*ep2};

  // Reject capability lacking ClientCall and roll back intermediate "/bad" directory.
  const auto ro_ep = sys::cap::copy(sys::NULL_CAP, *ep1, sys::NULL_CAP, sys::CapRights::Read);
  KREQUIRE_OK(ro_ep);
  rt::UniqueCap ro_del{*ro_ep};
  KEXPECT_ERROR(
      devfs.publish_device(10, "/bad/ro", *ro_ep, rt::vfs::NodeKind::Service, 0, 4096, 0660),
      sys::Error::PrivilegeEscalationDetected);
  KEXPECT_ERROR(devfs.stat_path(0, "/bad"), sys::Error::NotFound);

  const auto ep1_pub = sys::cap::copy(sys::NULL_CAP, *ep1, sys::NULL_CAP);
  const auto ep2_pub = sys::cap::copy(sys::NULL_CAP, *ep2, sys::NULL_CAP);
  KREQUIRE_OK(ep1_pub);
  KREQUIRE_OK(ep2_pub);

  const auto dev1 = devfs.publish_device(101, "/block/nvme0", *ep1_pub,
                                         rt::vfs::NodeKind::BlockDevice, 4096, 512, 0660);
  KREQUIRE_OK(dev1);
  const auto dev2 = devfs.publish_device(101, "/block/nvme0p1", *ep2_pub,
                                         rt::vfs::NodeKind::BlockDevice, 2048, 512, 0660);
  KREQUIRE_OK(dev2);

  // Builtins and driver devices cannot be unlinked or renamed via FS ops.
  KEXPECT_ERROR(devfs.unlink(0, "/null"), sys::Error::AccessDenied);
  KEXPECT_ERROR(devfs.unlink(0, "/block/nvme0"), sys::Error::AccessDenied);
  KEXPECT_ERROR(devfs.rename(0, "/block/nvme0", 0, "/block/other"), sys::Error::AccessDenied);
  KEXPECT_ERROR(devfs.unpublish_device(202, *dev1), sys::Error::AccessDenied);

  // Opening a driver node returns OpenStatus::Service with a duplicated endpoint cap.
  const auto opened = devfs.open(0, "/block/nvme0", rt::vfs::Rights::Read,
                                 rt::vfs::OpenDisposition::OpenExisting, 0);
  KREQUIRE_OK(opened);
  KEXPECT_EQ(opened->status, rt::vfs::OpenStatus::Service);
  KEXPECT(!opened->cap.is_null());
  (void)sys::cap::remove(sys::NULL_CAP, opened->cap);

  // Owner exit hot-unplugs all published devices owned by badge 101.
  devfs.release_owner(101);
  KEXPECT_ERROR(devfs.stat_path(0, "/block/nvme0"), sys::Error::NotFound);
  KEXPECT_ERROR(devfs.stat_path(0, "/block/nvme0p1"), sys::Error::NotFound);
}

KTEST(FsServer, capabilities_share_modes_vmo_and_ioring) {
  vfs::TmpFs backend{};
  KREQUIRE(backend.valid());
  auto harness_res = FsHarness::start(backend, "fs-srv-test");
  KREQUIRE_OK(harness_res);
  FsHarness* harness = *harness_res;
  struct HarnessGuard {
    FsHarness* h;
    ~HarnessGuard() noexcept { delete h; }
  } guard{harness};

  const auto client_a = sys::cap::mint(sys::NULL_CAP, harness->ep, sys::NULL_CAP,
                                       sys::CapRights::ClientCall | sys::CapRights::Grant,
                                       rt::vfs::pack_mount_badge(10, rt::vfs::MountFlags::None));
  const auto client_b = sys::cap::mint(sys::NULL_CAP, harness->ep, sys::NULL_CAP,
                                       sys::CapRights::ClientCall | sys::CapRights::Grant,
                                       rt::vfs::pack_mount_badge(20, rt::vfs::MountFlags::None));
  const auto client_ro = sys::cap::mint(
      sys::NULL_CAP, harness->ep, sys::NULL_CAP, sys::CapRights::ClientCall | sys::CapRights::Grant,
      rt::vfs::pack_mount_badge(10, rt::vfs::MountFlags::ReadOnly | rt::vfs::MountFlags::NoExec));
  KREQUIRE_OK(client_a);
  KREQUIRE_OK(client_b);
  KREQUIRE_OK(client_ro);
  rt::UniqueCap a_del{*client_a};
  rt::UniqueCap b_del{*client_b};
  rt::UniqueCap ro_del{*client_ro};

  const rt::vfs::FsClient cli_a{*client_a};
  const rt::vfs::FsClient cli_b{*client_b};
  const rt::vfs::FsClient cli_ro{*client_ro};

  // Invalid disposition/share/io flags rejected cleanly (cannot bypass ModifyDir/Write).
  KEXPECT_ERROR(
      cli_ro.open("/bypass", rt::vfs::Rights::Read, static_cast<rt::vfs::OpenDisposition>(99)),
      sys::Error::InvalidFlags);
  KEXPECT_ERROR(cli_ro.open("/bypass", rt::vfs::Rights::Read, rt::vfs::OpenDisposition::CreateNew),
                sys::Error::AccessDenied);
  KEXPECT_ERROR(cli_ro.sync(0), sys::Error::AccessDenied);
  KEXPECT(rt::vfs::has_flag(cli_ro.fs_info().value().caps, rt::vfs::FsCaps::ReadOnly));

  // Monotonic directory capability attenuation.
  KEXPECT_OK(cli_a.mkdir("/sub"));
  const auto dir_ro =
      cli_a.open("/sub", rt::vfs::Rights::Read | rt::vfs::Rights::Stat | rt::vfs::Rights::Traverse);
  KREQUIRE_OK(dir_ro);
  const rt::vfs::File dir_file{*client_a, dir_ro->handle_id, false};
  KEXPECT_ERROR(dir_file.open_at("/x", rt::vfs::Rights::Write, rt::vfs::OpenDisposition::CreateNew),
                sys::Error::AccessDenied);
  KEXPECT_ERROR(cli_a.mkdir("/sub2/nested", dir_ro->handle_id), sys::Error::AccessDenied);

  // NT ShareMode enforcement across owners and Rename overwrite protection.
  const auto excl = cli_a.open("/sub/item.bin", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                               rt::vfs::OpenDisposition::CreateNew, rt::vfs::ShareMode::Read);
  KREQUIRE_OK(excl);
  KEXPECT_ERROR(cli_b.open("/sub/item.bin", rt::vfs::Rights::Write,
                           rt::vfs::OpenDisposition::OpenExisting, rt::vfs::ShareMode::All),
                sys::Error::WouldBlock);
  KEXPECT_ERROR(cli_b.unlink("/sub/item.bin"), sys::Error::WouldBlock);
  const auto victim =
      cli_b.open("/sub/other.bin", rt::vfs::Rights::ReadWrite, rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(victim);
  KEXPECT_OK(cli_b.close(victim->handle_id));
  KEXPECT_ERROR(cli_b.rename("/sub/other.bin", "/sub/item.bin"), sys::Error::WouldBlock);
  KEXPECT_OK(cli_a.close(excl->handle_id));

  // Reopen with All rights for Mode 1, Mode 2, Mode 3, and GetBackingVmo checks.
  const auto rw = cli_a.open("/sub/item.bin", rt::vfs::Rights::All,
                             rt::vfs::OpenDisposition::OpenExisting, rt::vfs::ShareMode::All);
  KREQUIRE_OK(rw);
  const rt::vfs::File fh{*client_a, rw->handle_id, false};

  // Mode 1 inline I/O.
  const std::string_view inline_txt = "InlinePayload";
  KEXPECT_EQ(fh.write_at(0, std::as_bytes(std::span{inline_txt})).value(), inline_txt.size());
  std::array<char, 32> inline_out{};
  KEXPECT_EQ(
      fh.read_at(0, std::as_writable_bytes(std::span{inline_out}.first(inline_txt.size()))).value(),
      inline_txt.size());
  KEXPECT_EQ((std::string_view{inline_out.data(), inline_txt.size()}), inline_txt);

  // Mode 2 SharedBuffer VMO I/O + OOB check.
  auto sbuf = rt::vfs::SharedBuffer::create(*client_a, 4096, true);
  KREQUIRE_OK(sbuf);
  const std::string_view vmo_txt = "ZeroCopyVmoIO";
  std::memcpy(sbuf->bytes().data(), vmo_txt.data(), vmo_txt.size());
  KEXPECT_EQ(fh.write_vmo(sbuf->buf_id(), 64, 0, vmo_txt.size()).value(), vmo_txt.size());
  KEXPECT_ERROR(fh.read_vmo(sbuf->buf_id(), 0, 4090, 16), sys::Error::OutOfBounds);

  // Mode 3 async RingSession I/O (Write, Read, Sync) + corrupted ring isolation.
  auto ring = rt::vfs::RingSession::open(*client_a);
  KREQUIRE_OK(ring);

  const std::string_view ring_txt = "AsyncRingData";
  std::memcpy(sbuf->bytes().data() + 128, ring_txt.data(), ring_txt.size());

  const auto cqe_w = ring->submit_sync(rt::vfs::FsSqe{
      .user_data = 1,
      .file_offset = 1024,
      .buf_offset = 128,
      .len = ring_txt.size(),
      .handle_id = fh.handle_id(),
      .buf_id = sbuf->buf_id(),
      .op = rt::vfs::RingOp::Write,
  });
  KREQUIRE_OK(cqe_w);
  KEXPECT_EQ(cqe_w->status, sys::Error::Success);
  KEXPECT_EQ(cqe_w->bytes_transferred, ring_txt.size());

  const auto cqe_r = ring->submit_sync(rt::vfs::FsSqe{
      .user_data = 2,
      .file_offset = 1024,
      .buf_offset = 256,
      .len = ring_txt.size(),
      .handle_id = fh.handle_id(),
      .buf_id = sbuf->buf_id(),
      .op = rt::vfs::RingOp::Read,
  });
  KREQUIRE_OK(cqe_r);
  KEXPECT_EQ(cqe_r->status, sys::Error::Success);
  KEXPECT_EQ(std::memcmp(sbuf->bytes().data() + 256, ring_txt.data(), ring_txt.size()), 0);

  // Handle-0 RingOp::Sync requires Rights::Admin; badged client_b has Admin unless ReadOnly.
  const auto cqe_sync = ring->submit_sync(rt::vfs::FsSqe{
      .user_data = 3,
      .handle_id = 0,
      .op = rt::vfs::RingOp::Sync,
  });
  KREQUIRE_OK(cqe_sync);
  KEXPECT_EQ(cqe_sync->status, sys::Error::Success);

  // Test ReleaseOwner on unbadged endpoint cleans up client_a's open handles/buffers/rings.
  KEXPECT_OK(cli_b.sync(0));
  KEXPECT_ERROR(rt::rpc::call_void(*client_b, std::to_underlying(rt::vfs::FsOp::ReleaseOwner),
                                   rt::rpc::OwnerReq{.owner_badge = 10}),
                sys::Error::AccessDenied);
  KEXPECT_OK(rt::rpc::call_void(harness->ep, std::to_underlying(rt::vfs::FsOp::ReleaseOwner),
                                rt::rpc::OwnerReq{.owner_badge = 10}));
  KEXPECT_ERROR(cli_a.stat_handle(fh.handle_id()), sys::Error::NotFound);
  KEXPECT_ERROR(cli_a.unregister_buffer(sbuf->buf_id()), sys::Error::NotFound);
  KEXPECT_ERROR(cli_a.close_ring(ring->ring_id()), sys::Error::NotFound);

  // ReadOnly + NoExec mount denies Execute GetBackingVmo even on newly opened file.
  const auto ro_f = cli_ro.open("/sub/item.bin", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
  KREQUIRE_OK(ro_f);
  KEXPECT_ERROR(cli_ro.get_backing_vmo(ro_f->handle_id, rt::vfs::Rights::Execute),
                sys::Error::AccessDenied);
  KEXPECT_OK(cli_ro.close(ro_f->handle_id));
}

KTEST(VfsService, mount_reparse_namespace_and_dead_server_release_owner) {
  vfs::TmpFs root_fs{};
  vfs::DevTmpFs dev_fs{};
  vfs::TmpFs ext_fs{};
  KREQUIRE(root_fs.valid() && dev_fs.valid() && ext_fs.valid());

  auto root_h = FsHarness::start(root_fs, "vfs-test-root");
  auto dev_h = FsHarness::start(dev_fs, "vfs-test-dev", false);
  auto ext_h = FsHarness::start(ext_fs, "vfs-test-ext");
  KREQUIRE_OK(root_h);
  KREQUIRE_OK(dev_h);
  KREQUIRE_OK(ext_h);

  const auto mgr_ep = sys::cap::create_endpoint();
  KREQUIRE_OK(mgr_ep);

  vfs::VfsService svc{&dev_fs};
  const auto root_cap =
      sys::cap::copy(sys::NULL_CAP, (*root_h)->ep, sys::NULL_CAP,
                     sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint);
  const auto dev_cap =
      sys::cap::copy(sys::NULL_CAP, (*dev_h)->ep, sys::NULL_CAP,
                     sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint);
  KREQUIRE_OK(root_cap);
  KREQUIRE_OK(dev_cap);
  KREQUIRE_OK(svc.mount_internal("/", *root_cap));
  KREQUIRE_OK(svc.mount_internal("/dev", *dev_cap));

  struct MgrCtx {
    sys::CapId ep;
    vfs::VfsService* svc;
  } mgr_ctx{.ep = *mgr_ep, .svc = &svc};

  auto mgr_th = rt::Thread::spawn(
      "vfs-mgr-test",
      [](void* raw) noexcept {
        auto* c = static_cast<MgrCtx*>(raw);
        rt::rpc::Server srv{c->ep};
        (void)srv.run(
            [c](const rt::rpc::Request& req) noexcept { return c->svc->handle_rpc(req); });
      },
      &mgr_ctx);
  KREQUIRE_OK(mgr_th);

  struct MgrGuard {
    sys::CapId ep;
    vfs::VfsService& svc;
    rt::Thread& th;
    FsHarness* r;
    FsHarness* d;
    FsHarness* e;
    ~MgrGuard() noexcept {
      (void)sys::cap::revoke(sys::NULL_CAP, ep);
      (void)sys::cap::remove(sys::NULL_CAP, ep);
      if (th.joinable()) {
        (void)th.join();
      }
      svc.unmount_all();
      delete r;
      delete d;
      delete e;
    }
  } mgr_guard{*mgr_ep, svc, *mgr_th, *root_h, *dev_h, *ext_h};

  const auto client1_mgr = sys::cap::mint(sys::NULL_CAP, *mgr_ep, sys::NULL_CAP,
                                          sys::CapRights::ClientCall | sys::CapRights::Grant, 1001);
  const auto client2_mgr = sys::cap::mint(sys::NULL_CAP, *mgr_ep, sys::NULL_CAP,
                                          sys::CapRights::ClientCall | sys::CapRights::Grant, 1002);
  KREQUIRE_OK(client1_mgr);
  KREQUIRE_OK(client2_mgr);
  rt::UniqueCap c1_del{*client1_mgr};
  rt::UniqueCap c2_del{*client2_mgr};

  const rt::vfs::VfsClient vfs1{*client1_mgr};
  const rt::vfs::VfsClient vfs2{*client2_mgr};

  // Reject pre-badged FS endpoint and invalid mount flags on Mount.
  const auto pre_badged =
      sys::cap::mint(sys::NULL_CAP, (*ext_h)->ep, sys::NULL_CAP,
                     sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint, 7);
  KREQUIRE_OK(pre_badged);
  rt::UniqueCap pb_del{*pre_badged};
  KEXPECT_ERROR(vfs1.mount("/bad", *pre_badged), sys::Error::SecurityViolation);
  KEXPECT_ERROR(vfs1.mount("/bad2", (*ext_h)->ep, static_cast<rt::vfs::MountFlags>(0x80u)),
                sys::Error::InvalidArgument);

  // Mount ext_fs ReadOnly at /mnt/ro by client1 (badge 1001).
  const auto ro_mount = vfs1.mount("/mnt/ro", (*ext_h)->ep, rt::vfs::MountFlags::ReadOnly);
  KREQUIRE_OK(ro_mount);
  KEXPECT_ERROR(vfs2.unmount(*ro_mount), sys::Error::AccessDenied);

  // ResolveMount packs MountFlags::ReadOnly into the minted endpoint badge.
  const auto res_ro = vfs2.resolve_mount("/mnt/ro/../ro/file.txt");
  KREQUIRE_OK(res_ro);
  KEXPECT_EQ(res_ro->rel_path_view(), "/file.txt");
  KEXPECT(rt::vfs::has_flag(res_ro->flags, rt::vfs::MountFlags::ReadOnly));
  KEXPECT_ERROR(rt::vfs::FsClient{res_ro->fs_endpoint}.open("/file.txt", rt::vfs::Rights::Read,
                                                            rt::vfs::OpenDisposition::CreateNew),
                sys::Error::AccessDenied);
  (void)sys::cap::remove(sys::NULL_CAP, res_ro->fs_endpoint);

  // Publish a dummy device service under /dev/tty0 and open it via Namespace::open_service().
  const auto tty_ep = sys::cap::create_endpoint();
  KREQUIRE_OK(tty_ep);
  rt::UniqueCap tty_del{*tty_ep};
  const auto tty_id = vfs1.publish_device("/tty0", *tty_ep, rt::vfs::NodeKind::CharDevice, 0, 4096);
  KREQUIRE_OK(tty_id);

  rt::vfs::Namespace ns{};
  KREQUIRE_OK(ns.resolve_and_bind(vfs2, "/"));
  KREQUIRE_OK(ns.resolve_and_bind(vfs2, "/dev"));

  const auto svc_cap = ns.open_service("/dev/./tty0");
  KREQUIRE_OK(svc_cap);
  KEXPECT(!svc_cap->is_null());
  (void)sys::cap::remove(sys::NULL_CAP, *svc_cap);

  // Open /dev/zero through Namespace and verify reads return zeros.
  auto zero_file = ns.open("/dev/zero", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
  KREQUIRE_OK(zero_file);
  std::array<std::byte, 4> zbuf{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  KEXPECT_EQ(zero_file->read(zbuf).value(), 4u);
  for (const std::byte b : zbuf) {
    KEXPECT_EQ(b, std::byte{0});
  }

  // Bind /mnt/ro into ns: ReadOnly mount rejects Rights::All, allows Rights::ReadOnly.
  KREQUIRE_OK(ns.resolve_and_bind(vfs2, "/mnt/ro"));
  KEXPECT_ERROR(ns.open("/mnt/ro", rt::vfs::Rights::All), sys::Error::AccessDenied);
  {
    auto ro_root = ns.open("/mnt/ro", rt::vfs::Rights::ReadOnly);
    KREQUIRE_OK(ro_root);
  }
  KEXPECT_OK(ns.unbind("/mnt/ro"));

  // Writable root allows open_at(ReadWrite) while rejecting direct data writes to the dir node.
  auto root_dir = ns.open("/", rt::vfs::Rights::All);
  KREQUIRE_OK(root_dir);
  const std::string_view hi = "hi";
  KEXPECT_ERROR(root_dir->write_at(0, std::as_bytes(std::span{hi})), sys::Error::InvalidArgument);
  auto child_f = root_dir->open_at("/hello", rt::vfs::Rights::ReadWrite | rt::vfs::Rights::Stat,
                                   rt::vfs::OpenDisposition::CreateNew);
  KREQUIRE_OK(child_f);
  root_dir->close();
  KEXPECT_EQ(child_f->write(std::as_bytes(std::span{hi})).value(), 2u);
  child_f->close();

  // Multi-hop OpenStatus::Reparse chasing across Namespace::open, open_service, and File::open_at.
  class ReparseBackend final : public vfs_server::FsBackend {
    sys::CapId m_target_ep;

   public:
    explicit ReparseBackend(sys::CapId target_ep) noexcept : m_target_ep(target_ep) {}

    [[nodiscard]] rt::vfs::FsInfoReply info() const noexcept override { return {}; }

    [[nodiscard]] sys::Result<vfs_server::BackendOpenResult> open(std::uint64_t,
                                                                  std::string_view rel_path,
                                                                  rt::vfs::Rights,
                                                                  rt::vfs::OpenDisposition,
                                                                  std::uint32_t) noexcept override {
      if (rel_path == "/") {
        return vfs_server::BackendOpenResult{
            .status = rt::vfs::OpenStatus::Opened,
            .node_id = 1,
            .stat = rt::vfs::Stat{.node_id = 1, .kind = rt::vfs::NodeKind::Directory},
        };
      }
      const auto dup = sys::cap::copy(sys::NULL_CAP, m_target_ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant);
      if (!dup) {
        return std::unexpected(dup.error());
      }
      vfs_server::BackendOpenResult out{
          .status = rt::vfs::OpenStatus::Reparse,
          .cap = *dup,
          .reparse_flags = rt::vfs::MountFlags::ReadOnly,
          .reparse_len = static_cast<std::uint16_t>(rel_path.size()),
      };
      std::memcpy(out.reparse_path.data(), rel_path.data(), rel_path.size());
      return out;
    }

    void close(std::uint64_t) noexcept override {}
    [[nodiscard]] sys::Result<std::uint64_t> lookup_node(std::uint64_t,
                                                         std::string_view) noexcept override {
      return std::unexpected(sys::Error::NotFound);
    }
    [[nodiscard]] sys::Result<rt::vfs::Stat> stat_node(std::uint64_t) noexcept override {
      return std::unexpected(sys::Error::NotFound);
    }
    [[nodiscard]] sys::Result<rt::vfs::Stat> stat_path(std::uint64_t,
                                                       std::string_view) noexcept override {
      return std::unexpected(sys::Error::NotFound);
    }
    [[nodiscard]] sys::Result<std::size_t> read(std::uint64_t, std::uint64_t,
                                                std::span<std::byte>) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
    [[nodiscard]] sys::Result<std::size_t> write(std::uint64_t, std::uint64_t,
                                                 std::span<const std::byte>,
                                                 rt::vfs::IoFlags) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
    [[nodiscard]] sys::Result<void> truncate(std::uint64_t, std::uint64_t) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
    [[nodiscard]] sys::Result<vfs_server::ReadDirBatch> readdir(
        std::uint64_t, std::uint64_t, std::span<rt::vfs::DirEntry>) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
    [[nodiscard]] sys::Result<void> mkdir(std::uint64_t, std::string_view,
                                          std::uint32_t) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
    [[nodiscard]] sys::Result<void> unlink(std::uint64_t, std::string_view) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
    [[nodiscard]] sys::Result<void> rename(std::uint64_t, std::string_view, std::uint64_t,
                                           std::string_view) noexcept override {
      return std::unexpected(sys::Error::NotImplemented);
    }
  };

  ReparseBackend reparse_backend{(*dev_h)->ep};
  auto reparse_h = FsHarness::start(reparse_backend, "vfs-test-reparse", false);
  KREQUIRE_OK(reparse_h);
  struct ReparseGuard {
    FsHarness* h;
    ~ReparseGuard() noexcept { delete h; }
  } reparse_guard{*reparse_h};

  const auto reparse_ep = sys::cap::copy(sys::NULL_CAP, (*reparse_h)->ep, sys::NULL_CAP,
                                         sys::CapRights::ClientCall | sys::CapRights::Grant);
  KREQUIRE_OK(reparse_ep);
  KREQUIRE_OK(ns.bind("/reparse", *reparse_ep, rt::vfs::Rights::All, /*take_ownership=*/true));

  // Namespace::open follows Reparse -> devfs /zero and enforces ReadOnly attenuation.
  auto rep_zero = ns.open("/reparse/zero", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
  KREQUIRE_OK(rep_zero);
  KEXPECT_EQ(rep_zero->read(zbuf).value(), 4u);
  KEXPECT_ERROR(ns.open("/reparse/zero", rt::vfs::Rights::Write), sys::Error::AccessDenied);
  rep_zero->close();

  // Namespace::open_service chases Reparse -> devfs /tty0 -> Service cap.
  const auto rep_svc = ns.open_service("/reparse/tty0");
  KREQUIRE_OK(rep_svc);
  KEXPECT(!rep_svc->is_null());
  (void)sys::cap::remove(sys::NULL_CAP, *rep_svc);

  // File::open_at on "/reparse" root chases Reparse -> devfs /zero.
  auto rep_dir = ns.open("/reparse", rt::vfs::Rights::ReadOnly);
  KREQUIRE_OK(rep_dir);
  auto rep_at = rep_dir->open_at("/zero", rt::vfs::Rights::Read | rt::vfs::Rights::Stat);
  KREQUIRE_OK(rep_at);
  rep_dir->close();
  KEXPECT_EQ(rep_at->read(zbuf).value(), 4u);
  rep_at->close();
  KEXPECT_OK(ns.unbind("/reparse"));

  // Kill ext_fs harness BEFORE sending ReleaseOwner(1001) to prove VfsService unmounts dead
  // mounts without sending RPCs to them and without hanging, while still cleaning /dev nodes.
  delete mgr_guard.e;
  mgr_guard.e = nullptr;

  KEXPECT_OK(rt::rpc::call_void(*mgr_ep, std::to_underlying(rt::vfs::VfsOp::ReleaseOwner),
                                rt::rpc::OwnerReq{.owner_badge = 1001}));
  KEXPECT_ERROR(ns.open_service("/dev/tty0"), sys::Error::NotFound);
  const auto after = vfs2.resolve_mount("/mnt/ro/file.txt");
  KREQUIRE_OK(after);
  KEXPECT_NE(after->mount_id, *ro_mount);  // Falls back to "/" mount.
  (void)sys::cap::remove(sys::NULL_CAP, after->fs_endpoint);
}

KTEST(VfsScalability, handles_multiplexed_rings_mounts_and_nodes) {
  vfs::TmpFs tmpfs{};
  KREQUIRE(tmpfs.valid());

  // >1024 nodes in DevTmpFs (past old MAX_NODES = 1024).
  vfs::DevTmpFs devfs{};
  KREQUIRE(devfs.valid());
  for (std::uint32_t i = 0; i < 1050; ++i) {
    char path[32]{};
    ulib::StringBuffer sb{path, sizeof(path)};
    ulib::format_to(sb, "/d{}", i);
    KREQUIRE_OK(devfs.mkdir(0, sb.view(), 0755));
  }

  // >2048 nodes in TmpFs (past old MAX_NODES = 2048).
  for (std::uint32_t i = 0; i < 2060; ++i) {
    char path[32]{};
    ulib::StringBuffer sb{path, sizeof(path)};
    ulib::format_to(sb, "/n{}", i);
    auto opened =
        tmpfs.open(0, sb.view(), rt::vfs::Rights::All, rt::vfs::OpenDisposition::CreateNew, 0644);
    KREQUIRE_OK(opened);
    tmpfs.close(opened->node_id);
  }

  // Create a seed file for handle + ring I/O tests.
  {
    auto f =
        tmpfs.open(0, "/seed", rt::vfs::Rights::All, rt::vfs::OpenDisposition::CreateNew, 0644);
    KREQUIRE_OK(f);
    const std::array<std::byte, 4> payload{std::byte{'o'}, std::byte{'r'}, std::byte{'b'},
                                           std::byte{'s'}};
    KREQUIRE_OK(tmpfs.write(f->node_id, 0, payload, rt::vfs::IoFlags::None));
    tmpfs.close(f->node_id);
  }

  auto fs_h = FsHarness::start(tmpfs, "vfs-scale-fs", true);
  KREQUIRE_OK(fs_h);
  struct FsGuard {
    FsHarness* h;
    ~FsGuard() noexcept { delete h; }
  } fs_guard{*fs_h};

  const auto client_ep = sys::cap::mint(sys::NULL_CAP, (*fs_h)->ep, sys::NULL_CAP,
                                        sys::CapRights::ClientCall | sys::CapRights::Grant, 42);
  KREQUIRE_OK(client_ep);
  const rt::vfs::FsClient cli{*client_ep};

  // >64 handles for a single owner (past old MAX_HANDLES_PER_OWNER = 64).
  ulib::Vector<std::uint32_t> handles{};
  KREQUIRE(handles.reserve(80));
  for (std::size_t i = 0; i < 80; ++i) {
    auto opened = cli.open("/seed", rt::vfs::Rights::Read | rt::vfs::Rights::Stat,
                           rt::vfs::OpenDisposition::OpenExisting, rt::vfs::ShareMode::All, 0);
    KREQUIRE_OK(opened);
    KREQUIRE(handles.push_back(opened->handle_id));
  }

  // >63 IoRings for a single owner (past old MAX_RINGS_PER_OWNER=8, MAX_RINGS=32, and
  // DOORBELL_BUCKETS=63).
  const auto vmo = sys::cap::create_vmo(4096);
  KREQUIRE_OK(vmo);
  const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, 1);
  KREQUIRE_OK(mapped);
  const auto buf_id = cli.register_buffer(*vmo, 4096, true);
  KREQUIRE_OK(buf_id);

  ulib::Vector<rt::vfs::RingSession> rings{};
  KREQUIRE(rings.reserve(66));
  for (std::size_t i = 0; i < 66; ++i) {
    auto rs = rt::vfs::RingSession::open(*client_ep);
    KREQUIRE_OK(rs);
    KREQUIRE(rings.push_back(std::move(*rs)));
  }

  for (const std::size_t ri : std::array<std::size_t, 3>{0, 63, 65}) {
    std::memset(*mapped, 0, 4);
    const auto cqe = rings[ri].submit_sync({
        .user_data = ri + 1,
        .file_offset = 0,
        .buf_offset = 0,
        .len = 4,
        .handle_id = handles[0],
        .buf_id = *buf_id,
        .op = rt::vfs::RingOp::Read,
    });
    KREQUIRE_OK(cqe);
    KEXPECT_EQ(cqe->status, sys::Error::Success);
    KEXPECT_EQ(cqe->bytes_transferred, 4u);
    KEXPECT_EQ(std::memcmp(*mapped, "orbs", 4), 0);
  }

  rings.clear();
  (void)cli.unregister_buffer(*buf_id);
  (void)sys::mem::unmap(*mapped);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);
  for (const std::uint32_t hid : handles) {
    KEXPECT_OK(cli.close(hid));
  }
  (void)sys::cap::remove(sys::NULL_CAP, *client_ep);

  // >64 mounts in VfsService (past old MAX_MOUNTS = 64).
  vfs::VfsService vfs_srv{};
  for (std::uint32_t i = 0; i < 70; ++i) {
    const auto dup =
        sys::cap::copy(sys::NULL_CAP, (*fs_h)->ep, sys::NULL_CAP,
                       sys::CapRights::ClientCall | sys::CapRights::Grant | sys::CapRights::Mint);
    KREQUIRE_OK(dup);
    char mp[32]{};
    ulib::StringBuffer sb{mp, sizeof(mp)};
    ulib::format_to(sb, "/m{}", i);
    KREQUIRE_OK(vfs_srv.mount_internal(sb.view(), *dup));
  }
  vfs_srv.unmount_all();
}
}  // namespace user::testing
