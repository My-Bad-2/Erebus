#include <fuzzer/FuzzedDataProvider.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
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

struct ZstdTemplate {
  std::vector<std::byte> img{};
  std::uint64_t ino{0};
  std::uint64_t file_size{0};
  std::uint64_t ext_lba{0};
  std::uint32_t ext_phys_blocks{0};
  std::uint64_t leaf_lba{0};
  std::uint16_t leaf_slot_idx{0};
  std::uint64_t total_blocks{256};

  ZstdTemplate() noexcept {
    MemDisk disk{total_blocks};
    TrackingCache cache{};
    DetRuntime rt{0x257D123456789ull};
    HostVolume vol{disk, cache, rt};
    if (!vol.format({.label = "zstd-fuzz", .compression = CompressionCodec::Zstd})) {
      return;
    }

    auto f = vol.create_file(ROOT_INODE_ID, "comp.bin");
    if (!f) {
      return;
    }

    std::vector<std::byte> plain(16384, std::byte{'A'});
    for (std::size_t i = 0; i < plain.size(); i += 64) {
      plain[i] = static_cast<std::byte>('A' + (i / 64) % 26);
    }

    if (!vol.write(*f, 0, plain) || !vol.sync()) {
      return;
    }

    ino = *f;
    file_size = plain.size();
    auto raw = disk.raw_bytes(0);
    img.assign(raw.begin(), raw.end());

    const auto sb = disk.read_struct<SuperBlock>(superblock_slot_lbas(total_blocks)[0]);
    std::vector<std::uint64_t> stack;
    if (!sb.main_root.empty()) {
      stack.push_back(sb.main_root.lba);
    }

    while (!stack.empty()) {
      std::uint64_t lba = stack.back();
      stack.pop_back();
      NodeHeader hdr = disk.read_struct<NodeHeader>(lba);
      if (hdr.level > 0) {
        for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
          InternalSlot s{};
          std::size_t off =
              static_cast<std::size_t>(lba) * BLOCK_SIZE + sizeof(NodeHeader) + i * sizeof(s);
          std::memcpy(&s, img.data() + off, sizeof(s));
          if (!s.child.empty()) {
            stack.push_back(s.child.lba);
          }
        }

        continue;
      }

      for (std::uint16_t i = 0; i < hdr.item_count; ++i) {
        LeafSlot s{};
        std::size_t off =
            static_cast<std::size_t>(lba) * BLOCK_SIZE + sizeof(NodeHeader) + i * sizeof(s);
        std::memcpy(&s, img.data() + off, sizeof(s));
        if (s.key.object_id != ino || s.key.record_type != RecordType::Extent) {
          continue;
        }

        std::size_t voff = static_cast<std::size_t>(lba) * BLOCK_SIZE + s.val_offset;
        if (s.val_len < sizeof(ValHeader) + sizeof(ExtentPtr)) {
          continue;
        }

        ValHeader vh{};
        ExtentPtr ext{};
        std::memcpy(&vh, img.data() + voff, sizeof(vh));
        std::memcpy(&ext, img.data() + voff + sizeof(vh), sizeof(ext));
        if (erebus::has_flag(vh.val_flags, ValFlags::Compressed) &&
            ext.physical_len >= BLOCK_SIZE) {
          ext_lba = ext.physical_lba;
          ext_phys_blocks = ext.physical_len / BLOCK_SIZE;
          leaf_lba = lba;
          leaf_slot_idx = i;
          return;
        }
      }
    }
  }
};

const ZstdTemplate& get_template() noexcept {
  static const ZstdTemplate tmpl{};
  return tmpl;
}

