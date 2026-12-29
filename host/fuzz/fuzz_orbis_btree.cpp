#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fuzzer/FuzzedDataProvider.h>
#include <map>
#include <span>
#include <vector>

import std;
import erebus.crypto;
import erebus.host.disk;
import erebus.orbis;

namespace {
using namespace orbis;
using host::MemDisk;
using host::TrackingCache;

struct BumpAlloc {
  std::uint64_t next{1};
  std::uint64_t limit{128};
  bool dup{false};
  std::uint64_t fail_after{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t allocs{0};

  [[nodiscard]] Result<MetaNodeAlloc> alloc_node() noexcept {
    if (allocs >= fail_after) {
      return std::unexpected(FsError::IoError);
    }

    std::uint64_t need = dup ? 2u : 1u;
    if (next > limit || need > limit - next) {
      return std::unexpected(FsError::NoSpace);
    }

    ++allocs;
    std::uint64_t lba = next;
    next += need;
    return MetaNodeAlloc{
        .lba = lba,
        .mirror_lba = dup ? (lba + 1) : 0,
        .mirror_device_id = 0,
        .cross_dev = false,
        .same_dev_dup = dup,
    };
  }

  [[nodiscard]] Result<void> free_node(const TreePtr&) noexcept { return {}; }
};

void fuzz_hostile_tree_pages(FuzzedDataProvider& fdp) noexcept {
  constexpr std::uint64_t BLOCKS = 32;
  MemDisk disk{BLOCKS};
  TrackingCache cache{};
  bool dup_meta = fdp.ConsumeBool();
  bool fix_checksums = fdp.ConsumeBool();
  std::uint8_t root_level = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 20);
  std::uint64_t root_lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, BLOCKS + 4);
  std::uint8_t root_flags = fdp.ConsumeIntegral<std::uint8_t>();
  std::uint32_t root_byte_len = fdp.ConsumeBool() ? BLOCK_SIZE : fdp.ConsumeIntegral<std::uint32_t>();
  std::uint64_t root_gen = fdp.ConsumeIntegral<std::uint64_t>();
  std::uint64_t root_mirror_lba = fdp.ConsumeIntegralInRange<std::uint64_t>(0, BLOCKS + 4);

  auto raw = disk.raw_bytes(0);
  std::size_t fill_pages = fdp.ConsumeIntegralInRange<std::size_t>(0, 8);
  for (std::size_t p = 1; p <= fill_pages && p < BLOCKS; ++p) {
    bool craft_header = fdp.ConsumeBool();
    std::size_t base = p * BLOCK_SIZE;
    if (craft_header) {
      NodeHeader hdr{};
      hdr.magic = fdp.ConsumeBool() ? NODE_MAGIC : fdp.ConsumeIntegral<std::uint32_t>();
      hdr.level = fdp.ConsumeIntegralInRange<std::uint16_t>(0, 18);
      hdr.item_count = fdp.ConsumeIntegralInRange<std::uint16_t>(0, 150);
      hdr.generation = root_gen;
      hdr.self_lba = fdp.ConsumeBool() ? p : fdp.ConsumeIntegralInRange<std::uint64_t>(0, BLOCKS + 4);
      hdr.free_offset = fdp.ConsumeIntegralInRange<std::uint16_t>(0, BLOCK_SIZE + 64);
      hdr.data_offset = fdp.ConsumeIntegralInRange<std::uint16_t>(0, BLOCK_SIZE + 64);
      std::memcpy(raw.data() + base, &hdr, sizeof(hdr));
      std::size_t body_n = fdp.ConsumeIntegralInRange<std::size_t>(0, 512);
      auto body = fdp.ConsumeBytes<std::byte>(body_n);
      if (!body.empty()) {
        std::memcpy(raw.data() + base + sizeof(hdr), body.data(),
                    std::min(body.size(), BLOCK_SIZE - sizeof(hdr)));
      }
    } else {
      auto body = fdp.ConsumeBytes<std::byte>(std::min<std::size_t>(512, fdp.remaining_bytes()));
      if (!body.empty()) {
        std::memcpy(raw.data() + base, body.data(), body.size());
      }
    }
  }
  disk.sync_durable();

  TreePtr root{};
  root.lba = root_lba;
  root.level = root_level;
  root.flags = root_flags;
  root.byte_len = root_byte_len;
  root.generation = root_gen;
  root.mirror_lba = root_mirror_lba;
  if (fix_checksums && root_lba < BLOCKS) {
    root.checksum = disk.block_hash128(root_lba);
  } else {
    fdp.ConsumeData(root.checksum.data(), root.checksum.size());
  }

  BlockCache<MemDisk, TrackingCache> bcache{disk, cache, 32};
  CowBTree<MemDisk, TrackingCache> tree{disk, cache, bcache};
  tree.set_dup_meta(dup_meta);

  std::array<std::byte, BLOCK_SIZE> val_buf{};
  Key probe{fdp.ConsumeIntegralInRange<std::uint64_t>(0, 10),
            fdp.ConsumeIntegralInRange<std::uint64_t>(0, 10), 0, 0, RecordType::Inode,
            KeyFlags::None};
  (void)tree.get(root, probe, val_buf);

