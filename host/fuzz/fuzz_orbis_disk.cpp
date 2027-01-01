#include <fuzzer/FuzzedDataProvider.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

import std;
import erebus.crypto;
import erebus.host.disk;
import erebus.orbis;

namespace {
using namespace orbis;
using host::DetRuntime;
using host::HostVolume;
using host::MemDisk;
using host::TrackingCache;

constexpr std::uint64_t TMPL_BLOCKS = 256;

VolumeKey test_kek() noexcept {
  VolumeKey k{};
  for (std::size_t i = 0; i < k.size(); ++i) {
    k[i] = static_cast<std::byte>(0xA0 + i);
  }

  return k;
}

struct TemplateImg {
  std::vector<std::byte> dev0{};
  std::vector<std::byte> dev1{};
  bool has_dev1{false};
  bool encrypted{false};
  bool dup_meta{false};
  std::uint32_t snap_id{0};
};

TemplateImg build_template(bool encrypted, bool dup_meta, bool multi_dev) noexcept {
  TemplateImg out{};
  out.encrypted = encrypted;
  out.dup_meta = dup_meta;
  out.has_dev1 = multi_dev;

  MemDisk disk{TMPL_BLOCKS};
  if (multi_dev) {
    disk.init_device(1, 128);
  }

  TrackingCache cache{};
  DetRuntime rt{0x517cc1b727220a95ul};
  HostVolume vol{disk, cache, rt};

  FormatOptions opts{
      .label = dup_meta ? "dup-tmpl" : (encrypted ? "enc-tmpl" : "std-tmpl"),
      .enc_algo = encrypted ? EncAlgo::XChaCha20Poly1305 : EncAlgo::None,
      .compression = encrypted ? CompressionCodec::None : CompressionCodec::Lz4,
      .policy_flags = dup_meta ? VolumePolicyFlags::DupMeta : VolumePolicyFlags::None,
      .kek = encrypted ? std::optional<VolumeKey>{test_kek()} : std::nullopt,
      .meta_redundancy = dup_meta ? RedundancyProfile::DupMeta : RedundancyProfile::Single,
  };
  if (!vol.format(opts)) {
    return out;
  }

  if (multi_dev) {
    DeviceDescriptor desc{};
    desc.device_id = 1;
    desc.tier = DeviceTier::CapacityHdd;
    desc.state = DeviceState::Online;
    desc.total_blocks = 128;
    desc.sector_size = BLOCK_SIZE;
    (void)vol.register_device(desc);
  }

  // Populate every on-disk record type so mutated images exercise all parsers.
  auto dir = vol.mkdir(ROOT_INODE_ID, "dir");
  if (dir) {
    // Multiple small files (2..16 KiB) to coalesce into a 64 KiB small-file slab.
    std::vector<std::byte> small_a(4096, std::byte{'a'});
    std::vector<std::byte> small_b(6144, std::byte{'b'});
    if (auto f1 = vol.create_file(*dir, "s1.bin")) {
      (void)vol.write(*f1, 0, small_a);
      (void)vol.setxattr(*f1, "user.tag", std::span{small_a}.first(16));
      AclEntry ace{.tag = AclTag::Owner, .type = AclType::Allow, .perms = AclPerm::All};
      (void)vol.set_acl(*f1, std::span{&ace, 1});
      StoragePolicyVal pol{};
      pol.mask = PolicyFieldMask::Profile | PolicyFieldMask::DedupOptIn;
      pol.profile = WorkloadProfile::LowLatencyOltp;
      pol.dedup_opt_in = 1;
      (void)vol.set_storage_policy(*f1, pol);
      if (auto f2 = vol.create_file(*dir, "s2.bin")) {
        (void)vol.write(*f2, 0, small_b);
        (void)vol.set_storage_policy(*f2, pol);
      }

      // Leave an unlinked-while-open orphan record in the volume.
      if (auto f_orph = vol.create_file(*dir, "orphan.tmp")) {
        (void)vol.open_inode(*f_orph);
        (void)vol.write(*f_orph, 0, std::span{small_a}.first(128));
        (void)vol.unlink(*dir, "orphan.tmp");
      }
    }

    (void)vol.symlink(*dir, "lnk", "/dir/s1.bin");
  }

  (void)vol.set_quota(0, 0, 1024 * 1024, 100);
  if (auto f_big = vol.create_file(ROOT_INODE_ID, "big.bin")) {
    std::vector<std::byte> big(16384, std::byte{'Z'});
    (void)vol.write(*f_big, 0, big);
    if (!encrypted) {
      (void)vol.dedup_inode(*f_big);
    }

    if (auto f_ref = vol.create_file(ROOT_INODE_ID, "ref.bin")) {
      (void)vol.reflink(*f_big, *f_ref);
    }
  }

  if (auto snap = vol.create_snapshot("snap0")) {
    out.snap_id = *snap;
  }

  (void)vol.sync();
  auto r0 = disk.raw_bytes(0);
  out.dev0.assign(r0.begin(), r0.end());
  if (multi_dev) {
    auto r1 = disk.raw_bytes(1);
    out.dev1.assign(r1.begin(), r1.end());
  }

  return out;
}

const std::array<TemplateImg, 4>& templates() noexcept {
  static const std::array<TemplateImg, 4> t = {
      build_template(/*encrypted=*/false, /*dup_meta=*/false, /*multi_dev=*/false),
      build_template(/*encrypted=*/false, /*dup_meta=*/true, /*multi_dev=*/false),
      build_template(/*encrypted=*/true, /*dup_meta=*/false, /*multi_dev=*/false),
      build_template(/*encrypted=*/false, /*dup_meta=*/false, /*multi_dev=*/true),
  };
  return t;
}

void fixup_all_sb_checksums(MemDisk& disk, std::uint64_t total_blocks) noexcept {
  for (std::uint64_t slot : superblock_slot_lbas(total_blocks)) {
    disk.fixup_superblock_checksum(slot);
  }
}

void fixup_tree_checksums(MemDisk& disk, std::uint64_t total_blocks, TreePtr& root) noexcept {
  auto raw = disk.raw_bytes(0);
  auto hash_blk = [&](std::uint64_t lba) -> Checksum128 {
    return ulib::crypto::Blake3::hash<16>(
        raw.subspan(static_cast<std::size_t>(lba) * BLOCK_SIZE, BLOCK_SIZE));
  };

  std::size_t budget = 128;
  auto dfs = [&](auto&& self, TreePtr& ptr) -> void {
    if (budget == 0 || ptr.empty() || ptr.lba >= total_blocks || ptr.level >= 16) {
      return;
    }

    --budget;
    NodeHeader hdr = disk.read_struct<NodeHeader>(ptr.lba);
    if (hdr.level > 0 && hdr.level < 16 && hdr.item_count <= 64) {
      for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
        std::size_t off = static_cast<std::size_t>(ptr.lba) * BLOCK_SIZE + sizeof(NodeHeader) +
                          i * sizeof(InternalSlot);
        if (off + sizeof(InternalSlot) > raw.size()) {
          break;
        }

        InternalSlot s{};
        std::memcpy(&s, raw.data() + off, sizeof(s));
        self(self, s.child);
        std::memcpy(raw.data() + off, &s, sizeof(s));
      }
    }

    ptr.checksum = hash_blk(ptr.lba);
  };

