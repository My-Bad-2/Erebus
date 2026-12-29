#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fuzzer/FuzzedDataProvider.h>
#include <span>
#include <vector>

import std;
import erebus.host.blk_driver;
import erebus.host.disk;
import erebus.host.sys_ctrl;
import erebus.orbis;
import erebus.rt;
import erebus.svc.orbis;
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

sys::Error reply_status(const rt::rpc::Reply& rep) noexcept {
  auto msg = rep.stage();
  return msg ? msg->tag.error() : msg.error();
}

void pack_raw(RawMsg& out, std::uint32_t label, std::uint64_t badge,
              std::span<const std::byte> bytes, std::uint8_t wc_override, bool use_override,
              std::span<const sys::CapId> caps = {}) noexcept {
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

  std::uint8_t wc = use_override ? wc_override : static_cast<std::uint8_t>((n + 7) / 8);
  std::uint8_t cc =
      static_cast<std::uint8_t>(std::min<std::size_t>(caps.size(), sys::MsgTag::MAX_EXTRA_CAPS));
  for (std::uint8_t i = 0; i < cc; ++i) {
    out.buf.recv_caps[i] = caps[i];
  }
  out.buf.received_cap_count = cc;
  out.msg.tag = sys::MsgTag::make(label, wc, cc, sys::MsgFlags::ReplyRequired);
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  host::sys_ctrl::reset_all();
  FuzzedDataProvider fdp(data, size);

  host::MemDisk disk{DISK_BLOCKS};
  host::HostBlkDriver drv{disk};
  {
    auto tr = drv.open_transport(0);
    if (!tr) {
      return 0;
    }

    auto doorbell = sys::cap::create_notification();
    if (!doorbell) {
      drv.shutdown();
      return 0;
    }

    const bool encrypted = fdp.ConsumeBool();
    orbis::VolumeKey kek{};
    for (std::size_t i = 0; i < kek.size(); ++i) {
      kek[i] = static_cast<std::byte>(0x55 + i);
    }

    {
      orbis_srv::PageCache cache{};
      orbis_srv::Runtime rt{};
      orbis_srv::Backend backend{*tr, cache, rt, 32};
      orbis::FormatOptions fopts{
          .label = "admin-fuzz",
          .enc_algo = encrypted ? orbis::EncAlgo::XChaCha20Poly1305 : orbis::EncAlgo::None,
          .compression = encrypted ? orbis::CompressionCodec::None : orbis::CompressionCodec::Lz4,
          .kek = encrypted ? std::optional<orbis::VolumeKey>{kek} : std::nullopt,
      };
      if (!backend.format(fopts) || !backend.mount()) {
        (void)sys::cap::remove(sys::NULL_CAP, *doorbell);
        drv.shutdown();
        return 0;
      }

      vfs_server::FsServer fs_server{backend, *doorbell, rt::vfs::MountFlags::None};
      orbis_srv::MaintenanceConfig mcfg{};
      mcfg.gc_interval_ticks = 1;
      mcfg.dedup_interval_ticks = 2;
      mcfg.scrub_interval_ticks = 2;
      mcfg.tier_migrate_interval_ticks = 3;
      mcfg.checkpoint_interval_ticks = 1;
      orbis_srv::OrbisDispatcher disp{fs_server, backend, cache, rt, mcfg};

      // Seed one file and one snapshot so admin ops have real targets.
      if (auto f = backend.volume().create_file(orbis::ROOT_INODE_ID, "f")) {
        std::array<std::byte, 256> b{};
        b.fill(std::byte{0x44});
        (void)backend.volume().write(*f, 0, b);
        (void)backend.volume().sync();
      }

      RawMsg req{};
      const std::size_t ops = fdp.ConsumeIntegralInRange<std::size_t>(1, 32);
      for (std::size_t i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
        std::uint8_t lane = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 4);

        if (lane == 0 || lane == 1) {
          std::uint32_t op = fdp.ConsumeBool()
                                 ? fdp.ConsumeIntegralInRange<std::uint32_t>(0, 55)
                                 : fdp.ConsumeIntegral<std::uint32_t>();
          std::size_t plen = fdp.ConsumeIntegralInRange<std::size_t>(0, rt::rpc::MAX_PAYLOAD_BYTES);
          std::vector<std::byte> payload = fdp.ConsumeBytes<std::byte>(plen);
          bool override_wc = fdp.ConsumeBool();
          std::uint8_t wc = fdp.ConsumeIntegral<std::uint8_t>();

          if (op == std::to_underlying(orbis_srv::AdminOp::AttachDevice)) {
            std::vector<sys::CapId> caps{};
            if (fdp.ConsumeBool()) {
              if (auto c = sys::cap::create_endpoint()) {
                caps.push_back(*c);
              }
            }
            pack_raw(req, op, 0, payload, wc, override_wc, caps);
            (void)disp.handle_admin_rpc(req.view());
          } else if (op == std::to_underlying(orbis_srv::AdminOp::OpenSnapshotMount)) {
            orbis_srv::SnapshotMountReq sm{.snap_id = fdp.ConsumeBool() ? 0u : 9999u};
            pack_raw(req, op, 0, std::as_bytes(std::span{&sm, 1}), 0, false);
            (void)disp.handle_admin_rpc(req.view());
          } else {
            pack_raw(req, op, 0, payload, wc, override_wc);
            (void)disp.handle_admin_rpc(req.view());
          }
        } else if (lane == 2) {
          std::uint32_t op = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 50);
          std::uint64_t badge = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 2);

          if (op == std::to_underlying(rt::vfs::FsOp::Open)) {
            rt::vfs::OpenReq o{};
            o.disposition = static_cast<rt::vfs::OpenDisposition>(fdp.ConsumeIntegral<std::uint8_t>());
            o.rights = static_cast<rt::vfs::Rights>(fdp.ConsumeIntegral<std::uint32_t>());
            o.share = rt::vfs::ShareMode::All;
            assign_wire_str(o.path, o.path_len, "/f");
            pack_raw(req, op, badge, std::as_bytes(std::span{&o, 1}), 0, false);
            auto rep = disp.handle_pager_rpc(req.view());

            constexpr rt::vfs::Rights FORBIDDEN =
                rt::vfs::Rights::Write | rt::vfs::Rights::ModifyDir | rt::vfs::Rights::Admin;
            bool should_deny = (o.disposition != rt::vfs::OpenDisposition::OpenExisting) ||
                               ((o.rights & FORBIDDEN) != rt::vfs::Rights::None);
            if (should_deny && reply_status(rep) != sys::Error::PermissionDenied) {
              std::fprintf(stderr, "Pager lane allowed forbidden Open (disp=%u rights=%u)\n",
                           static_cast<unsigned>(o.disposition),
                           static_cast<unsigned>(o.rights));
              std::abort();
            }
          } else {
            std::vector<std::byte> payload =
                fdp.ConsumeBytes<std::byte>(fdp.ConsumeIntegralInRange<std::size_t>(0, 128));
            pack_raw(req, op, badge, payload, 0, false);
            auto rep = disp.handle_pager_rpc(req.view());
            if (op == std::to_underlying(rt::vfs::FsOp::ReleaseOwner) && badge != 0 &&
                reply_status(rep) != sys::Error::PermissionDenied) {
              std::fprintf(stderr, "Pager lane allowed ReleaseOwner with non-zero badge\n");
              std::abort();
            }
            if ((op == std::to_underlying(rt::vfs::FsOp::WriteInline) ||
                 op == std::to_underlying(rt::vfs::FsOp::WriteVmo) ||
                 op == std::to_underlying(rt::vfs::FsOp::Truncate) ||
                 op == std::to_underlying(rt::vfs::FsOp::Mkdir) ||
                 op == std::to_underlying(rt::vfs::FsOp::Unlink) ||
                 op == std::to_underlying(rt::vfs::FsOp::Rename) ||
                 op == std::to_underlying(rt::vfs::FsOp::SnapshotCreate) ||
                 op == std::to_underlying(rt::vfs::FsOp::SnapshotDelete)) &&
                reply_status(rep) != sys::Error::PermissionDenied) {
              std::fprintf(stderr, "Pager lane allowed mutating FsOp %u\n", op);
              std::abort();
            }
          }
        } else if (lane == 3) {
          std::uint32_t op = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 50);
          std::vector<std::byte> payload =
              fdp.ConsumeBytes<std::byte>(fdp.ConsumeIntegralInRange<std::size_t>(0, 128));
          pack_raw(req, op, fdp.ConsumeIntegralInRange<std::uint64_t>(0, 3), payload, 0, false);
          (void)disp.handle_general_rpc(req.view());
        } else {
          disp.handle_doorbell(fdp.ConsumeIntegral<std::uint64_t>());
          disp.run_maintenance_tick();
          (void)disp.handle_memory_pressure(
              static_cast<orbis::MemoryPressure>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3)));
        }
      }

      disp.close_all_snapshot_mounts();
      (void)backend.shutdown_sync();
    }

    (void)sys::cap::remove(sys::NULL_CAP, *doorbell);
    tr->close();
  }
  drv.shutdown();

  if (host::sys_ctrl::live_cap_count() != 0 || host::sys_ctrl::live_mapping_count() != 0) {
    std::fprintf(stderr, "Cap/mapping leak in fuzz_ipc_orbis_admin: caps=%zu maps=%zu\n",
                 host::sys_ctrl::live_cap_count(), host::sys_ctrl::live_mapping_count());
    std::abort();
  }

  return 0;
}