  std::size_t visited = 0;
  (void)tree.scan_range(root, Key{}, Key{UINT64_MAX, UINT64_MAX, UINT32_MAX, UINT16_MAX,
                                         RecordType::Rmap, KeyFlags::None},
                        [&](const Key&, std::span<const std::byte>) noexcept {
                          return ++visited < 64;
                        });

  std::size_t nodes_seen = 0;
  (void)tree.verify_tree(root, fdp.ConsumeBool());
  (void)tree.walk_tree(
      root, [&](const TreePtr&) noexcept -> Result<bool> { return ++nodes_seen < 64; },
      [&](const Key&, std::span<const std::byte>) noexcept -> Result<bool> {
        return ++visited < 128;
      });

  BumpAlloc alloc{.next = 10, .limit = BLOCKS, .dup = dup_meta};
  std::array<std::byte, 16> ins_val{};
  (void)tree.put(root, probe, ins_val, root_gen + 1, alloc);
  (void)tree.erase(root, probe, root_gen + 2, alloc);

  if (cache.live_allocs != 0 && cache.live_bytes == 0) {
    std::abort();
  }
}

void fuzz_stateful_btree_diff(FuzzedDataProvider& fdp) noexcept {
  constexpr std::uint64_t BLOCKS = 256;
  MemDisk disk{BLOCKS};
  TrackingCache cache{};
  bool dup_meta = fdp.ConsumeBool();
  bool inject_faults = fdp.ConsumeBool();

  {
    BlockCache<MemDisk, TrackingCache> bcache{disk, cache, 64};
    CowBTree<MemDisk, TrackingCache> tree{disk, cache, bcache};
    tree.set_dup_meta(dup_meta);

    BumpAlloc alloc{.next = 1, .limit = BLOCKS, .dup = dup_meta};
    TreePtr root{};
    std::map<Key, std::vector<std::byte>> model{};
    std::uint64_t gen = 1;

    std::size_t ops = fdp.ConsumeIntegralInRange<std::size_t>(1, 48);
    for (std::size_t i = 0; i < ops && fdp.remaining_bytes() > 0; ++i) {
      std::uint8_t op = fdp.ConsumeIntegralInRange<std::uint8_t>(0, 3);
      Key k{};
      k.object_id = fdp.ConsumeIntegralInRange<std::uint64_t>(1, 8);
      k.offset_or_hash = fdp.ConsumeIntegralInRange<std::uint64_t>(0, 32);
      k.record_type = static_cast<RecordType>(fdp.ConsumeIntegralInRange<std::uint8_t>(1, 15));

      if (inject_faults && fdp.ConsumeIntegralInRange<int>(0, 7) == 0) {
        disk.fail_writes_after(fdp.ConsumeIntegralInRange<std::uint64_t>(0, 2));
      } else {
        disk.clear_faults();
      }

      if (op == 0) {
        std::size_t len = fdp.ConsumeIntegralInRange<std::size_t>(0, 128);
        std::vector<std::byte> val = fdp.ConsumeBytes<std::byte>(len);
        TreePtr saved = root;
        auto r = tree.put(root, k, val, ++gen, alloc);
        if (r) {
          root = *r;
          model[k] = std::move(val);
        } else {
          root = saved;
        }
      } else if (op == 1) {
        TreePtr saved = root;
        auto r = tree.erase(root, k, ++gen, alloc);
        if (r) {
          root = *r;
          model.erase(k);
        } else {
          root = saved;
        }
      } else if (op == 2) {
        std::array<std::byte, 256> out{};
        disk.clear_faults();
        auto r = tree.get(root, k, out);
        auto it = model.find(k);
        if (it == model.end()) {
          if (r.has_value()) {
            std::fprintf(stderr, "CowBTree ghost key found\n");
            std::abort();
          }
        } else if (!inject_faults) {
          if (!r || *r != it->second.size() ||
              (it->second.size() > 0 &&
               std::memcmp(out.data(), it->second.data(), it->second.size()) != 0)) {
            std::fprintf(stderr, "CowBTree value mismatch against std::map model\n");
            std::abort();
          }
        }
      } else {
        disk.clear_faults();
        std::size_t cnt = 0;
        (void)tree.scan_range(root, Key{},
                              Key{UINT64_MAX, UINT64_MAX, UINT32_MAX, UINT16_MAX,
                                  RecordType::Rmap, KeyFlags::None},
                              [&](const Key&, std::span<const std::byte>) noexcept {
                                ++cnt;
                                return true;
                              });
        if (!inject_faults && cnt != model.size()) {
          std::fprintf(stderr, "CowBTree scan count %zu != model %zu\n", cnt, model.size());
          std::abort();
        }
      }
    }
  }

  if (cache.live_allocs != 0 || cache.live_bytes != 0) {
    std::fprintf(stderr, "PageCache leak in fuzz_orbis_btree: %zu allocs / %zu bytes\n",
                 cache.live_allocs, cache.live_bytes);
    std::abort();
  }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  FuzzedDataProvider fdp(data, size);
  if (fdp.ConsumeBool()) {
    fuzz_hostile_tree_pages(fdp);
  } else {
    fuzz_stateful_btree_diff(fdp);
  }

  return 0;
}
