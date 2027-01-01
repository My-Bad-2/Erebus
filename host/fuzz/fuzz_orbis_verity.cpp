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

void recompute_leaf_and_sb(MemDisk& disk, std::uint64_t total_blocks,
                           std::uint64_t target_leaf_lba) noexcept {
  auto raw = disk.raw_bytes(0);
  auto slots = superblock_slot_lbas(total_blocks);
  SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
  if (sb.main_root.empty()) {
    return;
  }

  auto patch_node = [&](auto&& self, TreePtr& ptr) -> bool {
    if (ptr.empty() || ptr.lba >= total_blocks || ptr.level >= 16) {
      return false;
    }

    if (ptr.level == 0) {
      if (ptr.lba == target_leaf_lba) {
        ptr.checksum = ulib::crypto::Blake3::hash<16>(
            raw.subspan(static_cast<std::size_t>(ptr.lba) * BLOCK_SIZE, BLOCK_SIZE));
        return true;
      }

      return false;
    }

    NodeHeader hdr = disk.read_struct<NodeHeader>(ptr.lba);
    bool changed = false;
    for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
      std::size_t off = static_cast<std::size_t>(ptr.lba) * BLOCK_SIZE + sizeof(NodeHeader) +
                        i * sizeof(InternalSlot);
      if (off + sizeof(InternalSlot) > raw.size()) {
        break;
      }

      InternalSlot s{};
      std::memcpy(&s, raw.data() + off, sizeof(s));
      if (self(self, s.child)) {
        std::memcpy(raw.data() + off, &s, sizeof(s));
        changed = true;
      }
    }

    if (changed) {
      ptr.checksum = ulib::crypto::Blake3::hash<16>(
          raw.subspan(static_cast<std::size_t>(ptr.lba) * BLOCK_SIZE, BLOCK_SIZE));
    }

    return changed;
  };

  if (patch_node(patch_node, sb.main_root)) {
    sb.sb_checksum = compute_superblock_checksum(sb);
    for (std::uint64_t slot : slots) {
      disk.write_struct_durable(slot, sb);
    }

    disk.sync_durable();
  }
}

