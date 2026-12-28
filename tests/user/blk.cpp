// Tests for blk_mgr partition parsing, libblk_server I/O ring & bounds enforcement, and
// BlockManagerService probe/slice/ownership lifecycle.
#include <cstring>
#include <macros/ktest.hpp>
#include <macros/support.hpp>

import std;
import erebus.base;
import erebus.containers;
import erebus.sys;
import erebus.rt;
import erebus.blk_server;
import erebus.svc.blk_mgr;
import erebus.svc.ramdisk;
import erebus.utest.support;

namespace user::testing {
namespace {
constexpr std::uint32_t SECTOR_SIZE = 512;
constexpr std::uint64_t GPT_SIG = 0x5452415020494645ul;

void write_u32_le(std::byte* p, std::uint32_t v) noexcept {
  ulib::endian::store_le32(std::span<std::byte, 4>{p, 4}, v);
}
void write_u64_le(std::byte* p, std::uint64_t v) noexcept {
  ulib::endian::store_le64(std::span<std::byte, 8>{p, 8}, v);
}

void build_gpt_image(std::span<std::byte> buf, std::uint64_t total_blocks, std::uint64_t p1_first,
                     std::uint64_t p1_last, std::uint64_t p2_first,
                     std::uint64_t p2_last) noexcept {
  std::memset(buf.data(), 0, buf.size());

  // Protective MBR at LBA 0.
  buf[446 + 4] = std::byte{0xEE};
  write_u32_le(&buf[446 + 8], 1);
  write_u32_le(&buf[446 + 12], static_cast<std::uint32_t>(total_blocks - 1));
  buf[510] = std::byte{0x55};
  buf[511] = std::byte{0xAA};

  // Partition entries starting at LBA 2.
  std::size_t entries_off = 2 * SECTOR_SIZE;
  std::byte* e0 = &buf[entries_off];
  e0[0] = std::byte{0x28};  // Non-zero type GUID.
  write_u64_le(&e0[32], p1_first);
  write_u64_le(&e0[40], p1_last);

  std::byte* e1 = &buf[entries_off + 128];
  e1[0] = std::byte{0xAF};
  write_u64_le(&e1[32], p2_first);
  write_u64_le(&e1[40], p2_last);

  std::uint32_t entries_crc = blk_mgr::crc32_ieee(buf.subspan(entries_off, 128 * 128));

  // GPT header at LBA 1.
  std::byte* hdr = &buf[SECTOR_SIZE];
  write_u64_le(&hdr[0], GPT_SIG);
  write_u32_le(&hdr[8], 0x00010000);
  write_u32_le(&hdr[12], 92);
  write_u64_le(&hdr[24], 1);
  write_u64_le(&hdr[32], total_blocks - 1);
  write_u64_le(&hdr[40], 34);
  write_u64_le(&hdr[48], total_blocks - 34);
  hdr[56] = std::byte{0x01};
  write_u64_le(&hdr[72], 2);
  write_u32_le(&hdr[80], 128);
  write_u32_le(&hdr[84], 128);
  write_u32_le(&hdr[88], entries_crc);

  std::uint32_t hdr_crc = blk_mgr::crc32_ieee(buf.subspan(SECTOR_SIZE, 92));
  write_u32_le(&hdr[16], hdr_crc);
}
}  // namespace

KTEST(BlkPartition, crc32_ieee_and_gpt_mbr_parsing) {
  constexpr char CHECK_INPUT[] = "123456789";
  std::uint32_t check =
      blk_mgr::crc32_ieee(std::as_bytes(std::span{CHECK_INPUT, sizeof(CHECK_INPUT) - 1}));
  KEXPECT_EQ(check, 0xCBF43926u);

  std::array<std::byte, 34 * SECTOR_SIZE> disk{};
  constexpr std::uint64_t TOTAL_BLOCKS = 2048;
  build_gpt_image(disk, TOTAL_BLOCKS, 40, 139, 200, 599);

  auto gpt_parts = blk_mgr::parse_partitions(disk, SECTOR_SIZE, TOTAL_BLOCKS);
  KREQUIRE_EQ(gpt_parts.size(), 2u);
  KEXPECT(gpt_parts[0].is_gpt);
  KEXPECT_EQ(gpt_parts[0].index, 1u);
  KEXPECT_EQ(gpt_parts[0].start_lba, 40u);
  KEXPECT_EQ(gpt_parts[0].block_count, 100u);
  KEXPECT_EQ(gpt_parts[1].index, 2u);
  KEXPECT_EQ(gpt_parts[1].start_lba, 200u);
  KEXPECT_EQ(gpt_parts[1].block_count, 400u);

  // Corrupted GPT entry CRC should not emit bogus GPT partitions or treat 0xEE protective MBR.
  disk[2 * SECTOR_SIZE] = std::byte{0x99};
  auto bad_gpt = blk_mgr::parse_partitions(disk, SECTOR_SIZE, TOTAL_BLOCKS);
  KEXPECT_EQ(bad_gpt.size(), 0u);

  // Valid legacy MBR with two good entries and one out-of-bounds entry.
  std::memset(disk.data(), 0, SECTOR_SIZE);
  disk[446 + 4] = std::byte{0x83};
  write_u32_le(&disk[446 + 8], 64);
  write_u32_le(&disk[446 + 12], 256);

  disk[446 + 16 + 4] = std::byte{0x0C};
  write_u32_le(&disk[446 + 16 + 8], 512);
  write_u32_le(&disk[446 + 16 + 12], 512);

  disk[446 + 32 + 4] = std::byte{0x83};
  write_u32_le(&disk[446 + 32 + 8], 1900);
  write_u32_le(&disk[446 + 32 + 12], 500);

  disk[510] = std::byte{0x55};
  disk[511] = std::byte{0xAA};

  auto mbr_parts = blk_mgr::parse_partitions(disk, SECTOR_SIZE, TOTAL_BLOCKS);
  KREQUIRE_EQ(mbr_parts.size(), 2u);
  KEXPECT(!mbr_parts[0].is_gpt);
  KEXPECT_EQ(mbr_parts[0].start_lba, 64u);
  KEXPECT_EQ(mbr_parts[0].block_count, 256u);
  KEXPECT_EQ(mbr_parts[1].start_lba, 512u);
  KEXPECT_EQ(mbr_parts[1].block_count, 512u);
}

KTEST(BlkDriver, ioring_read_write_discard_and_bounds) {
  auto disk = ramdisk::RamDiskBackend::create("ramtest", SECTOR_SIZE, 128);
  KREQUIRE_OK(disk);

  auto drv_ep = sys::cap::create_endpoint();
  auto bell = sys::cap::create_notification();
  KREQUIRE_OK(drv_ep);
  KREQUIRE_OK(bell);

  blk_server::BlockDriverServer server_obj{*bell};
  auto dev_id = server_obj.add_backend(*disk);
  KREQUIRE_OK(dev_id);

  struct ServerCtx {
    sys::CapId ep;
    sys::CapId bell;
    blk_server::BlockDriverServer* srv;
  } ctx{*drv_ep, *bell, &server_obj};

  auto srv_thread = rt::Thread::spawn(
      "blk-drv-test",
      [](void* raw) noexcept {
        const auto* c = static_cast<const ServerCtx*>(raw);
        rt::rpc::Server rpc_srv{c->ep, c->bell};
        (void)rpc_srv.run(
            [c](const rt::rpc::Request& req) noexcept { return c->srv->handle_rpc(req); },
            [c](std::uint64_t bits) noexcept { c->srv->handle_doorbell(bits); });
      },
      &ctx);
  KREQUIRE_OK(srv_thread);

  auto stop_server = [&]() noexcept {
    if (!drv_ep->is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, *drv_ep);
      (void)sys::cap::remove(sys::NULL_CAP, *drv_ep);
      *drv_ep = sys::NULL_CAP;
    }

    if (!bell->is_null()) {
      (void)sys::cap::revoke(sys::NULL_CAP, *bell);
      (void)sys::cap::remove(sys::NULL_CAP, *bell);
      *bell = sys::NULL_CAP;
    }

    if (srv_thread->joinable()) {
      (void)srv_thread->join();
    }
  };

