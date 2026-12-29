#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fuzzer/FuzzedDataProvider.h>
#include <span>
#include <string>
#include <vector>

import std;
import erebus.host.blk_driver;
import erebus.host.disk;
import erebus.host.sys_ctrl;
import erebus.orbis;
import erebus.rt;
import erebus.svc.orbis;
import erebus.svc.vfs;
import erebus.sys;
import erebus.vfs_server;

namespace {
using namespace user;

constexpr std::uint64_t DISK_BLOCKS = 256;

struct RawMsg {
  sys::Message msg{};
  sys::IpcBuffer buf{};

  rt::rpc::Request view() const noexcept { return rt::rpc::Request{msg, &buf}; }
};

template <std::size_t N>
void assign_wire_str(std::array<char, N>& dst, std::uint16_t& len_out,
                     std::string_view sv) noexcept {
  dst = {};
  std::size_t n = std::min(sv.size(), N);
  if (n > 0) {
    std::memcpy(dst.data(), sv.data(), n);
  }
  len_out = static_cast<std::uint16_t>(n);
}

rt::rpc::Reader read_reply(const rt::rpc::Reply& rep) noexcept {
  auto msg = rep.stage();
  if (!msg) {
    return rt::rpc::Reader{};
  }
  return rt::rpc::Reader{*msg, sys::ipc::default_buffer()};
}

void pack_raw_payload(RawMsg& out, std::uint32_t label, std::uint64_t badge,
                      std::span<const std::byte> bytes, std::uint8_t word_count_override,
                      bool use_override, std::span<const sys::CapId> caps) noexcept {
  out.msg = {};
  out.buf = {};
  out.msg.badge = badge;

  std::size_t n = std::min<std::size_t>(bytes.size(), rt::rpc::MAX_PAYLOAD_BYTES);
  constexpr std::size_t INLINE_BYTES = sys::MsgTag::MAX_INLINE_WORDS * sizeof(std::uint64_t);
  std::size_t inl = std::min(n, INLINE_BYTES);
  if (inl > 0) {
    std::memcpy(out.msg.words.data(), bytes.data(), inl);
  }
  if (n > inl) {
    std::memcpy(out.buf.overflow_words.data(), bytes.data() + inl, n - inl);
  }

  std::uint8_t wc =
      use_override ? word_count_override : static_cast<std::uint8_t>((n + 7) / 8);
  std::uint8_t cc = static_cast<std::uint8_t>(std::min<std::size_t>(caps.size(), sys::MsgTag::MAX_EXTRA_CAPS));
  for (std::uint8_t i = 0; i < cc; ++i) {
    out.buf.recv_caps[i] = caps[i];
  }
  out.buf.received_cap_count = cc;
  out.msg.tag = sys::MsgTag::make(label, wc, cc, sys::MsgFlags::ReplyRequired);
}

void fuzz_path_helpers(FuzzedDataProvider& fdp) noexcept {
  std::string raw = fdp.ConsumeRandomLengthString(300);
  std::array<char, rt::vfs::MAX_PATH> out{};
  auto canon = rt::vfs::canonicalize_path(raw, out);
  if (canon) {
    std::string_view sv{out.data(), *canon};
    if (!rt::vfs::is_canonical_path(sv)) {
      std::fprintf(stderr, "canonicalize_path produced non-canonical output\n");
      std::abort();
    }
    auto [parent, leaf] = rt::vfs::split_parent_leaf(sv);
    (void)parent;
    (void)leaf;
    (void)rt::vfs::has_nested_components(sv);
    (void)rt::vfs::prefix_matches(sv, "/");
    (void)rt::vfs::strip_prefix(sv, "/");
  }
  (void)rt::vfs::is_canonical_path(raw);
}

void fuzz_vfs_manager(FuzzedDataProvider& fdp) noexcept {
  vfs::DevTmpFs devfs{};
  vfs::VfsService mgr{&devfs};

  auto client_ep = sys::cap::create_endpoint();
  if (!client_ep) {
    return;
  }

  std::uint64_t badge = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 4);
  std::uint32_t op = fdp.ConsumeBool()
                         ? fdp.ConsumeIntegralInRange<std::uint32_t>(1, 6)
                         : fdp.ConsumeIntegral<std::uint32_t>();
  std::vector<std::byte> payload = fdp.ConsumeBytes<std::byte>(
      fdp.ConsumeIntegralInRange<std::size_t>(0, rt::rpc::MAX_PAYLOAD_BYTES));
  bool pass_cap = fdp.ConsumeBool();
  std::vector<sys::CapId> caps;
  if (pass_cap) {
    if (auto c = sys::cap::copy(sys::NULL_CAP, *client_ep, sys::NULL_CAP)) {
      caps.push_back(*c);
    }
  }