void tamper_verity_or_inode(MemDisk& disk, std::uint64_t total_blocks, std::uint64_t ino,
                            FuzzedDataProvider& fdp) noexcept {
  auto raw = disk.raw_bytes(0);
  const auto slots = superblock_slot_lbas(total_blocks);
  const SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
  const std::uint8_t tamper_kind = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3);
  const bool fix_csum = fdp.ConsumeBool();
  const std::uint8_t flip_mask = static_cast<std::uint8_t>(fdp.ConsumeIntegralInRange<int>(1, 255));

  std::vector<std::uint64_t> stack;
  if (!sb.main_root.empty()) {
    stack.push_back(sb.main_root.lba);
  }

  while (!stack.empty()) {
    std::uint64_t lba = stack.back();
    stack.pop_back();
    if (lba >= total_blocks) {
      continue;
    }

    NodeHeader hdr = disk.read_struct<NodeHeader>(lba);
    if (hdr.level > 0) {
      for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
        std::size_t off = static_cast<std::size_t>(lba) * BLOCK_SIZE + sizeof(NodeHeader) +
                          i * sizeof(InternalSlot);
        if (off + sizeof(InternalSlot) > raw.size()) {
          break;
        }

        InternalSlot s{};
        std::memcpy(&s, raw.data() + off, sizeof(s));
        if (!s.child.empty() && s.child.lba < total_blocks) {
          stack.push_back(s.child.lba);
        }
      }

      continue;
    }

    for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
      std::size_t soff =
          static_cast<std::size_t>(lba) * BLOCK_SIZE + sizeof(NodeHeader) + i * sizeof(LeafSlot);
      if (soff + sizeof(LeafSlot) > raw.size()) {
        break;
      }

      LeafSlot s{};
      std::memcpy(&s, raw.data() + soff, sizeof(s));
      std::size_t voff = static_cast<std::size_t>(lba) * BLOCK_SIZE + s.val_offset;
      if (s.key.object_id != ino || voff + s.val_len > raw.size()) {
        continue;
      }

      if (tamper_kind == 0 && s.key.record_type == RecordType::Extent &&
          s.val_len >= sizeof(ValHeader) + sizeof(ExtentPtr)) {
        ExtentPtr ext{};
        std::memcpy(&ext, raw.data() + voff + sizeof(ValHeader), sizeof(ext));
        if (ext.physical_lba < total_blocks && ext.physical_len >= BLOCK_SIZE) {
          std::size_t ext_off = static_cast<std::size_t>(ext.physical_lba) * BLOCK_SIZE;
          std::size_t bit_off = fdp.ConsumeIntegralInRange<std::size_t>(0, ext.physical_len - 1);
          if (ext_off + bit_off < raw.size()) {
            raw[ext_off + bit_off] ^= std::byte{flip_mask};
            if (fix_csum && ext_off + ext.physical_len <= raw.size()) {
              ext.checksum = ulib::crypto::Blake3::hash<16>(raw.subspan(ext_off, ext.physical_len));
              std::memcpy(raw.data() + voff + sizeof(ValHeader), &ext, sizeof(ext));
              recompute_leaf_and_sb(disk, total_blocks, lba);
            }
          }

          disk.sync_durable();
          return;
        }
      } else if (tamper_kind == 1 && s.key.record_type == RecordType::Policy &&
                 s.key.offset_or_hash == VERITY_POLICY_OFFSET &&
                 s.val_len >= sizeof(ValHeader) + sizeof(FsVerityDescriptor)) {
        std::size_t d_off = voff + sizeof(ValHeader);
        std::size_t field =
            fdp.ConsumeIntegralInRange<std::size_t>(0, sizeof(FsVerityDescriptor) - 1);
        raw[d_off + field] ^= std::byte{flip_mask};
        if (fix_csum) {
          recompute_leaf_and_sb(disk, total_blocks, lba);
        }

        disk.sync_durable();
        return;
      } else if (tamper_kind == 2 && s.key.record_type == RecordType::Inode &&
                 s.val_len >= sizeof(ValHeader) + sizeof(InodeVal)) {
        InodeVal iv{};
        std::memcpy(&iv, raw.data() + voff + sizeof(ValHeader), sizeof(iv));
        iv.size = fdp.ConsumeBool() ? (iv.size > 0 ? iv.size - 1 : 1) : (iv.size + 17);
        std::memcpy(raw.data() + voff + sizeof(ValHeader), &iv, sizeof(iv));
        if (fix_csum) {
          recompute_leaf_and_sb(disk, total_blocks, lba);
        }

        disk.sync_durable();
        return;
      } else if (tamper_kind == 3 && s.key.record_type == RecordType::InlineData &&
                 s.val_len > sizeof(ValHeader)) {
        std::size_t pos =
            fdp.ConsumeIntegralInRange<std::size_t>(0, s.val_len - sizeof(ValHeader) - 1);
        raw[voff + sizeof(ValHeader) + pos] ^= std::byte{flip_mask};
        if (fix_csum) {
          recompute_leaf_and_sb(disk, total_blocks, lba);
        }

        disk.sync_durable();
        return;
      }
    }
  }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fdp(data, size);
  constexpr std::uint64_t BLOCKS = 256;
  bool use_comp = fdp.ConsumeBool();
  bool use_enc = fdp.ConsumeBool();
  static constexpr std::size_t SIZE_CHOICES[] = {0,    1,    512,  2048, 2049,
                                                 4095, 4096, 4097, 8192, 16385};
  std::size_t file_size = fdp.ConsumeBool()
                              ? SIZE_CHOICES[fdp.ConsumeIntegralInRange<std::size_t>(0, 9)]
                              : fdp.ConsumeIntegralInRange<std::size_t>(0, 20480);

  VolumeKey kek{};
  for (std::size_t i = 0; i < kek.size(); ++i) {
    kek[i] = static_cast<std::byte>(0x11 + i);
  }

  MemDisk disk{BLOCKS};
  TrackingCache cache{};
  DetRuntime rt{fdp.ConsumeIntegral<std::uint64_t>()};

  std::uint64_t ino = 0;
  Checksum256 expected_digest{};
  {
    HostVolume vol{disk, cache, rt};
    FormatOptions opts{
        .label = "verity-fuzz",
        .enc_algo = use_enc ? EncAlgo::XChaCha20Poly1305 : EncAlgo::None,
        .compression = use_comp ? CompressionCodec::Lz4 : CompressionCodec::None,
        .kek = use_enc ? std::optional<VolumeKey>{kek} : std::nullopt,
    };
    if (!vol.format(opts)) {
      return 0;
    }

    auto f = vol.create_file(ROOT_INODE_ID, "sealed.bin");
    if (!f) {
      return 0;
    }

    ino = *f;
    if (file_size > 0) {
      std::vector<std::byte> body(file_size, std::byte{'V'});
      std::size_t n =
          fdp.ConsumeIntegralInRange<std::size_t>(0, std::min<std::size_t>(file_size, 256));
      auto prefix = fdp.ConsumeBytes<std::byte>(n);
      if (!prefix.empty()) {
        std::memcpy(body.data(), prefix.data(), prefix.size());
      }

      if (!vol.write(ino, 0, body)) {
        return 0;
      }
    }

    auto sealed = vol.enable_verity(ino);
    if (!sealed) {
      return 0;
    }

    expected_digest = *sealed;

    // Sealed files must reject all mutations.
    std::array<std::byte, 4> one{std::byte{'X'}};
    if (vol.write(ino, 0, one).has_value() || vol.truncate(ino, 0).has_value() ||
        vol.fallocate(ino, 0, 4096).has_value()) {
      std::fprintf(stderr, "FsVerity file allowed mutation after sealing\n");
      std::abort();
    }

    if (!vol.verify_verity(ino)) {
      std::fprintf(stderr, "FsVerity failed verify immediately after sealing\n");
      std::abort();
    }

    auto m = vol.measure_verity(ino);
    if (!m || *m != expected_digest) {
      std::fprintf(stderr, "FsVerity measure mismatch\n");
      std::abort();
    }

    if (!vol.sync()) {
      return 0;
    }
  }

  // Adversarial tampering of data, descriptor, inline payload, or inode size.
  tamper_verity_or_inode(disk, BLOCKS, ino, fdp);

  {
    HostVolume vol{disk, cache, rt};
    if (vol.mount()) {
      if (use_enc) {
        (void)vol.unlock_volume(kek);
      }

      (void)vol.read_verity_descriptor(ino);
      (void)vol.measure_verity(ino);
      (void)vol.verify_verity(ino);
      (void)vol.fsck();
    }
  }

  if (cache.live_allocs != 0 || cache.live_bytes != 0) {
    std::fprintf(stderr, "PageCache leak in fuzz_orbis_verity: %zu allocs / %zu bytes\n",
                 cache.live_allocs, cache.live_bytes);
    std::abort();
  }

  return 0;
}