  auto client_ep = sys::cap::mint(sys::NULL_CAP, *drv_ep, sys::NULL_CAP,
                                  sys::CapRights::ClientCall | sys::CapRights::Grant, 7);
  KREQUIRE_OK(client_ep);
  rt::blk::DriverClient client{*client_ep};

  auto vmo = sys::cap::create_vmo(8192);
  KREQUIRE_OK(vmo);
  auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, 2);
  KREQUIRE_OK(mapped);

  // Oversized RegisterBuffer exceeding VMO bounds must fail instead of mapping short.
  KEXPECT_ERROR(client.register_buffer(*vmo, 16384, true), sys::Error::OutOfBounds);

  auto buf_id = client.register_buffer(*vmo, 8192, true);
  KREQUIRE_OK(buf_id);

  auto session = rt::blk::QueueSession::open(*client_ep, *dev_id);
  KREQUIRE_OK(session);
  KEXPECT(session->is_open());

  // Write 4 sectors at LBA 8 from buffer offset 0, read back into buffer offset 2048.
  auto* bytes = static_cast<std::byte*>(*mapped);
  for (std::size_t i = 0; i < 2048; ++i) {
    bytes[i] = static_cast<std::byte>((i * 13 + 7) & 0xFF);
  }
  std::memset(bytes + 2048, 0, 2048);

  auto wr = session->submit_sync({
      .user_data = 11,
      .lba = 8,
      .count = 4,
      .buf_id = *buf_id,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Write,
  });
  KREQUIRE_OK(wr);
  KEXPECT_EQ(wr->status, sys::Error::Success);
  KEXPECT_EQ(wr->transferred_blocks, 4u);

  auto rd = session->submit_sync({
      .user_data = 12,
      .lba = 8,
      .count = 4,
      .buf_id = *buf_id,
      .buf_offset = 2048,
      .op = rt::blk::IoOp::Read,
  });
  KREQUIRE_OK(rd);
  KEXPECT_EQ(rd->status, sys::Error::Success);
  KEXPECT_EQ(std::memcmp(bytes, bytes + 2048, 2048), 0);

  // Discard zeroes those sectors.
  auto dc = session->submit_sync({
      .user_data = 13,
      .lba = 8,
      .count = 4,
      .op = rt::blk::IoOp::Discard,
  });
  KREQUIRE_OK(dc);
  KEXPECT_EQ(dc->status, sys::Error::Success);

  auto rd2 = session->submit_sync({
      .user_data = 14,
      .lba = 8,
      .count = 4,
      .buf_id = *buf_id,
      .buf_offset = 2048,
      .op = rt::blk::IoOp::Read,
  });
  KREQUIRE_OK(rd2);
  KEXPECT_EQ(rd2->status, sys::Error::Success);
  for (std::size_t i = 0; i < 2048; ++i) {
    KEXPECT_EQ(bytes[2048 + i], std::byte{0});
  }

  // Invalid opcode and out-of-bounds LBA are rejected explicitly.
  auto bad_op = session->submit_sync({
      .user_data = 15,
      .op = static_cast<rt::blk::IoOp>(99),
  });
  KREQUIRE_OK(bad_op);
  KEXPECT_EQ(bad_op->status, sys::Error::InvalidArgument);

  auto oob = session->submit_sync({
      .user_data = 16,
      .lba = 127,
      .count = 2,
      .buf_id = *buf_id,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Read,
  });
  KREQUIRE_OK(oob);
  KEXPECT_EQ(oob->status, sys::Error::OutOfBounds);

  session->close();
  KEXPECT_OK(client.unregister_buffer(*buf_id));
  (void)sys::mem::unmap(*mapped);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);
  (void)sys::cap::remove(sys::NULL_CAP, *client_ep);
  stop_server();
}