  dfs(dfs, root);
}

void exercise_mounted(HostVolume& vol, bool locked_mode, std::uint32_t snap_id,
                      FuzzedDataProvider& fdp) noexcept {
  if (!vol.mount()) {
    return;
  }

  if (vol.is_encrypted() && !locked_mode) {
    (void)vol.unlock_volume(test_kek());
  }

  // Always exercise locked zero-knowledge fsck on encrypted volumes (and full fsck otherwise).
  (void)vol.fsck();
  (void)vol.statfs();

  ScrubOptions scrub_opts{
      .max_extents = 32,
      .verify_data_checksums = fdp.ConsumeBool(),
      .verify_snapshots = fdp.ConsumeBool(),
      .bypass_cache = fdp.ConsumeBool(),
  };
  (void)vol.scrub(scrub_opts);

  std::size_t seen = 0;
  (void)vol.readdir(ROOT_INODE_ID, 0, [&](const DirEntryView& ent) noexcept {
    std::array<std::byte, 256> buf{};
    (void)vol.stat(ent.ino);
    (void)vol.read(ent.ino, 0, buf);
    std::array<char, 128> lnk{};
    (void)vol.readlink(ent.ino, lnk);
    (void)vol.get_storage_policy(ent.ino);
    (void)vol.getxattr(ent.ino, "user.tag", buf);
    std::array<AclEntry, 4> acl{};
    (void)vol.get_acl(ent.ino, acl);
    (void)vol.extent_count(ent.ino);
    return ++seen < 16;
  });

  (void)vol.get_quota(0);
  (void)vol.device_descriptor(0);
  (void)vol.device_descriptor(1);

  std::size_t snaps = 0;
  (void)vol.list_snapshots([&](const SnapshotView&) noexcept { return ++snaps < 8; });

  if (snap_id != 0 && fdp.ConsumeBool()) {
    (void)vol.stat_snapshot(snap_id);
    (void)vol.delete_snapshot(snap_id);
    (void)vol.fsck();
  }
}