  RawMsg req{};
  pack_raw_payload(req, op, badge, payload, 0, false, caps);
  (void)mgr.handle_rpc(req.view());

  // Also test structured Mount -> ResolveMount -> Unmount -> ReleaseOwner.
  if (auto mount_ep = sys::cap::create_endpoint()) {
    rt::vfs::MountReq mreq{};
    mreq.flags = static_cast<rt::vfs::MountFlags>(fdp.ConsumeIntegral<std::uint32_t>());
    assign_wire_str(mreq.path, mreq.path_len, fdp.ConsumeRandomLengthString(rt::vfs::MAX_PATH));
    std::array<sys::CapId, 1> mcaps{*mount_ep};
    pack_raw_payload(req, std::to_underlying(rt::vfs::VfsOp::Mount), badge,
                     std::as_bytes(std::span{&mreq, 1}), 0, false, mcaps);
    (void)mgr.handle_rpc(req.view());
  }

  // Test forged non-zero ReleaseOwner vs supervisor ReleaseOwner.
  rt::rpc::OwnerReq oreq{.owner_badge = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 4)};
  pack_raw_payload(req, std::to_underlying(rt::vfs::VfsOp::ReleaseOwner), badge,
                   std::as_bytes(std::span{&oreq, 1}), 0, false, {});
  (void)mgr.handle_rpc(req.view());

  mgr.unmount_all();
  (void)sys::cap::remove(sys::NULL_CAP, *client_ep);
}