KTEST(BlkManager, probes_gpt_disk_creates_slices_and_enforces_bounds) {
  constexpr std::uint64_t TOTAL_BLOCKS = 2048;
  auto disk = ramdisk::RamDiskBackend::create("gptdisk", SECTOR_SIZE, TOTAL_BLOCKS);
  KREQUIRE_OK(disk);

  // Stamp a GPT directly onto the backing disk before registering with BlockManagerService.
  std::array<std::byte, 34 * SECTOR_SIZE> gpt_prefix{};
  build_gpt_image(gpt_prefix, TOTAL_BLOCKS, 40, 139, 200, 599);
  auto prep = disk->execute({
      .op = rt::blk::IoOp::Write,
      .lba = 0,
      .block_count = 34,
      .data = gpt_prefix,
  });
  KREQUIRE_OK(prep);

  auto drv_ep = sys::cap::create_endpoint();
  auto drv_bell = sys::cap::create_notification();
  auto mgr_ep = sys::cap::create_endpoint();
  auto probe_notif = sys::cap::create_notification();
  KREQUIRE_OK(drv_ep);
  KREQUIRE_OK(drv_bell);
  KREQUIRE_OK(mgr_ep);
  KREQUIRE_OK(probe_notif);

  blk_server::BlockDriverServer drv_srv{*drv_bell};
  auto local_id = drv_srv.add_backend(*disk);
  KREQUIRE_OK(local_id);

  blk_mgr::BlockManagerService mgr_srv{*probe_notif};

  struct DrvCtx {
    sys::CapId ep;
    sys::CapId bell;
    blk_server::BlockDriverServer* srv;
  } drv_ctx{*drv_ep, *drv_bell, &drv_srv};

  auto drv_thread = rt::Thread::spawn(
      "mgr-drv-test",
      [](void* raw) noexcept {
        const auto* c = static_cast<const DrvCtx*>(raw);
        rt::rpc::Server rpc_srv{c->ep, c->bell};
        (void)rpc_srv.run(
            [c](const rt::rpc::Request& req) noexcept { return c->srv->handle_rpc(req); },
            [c](std::uint64_t bits) noexcept { c->srv->handle_doorbell(bits); });
      },
      &drv_ctx);
  KREQUIRE_OK(drv_thread);

  struct MgrCtx {
    sys::CapId ep;
    blk_mgr::BlockManagerService* srv;
  } mgr_ctx{*mgr_ep, &mgr_srv};

  auto mgr_thread = rt::Thread::spawn(
      "mgr-rpc-test",
      [](void* raw) noexcept {
        const auto* c = static_cast<const MgrCtx*>(raw);
        rt::rpc::Server rpc_srv{c->ep};
        (void)rpc_srv.run(
            [c](const rt::rpc::Request& req) noexcept { return c->srv->handle(req); });
      },
      &mgr_ctx);
  KREQUIRE_OK(mgr_thread);

  auto drv_mgr_cap = sys::cap::mint(sys::NULL_CAP, *mgr_ep, sys::NULL_CAP,
                                    sys::CapRights::ClientCall | sys::CapRights::Grant, 10);
  auto client_mgr_cap = sys::cap::mint(sys::NULL_CAP, *mgr_ep, sys::NULL_CAP,
                                       sys::CapRights::ClientCall | sys::CapRights::Grant, 20);
  KREQUIRE_OK(drv_mgr_cap);
  KREQUIRE_OK(client_mgr_cap);

  rt::blk::ManagerClient drv_mgr{*drv_mgr_cap};
  std::array ids{*local_id};
  KEXPECT_OK(drv_mgr.register_driver(*drv_ep, ids));

  // Probe the newly registered disk and create partition slices on the driver.
  mgr_srv.probe_pending_disks();

  rt::blk::ManagerClient client_mgr{*client_mgr_cap};
  auto list = client_mgr.list_devices();
  KREQUIRE_OK(list);
  KREQUIRE_EQ(list->total, 3u);
  KEXPECT_EQ(list->entries[0].name_view(), "gptdisk");
  KEXPECT_EQ(list->entries[1].name_view(), "gptdiskp1");
  KEXPECT_EQ(list->entries[1].block_count, 100u);
  KEXPECT_EQ(list->entries[2].name_view(), "gptdiskp2");
  KEXPECT_EQ(list->entries[2].block_count, 400u);

  // Open slice 1 and verify LBA 0 maps to physical LBA 40 and respects 100-block limit.
  auto opened = client_mgr.open_device(list->entries[1].device_id);
  KREQUIRE_OK(opened);
  rt::blk::DriverClient slice_drv{opened->driver_ep};
  auto vmo = sys::cap::create_vmo(4096);
  KREQUIRE_OK(vmo);
  auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, 1);
  KREQUIRE_OK(mapped);
  auto buf_id = slice_drv.register_buffer(*vmo, 4096, true);
  KREQUIRE_OK(buf_id);

  auto session = rt::blk::QueueSession::open(opened->driver_ep, opened->local_device_id);
  KREQUIRE_OK(session);

  std::memset(*mapped, 0x5A, SECTOR_SIZE);
  auto wr = session->submit_sync({
      .user_data = 1,
      .lba = 0,
      .count = 1,
      .buf_id = *buf_id,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Write,
  });
  KREQUIRE_OK(wr);
  KEXPECT_EQ(wr->status, sys::Error::Success);

  std::array<std::byte, SECTOR_SIZE> verify{};
  KREQUIRE_OK(disk->execute({
      .op = rt::blk::IoOp::Read,
      .lba = 40,
      .block_count = 1,
      .data = verify,
  }));
  KEXPECT_EQ(std::memcmp(verify.data(), *mapped, SECTOR_SIZE), 0);

  auto slice_oob = session->submit_sync({
      .user_data = 2,
      .lba = 100,
      .count = 1,
      .buf_id = *buf_id,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Read,
  });
  KREQUIRE_OK(slice_oob);
  KEXPECT_EQ(slice_oob->status, sys::Error::OutOfBounds);

  session->close();
  (void)sys::mem::unmap(*mapped);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);
  (void)sys::cap::remove(sys::NULL_CAP, opened->driver_ep);

  // Release client badge 20 via supervisor manager endpoint and verify cleanup.
  rt::blk::ManagerClient sup_mgr{*mgr_ep};
  KEXPECT_OK(sup_mgr.release_owner(20));

  (void)sys::cap::remove(sys::NULL_CAP, *drv_mgr_cap);
  (void)sys::cap::remove(sys::NULL_CAP, *client_mgr_cap);
  (void)sys::cap::revoke(sys::NULL_CAP, *mgr_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *mgr_ep);
  (void)sys::cap::revoke(sys::NULL_CAP, *drv_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_ep);
  (void)sys::cap::revoke(sys::NULL_CAP, *drv_bell);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_bell);
  (void)sys::cap::remove(sys::NULL_CAP, *probe_notif);
  KEXPECT_OK(mgr_thread->join());
  KEXPECT_OK(drv_thread->join());
}