void fuzz_template_mutation(FuzzedDataProvider& fdp) noexcept {
  const auto& tmpl = templates()[fdp.ConsumeIntegralInRange<std::size_t>(0, 3)];
  if (tmpl.dev0.empty()) {
    return;
  }

  MemDisk disk{TMPL_BLOCKS};
  disk.load_image(tmpl.dev0, 0);
  if (tmpl.has_dev1) {
    disk.init_device(1, 128);
    disk.load_image(tmpl.dev1, 1);
  }

  auto raw = disk.raw_bytes(0);
  const auto slots = superblock_slot_lbas(TMPL_BLOCKS);
  const bool locked_mode = tmpl.encrypted && fdp.ConsumeBool();
  const bool fix_sb = fdp.ConsumeBool();
  const bool fix_tree = fdp.ConsumeBool();

  // Apply structured superblock field mutations to bypass trivial magic rejection.
  if (fdp.ConsumeBool()) {
    std::size_t target_slot = slots[fdp.ConsumeIntegralInRange<std::size_t>(0, 2)];
    SuperBlock sb = disk.read_struct<SuperBlock>(target_slot);
    std::uint8_t sb_mut = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 12);
    switch (sb_mut) {
      case 0:
        sb.magic ^= fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 1:
        sb.version = fdp.ConsumeIntegral<std::uint32_t>();
        break;
      case 2:
        sb.compat_flags = fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 3:
        sb.ro_compat_flags = fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 4:
        sb.incompat_flags = fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 5:
        sb.total_sectors = fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 6:
        sb.wal_ring_start_lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS + 10);
        sb.wal_ring_blocks = fdp.ConsumeIntegralInRange<std::uint32_t>(0, 512);
        break;
      case 7:
        sb.next_alloc_lba = fdp.ConsumeIntegral<std::uint64_t>();
        sb.free_block_count = fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 8:
        sb.segment_size_mib = fdp.ConsumeIntegral<std::uint32_t>();
        sb.total_segments = fdp.ConsumeIntegral<std::uint64_t>();
        sb.reserved_meta_segs = fdp.ConsumeIntegral<std::uint64_t>();
        break;
      case 9:
        sb.sector_size = fdp.ConsumeIntegral<std::uint32_t>();
        sb.node_size_bytes = fdp.ConsumeIntegral<std::uint32_t>();
        break;
      case 10:
        sb.reserved[fdp.ConsumeIntegralInRange<std::size_t>(0, sb.reserved.size() - 1)] ^= 0xFF;
        break;
      case 11:
        sb.main_root.lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS + 8);
        sb.main_root.level = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 20);
        sb.main_root.flags = fdp.ConsumeIntegral<std::uint8_t>();
        break;
      case 12:
        sb.device_table_ptr.lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS + 8);
        sb.rmap_root.lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS + 8);
        sb.snap_root.lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS + 8);
        sb.alloc_root.lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS + 8);
        break;
    }

    disk.write_struct_durable(target_slot, sb);
    if (fdp.ConsumeBool()) {
      for (std::uint64_t s : slots) {
        disk.write_struct_durable(s, sb);
      }
    }
  }

  // Targeted DUP_META mirror corruption: single-mirror heal vs double-mirror failure.
  if (tmpl.dup_meta && fdp.ConsumeBool()) {
    SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
    if (!sb.main_root.empty() && sb.main_root.lba < TMPL_BLOCKS) {
      std::size_t off = fdp.ConsumeIntegralInRange<std::size_t>(0, BLOCK_SIZE - 1);
      disk.flip_bit(sb.main_root.lba, off, 0xFF);
      if (fdp.ConsumeBool() && sb.main_root.mirror_lba != 0 &&
          sb.main_root.mirror_lba < TMPL_BLOCKS) {
        disk.flip_bit(sb.main_root.mirror_lba, off, 0xFF);
      }
    }
  }

  // Arbitrary byte mutations across metadata/WAL/slab/data blocks.
  std::size_t muts = fdp.ConsumeIntegralInRange<std::size_t>(1, 16);
  for (std::size_t i = 0; i < muts && fdp.remaining_bytes() >= 4; ++i) {
    std::uint64_t blk = fdp.ConsumeIntegralInRange<std::uint64_t>(0, TMPL_BLOCKS - 1);
    std::size_t off = fdp.ConsumeIntegralInRange<std::size_t>(0, BLOCK_SIZE - 1);
    std::uint8_t val = fdp.ConsumeIntegral<std::uint8_t>();
    raw[static_cast<std::size_t>(blk) * BLOCK_SIZE + off] ^= std::byte{val};
  }

  if (fix_tree) {
    SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
    fixup_tree_checksums(disk, TMPL_BLOCKS, sb.main_root);
    fixup_tree_checksums(disk, TMPL_BLOCKS, sb.alloc_root);
    fixup_tree_checksums(disk, TMPL_BLOCKS, sb.snap_root);
    fixup_tree_checksums(disk, TMPL_BLOCKS, sb.device_table_ptr);
    fixup_tree_checksums(disk, TMPL_BLOCKS, sb.rmap_root);
    for (std::uint64_t s : slots) {
      disk.write_struct_durable(s, sb);
    }
  }

  if (fix_sb) {
    fixup_all_sb_checksums(disk, TMPL_BLOCKS);
  }

  disk.sync_durable();

  TrackingCache cache{};
  DetRuntime rt{42};
  {
    HostVolume vol{disk, cache, rt};
    exercise_mounted(vol, locked_mode, tmpl.snap_id, fdp);
  }

  if (cache.live_allocs != 0 || cache.live_bytes != 0) {
    std::fprintf(stderr, "PageCache leak in fuzz_orbis_disk: %zu allocs / %zu bytes\n",
                 cache.live_allocs, cache.live_bytes);
    std::abort();
  }
}

