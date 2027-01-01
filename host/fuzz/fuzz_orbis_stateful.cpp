#include <fuzzer/FuzzedDataProvider.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

import std;
import erebus.host.disk;
import erebus.orbis;

namespace {
using namespace orbis;
using host::DetRuntime;
using host::HostVolume;
using host::MemDisk;
using host::TrackingCache;

constexpr std::uint64_t BASE_BLOCKS = 384;

std::string pick_name(FuzzedDataProvider& fdp) noexcept {
  switch (fdp.ConsumeIntegralInRange<std::uint8_t>(0, 10)) {
    case 0:
      return "a";
    case 1:
      return "b";
    case 2:
      return "c";
    case 3:
      return "d";
    case 4:
      return "";
    case 5:
      return ".";
    case 6:
      return "..";
    case 7:
      return "a/b";
    case 8:
      return std::string("nul\0x", 5);
    case 9:
      return std::string(MAX_NAME_LEN, 'm');
    case 10:
      return std::string(MAX_NAME_LEN + 1, 'x');
  }

  return "f";
}

VolumeKey make_kek(std::byte seed) noexcept {
  VolumeKey k{};
  for (std::size_t i = 0; i < k.size(); ++i) {
    k[i] = static_cast<std::byte>(std::to_integer<std::uint8_t>(seed) + i);
  }

  return k;
}

void run_sequence(FuzzedDataProvider& fdp) noexcept {
  const bool use_enc = fdp.ConsumeBool();
  const bool use_comp = !use_enc && fdp.ConsumeBool();
  const bool use_dup = fdp.ConsumeBool();
  const VolumeKey kek0 = make_kek(std::byte{0x21});
  const VolumeKey kek1 = make_kek(std::byte{0x77});

  MemDisk disk{BASE_BLOCKS};
  TrackingCache cache{};
  DetRuntime rt{fdp.ConsumeIntegral<std::uint64_t>()};

  {
    HostVolume vol{disk, cache, rt};
    FormatOptions opts{
        .label = "stateful-fuzz",
        .enc_algo = use_enc ? EncAlgo::XChaCha20Poly1305 : EncAlgo::None,
        .compression = use_comp ? CompressionCodec::Lz4 : CompressionCodec::None,
        .policy_flags = use_dup ? VolumePolicyFlags::DupMeta : VolumePolicyFlags::None,
        .kek = use_enc ? std::optional<VolumeKey>{kek0} : std::nullopt,
        .meta_redundancy = use_dup ? RedundancyProfile::DupMeta : RedundancyProfile::Single,
    };
    if (!vol.format(opts)) {
      return;
    }

    std::vector<std::uint64_t> files{};
    std::vector<std::uint64_t> dirs{ROOT_INODE_ID};
    std::vector<std::uint64_t> opened{};
    std::vector<std::uint32_t> snaps{};
    std::vector<std::uint64_t> txs{};
    bool active_kek_is_1 = false;

    auto pick_dir = [&]() -> std::uint64_t {
      return dirs[fdp.ConsumeIntegralInRange<std::size_t>(0, dirs.size() - 1)];
    };
    auto pick_file = [&]() -> std::uint64_t {
      if (files.empty()) {
        return ROOT_INODE_ID;
      }

      return files[fdp.ConsumeIntegralInRange<std::size_t>(0, files.size() - 1)];
    };

    const std::size_t steps = fdp.ConsumeIntegralInRange<std::size_t>(1, 48);
    for (std::size_t s = 0; s < steps && fdp.remaining_bytes() > 0; ++s) {
      // Optional deterministic I/O fault injection before mutating op to hammer TxGuard rollback.
      const bool inject_io = fdp.ConsumeIntegralInRange<int>(0, 9) == 0;
      if (inject_io) {
        disk.fail_writes_after(fdp.ConsumeIntegralInRange<std::uint64_t>(0, 3));
      }

      const std::uint8_t op = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 33);
      switch (op) {
        case 0: {  // create_file
          if (auto f = vol.create_file(pick_dir(), pick_name(fdp))) {
            files.push_back(*f);
          }

          break;
        }
        case 1: {  // mkdir
          if (auto d = vol.mkdir(pick_dir(), pick_name(fdp))) {
            dirs.push_back(*d);
          }

          break;
        }
        case 2: {  // open_inode
          std::uint64_t ino = pick_file();
          if (vol.open_inode(ino)) {
            opened.push_back(ino);
          }

          break;
        }
        case 3: {  // close_inode
          if (!opened.empty()) {
            std::size_t idx = fdp.ConsumeIntegralInRange<std::size_t>(0, opened.size() - 1);
            (void)vol.close_inode(opened[idx]);
            opened.erase(opened.begin() + static_cast<std::ptrdiff_t>(idx));
          }

          break;
        }
        case 4: {  // read (including offset + len overflow edge values)
          std::uint64_t off = fdp.ConsumeBool()
                                  ? fdp.ConsumeIntegralInRange<std::uint64_t>(0, 32768)
                                  : std::numeric_limits<std::uint64_t>::max() -
                                        fdp.ConsumeIntegralInRange<std::uint64_t>(0, 16);
          std::size_t len = fdp.ConsumeIntegralInRange<std::size_t>(0, 8192);
          std::vector<std::byte> buf(len, std::byte{0});
          (void)vol.read(pick_file(), off, buf);
          break;
        }
        case 5: {  // write (inline, 64 KiB slab, growth past 16 KiB, overflow offsets)
          std::uint64_t off = fdp.ConsumeBool()
                                  ? fdp.ConsumeIntegralInRange<std::uint64_t>(0, 24576)
                                  : std::numeric_limits<std::uint64_t>::max() - 8;
          std::size_t len = fdp.ConsumeIntegralInRange<std::size_t>(0, 20480);
          std::vector<std::byte> buf(len,
                                     static_cast<std::byte>(fdp.ConsumeIntegral<std::uint8_t>()));
          (void)vol.write(pick_file(), off, buf);
          break;
        }
        case 6: {  // repeated small overwrites (shadow extent compaction)
          std::uint64_t ino = pick_file();
          std::array<std::byte, 256> small{};
          small.fill(std::byte{0x5A});
          for (std::uint64_t i = 0; i < 6; ++i) {
            (void)vol.write(ino, i * 64, small);
          }

          (void)vol.compact_file(ino);
          break;
        }
        case 7: {  // truncate
          std::uint64_t sz = fdp.ConsumeBool() ? fdp.ConsumeIntegralInRange<std::uint64_t>(0, 24576)
                                               : std::numeric_limits<std::uint64_t>::max();
          (void)vol.truncate(pick_file(), sz);
          break;
        }
        case 8: {  // fallocate
          std::uint64_t off = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 16384);
          std::uint64_t len = fdp.ConsumeBool()
                                  ? fdp.ConsumeIntegralInRange<std::uint64_t>(0, 16384)
                                  : std::numeric_limits<std::uint64_t>::max();
          (void)vol.fallocate(pick_file(), off, len);
          break;
        }
        case 9:  // fsync / fsync_inode / wal shard flush
          (void)vol.set_active_wal_shard(fdp.ConsumeIntegralInRange<std::uint32_t>(0, 7));
          (void)vol.fsync_inode(pick_file(), fdp.ConsumeIntegralInRange<std::uint32_t>(0, 3));
          (void)vol.fsync();
          break;
        case 10:  // sync
          (void)vol.sync();
          break;
        case 11:  // stat / lookup / readdir
          (void)vol.stat(pick_file());
          (void)vol.lookup(pick_dir(), pick_name(fdp));
          (void)vol.readdir(pick_dir(), 0, [](const DirEntryView&) noexcept { return true; });
          break;
        case 12:  // unlink (creates orphan if inode is in `opened`)
          (void)vol.unlink(pick_dir(), pick_name(fdp));
          break;
        case 13:  // rmdir
          (void)vol.rmdir(pick_dir(), pick_name(fdp));
          break;
        case 14:  // rename
          (void)vol.rename(pick_dir(), pick_name(fdp), pick_dir(), pick_name(fdp));
          break;
        case 15:  // symlink / readlink / hard link
          if (fdp.ConsumeBool()) {
            if (auto l = vol.symlink(pick_dir(), pick_name(fdp), pick_name(fdp))) {
              std::array<char, 256> out{};
              (void)vol.readlink(*l, out);
            }
          } else {
            (void)vol.link(pick_dir(), pick_name(fdp), pick_file());
          }

          break;
        case 16: {  // xattrs
          std::uint64_t ino = pick_file();
          std::string xn = pick_name(fdp);
          std::size_t vl = fdp.ConsumeIntegralInRange<std::size_t>(0, MAX_XATTR_VALUE_BYTES + 16);
          std::vector<std::byte> val(vl, std::byte{0x33});
          (void)vol.setxattr(ino, xn, val);
          std::vector<std::byte> out(vl + 8, std::byte{0});
          (void)vol.getxattr(ino, xn, out);
          (void)vol.listxattr(ino, [](std::string_view) noexcept { return true; });
          if (fdp.ConsumeBool()) {
            (void)vol.removexattr(ino, xn);
          }

          break;
        }
        case 17: {  // ACLs
          std::uint64_t ino = pick_file();
          std::size_t cnt = fdp.ConsumeIntegralInRange<std::size_t>(0, MAX_ACL_ENTRIES + 4);
          std::vector<AclEntry> entries(cnt);
          for (auto& e : entries) {
            e.tag = static_cast<AclTag>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 6));
            e.type = static_cast<AclType>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 2));
            e.perms = AclPerm::All;
            e.principal_id = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 100);
          }

          (void)vol.set_acl(ino, entries);
          std::vector<AclEntry> out(MAX_ACL_ENTRIES);
          (void)vol.get_acl(ino, out);
          if (fdp.ConsumeBool()) {
            (void)vol.remove_acl(ino);
          }

          break;
        }
        case 18: {  // flags / chmod / chown / utimens (exercises check_mutable)
          std::uint64_t ino = pick_file();
          (void)vol.chmod(ino, fdp.ConsumeIntegral<std::uint32_t>());
          (void)vol.chown(ino, fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4),
                          fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4));
          (void)vol.utimens(ino, UTIME_NOW, UTIME_OMIT);
          InodeFlags fl = fdp.ConsumeBool() ? InodeFlags::Immutable : InodeFlags::None;
          (void)vol.set_flags(ino, fl);
          break;
        }
        case 19: {  // create_snapshot
          std::uint32_t parent =
              snaps.empty() ? 0
                            : snaps[fdp.ConsumeIntegralInRange<std::size_t>(0, snaps.size() - 1)];
          if (auto id = vol.create_snapshot(pick_name(fdp), parent)) {
            snaps.push_back(*id);
          }

          break;
        }
        case 20: {  // delete_snapshot
          if (!snaps.empty()) {
            std::size_t idx = fdp.ConsumeIntegralInRange<std::size_t>(0, snaps.size() - 1);
            (void)vol.delete_snapshot(snaps[idx]);
            snaps.erase(snaps.begin() + static_cast<std::ptrdiff_t>(idx));
          }

          break;
        }
        case 21: {  // read/stat in snapshot
          if (!snaps.empty()) {
            std::uint32_t sid = snaps[fdp.ConsumeIntegralInRange<std::size_t>(0, snaps.size() - 1)];
            std::array<std::byte, 512> buf{};
            (void)vol.stat_snapshot(sid);
            (void)vol.stat_in_snapshot(sid, pick_file());
            (void)vol.lookup_in_snapshot(sid, pick_dir(), pick_name(fdp));
            (void)vol.read_in_snapshot(sid, pick_file(), 0, buf);
            (void)vol.readdir_in_snapshot(sid, ROOT_INODE_ID, 0,
                                          [](const DirEntryView&) noexcept { return true; });
          }

          break;
        }
        case 22:  // reflink
          (void)vol.reflink(pick_file(), pick_file());
          break;
        case 23: {  // evacuate_segment / gc_segments
          if (fdp.ConsumeBool()) {
            (void)vol.evacuate_segment(fdp.ConsumeIntegralInRange<std::uint64_t>(0, 4),
                                       fdp.ConsumeBool(), fdp.ConsumeBool());
          } else {
            GcOptions opts{
                .max_segments = 2,
                .max_relocate_blocks = 64,
                .min_free_percent = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 100),
                .relocate_metadata = fdp.ConsumeBool(),
                .checkpoint = fdp.ConsumeBool(),
            };
            (void)vol.gc_segments(opts);
          }

          break;
        }
        case 24: {  // shrink_volume / grow_volume
          if (fdp.ConsumeBool()) {
            std::uint64_t target = fdp.ConsumeIntegralInRange<std::uint64_t>(0, BASE_BLOCKS + 64);
            if (vol.shrink_volume(target)) {
              disk.resize_blocks(target);
            }
          } else {
            std::uint64_t target = BASE_BLOCKS + fdp.ConsumeIntegralInRange<std::uint64_t>(0, 128);
            disk.resize_blocks(target);
            (void)vol.grow_volume(target);
          }

          break;
        }
        case 25: {  // storage policy & quota
          StoragePolicyVal pol{};
          pol.mask = static_cast<PolicyFieldMask>(fdp.ConsumeIntegral<std::uint32_t>());
          pol.profile =
              static_cast<WorkloadProfile>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 5));
          pol.compression =
              static_cast<CompressionCodec>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3));
          pol.preferred_stream =
              static_cast<AllocStream>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 4));
          pol.dedup_opt_in = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 1);
          (void)vol.set_storage_policy(pick_file(), pol);
          (void)vol.get_storage_policy(pick_file());
          std::uint32_t qid = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 4);
          (void)vol.set_quota(qid, fdp.ConsumeIntegralInRange<std::uint64_t>(0, 65536),
                              fdp.ConsumeIntegralInRange<std::uint64_t>(0, 65536), 32);
          (void)vol.recompute_quota(qid);
          break;
        }
        case 26:  // dedup
          (void)vol.dedup_inode(pick_file(), 16);
          (void)vol.dedup_scan_and_merge(16);
          break;
        case 27: {  // session transactions
          std::uint64_t owner = fdp.ConsumeIntegralInRange<std::uint64_t>(1, 3);
          if (fdp.ConsumeBool() || txs.empty()) {
            if (auto tx = vol.tx_begin(owner)) {
              txs.push_back(*tx);
              std::array<std::byte, 64> p{};
              (void)vol.tx_stage_write(owner, *tx, pick_file(), 0, p);
              (void)vol.tx_stage_rename(owner, *tx, pick_dir(), pick_name(fdp), pick_dir(),
                                        pick_name(fdp));
              (void)vol.tx_stage_unlink(owner, *tx, pick_dir(), pick_name(fdp));
            }
          } else {
            std::uint64_t tx = txs.back();
            txs.pop_back();
            if (fdp.ConsumeBool()) {
              (void)vol.tx_commit(owner, tx);
            } else {
              (void)vol.tx_abort(owner, tx);
            }
          }

          break;
        }
        case 28:  // memory pressure / drop_caches
          (void)vol.handle_memory_pressure(
              static_cast<MemoryPressure>(fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3)));
          vol.drop_caches();
          break;
        case 29:  // encryption lock/unlock/rotate_kek
          if (use_enc) {
            if (fdp.ConsumeBool()) {
              vol.lock_volume();
            } else {
              (void)vol.unlock_volume(active_kek_is_1 ? kek1 : kek0);
              if (fdp.ConsumeBool() &&
                  vol.rotate_kek(active_kek_is_1 ? kek1 : kek0, active_kek_is_1 ? kek0 : kek1)) {
                active_kek_is_1 = !active_kek_is_1;
              }
            }
          }

          break;
        case 30:  // >256 free-extent fragmentation stress via alternating create/unlink
          if (files.size() < 40) {
            std::vector<std::uint64_t> temp_inos;
            for (int k = 0; k < 20; ++k) {
              char nm[16];
              std::snprintf(nm, sizeof(nm), "frag_%zu_%d", s, k);
              if (auto f = vol.create_file(ROOT_INODE_ID, nm)) {
                std::array<std::byte, 4096> b{};
                b.fill(static_cast<std::byte>(k));
                if (vol.write(*f, 0, b)) {
                  temp_inos.push_back(*f);
                }
              }
            }

            for (int k = 0; k < 20; k += 2) {
              char nm[16];
              std::snprintf(nm, sizeof(nm), "frag_%zu_%d", s, k);
              (void)vol.unlink(ROOT_INODE_ID, nm);
            }

            (void)vol.sync();
          }

          break;
        case 31:  // verity seal / verify
          (void)vol.enable_verity(pick_file());
          (void)vol.verify_verity(pick_file());
          break;
        case 32:  // fsck mid-run
          disk.clear_faults();
          (void)vol.fsck();
          break;
        case 33:  // power-loss recovery simulation
          disk.clear_faults();
          disk.simulate_power_loss();
          break;
      }

      if (inject_io) {
        disk.clear_faults();
      }
    }

    disk.clear_faults();
    (void)vol.tx_rollback_owner(1);
    (void)vol.tx_rollback_owner(2);
    (void)vol.tx_rollback_owner(3);
    for (std::uint64_t ino : opened) {
      (void)vol.close_inode(ino);
    }

    (void)vol.fsck();
  }

  // Verify clean remount after teardown.
  {
    HostVolume vol{disk, cache, rt};
    if (vol.mount()) {
      (void)vol.fsck();
    }
  }

  if (cache.live_allocs != 0 || cache.live_bytes != 0) {
    std::fprintf(stderr, "PageCache leak in fuzz_orbis_stateful: %zu allocs / %zu bytes\n",
                 cache.live_allocs, cache.live_bytes);
    std::abort();
  }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fdp(data, size);
  run_sequence(fdp);
  return 0;
}