KTEST(BlkManager, scalability_batches_slices_multiplexed_queues_and_large_gpt) {
  constexpr std::uint64_t TOTAL_BLOCKS = 2048;
  constexpr std::uint32_t GPT_ENTRIES = 256;
  constexpr std::uint32_t GPT_ENTRY_SECTORS = (GPT_ENTRIES * 128) / SECTOR_SIZE;  // 64 sectors
  constexpr std::uint64_t FIRST_USABLE = 2 + GPT_ENTRY_SECTORS;

  auto disk = ramdisk::RamDiskBackend::create("widegpt", SECTOR_SIZE, TOTAL_BLOCKS);
  KREQUIRE_OK(disk);

  // Build a 256-entry GPT image with a partition at entry #200 (past old MAX_GPT_ENTRIES = 128).
  ulib::Vector<std::byte> img{};
  KREQUIRE(img.resize((FIRST_USABLE)*SECTOR_SIZE));
  std::memset(img.data(), 0, img.size());
  img[446 + 4] = std::byte{0xEE};
  write_u32_le(&img[446 + 8], 1);
  write_u32_le(&img[446 + 12], static_cast<std::uint32_t>(TOTAL_BLOCKS - 1));
  img[510] = std::byte{0x55};
  img[511] = std::byte{0xAA};

  std::size_t entries_off = 2 * SECTOR_SIZE;
  std::byte* e199 = &img[entries_off + 199 * 128];
  e199[0] = std::byte{0x42};
  write_u64_le(&e199[32], 128);
  write_u64_le(&e199[40], 255);

  std::uint32_t entries_crc =
      blk_mgr::crc32_ieee(std::span{img.data() + entries_off, GPT_ENTRIES * 128});
  std::byte* hdr = &img[SECTOR_SIZE];
  write_u64_le(&hdr[0], GPT_SIG);
  write_u32_le(&hdr[8], 0x00010000);
  write_u32_le(&hdr[12], 92);
  write_u64_le(&hdr[24], 1);
  write_u64_le(&hdr[32], TOTAL_BLOCKS - 1);
  write_u64_le(&hdr[40], FIRST_USABLE);
  write_u64_le(&hdr[48], TOTAL_BLOCKS - 34);
  hdr[56] = std::byte{0x07};
  write_u64_le(&hdr[72], 2);
  write_u32_le(&hdr[80], GPT_ENTRIES);
  write_u32_le(&hdr[84], 128);
  write_u32_le(&hdr[88], entries_crc);
  write_u32_le(&hdr[16], blk_mgr::crc32_ieee(std::span{hdr, 92}));

  // Direct parser check.
  auto parsed = blk_mgr::parse_partitions(img.view(), SECTOR_SIZE, TOTAL_BLOCKS);
  KREQUIRE_EQ(parsed.size(), 1u);
  KEXPECT_EQ(parsed[0].index, 200u);
  KEXPECT_EQ(parsed[0].start_lba, 128u);
  KEXPECT_EQ(parsed[0].block_count, 128u);

  KREQUIRE_OK(disk->execute({
      .op = rt::blk::IoOp::Write,
      .lba = 0,
      .block_count = static_cast<std::uint32_t>(FIRST_USABLE),
      .data = img.view(),
  }));

  // Marker byte at physical LBA 128 for multiplexed queue I/O verification.
  std::array<std::byte, SECTOR_SIZE> marker{};
  marker[0] = std::byte{0xAB};
  KREQUIRE_OK(disk->execute({
      .op = rt::blk::IoOp::Write,
      .lba = 128,
      .block_count = 1,
      .data = marker,
  }));

  auto drv_ep = sys::cap::create_endpoint();
  auto drv_bell = sys::cap::create_notification();
  auto mgr_ep = sys::cap::create_endpoint();
  auto probe_notif = sys::cap::create_notification();
  KREQUIRE_OK(drv_ep);
  KREQUIRE_OK(drv_bell);
  KREQUIRE_OK(mgr_ep);
  KREQUIRE_OK(probe_notif);

  blk_server::BlockDriverServer drv_srv{*drv_bell};
  ulib::Vector<std::uint32_t> local_ids{};
  KREQUIRE(local_ids.reserve(70));
  auto primary_id = drv_srv.add_backend(*disk);
  KREQUIRE_OK(primary_id);
  KREQUIRE(local_ids.push_back(*primary_id));
  for (std::size_t i = 1; i < 70; ++i) {
    auto id = drv_srv.add_backend(*disk);
    KREQUIRE_OK(id);
    KREQUIRE(local_ids.push_back(*id));
  }

  blk_mgr::BlockManagerService mgr_srv{*probe_notif};
  struct DrvCtx {
    sys::CapId ep;
    sys::CapId bell;
    blk_server::BlockDriverServer* srv;
  } drv_ctx{*drv_ep, *drv_bell, &drv_srv};

  struct MgrCtx {
    sys::CapId ep;
    blk_mgr::BlockManagerService* srv;
  } mgr_ctx{*mgr_ep, &mgr_srv};

  auto drv_thread = rt::Thread::spawn(
      "blk-scale-drv",
      [](void* raw) noexcept {
        auto* ctx = static_cast<DrvCtx*>(raw);
        rt::rpc::Server srv{ctx->ep, ctx->bell};
        (void)srv.run(
            [ctx](const rt::rpc::Request& req) noexcept { return ctx->srv->handle_rpc(req); },
            [ctx](std::uint64_t bits) noexcept { ctx->srv->handle_doorbell(bits); });
      },
      &drv_ctx);
  auto mgr_thread = rt::Thread::spawn(
      "blk-scale-mgr",
      [](void* raw) noexcept {
        auto* ctx = static_cast<MgrCtx*>(raw);
        rt::rpc::Server srv{ctx->ep};
        (void)srv.run(
            [ctx](const rt::rpc::Request& req) noexcept { return ctx->srv->handle(req); });
      },
      &mgr_ctx);
  KREQUIRE_OK(drv_thread);
  KREQUIRE_OK(mgr_thread);

  rt::blk::DriverClient sup_drv{*drv_ep};
  // >128 slices total (past old MAX_DEVICES = 128).
  for (std::uint32_t i = 0; i < 70; ++i) {
    rt::blk::CreateSliceReq sreq{
        .parent_id = *primary_id,
        .start_lba = 0,
        .block_count = 16,
        .partition_index = i + 1,
    };
    auto sid = sup_drv.create_slice(sreq);
    KREQUIRE_OK(sid);
  }

  // Register >64 devices in a single driver (exercises AddDriverDevices chunking).
  auto drv_mgr_cap = sys::cap::mint(sys::NULL_CAP, *mgr_ep, sys::NULL_CAP,
                                    sys::CapRights::ClientCall | sys::CapRights::Grant, 77);
  KREQUIRE_OK(drv_mgr_cap);
  rt::blk::ManagerClient drv_mgr{*drv_mgr_cap};
  KREQUIRE_OK(drv_mgr.register_driver(*drv_ep, local_ids.view()));

  mgr_srv.probe_pending_disks();
  auto first_info = drv_mgr.list_devices(0);
  KREQUIRE_OK(first_info);
  // 70 whole disks + 70 wide-GPT partitions (each backend sees entry #200).
  KEXPECT_EQ(first_info->total, 140u);

  // Open >64 concurrent QueueSessions (past old MAX_QUEUES = 64, exercises doorbell multiplexing).
  auto vmo = sys::cap::create_vmo(4096);
  KREQUIRE_OK(vmo);
  auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, 1);
  KREQUIRE_OK(mapped);
  auto buf_id = sup_drv.register_buffer(*vmo, 4096, true);
  KREQUIRE_OK(buf_id);

  ulib::Vector<rt::blk::QueueSession> queues{};
  KREQUIRE(queues.reserve(70));
  for (std::size_t i = 0; i < 70; ++i) {
    auto qs = rt::blk::QueueSession::open(*drv_ep, *primary_id);
    KREQUIRE_OK(qs);
    KREQUIRE(queues.push_back(std::move(*qs)));
  }

  // Verify I/O on queue 0 and multiplexed queues 64..69.
  for (std::size_t qi : std::array<std::size_t, 3>{0, 64, 69}) {
    std::memset(*mapped, 0, SECTOR_SIZE);
    auto cqe = queues[qi].submit_sync({
        .user_data = qi + 1,
        .lba = 128,
        .count = 1,
        .buf_id = *buf_id,
        .buf_offset = 0,
        .op = rt::blk::IoOp::Read,
    });
    KREQUIRE_OK(cqe);
    KEXPECT_EQ(cqe->status, sys::Error::Success);
    KEXPECT_EQ(static_cast<const std::byte*>(*mapped)[0], std::byte{0xAB});
  }

  queues.clear();
  (void)sup_drv.unregister_buffer(*buf_id);
  (void)sys::mem::unmap(*mapped);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_mgr_cap);
  (void)sys::cap::revoke(sys::NULL_CAP, *mgr_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *mgr_ep);
  (void)sys::cap::revoke(sys::NULL_CAP, *drv_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_ep);
  (void)sys::cap::revoke(sys::NULL_CAP, *drv_bell);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_bell);
  (void)sys::cap::remove(sys::NULL_CAP, *probe_notif);
  KEXPECT_OK(mgr_thread->join());
  KEXPECT_OK(drv_thread->join());
}