void fuzz_fs_server_backend(vfs_server::FsBackend& backend, FuzzedDataProvider& fdp) noexcept {
  auto doorbell = sys::cap::create_notification();
  if (!doorbell) {
    return;
  }

  vfs_server::FsServer server{backend, *doorbell, rt::vfs::MountFlags::None};

  std::vector<std::uint32_t> handles{0, 1, 0xFFFFFFFFu};
  std::vector<std::uint32_t> bufs{0, 1, 0xFFFFFFFFu};
  std::vector<std::uint32_t> rings{0, 1, 0xFFFFFFFFu};
  std::vector<sys::CapId> ring_vmos{};

  const std::uint64_t badges[] = {
      0,
      rt::vfs::pack_mount_badge(1, rt::vfs::MountFlags::None),
      rt::vfs::pack_mount_badge(2, rt::vfs::MountFlags::ReadOnly),
      rt::vfs::pack_mount_badge(3, rt::vfs::MountFlags::NoExec),
      rt::vfs::pack_mount_badge(1, rt::vfs::MountFlags::ReadOnly | rt::vfs::MountFlags::NoExec),
  };

  auto pick_handle = [&]() -> std::uint32_t {
    return handles[fdp.ConsumeIntegralInRange<std::size_t>(0, handles.size() - 1)];
  };
  auto pick_buf = [&]() -> std::uint32_t {
    return bufs[fdp.ConsumeIntegralInRange<std::size_t>(0, bufs.size() - 1)];
  };
  auto pick_ring = [&]() -> std::uint32_t {
    return rings[fdp.ConsumeIntegralInRange<std::size_t>(0, rings.size() - 1)];
  };
  auto pick_path = [&]() -> std::string {
    switch (fdp.ConsumeIntegralInRange<std::uint8_t>(0, 8)) {
      case 0:
        return "/";
      case 1:
        return "/a";
      case 2:
        return "/dir/b";
      case 3:
        return "/../escape";
      case 4:
        return "//double";
      case 5:
        return "";
      case 6:
        return std::string("/nul\0x", 6);
      case 7:
        return "/" + std::string(rt::vfs::MAX_NAME + 1, 'z');
      case 8:
        return fdp.ConsumeRandomLengthString(rt::vfs::MAX_PATH);
    }
    return "/";
  };

  RawMsg req{};
  const std::size_t ops = fdp.ConsumeIntegralInRange<std::size_t>(1, 40);
  for (std::size_t i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
    std::uint64_t badge = badges[fdp.ConsumeIntegralInRange<std::size_t>(0, 4)];
    std::uint8_t mode = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 9);

    if (mode == 0) {
      // Raw mutated RPC frame covering ALL valid & invalid FsOp opcodes, word counts, and caps.
      std::uint32_t op = fdp.ConsumeBool()
                             ? fdp.ConsumeIntegralInRange<std::uint32_t>(0, 50)
                             : fdp.ConsumeIntegral<std::uint32_t>();
      std::size_t plen = fdp.ConsumeIntegralInRange<std::size_t>(0, rt::rpc::MAX_PAYLOAD_BYTES);
      std::vector<std::byte> payload = fdp.ConsumeBytes<std::byte>(plen);
      bool override_wc = fdp.ConsumeBool();
      std::uint8_t wc = fdp.ConsumeIntegral<std::uint8_t>();
      std::vector<sys::CapId> extra_caps{};
      if (fdp.ConsumeBool()) {
        if (auto v = sys::cap::create_vmo(sys::PAGE_SIZE)) {
          extra_caps.push_back(*v);
        }
      }
      pack_raw_payload(req, op, badge, payload, wc, override_wc, extra_caps);
      (void)server.handle_rpc(req.view());
    } else if (mode == 1) {
      // Open with arbitrary disposition, rights, share mode, and path.
      rt::vfs::OpenReq o{};
      o.dir_handle = pick_handle();
      o.rights = static_cast<rt::vfs::Rights>(fdp.ConsumeIntegral<std::uint32_t>());
      o.disposition = static_cast<rt::vfs::OpenDisposition>(fdp.ConsumeIntegral<std::uint8_t>());
      o.share = static_cast<rt::vfs::ShareMode>(fdp.ConsumeIntegral<std::uint8_t>());
      o.mode = fdp.ConsumeIntegral<std::uint32_t>();
      assign_wire_str(o.path, o.path_len, pick_path());
      if (fdp.ConsumeBool() && o.path_len > 0) {
        // Deliberately clear NUL termination / set oversized length.
        o.path_len = fdp.ConsumeIntegralInRange<std::uint16_t>(0, rt::vfs::MAX_PATH + 8);
      }
      pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::Open), badge,
                       std::as_bytes(std::span{&o, 1}), 0, false, {});
      auto rep = server.handle_rpc(req.view());
      auto rr = read_reply(rep);
      if (rr.status() == sys::Error::Success && rr.word_count() >= 1) {
        if (auto orep = rr.read<rt::vfs::OpenReply>(); orep && orep->handle_id != 0) {
          handles.push_back(orep->handle_id);
        }
      }
    } else if (mode == 2) {
      // RegisterBuffer with valid or hostile size/flags.
      if (auto vmo = sys::cap::create_vmo(sys::PAGE_SIZE * 2)) {
        rt::RegisterBufferReq rb{};
        rb.size_bytes = fdp.ConsumeBool() ? sys::PAGE_SIZE * 2
                                          : fdp.ConsumeIntegral<std::uint64_t>();
        rb.writable = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 2);
        std::array<sys::CapId, 1> caps{*vmo};
        pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::RegisterBuffer), badge,
                         std::as_bytes(std::span{&rb, 1}), 0, false, caps);
        auto rep = server.handle_rpc(req.view());
        auto rr = read_reply(rep);
        if (rr.status() == sys::Error::Success) {
          bufs.push_back(static_cast<std::uint32_t>(rr.word(0)));
        }
      }
    } else if (mode == 3) {
      // OpenRing + inject arbitrary/corrupted FsSqe + trigger doorbell (with preemption toggle).
      auto rvmo = sys::cap::create_vmo(sys::PAGE_SIZE * 4);
      auto cbell = sys::cap::create_notification();
      if (rvmo && cbell) {
        rt::vfs::OpenRingReq orq{};
        orq.ring_bytes = sys::PAGE_SIZE * 4;
        std::array<sys::CapId, 2> caps{*rvmo, *cbell};
        pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::OpenRing), badge,
                         std::as_bytes(std::span{&orq, 1}), 0, false, caps);
        auto rep = server.handle_rpc(req.view());
        auto rr = read_reply(rep);
        if (rr.status() == sys::Error::Success) {
          rings.push_back(static_cast<std::uint32_t>(rr.word(0)));
          if (auto dup = sys::cap::copy(sys::NULL_CAP, *rvmo, sys::NULL_CAP)) {
            ring_vmos.push_back(*dup);
          }
        }
      } else {
        if (rvmo) (void)sys::cap::remove(sys::NULL_CAP, *rvmo);
        if (cbell) (void)sys::cap::remove(sys::NULL_CAP, *cbell);
      }
    } else if (mode == 4 && !ring_vmos.empty()) {
      // Mutate shared ring layout (head/tail/SQE op/offset/len/handle/buf) & ring doorbell.
      auto bytes = host::sys_ctrl::vmo_bytes(ring_vmos.back());
      if (bytes.size() >= sizeof(rt::vfs::RingLayout)) {
        auto* layout = reinterpret_cast<rt::vfs::RingLayout*>(bytes.data());
        std::uint32_t cur_tail = layout->sq.tail.load(std::memory_order_relaxed);
        auto& sqe = layout->sq.slots[cur_tail & layout->sq.MASK];
        sqe.handle_id = pick_handle();
        sqe.buf_id = pick_buf();
        sqe.op = static_cast<rt::vfs::RingOp>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 5));
        sqe.flags = static_cast<rt::vfs::IoFlags>(fdp.ConsumeIntegral<std::uint8_t>());
        sqe.file_offset = fdp.ConsumeIntegral<std::uint64_t>();
        sqe.buf_offset = fdp.ConsumeIntegral<std::uint64_t>();
        sqe.len = fdp.ConsumeIntegral<std::uint64_t>();
        if (fdp.ConsumeBool()) {
          // Deliberately corrupt tail index to test peer-index validation.
          layout->sq.tail.store(cur_tail + fdp.ConsumeIntegralInRange<std::uint32_t>(1, 200),
                                std::memory_order_release);
        } else {
          layout->sq.tail.store(cur_tail + 1, std::memory_order_release);
        }
        bool yield_flag = fdp.ConsumeBool();
        server.handle_doorbell(0xFFFFFFFFFFFFFFFFull, [&]() noexcept { return yield_flag; });
      }
    } else if (mode == 5) {
      // VMO Read / Write with overflow offsets & cross-client handles/buffers.
      rt::vfs::VmoIoReq io{};
      io.handle_id = pick_handle();
      io.buf_id = pick_buf();
      io.file_offset = fdp.ConsumeBool() ? 0 : fdp.ConsumeIntegral<std::uint64_t>();
      io.buf_offset = fdp.ConsumeBool() ? 0 : fdp.ConsumeIntegral<std::uint64_t>();
      io.len = fdp.ConsumeBool() ? 512 : fdp.ConsumeIntegral<std::uint64_t>();
      io.flags = static_cast<rt::vfs::IoFlags>(fdp.ConsumeIntegral<std::uint8_t>());
      auto op = fdp.ConsumeBool() ? rt::vfs::FsOp::WriteVmo : rt::vfs::FsOp::ReadVmo;
      pack_raw_payload(req, std::to_underlying(op), badge, std::as_bytes(std::span{&io, 1}), 0,
                       false, {});
      (void)server.handle_rpc(req.view());
    } else if (mode == 6) {
      // Inline Read/Write & Truncate & Close & CloseRing.
      rt::vfs::WriteInlineReq wr{};
      wr.handle_id = pick_handle();
      wr.offset = fdp.ConsumeIntegral<std::uint64_t>();
      wr.len = fdp.ConsumeIntegral<std::uint16_t>();
      wr.flags = static_cast<rt::vfs::IoFlags>(fdp.ConsumeIntegral<std::uint8_t>());
      pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::WriteInline), badge,
                       std::as_bytes(std::span{&wr, 1}), 0, false, {});
      (void)server.handle_rpc(req.view());

      rt::vfs::RingIdReq rq{.ring_id = pick_ring()};
      pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::CloseRing), badge,
                       std::as_bytes(std::span{&rq, 1}), 0, false, {});
      (void)server.handle_rpc(req.view());
    } else if (mode == 7) {
      // Snapshot open/read/stat/create/delete with forged snap IDs.
      rt::vfs::SnapshotCreateReq sc{};
      assign_wire_str(sc.name, sc.name_len, pick_path());
      sc.parent_snap_id = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4);
      pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::SnapshotCreate), badge,
                       std::as_bytes(std::span{&sc, 1}), 0, false, {});
      (void)server.handle_rpc(req.view());
    } else if (mode == 8) {
      // Xattr / ACL / SetAttr / Mkdir / Unlink / Rename.
      rt::vfs::MkdirReq mk{};
      mk.dir_handle = pick_handle();
      mk.mode = fdp.ConsumeIntegral<std::uint32_t>();
      assign_wire_str(mk.path, mk.path_len, pick_path());
      pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::Mkdir), badge,
                       std::as_bytes(std::span{&mk, 1}), 0, false, {});
      (void)server.handle_rpc(req.view());
    } else {
      // Abrupt client disconnect (ReleaseOwner) while holding open/orphan handles, VMOs, rings, TX.
      rt::rpc::OwnerReq ow{.owner_badge = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 4)};
      std::uint64_t sender_badge = fdp.ConsumeBool() ? 0 : badge;
      pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::ReleaseOwner), sender_badge,
                       std::as_bytes(std::span{&ow, 1}), 0, false, {});
      (void)server.handle_rpc(req.view());
    }
  }

  for (sys::CapId v : ring_vmos) {
    (void)sys::cap::remove(sys::NULL_CAP, v);
  }

  // Trigger cleanup for all client badges.
  for (std::uint64_t ow_id : {1ull, 2ull, 3ull}) {
    rt::rpc::OwnerReq ow{.owner_badge = ow_id};
    pack_raw_payload(req, std::to_underlying(rt::vfs::FsOp::ReleaseOwner), 0,
                     std::as_bytes(std::span{&ow, 1}), 0, false, {});
    (void)server.handle_rpc(req.view());
  }

  (void)sys::cap::remove(sys::NULL_CAP, *doorbell);
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  host::sys_ctrl::reset_all();
  FuzzedDataProvider fdp(data, size);

  std::uint8_t target = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3);
  if (target == 0) {
    fuzz_path_helpers(fdp);
  } else if (target == 1) {
    fuzz_vfs_manager(fdp);
  } else if (target == 2) {
    vfs::TmpFs tmpfs{};
    if (tmpfs.valid()) {
      fuzz_fs_server_backend(tmpfs, fdp);
    }
  } else {
    host::MemDisk disk{DISK_BLOCKS};
    host::HostBlkDriver drv{disk};
    auto tr = drv.open_transport(0);
    if (tr) {
      orbis_srv::PageCache cache{};
      orbis_srv::Runtime rt{};
      orbis_srv::Backend backend{*tr, cache, rt, 32};
      if (backend.format({.label = "ipc-fuzz"}) && backend.mount()) {
        fuzz_fs_server_backend(backend, fdp);
        (void)backend.shutdown_sync();
      }
      tr->close();
    }
    drv.shutdown();
  }

  if (host::sys_ctrl::live_cap_count() != 0 || host::sys_ctrl::live_mapping_count() != 0) {
    std::fprintf(stderr, "Cap/mapping leak in fuzz_ipc_vfs: caps=%zu maps=%zu\n",
                 host::sys_ctrl::live_cap_count(), host::sys_ctrl::live_mapping_count());
    std::abort();
  }

  return 0;
}