void recompute_tree_checksums_and_sb(MemDisk& disk, std::uint64_t total_blocks,
                                     std::uint64_t target_leaf_lba) noexcept {
  auto raw = disk.raw_bytes(0);
  auto slots = superblock_slot_lbas(total_blocks);
  SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
  if (sb.main_root.empty()) {
    return;
  }

  auto hash_block = [&](std::uint64_t lba) -> Checksum128 {
    return ulib::crypto::Blake3::hash<16>(
        raw.subspan(static_cast<std::size_t>(lba) * BLOCK_SIZE, BLOCK_SIZE));
  };

  auto patch_node = [&](auto&& self, TreePtr& ptr) -> bool {
    if (ptr.empty() || ptr.lba >= total_blocks || ptr.level >= 16) {
      return false;
    }

    if (ptr.level == 0) {
      if (ptr.lba == target_leaf_lba) {
        ptr.checksum = hash_block(ptr.lba);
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
      ptr.checksum = hash_block(ptr.lba);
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

void fuzz_volume_zstd_framing(FuzzedDataProvider& fdp) noexcept {
  const auto& tmpl = get_template();
  if (tmpl.ext_lba == 0 || tmpl.ext_phys_blocks == 0) {
    return;
  }

  MemDisk disk{tmpl.total_blocks};
  disk.load_image(tmpl.img);
  auto raw = disk.raw_bytes(0);

  std::size_t ext_bytes = static_cast<std::size_t>(tmpl.ext_phys_blocks) * BLOCK_SIZE;
  std::size_t ext_off = static_cast<std::size_t>(tmpl.ext_lba) * BLOCK_SIZE;

  bool overwrite_header = fdp.ConsumeBool();
  bool fix_ext_csum = fdp.ConsumeBool();
  bool mutate_codec = fdp.ConsumeBool();
  std::uint8_t new_codec = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 15);
  std::uint64_t read_off = fdp.ConsumeIntegralInRange<std::uint64_t>(0, tmpl.file_size + 64);
  std::size_t read_len = fdp.ConsumeIntegralInRange<std::size_t>(0, 20000);
  std::vector<std::byte> payload = fdp.ConsumeRemainingBytes<std::byte>();

  if (overwrite_header) {
    std::size_t n = std::min(payload.size(), ext_bytes);
    if (n > 0) {
      std::memcpy(raw.data() + ext_off, payload.data(), n);
    }
  } else {
    // Preserve valid header so the fuzzer reaches chunk offset & Zstd decoder branches.
    std::size_t n = std::min(payload.size(), ext_bytes > 16 ? ext_bytes - 16 : 0);
    if (n > 0) {
      std::memcpy(raw.data() + ext_off + 16, payload.data(), n);
    }
  }

  if (fix_ext_csum || mutate_codec) {
    LeafSlot s{};
    std::size_t soff = static_cast<std::size_t>(tmpl.leaf_lba) * BLOCK_SIZE + sizeof(NodeHeader) +
                       tmpl.leaf_slot_idx * sizeof(LeafSlot);
    std::memcpy(&s, raw.data() + soff, sizeof(s));
    std::size_t voff = static_cast<std::size_t>(tmpl.leaf_lba) * BLOCK_SIZE + s.val_offset;
    ExtentPtr ext{};
    std::memcpy(&ext, raw.data() + voff + sizeof(ValHeader), sizeof(ext));
    if (mutate_codec) {
      ext.codec_and_crypto =
          pack_codec_and_crypto(static_cast<CompressionCodec>(new_codec), extent_encryption(ext));
    }

    if (fix_ext_csum) {
      ext.checksum = ulib::crypto::Blake3::hash<16>(raw.subspan(ext_off, ext_bytes));
    }

    std::memcpy(raw.data() + voff + sizeof(ValHeader), &ext, sizeof(ext));
    recompute_tree_checksums_and_sb(disk, tmpl.total_blocks, tmpl.leaf_lba);
  }

  disk.sync_durable();

  TrackingCache cache{};
  DetRuntime rt{456};
  {
    HostVolume vol{disk, cache, rt};
    if (vol.mount()) {
      std::vector<std::byte> out(read_len, std::byte{0});
      (void)vol.read(tmpl.ino, read_off, out);
      (void)vol.fsck();
    }
  }

  if (cache.live_allocs != 0 || cache.live_bytes != 0) {
    std::fprintf(stderr, "PageCache leak in fuzz_orbis_zstd: %zu allocs / %zu bytes\n",
                 cache.live_allocs, cache.live_bytes);
    std::abort();
  }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fdp(data, size);
  const std::uint8_t mode = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 4);

  if (mode == 0) {
    // Hostile Zstd frame decompression across boundary output capacities.
    static constexpr std::size_t CAPS[] = {0, 1, 15, 64, 4095, 4096, 65536};
    std::size_t dst_cap = CAPS[fdp.ConsumeIntegralInRange<std::size_t>(0, 6)];
    std::vector<std::byte> src = fdp.ConsumeRemainingBytes<std::byte>();
    std::vector<std::byte> dst(dst_cap, std::byte{0});
    auto r = zstd::decompress_block(src, dst);
    if (r && *r > dst_cap) {
      std::fprintf(stderr, "Zstd decompress returned %zu > dst_cap %zu\n", *r, dst_cap);
      std::abort();
    }
  } else if (mode == 1) {
    // Compress -> decompress round-trip differential (with/without XXH64 checksum).
    bool emit_csum = fdp.ConsumeBool();
    std::size_t shrink = fdp.ConsumeIntegralInRange<std::size_t>(0, 64);
    std::vector<std::byte> src = fdp.ConsumeRemainingBytes<std::byte>();
    if (src.size() > zstd::CHUNK_BYTES) {
      src.resize(zstd::CHUNK_BYTES);
    }

    std::size_t comp_cap = src.size() + (src.size() / 64) + 128;
    if (shrink > 0 && comp_cap > shrink) {
      comp_cap -= shrink;
    }

    std::vector<std::byte> comp(comp_cap, std::byte{0});
    if (auto clen = zstd::compress_block(src, comp, emit_csum)) {
      if (*clen > comp_cap) {
        std::abort();
      }

      std::vector<std::byte> out(src.size(), std::byte{0});
      auto dlen = zstd::decompress_block(std::span<const std::byte>{comp.data(), *clen}, out);
      if (!dlen || *dlen != src.size() ||
          (!src.empty() && std::memcmp(src.data(), out.data(), src.size()) != 0)) {
        std::fprintf(stderr, "Zstd round-trip mismatch (src=%zu clen=%zu csum=%d)\n", src.size(),
                     *clen, emit_csum ? 1 : 0);
        std::abort();
      }
    }
  } else if (mode == 2) {
    // 4 KiB incompressibility gate boundary cases.
    std::vector<std::byte> buf = fdp.ConsumeRemainingBytes<std::byte>();
    if (buf.size() > zstd::CHUNK_BYTES) {
      buf.resize(zstd::CHUNK_BYTES);
    }

    (void)zstd::passes_incompressibility_gate(buf);
    (void)passes_incompressibility_gate(CompressionCodec::Zstd, buf);
  } else if (mode == 3) {
    fuzz_volume_zstd_framing(fdp);
  } else {
    // Central codec dispatch across valid and unknown CompressionCodec IDs.
    auto codec = static_cast<CompressionCodec>(fdp.ConsumeIntegral<std::uint8_t>());
    std::size_t dst_cap = fdp.ConsumeIntegralInRange<std::size_t>(0, 4096);
    std::vector<std::byte> src = fdp.ConsumeRemainingBytes<std::byte>();
    if (src.size() > COMPRESS_CHUNK_BYTES) {
      src.resize(COMPRESS_CHUNK_BYTES);
    }

    std::vector<std::byte> dst(dst_cap, std::byte{0});
    (void)compress_chunk(codec, src, dst);
    (void)decompress_chunk(codec, src, dst);
  }

  return 0;
}