KTEST(Blk, hotplug_watch_unwatch_and_remove_devices) {
  auto drv_ep = sys::cap::create_endpoint();
  auto drv_bell = sys::cap::create_notification();
  auto mgr_ep = sys::cap::create_endpoint();
  auto probe_notif = sys::cap::create_notification();
  auto watch_notif = sys::cap::create_notification();
  KREQUIRE_OK(drv_ep);
  KREQUIRE_OK(drv_bell);
  KREQUIRE_OK(mgr_ep);
  KREQUIRE_OK(probe_notif);
  KREQUIRE_OK(watch_notif);

  auto disk1 = ramdisk::RamDiskBackend::create("hp1", SECTOR_SIZE, 128);
  auto disk2 = ramdisk::RamDiskBackend::create("hp2", SECTOR_SIZE, 128);
  KREQUIRE_OK(disk1);
  KREQUIRE_OK(disk2);

  blk_server::BlockDriverServer drv_srv{*drv_bell};
  auto id1 = drv_srv.add_backend(*disk1);
  auto id2 = drv_srv.add_backend(*disk2);
  KREQUIRE_OK(id1);
  KREQUIRE_OK(id2);

  blk_mgr::BlockManagerService mgr_srv{*probe_notif};
  struct DrvCtx {
    sys::CapId ep;
    sys::CapId bell;
    blk_server::BlockDriverServer* srv;
  } drv_ctx{*drv_ep, *drv_bell, &drv_srv};
  struct MgrCtx {
    sys::CapId ep;
    blk_mgr::BlockManagerService* srv;
  } mgr_ctx{*mgr_ep, &mgr_srv};

  auto drv_th = rt::Thread::spawn(
      "blk-hp-drv",
      [](void* raw) noexcept {
        auto* ctx = static_cast<DrvCtx*>(raw);
        rt::rpc::Server srv{ctx->ep, ctx->bell};
        (void)srv.run(
            [ctx](const rt::rpc::Request& req) noexcept { return ctx->srv->handle_rpc(req); },
            [ctx](std::uint64_t bits) noexcept { ctx->srv->handle_doorbell(bits); });
      },
      &drv_ctx);
  auto mgr_th = rt::Thread::spawn(
      "blk-hp-mgr",
      [](void* raw) noexcept {
        auto* ctx = static_cast<MgrCtx*>(raw);
        rt::rpc::Server srv{ctx->ep};
        (void)srv.run(
            [ctx](const rt::rpc::Request& req) noexcept { return ctx->srv->handle(req); });
      },
      &mgr_ctx);
  KREQUIRE_OK(drv_th);
  KREQUIRE_OK(mgr_th);

  rt::blk::ManagerClient client{*mgr_ep};
  auto wid = client.watch_devices(*watch_notif);
  KREQUIRE_OK(wid);

  auto drv_mgr_cap = sys::cap::mint(sys::NULL_CAP, *mgr_ep, sys::NULL_CAP,
                                    sys::CapRights::ClientCall | sys::CapRights::Grant, 91);
  KREQUIRE_OK(drv_mgr_cap);
  rt::blk::ManagerClient drv_mgr{*drv_mgr_cap};

  std::array<std::uint32_t, 1> first{*id1};
  auto driver_id = drv_mgr.register_driver(*drv_ep, first);
  KREQUIRE_OK(driver_id);
  mgr_srv.probe_pending_disks();
  KEXPECT_OK(sys::ipc::wait(*watch_notif, 500'000'000ull));
  KEXPECT_EQ(client.list_devices(0)->total, 1u);

  // Hot-add disk2 and expect watcher notification.
  std::array<std::uint32_t, 1> second{*id2};
  KREQUIRE_OK(drv_mgr.add_driver_devices(*driver_id, second));
  mgr_srv.probe_pending_disks();
  KEXPECT_OK(sys::ipc::wait(*watch_notif, 500'000'000ull));
  KEXPECT_EQ(client.list_devices(0)->total, 2u);

  // Remove disk2 and expect watcher notification.
  KREQUIRE_OK(drv_mgr.remove_driver_devices(*driver_id, second));
  KEXPECT_OK(sys::ipc::wait(*watch_notif, 500'000'000ull));
  KEXPECT_EQ(client.list_devices(0)->total, 1u);

  // Unwatch stops further notifications.
  KREQUIRE_OK(client.unwatch_devices(*wid));
  KREQUIRE_OK(drv_mgr.remove_driver_devices(*driver_id, first));
  KEXPECT_EQ(client.list_devices(0)->total, 0u);

  (void)sys::cap::remove(sys::NULL_CAP, *drv_mgr_cap);
  (void)sys::cap::revoke(sys::NULL_CAP, *mgr_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *mgr_ep);
  (void)sys::cap::revoke(sys::NULL_CAP, *drv_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_ep);
  (void)sys::cap::revoke(sys::NULL_CAP, *drv_bell);
  (void)sys::cap::remove(sys::NULL_CAP, *drv_bell);
  (void)sys::cap::remove(sys::NULL_CAP, *probe_notif);
  (void)sys::cap::remove(sys::NULL_CAP, *watch_notif);
  KEXPECT_OK(mgr_th->join());
  KEXPECT_OK(drv_th->join());
}
}  // namespace user::testing