void fuzz_raw_hostile_image(FuzzedDataProvider& fdp) noexcept {
  MemDisk disk{TMPL_BLOCKS};
  auto raw = disk.raw_bytes(0);
  const auto slots = superblock_slot_lbas(TMPL_BLOCKS);
  const bool fix_sb = fdp.ConsumeBool();
  const bool mirror_sbs = fdp.ConsumeBool();

  std::vector<std::byte> sb_bytes = fdp.ConsumeBytes<std::byte>(sizeof(SuperBlock));
  if (!sb_bytes.empty()) {
    std::size_t off = static_cast<std::size_t>(slots[0]) * BLOCK_SIZE;
    std::memcpy(raw.data() + off, sb_bytes.data(), sb_bytes.size());
    if (mirror_sbs) {
      for (std::size_t i = 1; i < slots.size(); ++i) {
        std::memcpy(raw.data() + static_cast<std::size_t>(slots[i]) * BLOCK_SIZE, raw.data() + off,
                    BLOCK_SIZE);
      }
    }
  }

  if (fix_sb) {
    fixup_all_sb_checksums(disk, TMPL_BLOCKS);
  }

  // Fill a few metadata blocks with remaining hostile bytes.
  std::vector<std::byte> rest = fdp.ConsumeRemainingBytes<std::byte>();
  if (!rest.empty()) {
    std::size_t dst_off = static_cast<std::size_t>(slots[0] + 1) * BLOCK_SIZE;
    std::size_t n = std::min(rest.size(), raw.size() - dst_off);
    std::memcpy(raw.data() + dst_off, rest.data(), n);
  }

  disk.sync_durable();

  TrackingCache cache{};
  DetRuntime rt{7};
  {
    HostVolume vol{disk, cache, rt};
    if (vol.mount()) {
      (void)vol.fsck();
      (void)vol.statfs();
    }
  }

  if (cache.live_allocs != 0 || cache.live_bytes != 0) {
    std::fprintf(stderr, "PageCache leak in raw fuzz_orbis_disk: %zu allocs / %zu bytes\n",
                 cache.live_allocs, cache.live_bytes);
    std::abort();
  }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fdp(data, size);
  if (fdp.ConsumeBool()) {
    fuzz_template_mutation(fdp);
  } else {
    fuzz_raw_hostile_image(fdp);
  }

  return 0;
}
