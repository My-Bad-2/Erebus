// Orbis filesystem tests: format/mount, inline/multi-block/shadow extents, truncate, dirs,
// symlink/rename, CowBTree splits/collapse, epoch-deferred reclamation, ENOSPC reserve,
// WAL/superblock crash recovery, rollback atomicity, corruption detection, and feature flags.
#include <cstring>
#include <macros/ktest.hpp>

import std;
import erebus.orbis;
import erebus.ktest.user;

namespace user::testing {
namespace {
using namespace orbis;

constexpr std::uint32_t TEST_SECTOR_SIZE = 512;
constexpr std::uint64_t TEST_BLOCKS = 256;  // 1 MiB volume

struct TestDisk {
  std::byte* volatile_img{nullptr};
  std::byte* durable_img{nullptr};
  std::uint64_t total_secs{0};
  std::uint32_t sec_sz{TEST_SECTOR_SIZE};
  std::uint64_t io_fail_after{std::numeric_limits<std::uint64_t>::max()};
  std::uint64_t read_ops{0};
  std::uint64_t write_ops{0};
  std::uint64_t discard_ops{0};

  explicit TestDisk(std::uint64_t blocks = TEST_BLOCKS) noexcept
      : total_secs{blocks * (BLOCK_SIZE / TEST_SECTOR_SIZE)} {
    std::size_t bytes = static_cast<std::size_t>(total_secs) * sec_sz;
    volatile_img = new std::byte[bytes]{};
    durable_img = new std::byte[bytes]{};
  }

  ~TestDisk() noexcept {
    delete[] volatile_img;
    delete[] durable_img;
  }

  TestDisk(const TestDisk&) = delete;
  TestDisk& operator=(const TestDisk&) = delete;

  [[nodiscard]] std::size_t byte_size() const noexcept {
    return static_cast<std::size_t>(total_secs) * sec_sz;
  }

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return sec_sz; }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return total_secs; }

  [[nodiscard]] Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                          std::span<std::byte> out) noexcept {
    std::size_t byte_len = static_cast<std::size_t>(count) * sec_sz;
    if (lba > total_secs || count > total_secs - lba || byte_len > out.size()) {
      return std::unexpected(FsError::OutOfBounds);
    }
    ++read_ops;
    std::memcpy(out.data(), volatile_img + lba * sec_sz, byte_len);
    return {};
  }

  [[nodiscard]] Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                           std::span<const std::byte> in, bool fua) noexcept {
    if (write_ops >= io_fail_after) {
      return std::unexpected(FsError::IoError);
    }
    std::size_t byte_len = static_cast<std::size_t>(count) * sec_sz;
    if (lba > total_secs || count > total_secs - lba || byte_len > in.size()) {
      return std::unexpected(FsError::OutOfBounds);
    }
    ++write_ops;
    std::memcpy(volatile_img + lba * sec_sz, in.data(), byte_len);
    if (fua) {
      std::memcpy(durable_img + lba * sec_sz, in.data(), byte_len);
    }
    return {};
  }

  [[nodiscard]] Result<void> flush() noexcept {
    std::memcpy(durable_img, volatile_img, byte_size());
    return {};
  }

  [[nodiscard]] Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    if (lba > total_secs || count > total_secs - lba) {
      return std::unexpected(FsError::OutOfBounds);
    }
    ++discard_ops;
    std::memset(volatile_img + lba * sec_sz, 0, static_cast<std::size_t>(count) * sec_sz);
    return {};
  }

  void simulate_power_loss() noexcept { std::memcpy(volatile_img, durable_img, byte_size()); }

  void flip_bit(std::uint64_t block_lba, std::size_t byte_off, std::uint8_t mask = 0x01) noexcept {
    std::size_t off = static_cast<std::size_t>(block_lba) * BLOCK_SIZE + byte_off;
    volatile_img[off] ^= std::byte{mask};
    durable_img[off] ^= std::byte{mask};
  }

  void clear_fault() noexcept { io_fail_after = std::numeric_limits<std::uint64_t>::max(); }

  template <typename T>
  void write_struct_durable(std::uint64_t block_lba, const T& obj) noexcept {
    std::size_t off = static_cast<std::size_t>(block_lba) * BLOCK_SIZE;
    std::memcpy(volatile_img + off, &obj, sizeof(obj));
    std::memcpy(durable_img + off, &obj, sizeof(obj));
  }

  template <typename T>
  [[nodiscard]] T read_struct(std::uint64_t block_lba) const noexcept {
    T obj{};
    std::memcpy(&obj, volatile_img + static_cast<std::size_t>(block_lba) * BLOCK_SIZE, sizeof(obj));
    return obj;
  }

  void shrink_blocks(std::uint64_t new_blocks) noexcept {
    total_secs = new_blocks * (BLOCK_SIZE / sec_sz);
  }
};

struct TrackingCache {
  std::size_t live_allocs{0};
  std::size_t live_bytes{0};

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept {
    auto* p = new (std::align_val_t{BLOCK_SIZE}) std::byte[bytes];
    if (p != nullptr) {
      ++live_allocs;
      live_bytes += bytes;
    }
    return p;
  }

  void free_aligned(std::byte* ptr, std::size_t bytes) noexcept {
    if (ptr != nullptr) {
      --live_allocs;
      live_bytes -= bytes;
      operator delete[](ptr, std::align_val_t{BLOCK_SIZE});
    }
  }
};

struct TestRuntime {
  std::uint64_t clock_ns{1'000'000};
  std::uint64_t rng_state{0x9E3779B97F4A7C15ul};

  [[nodiscard]] std::uint64_t now_ns() noexcept { return clock_ns += 1000; }

  void fill_random(std::span<std::byte> out) noexcept {
    for (std::byte& b : out) {
      rng_state = rng_state * 6364136223846793005ul + 1442695040888963407ul;
      b = static_cast<std::byte>(rng_state >> 56);
    }
  }
};

static_assert(BlockTransport<TestDisk>);
static_assert(PageCacheBackend<TrackingCache>);
static_assert(PlatformRuntime<TestRuntime>);

using TestVol = Volume<TestDisk, TrackingCache, TestRuntime>;

void fill_pattern(std::span<std::byte> buf, std::uint8_t seed) noexcept {
  for (std::size_t i = 0; i < buf.size(); ++i) {
    buf[i] = static_cast<std::byte>((i * 37u + seed) & 0xFFu);
  }
}

struct SimpleBumpAlloc {
  TestDisk& disk;
  std::uint64_t next{16};
  std::uint64_t freed{0};

  [[nodiscard]] Result<MetaNodeAlloc> alloc_node() noexcept {
    if (next >= disk.total_sectors() / (BLOCK_SIZE / TEST_SECTOR_SIZE)) {
      return std::unexpected(FsError::NoSpace);
    }

    return MetaNodeAlloc{.lba = next++};
  }

  [[nodiscard]] Result<void> free_node(const TreePtr&) noexcept {
    ++freed;
    return {};
  }
};
}  // namespace

KTEST(Orbis, format_mount_and_statfs) {
  TestDisk disk{};
  TrackingCache cache{};
  TestRuntime rt{};

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format({.label = "erebus-root"}).has_value());
    KEXPECT(vol.is_mounted());
    KEXPECT(!vol.is_read_only());
    KEXPECT_STREQ(vol.label(), "erebus-root");
    KEXPECT(vol.fsck().has_value());

    auto slots = superblock_slot_lbas(TEST_BLOCKS);
    for (std::uint64_t slot : slots) {
      auto sb = disk.read_struct<SuperBlock>(slot);
      KEXPECT(verify_superblock_checksum(sb));
      KEXPECT_EQ(sb.magic, SUPERBLOCK_MAGIC);
      KEXPECT_EQ(sb.generation, 1u);
      KEXPECT_EQ(sb.next_object_id, FIRST_USER_INODE_ID);
    }

    auto st = vol.statfs();
    KREQUIRE(st.has_value());
    KEXPECT_EQ(st->total_blocks, TEST_BLOCKS);
    KEXPECT(st->reserved_blocks > 0u);
    KEXPECT_EQ(st->user_free_blocks + st->reserved_blocks, st->free_blocks);
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT_STREQ(vol.label(), "erebus-root");
    auto root = vol.stat(ROOT_INODE_ID);
    KREQUIRE(root.has_value());
    KEXPECT(root->is_dir());
    KEXPECT(vol.fsck().has_value());
  }

  // Only the 3 long-lived Volume pages (2 free lists + WAL stage) exist per Volume, freed on dtor.
  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, inline_promotion_multiblock_and_shadow_slicing) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  // Inline file <= 2 KiB.
  auto f_inline = vol.create_file(ROOT_INODE_ID, "small.txt");
  KREQUIRE(f_inline.has_value());
  std::array<std::byte, 600> small_in{};
  fill_pattern(small_in, 11);
  KREQUIRE_EQ(*vol.write(*f_inline, 0, small_in), small_in.size());
  auto st_in = vol.stat(*f_inline);
  KREQUIRE(st_in.has_value());
  KEXPECT_EQ(st_in->blocks, 0u);
  KEXPECT_EQ(st_in->size, small_in.size());

  // fallocate() on an existing inline file must preserve its inline data.
  KREQUIRE(vol.fallocate(*f_inline, 4096, 8192).has_value());
  std::array<std::byte, 600> small_out{};
  KREQUIRE_EQ(*vol.read(*f_inline, 0, small_out), small_out.size());
  KEXPECT_EQ(std::memcmp(small_in.data(), small_out.data(), small_in.size()), 0);
  std::array<std::byte, 4096> zero_out{};
  KREQUIRE_EQ(*vol.read(*f_inline, 4096, zero_out), zero_out.size());
  for (std::byte b : zero_out) {
    KREQUIRE_EQ(b, std::byte{0});
  }

  // Multi-block 64 KiB write + 4 KiB shadow extent slicing in the middle.
  auto f_big = vol.create_file(ROOT_INODE_ID, "big.bin");
  KREQUIRE(f_big.has_value());
  constexpr std::size_t BIG_SIZE = 16 * BLOCK_SIZE;  // 64 KiB
  auto* big_in = new std::byte[BIG_SIZE];
  auto* big_out = new std::byte[BIG_SIZE];
  KREQUIRE(big_in != nullptr && big_out != nullptr);
  fill_pattern({big_in, BIG_SIZE}, 42);
  KREQUIRE_EQ(*vol.write(*f_big, 0, {big_in, BIG_SIZE}), BIG_SIZE);

  // Overwrite 4 KiB slice at offset 20 KiB and partial slice across 40 KiB.
  std::array<std::byte, BLOCK_SIZE> patch{};
  fill_pattern(patch, 99);
  KREQUIRE_EQ(*vol.write(*f_big, 5 * BLOCK_SIZE, patch), patch.size());
  std::memcpy(big_in + 5 * BLOCK_SIZE, patch.data(), patch.size());

  std::array<std::byte, 700> partial{};
  fill_pattern(partial, 177);
  KREQUIRE_EQ(*vol.write(*f_big, 10 * BLOCK_SIZE + 500, partial), partial.size());
  std::memcpy(big_in + 10 * BLOCK_SIZE + 500, partial.data(), partial.size());

  KREQUIRE_EQ(*vol.read(*f_big, 0, {big_out, BIG_SIZE}), BIG_SIZE);
  KEXPECT_EQ(std::memcmp(big_in, big_out, BIG_SIZE), 0);

  // Sparse hole read returns zeroes without disturbing adjacent data.
  auto f_sparse = vol.create_file(ROOT_INODE_ID, "sparse.bin");
  KREQUIRE(f_sparse.has_value());
  KREQUIRE_EQ(*vol.write(*f_sparse, 8 * BLOCK_SIZE, patch), patch.size());
  KREQUIRE_EQ(*vol.read(*f_sparse, 0, zero_out), zero_out.size());
  for (std::byte b : zero_out) {
    KREQUIRE_EQ(b, std::byte{0});
  }

  KEXPECT(vol.fsck().has_value());
  delete[] big_in;
  delete[] big_out;
}

KTEST(Orbis, truncate_tail_zeroing_and_straddling_extents) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  auto f = vol.create_file(ROOT_INODE_ID, "trunc.bin");
  KREQUIRE(f.has_value());

  constexpr std::size_t SIZE = 16 * BLOCK_SIZE;
  auto* buf = new std::byte[SIZE];
  KREQUIRE(buf != nullptr);
  fill_pattern({buf, SIZE}, 77);
  KREQUIRE_EQ(*vol.write(*f, 0, {buf, SIZE}), SIZE);

  // Overflow guard on write.
  KEXPECT_EQ(vol.write(*f, std::numeric_limits<std::uint64_t>::max() - 4,
                       std::span<const std::byte>{buf, 16})
                 .error(),
             FsError::OutOfBounds);

  // Shrink mid-extent to unaligned 5000 B, then re-extend back to 64 KiB.
  constexpr std::size_t SHRINK_TO = 5000;
  KREQUIRE(vol.truncate(*f, SHRINK_TO).has_value());
  KREQUIRE(vol.truncate(*f, SIZE).has_value());

  auto* readback = new std::byte[SIZE];
  KREQUIRE(readback != nullptr);
  KREQUIRE_EQ(*vol.read(*f, 0, {readback, SIZE}), SIZE);
  KEXPECT_EQ(std::memcmp(buf, readback, SHRINK_TO), 0);
  for (std::size_t i = SHRINK_TO; i < SIZE; ++i) {
    KREQUIRE_EQ(readback[i], std::byte{0});
  }

  KREQUIRE(vol.truncate(*f, 0).has_value());
  auto st = vol.stat(*f);
  KREQUIRE(st.has_value());
  KEXPECT_EQ(st->size, 0u);
  KEXPECT_EQ(st->blocks, 0u);
  KEXPECT(vol.fsck().has_value());

  delete[] buf;
  delete[] readback;
}

KTEST(Orbis, directories_readdir_symlink_and_rename) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  // Name validation.
  std::array<char, MAX_NAME_LEN + 1> too_long{};
  too_long.fill('a');
  KEXPECT_EQ(vol.create_file(ROOT_INODE_ID, {too_long.data(), too_long.size()}).error(),
             FsError::NameTooLong);
  KEXPECT_EQ(vol.create_file(ROOT_INODE_ID, "bad/name").error(), FsError::InvalidArgument);
  KEXPECT_EQ(vol.create_file(ROOT_INODE_ID, "..").error(), FsError::InvalidArgument);

  auto d1 = vol.mkdir(ROOT_INODE_ID, "d1");
  auto d2 = vol.mkdir(ROOT_INODE_ID, "d2");
  auto d1_sub = vol.mkdir(*d1, "sub");
  KREQUIRE(d1.has_value() && d2.has_value() && d1_sub.has_value());

  auto f1 = vol.create_file(*d1, "alpha");
  auto f2 = vol.create_file(*d1, "beta");
  auto f3 = vol.create_file(*d1, "gamma");
  KREQUIRE(f1.has_value() && f2.has_value() && f3.has_value());

  // Resume readdir deterministically across an interleaved unlink + create.
  std::uint64_t next_seq = 0;
  std::size_t seen = 0;
  KREQUIRE(vol.readdir(*d1, 0,
                       [&](const DirEntryView& e) noexcept {
                         next_seq = e.dir_seq + 1;
                         ++seen;
                         return false;
                       })
               .has_value());
  KEXPECT_EQ(seen, 1u);
  KREQUIRE(vol.create_file(*d1, "delta").has_value());
  KREQUIRE(vol.unlink(*d1, "beta").has_value());

  std::size_t rest = 0;
  KREQUIRE(vol.readdir(*d1, next_seq,
                       [&](const DirEntryView&) noexcept {
                         ++rest;
                         return true;
                       })
               .has_value());
  KEXPECT_EQ(rest, 3u);  // sub/gamma/delta (or remaining untouched + newly created)

  // Symlink / readlink.
  auto lnk = vol.symlink(ROOT_INODE_ID, "link", "/d1/alpha");
  KREQUIRE(lnk.has_value());
  std::array<char, 64> target{};
  auto tlen = vol.readlink(*lnk, target);
  KREQUIRE(tlen.has_value());
  KEXPECT_STREQ(std::string_view(target.data(), *tlen), "/d1/alpha");

  // Rename: same-dir, cross-dir, overwrite file, reject non-empty dir / mismatch / ancestor cycle.
  KREQUIRE(vol.rename(*d1, "alpha", *d1, "alpha2").has_value());
  KEXPECT_EQ(*vol.lookup(*d1, "alpha2"), *f1);
  KREQUIRE(vol.rename(*d1, "alpha2", *d2, "moved").has_value());
  KEXPECT_EQ(*vol.lookup(*d2, "moved"), *f1);

  KEXPECT_EQ(vol.rename(*d2, "moved", ROOT_INODE_ID, "d1").error(), FsError::IsDirectory);
  KEXPECT_EQ(vol.rename(ROOT_INODE_ID, "d1", *d2, "moved").error(), FsError::NotDirectory);
  KEXPECT_EQ(vol.rename(ROOT_INODE_ID, "d1", *d1_sub, "cycle").error(), FsError::InvalidArgument);

  auto f_dst = vol.create_file(*d2, "dst");
  KREQUIRE(f_dst.has_value());
  KREQUIRE(vol.rename(*d2, "moved", *d2, "dst").has_value());
  KEXPECT_EQ(*vol.lookup(*d2, "dst"), *f1);

  // Reject non-empty rmdir and overwrite of non-empty dir.
  KEXPECT_EQ(vol.rmdir(ROOT_INODE_ID, "d1").error(), FsError::DirectoryNotEmpty);
  auto empty_d = vol.mkdir(ROOT_INODE_ID, "empty");
  KREQUIRE(empty_d.has_value());
  KEXPECT_EQ(vol.rename(ROOT_INODE_ID, "empty", ROOT_INODE_ID, "d1").error(),
             FsError::DirectoryNotEmpty);
  KREQUIRE(vol.rename(ROOT_INODE_ID, "d1", ROOT_INODE_ID, "empty").has_value());
  KEXPECT_EQ(*vol.lookup(ROOT_INODE_ID, "empty"), *d1);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, cow_btree_splits_and_root_collapse) {
  TestDisk disk{1024};
  TrackingCache cache{};
  SimpleBumpAlloc alloc{disk};
  CowBTree<TestDisk, TrackingCache> tree{disk, cache};

  auto root = tree.create_empty_root(1, alloc);
  KREQUIRE(root.has_value());

  // 2000-byte values force 3-way leaf splits and multi-level internal nodes.
  std::array<std::byte, 2000> payload{};
  constexpr std::uint64_t N = 24;
  for (std::uint64_t i = 0; i < N; ++i) {
    fill_pattern(payload, static_cast<std::uint8_t>(i));
    Key k{FIRST_USER_INODE_ID + i, 0, 0, 0, RecordType::InlineData, KeyFlags::None};
    auto next = tree.put(*root, k, payload, 1, alloc);
    KREQUIRE(next.has_value());
    root = *next;
  }
  KEXPECT(root->level >= 1u);
  KEXPECT(tree.verify_tree(*root).has_value());

  // Erase every key and verify the root collapses back to level 0.
  for (std::uint64_t i = 0; i < N; ++i) {
    Key k{FIRST_USER_INODE_ID + i, 0, 0, 0, RecordType::InlineData, KeyFlags::None};
    auto next = tree.erase(*root, k, 2, alloc);
    KREQUIRE(next.has_value());
    root = *next;
  }
  KEXPECT_EQ(root->level, 0u);
  KEXPECT(tree.verify_tree(*root).has_value());
  KEXPECT_EQ(cache.live_allocs, 0u);
}

KTEST(Orbis, epoch_reclamation_and_enospc_reserve) {
  TestDisk disk{TEST_BLOCKS};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  std::array<std::byte, 4 * BLOCK_SIZE> data{};
  fill_pattern(data, 55);

  // Write + sync + unlink > 4x total volume capacity (1 MiB) to prove block + alloc_root reuse.
  for (int iter = 0; iter < 300; ++iter) {
    auto f = vol.create_file(ROOT_INODE_ID, "churn");
    KREQUIRE(f.has_value());
    auto w = vol.write(*f, 0, data);
    KREQUIRE(w.has_value());
    KREQUIRE_EQ(*w, data.size());
    KREQUIRE(vol.sync().has_value());
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "churn").has_value());
    KREQUIRE(vol.sync().has_value());
  }
  KEXPECT(vol.fsck().has_value());

  // Fill until user allocation hits NoSpace; unlink + sync must still succeed via ENOSPC reserve.
  auto big = vol.create_file(ROOT_INODE_ID, "fill");
  KREQUIRE(big.has_value());
  std::uint64_t off = 0;
  bool hit_nospace = false;
  for (int i = 0; i < 200; ++i) {
    auto w = vol.write(*big, off, data);
    if (!w) {
      KEXPECT_EQ(w.error(), FsError::NoSpace);
      hit_nospace = true;
      break;
    }
    off += *w;
  }
  KREQUIRE(hit_nospace);
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.unlink(ROOT_INODE_ID, "fill").has_value());
  KREQUIRE(vol.sync().has_value());

  auto st = vol.statfs();
  KREQUIRE(st.has_value());
  KEXPECT(st->user_free_blocks > 100u);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, crash_consistency_wal_and_superblock_recovery) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};

  std::array<std::byte, 4096> payload1{};
  std::array<std::byte, 4096> payload2{};
  fill_pattern(payload1, 13);
  fill_pattern(payload2, 71);

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    // WAL frame 1: fsync() without full sync().
    auto f1 = vol.create_file(ROOT_INODE_ID, "wal1.bin");
    KREQUIRE(f1.has_value());
    KREQUIRE_EQ(*vol.write(*f1, 0, payload1), payload1.size());
    KREQUIRE(vol.fsync().has_value());

    // WAL frame 2: fsync(), then corrupt its tail before power loss.
    auto f2 = vol.create_file(ROOT_INODE_ID, "wal2.bin");
    KREQUIRE(f2.has_value());
    KREQUIRE_EQ(*vol.write(*f2, 0, payload2), payload2.size());
    KREQUIRE(vol.fsync().has_value());

    std::uint64_t wal2_lba = vol.superblock().wal_ring_start_lba + 1;
    disk.flip_bit(wal2_lba, 16, 0xFF);
    disk.simulate_power_loss();
  }

  // Remount: frame 1 must survive, torn frame 2 must be discarded cleanly.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());

    auto f1 = vol.lookup(ROOT_INODE_ID, "wal1.bin");
    KREQUIRE(f1.has_value());
    std::array<std::byte, 4096> out{};
    auto rr = vol.read(*f1, 0, out);
    KREQUIRE(rr.has_value());
    KREQUIRE_EQ(*rr, out.size());
    KEXPECT_EQ(std::memcmp(out.data(), payload1.data(), out.size()), 0);
    KEXPECT_EQ(vol.lookup(ROOT_INODE_ID, "wal2.bin").error(), FsError::NotFound);

    // Sync to gen G+1, then simulate a torn write to slot (G+1)%3 before discard/flush completes;
    // remount must fall back cleanly to durable slot G%3.
    std::uint64_t prev_gen = vol.superblock().generation;
    auto f3 = vol.create_file(ROOT_INODE_ID, "after_wal");
    KREQUIRE(f3.has_value());
    auto slots = superblock_slot_lbas(512);
    std::uint64_t next_slot = slots[(prev_gen + 1) % 3];
    std::byte* pre_sync_durable = new std::byte[disk.byte_size()];
    KREQUIRE(pre_sync_durable != nullptr);
    std::memcpy(pre_sync_durable, disk.durable_img, disk.byte_size());
    KREQUIRE(vol.sync().has_value());
    std::memcpy(disk.durable_img, pre_sync_durable, disk.byte_size());
    delete[] pre_sync_durable;
    disk.simulate_power_loss();
    disk.flip_bit(next_slot, 4, 0xFF);
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());
    KEXPECT(vol.lookup(ROOT_INODE_ID, "wal1.bin").has_value());

    // Inject IoError during sync() after creating a file: retry must succeed cleanly.
    auto staged = vol.create_file(ROOT_INODE_ID, "sync_retry");
    KREQUIRE(staged.has_value());
    disk.io_fail_after = disk.write_ops;
    KEXPECT(!vol.sync().has_value());
    disk.clear_fault();
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.lookup(ROOT_INODE_ID, "sync_retry").has_value());
    KEXPECT(vol.fsck().has_value());
  }

  // Inject IoError during mid-mutation cache eviction on a tiny cache: create_file rolls back.
  {
    TestVol vol{disk, cache, rt, 2};
    KREQUIRE(vol.mount().has_value());
    auto filler = vol.create_file(ROOT_INODE_ID, "evict_seed");
    KREQUIRE(filler.has_value());
    KREQUIRE_EQ(*vol.write(*filler, 0, payload1), payload1.size());
    disk.io_fail_after = disk.write_ops;
    auto failed = vol.create_file(ROOT_INODE_ID, "rollback_me");
    KEXPECT(!failed.has_value());
    disk.clear_fault();
    KEXPECT_EQ(vol.lookup(ROOT_INODE_ID, "rollback_me").error(), FsError::NotFound);
    KEXPECT(vol.fsck().has_value());
  }
}

KTEST(Orbis, corruption_and_feature_flags) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};

  std::uint64_t data_lba = 0;
  std::uint64_t file_ino = 0;
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());
    auto f = vol.create_file(ROOT_INODE_ID, "checked.bin");
    KREQUIRE(f.has_value());
    file_ino = *f;
    std::array<std::byte, BLOCK_SIZE> data{};
    fill_pattern(data, 200);
    KREQUIRE_EQ(*vol.write(*f, 0, data), data.size());
    KREQUIRE(vol.sync().has_value());

    // Locate the first physical block written to the data extent by scanning past the WAL ring.
    std::uint64_t start =
        first_data_lba(vol.superblock().wal_ring_start_lba, vol.superblock().wal_ring_blocks);
    for (std::uint64_t lba = start; lba < vol.superblock().next_alloc_lba; ++lba) {
      std::array<std::byte, BLOCK_SIZE> raw{};
      KREQUIRE(disk.read_sectors(lba * (BLOCK_SIZE / TEST_SECTOR_SIZE),
                                 BLOCK_SIZE / TEST_SECTOR_SIZE, raw)
                   .has_value());
      if (std::memcmp(raw.data(), data.data(), data.size()) == 0) {
        data_lba = lba;
        break;
      }
    }
    KREQUIRE(data_lba != 0u);

    disk.flip_bit(data_lba, 123, 0x04);
    vol.drop_caches();
    std::array<std::byte, BLOCK_SIZE> out{};
    KEXPECT_EQ(vol.read(file_ino, 0, out).error(), FsError::ChecksumMismatch);

    // Flip bit back and corrupt the main_root B-tree node.
    disk.flip_bit(data_lba, 123, 0x04);
    disk.flip_bit(vol.superblock().main_root.lba, 32, 0x80);
    KEXPECT_EQ(vol.fsck().error(), FsError::ChecksumMismatch);
    disk.flip_bit(vol.superblock().main_root.lba, 32, 0x80);
  }

  // Unknown ro_compat flag -> read-only mount.
  auto slots = superblock_slot_lbas(512);
  SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
  SuperBlock best = sb;
  for (std::uint64_t slot : slots) {
    SuperBlock cand = disk.read_struct<SuperBlock>(slot);
    if (verify_superblock_checksum(cand) && cand.generation > best.generation) {
      best = cand;
    }
  }
  SuperBlock ro_sb = best;
  ro_sb.ro_compat_flags |= (1ul << 60);
  ro_sb.sb_checksum = compute_superblock_checksum(ro_sb);
  for (std::uint64_t slot : slots) {
    disk.write_struct_durable(slot, ro_sb);
  }
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.is_read_only());
    KEXPECT_EQ(vol.create_file(ROOT_INODE_ID, "nope").error(), FsError::ReadOnlyVolume);
  }

  // Unknown incompat flag -> refuse mount.
  SuperBlock inc_sb = best;
  inc_sb.incompat_flags |= (1ul << 60);
  inc_sb.sb_checksum = compute_superblock_checksum(inc_sb);
  for (std::uint64_t slot : slots) {
    disk.write_struct_durable(slot, inc_sb);
  }
  {
    TestVol vol{disk, cache, rt};
    KEXPECT_EQ(vol.mount().error(), FsError::IncompatibleFeature);
  }
}

KTEST(Orbis, free_list_overflow_coalescing_and_persistence) {
  constexpr std::uint64_t BIG_BLOCKS = 2048;  // 8 MiB volume
  constexpr std::size_t NUM_FILES = 640;      // Unlinking every other yields >300 free extents

  TestDisk disk{BIG_BLOCKS};
  TrackingCache cache{};
  TestRuntime rt{};

  std::array<std::byte, BLOCK_SIZE> blk{};
  fill_pattern(blk, 33);

  std::uint64_t baseline_free = 0;
  std::uint64_t after_all_free = 0;
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());
    KREQUIRE(vol.sync().has_value());
    auto st0 = vol.statfs();
    KREQUIRE(st0.has_value());
    baseline_free = st0->free_blocks;

    std::array<char, 16> name{};
    auto make_name = [&](std::size_t i) noexcept -> std::string_view {
      name[0] = 'f';
      name[1] = static_cast<char>('0' + (i / 100) % 10);
      name[2] = static_cast<char>('0' + (i / 10) % 10);
      name[3] = static_cast<char>('0' + i % 10);
      return {name.data(), 4};
    };

    for (std::size_t i = 0; i < NUM_FILES; ++i) {
      auto f = vol.create_file(ROOT_INODE_ID, make_name(i));
      KREQUIRE(f.has_value());
      KREQUIRE_EQ(*vol.write(*f, 0, blk), blk.size());
    }
    KREQUIRE(vol.sync().has_value());

    // Unlink even-indexed files to create >256 non-contiguous free extents.
    for (std::size_t i = 0; i < NUM_FILES; i += 2) {
      KREQUIRE(vol.unlink(ROOT_INODE_ID, make_name(i)).has_value());
    }
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.fsck().has_value());

    auto st_half = vol.statfs();
    KREQUIRE(st_half.has_value());
    KEXPECT(st_half->free_blocks >= baseline_free - NUM_FILES - 80);
  }

  // Remount: all >300 fragmented free extents must survive in alloc_root without leaking.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());

    std::array<char, 16> name{};
    auto make_name = [&](std::size_t i) noexcept -> std::string_view {
      name[0] = 'f';
      name[1] = static_cast<char>('0' + (i / 100) % 10);
      name[2] = static_cast<char>('0' + (i / 10) % 10);
      name[3] = static_cast<char>('0' + i % 10);
      return {name.data(), 4};
    };

    for (std::size_t i = 1; i < NUM_FILES; i += 2) {
      KREQUIRE(vol.unlink(ROOT_INODE_ID, make_name(i)).has_value());
    }
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.fsck().has_value());

    auto st_end = vol.statfs();
    KREQUIRE(st_end.has_value());
    after_all_free = st_end->free_blocks;
    // Allow small delta only for residual empty/collapsed tree metadata blocks.
    KEXPECT(after_all_free + 8 >= baseline_free);
  }

  // Remount once more after full coalescing to confirm zero leak persists.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());
    auto st = vol.statfs();
    KREQUIRE(st.has_value());
    KEXPECT(st->free_blocks + 8 >= baseline_free);
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, block_cache_hits_eviction_flush_and_invalidation) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};

  constexpr std::size_t CACHE_PAGES = 8;
  std::array<std::byte, BLOCK_SIZE> blk{};
  std::array<std::byte, BLOCK_SIZE> out{};
  fill_pattern(blk, 91);

  {
    TestVol vol{disk, cache, rt, CACHE_PAGES};
    KREQUIRE(vol.format().has_value());
    auto f = vol.create_file(ROOT_INODE_ID, "hot.bin");
    KREQUIRE(f.has_value());
    KREQUIRE_EQ(*vol.write(*f, 0, blk), blk.size());
    KREQUIRE(vol.sync().has_value());

    // Repeated reads of a hot file must hit cache with zero extra disk reads.
    KREQUIRE_EQ(*vol.read(*f, 0, out), out.size());
    std::uint64_t reads_after_warm = disk.read_ops;
    std::uint64_t hits_after_warm = vol.cache_stats().hits;
    for (int i = 0; i < 8; ++i) {
      KREQUIRE(vol.stat(*f).has_value());
      KREQUIRE_EQ(*vol.read(*f, 0, out), out.size());
      KEXPECT_EQ(std::memcmp(out.data(), blk.data(), blk.size()), 0);
    }
    KEXPECT_EQ(disk.read_ops, reads_after_warm);
    KEXPECT(vol.cache_stats().hits > hits_after_warm);
    KEXPECT(vol.cache_stats().cached_pages <= CACHE_PAGES);

    // Overwrite and sync to verify invalidation of CoW-replaced blocks.
    fill_pattern(blk, 144);
    KREQUIRE_EQ(*vol.write(*f, 0, blk), blk.size());
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.cache_stats().invalidations > 0u);

    // Write >2x cache capacity to trigger bounded LRU eviction and dirty flushes.
    auto many = vol.create_file(ROOT_INODE_ID, "stream.bin");
    KREQUIRE(many.has_value());
    for (std::uint64_t b = 0; b < 24; ++b) {
      fill_pattern(blk, static_cast<std::uint8_t>(b * 7 + 3));
      KREQUIRE_EQ(*vol.write(*many, b * BLOCK_SIZE, blk), blk.size());
    }
    auto st_evict = vol.cache_stats();
    KEXPECT(st_evict.cached_pages <= CACHE_PAGES);
    KEXPECT(st_evict.evictions > 0u);
    KEXPECT(st_evict.dirty_flushes > 0u);

    // Write error during sync() must propagate and leave dirty pages intact for retry.
    KEXPECT(vol.cache_stats().dirty_pages > 0u);
    disk.io_fail_after = disk.write_ops;
    KEXPECT(!vol.sync().has_value());
    KEXPECT(vol.cache_stats().dirty_pages > 0u);
    disk.clear_fault();
    KREQUIRE(vol.sync().has_value());
    KEXPECT_EQ(vol.cache_stats().dirty_pages, 0u);
    KEXPECT(vol.fsck().has_value());

    // Power-loss check after sync(): every evicted and flushed block must be durable.
    disk.simulate_power_loss();
  }

  {
    TestVol vol{disk, cache, rt, CACHE_PAGES};
    KREQUIRE(vol.mount().has_value());
    auto many = vol.lookup(ROOT_INODE_ID, "stream.bin");
    KREQUIRE(many.has_value());
    for (std::uint64_t b = 0; b < 24; ++b) {
      fill_pattern(blk, static_cast<std::uint8_t>(b * 7 + 3));
      KREQUIRE_EQ(*vol.read(*many, b * BLOCK_SIZE, out), out.size());
      KEXPECT_EQ(std::memcmp(out.data(), blk.data(), blk.size()), 0);
    }
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, shadow_extent_compaction_and_merge) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  constexpr std::size_t FILE_BYTES = 16 * BLOCK_SIZE;  // 64 KiB
  auto* expected = new std::byte[FILE_BYTES];
  auto* actual = new std::byte[FILE_BYTES];
  KREQUIRE(expected != nullptr && actual != nullptr);
  fill_pattern({expected, FILE_BYTES}, 19);

  auto f = vol.create_file(ROOT_INODE_ID, "shadow.bin");
  KREQUIRE(f.has_value());
  KREQUIRE_EQ(*vol.write(*f, 0, {expected, FILE_BYTES}), FILE_BYTES);
  KREQUIRE_EQ(*vol.extent_count(*f), 1u);

  // Overwrite 2/16 blocks (12.5% <= 25%): stays shadowed.
  std::array<std::byte, BLOCK_SIZE> patch{};
  for (std::size_t idx : {1u, 3u}) {
    fill_pattern(patch, static_cast<std::uint8_t>(100 + idx));
    KREQUIRE_EQ(*vol.write(*f, idx * BLOCK_SIZE, patch), patch.size());
    std::memcpy(expected + idx * BLOCK_SIZE, patch.data(), patch.size());
  }
  KEXPECT_EQ(*vol.extent_count(*f), 3u);

  // Overwrite 3 more blocks (5/16 = 31.25% > 25%): auto-compacts back to 1 clean extent.
  for (std::size_t idx : {5u, 7u, 9u}) {
    fill_pattern(patch, static_cast<std::uint8_t>(100 + idx));
    KREQUIRE_EQ(*vol.write(*f, idx * BLOCK_SIZE, patch), patch.size());
    std::memcpy(expected + idx * BLOCK_SIZE, patch.data(), patch.size());
  }
  KEXPECT_EQ(*vol.extent_count(*f), 1u);
  KREQUIRE_EQ(*vol.read(*f, 0, {actual, FILE_BYTES}), FILE_BYTES);
  KEXPECT_EQ(std::memcmp(expected, actual, FILE_BYTES), 0);

  // Full-range overwrite replaces the existing extent cleanly with 1 extent.
  fill_pattern({expected, FILE_BYTES}, 211);
  KREQUIRE_EQ(*vol.write(*f, 0, {expected, FILE_BYTES}), FILE_BYTES);
  KEXPECT_EQ(*vol.extent_count(*f), 1u);
  KREQUIRE_EQ(*vol.read(*f, 0, {actual, FILE_BYTES}), FILE_BYTES);
  KEXPECT_EQ(std::memcmp(expected, actual, FILE_BYTES), 0);

  // Write 8 separate 4 KiB blocks and call compact_file() to coalesce into 1 contiguous extent.
  auto frag = vol.create_file(ROOT_INODE_ID, "frag.bin");
  KREQUIRE(frag.has_value());
  for (std::size_t b = 0; b < 8; ++b) {
    fill_pattern(patch, static_cast<std::uint8_t>(50 + b));
    KREQUIRE_EQ(*vol.write(*frag, b * BLOCK_SIZE, patch), patch.size());
    std::memcpy(expected + b * BLOCK_SIZE, patch.data(), patch.size());
  }
  KEXPECT_EQ(*vol.extent_count(*frag), 8u);
  auto merged = vol.compact_file(*frag);
  KREQUIRE(merged.has_value());
  KEXPECT(*merged > 0u);
  KEXPECT_EQ(*vol.extent_count(*frag), 1u);
  KREQUIRE_EQ(*vol.read(*frag, 0, {actual, 8 * BLOCK_SIZE}), 8 * BLOCK_SIZE);
  KEXPECT_EQ(std::memcmp(expected, actual, 8 * BLOCK_SIZE), 0);

  KREQUIRE(vol.sync().has_value());
  KEXPECT(vol.fsck().has_value());

  delete[] expected;
  delete[] actual;
}

KTEST(Orbis, orphan_inode_lifecycle_and_crash_recovery) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};

  std::array<std::byte, 4 * BLOCK_SIZE> data{};
  std::array<std::byte, 4 * BLOCK_SIZE> out{};
  fill_pattern(data, 61);

  std::uint64_t baseline_free = 0;
  std::uint64_t crash_orphan_ino = 0;
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());
    KREQUIRE(vol.sync().has_value());
    auto st0 = vol.statfs();
    KREQUIRE(st0.has_value());
    baseline_free = st0->free_blocks;

    // 1) Open -> unlink -> read/write while open -> close reclaims data + inode + orphan.
    auto f1 = vol.create_file(ROOT_INODE_ID, "open_unlink");
    KREQUIRE(f1.has_value());
    KREQUIRE_EQ(*vol.write(*f1, 0, data), data.size());
    KREQUIRE(vol.open_inode(*f1).has_value());
    KEXPECT_EQ(vol.open_refcount(*f1), 1u);
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "open_unlink").has_value());
    KEXPECT_EQ(vol.lookup(ROOT_INODE_ID, "open_unlink").error(), FsError::NotFound);

    auto st_orphan = vol.stat(*f1);
    KREQUIRE(st_orphan.has_value());
    KEXPECT_EQ(st_orphan->nlink, 0u);
    KREQUIRE_EQ(*vol.read(*f1, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), data.data(), data.size()), 0);

    std::array<std::byte, BLOCK_SIZE> extra{};
    fill_pattern(extra, 129);
    KREQUIRE_EQ(*vol.write(*f1, 0, extra), extra.size());
    KREQUIRE_EQ(*vol.read(*f1, 0, std::span{out}.first(extra.size())), extra.size());
    KEXPECT_EQ(std::memcmp(out.data(), extra.data(), extra.size()), 0);
    KEXPECT(vol.fsck().has_value());

    KREQUIRE(vol.close_inode(*f1).has_value());
    KEXPECT_EQ(vol.open_refcount(*f1), 0u);
    KEXPECT_EQ(vol.stat(*f1).error(), FsError::NotFound);

    // 2) Rename overwrite of an open file also creates an orphan reclaimed on close.
    auto dst = vol.create_file(ROOT_INODE_ID, "dst_open");
    auto src = vol.create_file(ROOT_INODE_ID, "src_repl");
    KREQUIRE(dst.has_value() && src.has_value());
    KREQUIRE_EQ(*vol.write(*dst, 0, data), data.size());
    KREQUIRE(vol.open_inode(*dst).has_value());
    KREQUIRE(vol.rename(ROOT_INODE_ID, "src_repl", ROOT_INODE_ID, "dst_open").has_value());
    KEXPECT_EQ(*vol.lookup(ROOT_INODE_ID, "dst_open"), *src);
    KEXPECT_EQ(vol.stat(*dst)->nlink, 0u);
    KREQUIRE(vol.close_inode(*dst).has_value());
    KEXPECT_EQ(vol.stat(*dst).error(), FsError::NotFound);
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "dst_open").has_value());
    KREQUIRE(vol.sync().has_value());

    // 3) Unclean shutdown while orphaned: mount() must reclaim orphan and free blocks.
    auto f_crash = vol.create_file(ROOT_INODE_ID, "crash_orphan");
    KREQUIRE(f_crash.has_value());
    crash_orphan_ino = *f_crash;
    KREQUIRE_EQ(*vol.write(*f_crash, 0, data), data.size());
    KREQUIRE(vol.open_inode(*f_crash).has_value());
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "crash_orphan").has_value());
    KREQUIRE(vol.fsync().has_value());
    disk.simulate_power_loss();
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());
    KEXPECT_EQ(vol.lookup(ROOT_INODE_ID, "crash_orphan").error(), FsError::NotFound);
    KEXPECT_EQ(vol.stat(crash_orphan_ino).error(), FsError::NotFound);
    auto st_after = vol.statfs();
    KREQUIRE(st_after.has_value());
    KEXPECT(st_after->free_blocks + 8 >= baseline_free);
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, snapshots_isolation_remount_reclamation_and_crash_atomicity) {
  TestDisk disk{2048};
  TrackingCache cache{};
  TestRuntime rt{};

  std::array<std::byte, 4 * BLOCK_SIZE> v1_data{};
  std::array<std::byte, 4 * BLOCK_SIZE> v2_data{};
  std::array<std::byte, 4 * BLOCK_SIZE> out{};
  fill_pattern(v1_data, 17);
  fill_pattern(v2_data, 93);

  std::uint64_t f_ino = 0;
  std::uint64_t d_ino = 0;
  std::uint64_t sym_ino = 0;
  std::uint32_t s1 = 0;
  std::uint32_t s2 = 0;
  std::uint64_t free_before_s1_data = 0;
  std::uint64_t free_after_s1_live_del = 0;

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());
    KREQUIRE(vol.sync().has_value());
    free_before_s1_data = vol.statfs()->free_blocks;

    auto f = vol.create_file(ROOT_INODE_ID, "data.bin");
    auto d = vol.mkdir(ROOT_INODE_ID, "sub");
    auto sym = vol.symlink(ROOT_INODE_ID, "link", "/data.bin");
    KREQUIRE(f.has_value() && d.has_value() && sym.has_value());
    f_ino = *f;
    d_ino = *d;
    sym_ino = *sym;

    KREQUIRE_EQ(*vol.write(f_ino, 0, v1_data), v1_data.size());
    std::array<std::byte, 3> xv{std::byte{'o'}, std::byte{'r'}, std::byte{'b'}};
    KREQUIRE(vol.setxattr(f_ino, "user.tag", xv).has_value());
    std::array<AclEntry, 1> acl{{
        {.tag = AclTag::Owner, .type = AclType::Allow, .perms = AclPerm::Read | AclPerm::Write},
    }};
    KREQUIRE(vol.set_acl(f_ino, acl).has_value());

    // 64-byte snapshot name (full MAX_SNAPSHOT_NAME_LEN) must succeed; bogus parent fails.
    std::array<char, MAX_SNAPSHOT_NAME_LEN> long_name{};
    long_name.fill('s');
    auto bad_parent = vol.create_snapshot("bad", 999);
    KEXPECT_EQ(bad_parent.error(), FsError::NotFound);

    auto snap1 = vol.create_snapshot({long_name.data(), long_name.size()});
    KREQUIRE(snap1.has_value());
    s1 = *snap1;
    KEXPECT(vol.fsck().has_value());

    // Drive next_extent_gen well past s1.created_gen to prove extent-gen pinning works.
    for (int iter = 0; iter < 8; ++iter) {
      std::array<std::byte, BLOCK_SIZE> churn{};
      fill_pattern(churn, static_cast<std::uint8_t>(200 + iter));
      KREQUIRE_EQ(*vol.write(f_ino, 0, churn), churn.size());
    }
    KREQUIRE_EQ(*vol.write(f_ino, 0, v2_data), v2_data.size());
    KREQUIRE(vol.removexattr(f_ino, "user.tag").has_value());
    KREQUIRE(vol.remove_acl(f_ino).has_value());
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "link").has_value());
    KREQUIRE(vol.rmdir(ROOT_INODE_ID, "sub").has_value());
    KREQUIRE(vol.sync().has_value());
    disk.simulate_power_loss();
  }

  // Remount after simulated power loss: s1 must remain 100% intact across remount.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());

    KREQUIRE_EQ(*vol.read_in_snapshot(s1, f_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), v1_data.data(), v1_data.size()), 0);
    KEXPECT_EQ(*vol.lookup_in_snapshot(s1, ROOT_INODE_ID, "sub"), d_ino);
    KEXPECT_EQ(vol.stat_in_snapshot(s1, f_ino)->size, v1_data.size());

    std::array<char, 64> lbuf{};
    auto ll = vol.readlink_in_snapshot(s1, sym_ino, lbuf);
    KREQUIRE(ll.has_value());
    KEXPECT_EQ(std::string_view(lbuf.data(), *ll), "/data.bin");

    std::size_t dir_entries = 0;
    KREQUIRE(vol.readdir_in_snapshot(s1, ROOT_INODE_ID, 0,
                                     [&](const DirEntryView&) noexcept {
                                       ++dir_entries;
                                       return true;
                                     })
                 .has_value());
    KEXPECT_EQ(dir_entries, 3u);

    std::array<std::byte, 16> xbuf{};
    auto xl = vol.getxattr_in_snapshot(s1, f_ino, "user.tag", xbuf);
    KREQUIRE(xl.has_value());
    KEXPECT_EQ(*xl, 3u);
    std::size_t xcount = 0;
    KREQUIRE(vol.listxattr_in_snapshot(s1, f_ino,
                                       [&](std::string_view) noexcept {
                                         ++xcount;
                                         return true;
                                       })
                 .has_value());
    KEXPECT_EQ(xcount, 1u);

    std::array<AclEntry, 4> abuf{};
    auto al = vol.get_acl_in_snapshot(s1, f_ino, abuf);
    KREQUIRE(al.has_value());
    KEXPECT_EQ(*al, 1u);

    // Fault during create_snapshot must roll back cleanly without publishing a partial snapshot.
    disk.io_fail_after = disk.write_ops;
    KEXPECT(!vol.create_snapshot("fault_snap", s1).has_value());
    disk.clear_fault();
    std::size_t snap_count = 0;
    KREQUIRE(vol.list_snapshots([&](const SnapshotView&) noexcept {
                  ++snap_count;
                  return true;
                })
                 .has_value());
    KEXPECT_EQ(snap_count, 1u);

    // Take s2 on live v2_data, unlink live data.bin, delete s1 while s2 survives.
    auto snap2 = vol.create_snapshot("s2", s1);
    KREQUIRE(snap2.has_value());
    s2 = *snap2;
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "data.bin").has_value());
    KREQUIRE(vol.sync().has_value());
    free_after_s1_live_del = vol.statfs()->free_blocks;

    // Fault during delete_snapshot must leave s1 intact.
    disk.io_fail_after = disk.write_ops;
    KEXPECT(!vol.delete_snapshot(s1).has_value());
    disk.clear_fault();
    KEXPECT(vol.stat_snapshot(s1).has_value());

    KREQUIRE(vol.delete_snapshot(s1).has_value());
    KEXPECT_EQ(vol.stat_snapshot(s1).error(), FsError::NotFound);
    KEXPECT(vol.fsck().has_value());

    // s2 must still read v2_data intact after s1 deletion.
    KREQUIRE_EQ(*vol.read_in_snapshot(s2, f_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), v2_data.data(), v2_data.size()), 0);
    KEXPECT(vol.statfs()->free_blocks > free_after_s1_live_del);
    disk.simulate_power_loss();
  }

  // Remount, delete s2, and confirm pinned blocks are reclaimed cleanly.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KREQUIRE(vol.delete_snapshot(s2).has_value());
    KEXPECT(vol.fsck().has_value());
    KEXPECT(vol.statfs()->free_blocks + 16 >= free_before_s1_data);
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, reflink_with_snapshots_and_rollback) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    std::array<std::byte, 4 * BLOCK_SIZE> data{};
    std::array<std::byte, 4 * BLOCK_SIZE> patch{};
    std::array<std::byte, 4 * BLOCK_SIZE> out{};
    fill_pattern(data, 41);
    fill_pattern(patch, 155);

    auto src = vol.create_file(ROOT_INODE_ID, "src.bin");
    auto dst = vol.create_file(ROOT_INODE_ID, "dst.bin");
    KREQUIRE(src.has_value() && dst.has_value());
    KREQUIRE_EQ(*vol.write(*src, 0, data), data.size());
    KREQUIRE(vol.reflink(*src, *dst).has_value());
    KREQUIRE(vol.sync().has_value());

    auto snap = vol.create_snapshot("refsnap");
    KREQUIRE(snap.has_value());

    // Overwriting and truncating src must not corrupt dst or the snapshot.
    KREQUIRE_EQ(*vol.write(*src, 0, patch), patch.size());
    KREQUIRE(vol.truncate(*src, BLOCK_SIZE).has_value());
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "src.bin").has_value());
    KREQUIRE(vol.sync().has_value());

    KREQUIRE_EQ(*vol.read(*dst, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), data.data(), data.size()), 0);
    KREQUIRE_EQ(*vol.read_in_snapshot(*snap, *src, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), data.data(), data.size()), 0);

    // Unlinking dst while snap is active must still preserve snapshot data.
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "dst.bin").has_value());
    KREQUIRE(vol.sync().has_value());
    KREQUIRE_EQ(*vol.read_in_snapshot(*snap, *dst, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), data.data(), data.size()), 0);

    KREQUIRE(vol.delete_snapshot(*snap).has_value());
    KEXPECT(vol.fsck().has_value());
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, immutable_check_mutable_blocks_all_mutations) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    auto d_mut = vol.mkdir(ROOT_INODE_ID, "mut_dir");
    auto d_imm = vol.mkdir(ROOT_INODE_ID, "imm_dir");
    KREQUIRE(d_mut.has_value() && d_imm.has_value());

    auto f_imm = vol.create_file(*d_mut, "imm_file");
    auto f_mut = vol.create_file(*d_mut, "mut_file");
    KREQUIRE(f_imm.has_value() && f_mut.has_value());

    std::array<std::byte, BLOCK_SIZE> blk{};
    fill_pattern(blk, 77);
    KREQUIRE_EQ(*vol.write(*f_imm, 0, blk), blk.size());
    KREQUIRE_EQ(*vol.write(*f_mut, 0, blk), blk.size());

    std::array<std::byte, 2> xv{std::byte{'a'}, std::byte{'b'}};
    KREQUIRE(vol.setxattr(*f_imm, "user.k", xv).has_value());

    KREQUIRE(vol.set_flags(*f_imm, InodeFlags::Immutable).has_value());
    KREQUIRE(vol.set_flags(*d_imm, InodeFlags::Immutable).has_value());

    // File mutations on immutable file.
    KEXPECT_EQ(vol.write(*f_imm, 0, blk).error(), FsError::Immutable);
    KEXPECT_EQ(vol.truncate(*f_imm, 0).error(), FsError::Immutable);
    KEXPECT_EQ(vol.fallocate(*f_imm, 0, BLOCK_SIZE * 2).error(), FsError::Immutable);
    KEXPECT_EQ(vol.compact_file(*f_imm).error(), FsError::Immutable);
    KEXPECT_EQ(vol.chmod(*f_imm, 0600).error(), FsError::Immutable);
    KEXPECT_EQ(vol.chown(*f_imm, 1, 2).error(), FsError::Immutable);
    KEXPECT_EQ(vol.utimens(*f_imm, 123, 456).error(), FsError::Immutable);
    KEXPECT_EQ(vol.setxattr(*f_imm, "user.k2", xv).error(), FsError::Immutable);
    KEXPECT_EQ(vol.removexattr(*f_imm, "user.k").error(), FsError::Immutable);
    KEXPECT_EQ(vol.set_acl(*f_imm, {}).error(), FsError::Immutable);
    KEXPECT_EQ(vol.remove_acl(*f_imm).error(), FsError::Immutable);
    KEXPECT_EQ(vol.reflink(*f_mut, *f_imm).error(), FsError::Immutable);

    // Directory & link mutations (parent + target).
    KEXPECT_EQ(vol.create_file(*d_imm, "x").error(), FsError::Immutable);
    KEXPECT_EQ(vol.mkdir(*d_imm, "xd").error(), FsError::Immutable);
    KEXPECT_EQ(vol.symlink(*d_imm, "xs", "/a").error(), FsError::Immutable);
    KEXPECT_EQ(vol.link(*d_imm, "xl", *f_mut).error(), FsError::Immutable);
    KEXPECT_EQ(vol.link(*d_mut, "xl2", *f_imm).error(), FsError::Immutable);
    KEXPECT_EQ(vol.unlink(*d_mut, "imm_file").error(), FsError::Immutable);
    KEXPECT_EQ(vol.rmdir(ROOT_INODE_ID, "imm_dir").error(), FsError::Immutable);

    // Rename checks: old_parent, new_parent, src, dst.
    KEXPECT_EQ(vol.rename(*d_mut, "imm_file", *d_mut, "moved").error(), FsError::Immutable);
    KEXPECT_EQ(vol.rename(*d_mut, "mut_file", *d_mut, "imm_file").error(), FsError::Immutable);
    KEXPECT_EQ(vol.rename(*d_mut, "mut_file", *d_imm, "moved").error(), FsError::Immutable);
    KEXPECT_EQ(vol.rename(ROOT_INODE_ID, "imm_dir", ROOT_INODE_ID, "moved_dir").error(),
               FsError::Immutable);

    // Immutable parent on unlink/rmdir.
    KREQUIRE(vol.set_flags(*d_mut, InodeFlags::Immutable).has_value());
    KEXPECT_EQ(vol.unlink(*d_mut, "mut_file").error(), FsError::Immutable);
    KEXPECT_EQ(vol.rename(*d_mut, "mut_file", ROOT_INODE_ID, "escaped").error(),
               FsError::Immutable);

    // Clearing Immutable re-enables mutations.
    KREQUIRE(vol.set_flags(*d_mut, InodeFlags::None).has_value());
    KREQUIRE(vol.set_flags(*f_imm, InodeFlags::None).has_value());
    KREQUIRE(vol.unlink(*d_mut, "imm_file").has_value());
    KEXPECT(vol.fsck().has_value());
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, reclaim_erases_xattr_and_acl_records) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};

  std::uint64_t f_ino = 0;
  std::uint64_t d_ino = 0;
  std::uint32_t snap = 0;

  std::array<std::byte, 4> xv{std::byte{'1'}, std::byte{'2'}, std::byte{'3'}, std::byte{'4'}};
  std::array<AclEntry, 1> acl{{
      {.tag = AclTag::Everyone, .type = AclType::Allow, .perms = AclPerm::Read},
  }};

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    auto f = vol.create_file(ROOT_INODE_ID, "meta_file");
    auto d = vol.mkdir(ROOT_INODE_ID, "meta_dir");
    KREQUIRE(f.has_value() && d.has_value());
    f_ino = *f;
    d_ino = *d;

    KREQUIRE(vol.setxattr(f_ino, "user.a", xv).has_value());
    KREQUIRE(vol.setxattr(f_ino, "user.b", xv).has_value());
    KREQUIRE(vol.set_acl(f_ino, acl).has_value());
    KREQUIRE(vol.setxattr(d_ino, "user.dir", xv).has_value());
    KREQUIRE(vol.set_acl(d_ino, acl).has_value());

    // Remove and re-set xattr to ensure no duplicate entry bug.
    KREQUIRE(vol.removexattr(f_ino, "user.a").has_value());
    KREQUIRE(vol.setxattr(f_ino, "user.b", xv).has_value());
    std::size_t xcnt = 0;
    KREQUIRE(vol.listxattr(f_ino,
                           [&](std::string_view) noexcept {
                             ++xcnt;
                             return true;
                           })
                 .has_value());
    KEXPECT_EQ(xcnt, 1u);

    auto s = vol.create_snapshot("meta_snap");
    KREQUIRE(s.has_value());
    snap = *s;

    // Unlink file and rmdir directory: live Xattr/Acl records must disappear.
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "meta_file").has_value());
    KREQUIRE(vol.rmdir(ROOT_INODE_ID, "meta_dir").has_value());
    KREQUIRE(vol.sync().has_value());

    // Verify no leftover Xattr/Acl keys exist in live main_root for f_ino or d_ino.
    KEXPECT_EQ(vol.listxattr(f_ino, [](std::string_view) noexcept { return true; }).error(),
               FsError::NotFound);
    KEXPECT_EQ(vol.get_acl(d_ino, {}).error(), FsError::NotFound);

    // Snapshot must still contain all Xattr/Acl records for both inodes.
    std::array<std::byte, 8> buf{};
    KREQUIRE_EQ(*vol.getxattr_in_snapshot(snap, f_ino, "user.b", buf), 4u);
    KREQUIRE_EQ(*vol.getxattr_in_snapshot(snap, d_ino, "user.dir", buf), 4u);
    KREQUIRE_EQ(*vol.get_acl_in_snapshot(snap, f_ino, {}), 1u);
    KREQUIRE_EQ(*vol.get_acl_in_snapshot(snap, d_ino, {}), 1u);

    KREQUIRE(vol.delete_snapshot(snap).has_value());
    KEXPECT(vol.fsck().has_value());
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, scalability_session_tx_deep_rename_and_wal_shards) {
  TestDisk disk{2048};
  TrackingCache cache{};
  TestRuntime rt{};

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    // >32 concurrent session transactions (past old MAX_ACTIVE_SESSION_TX = 32).
    std::array<std::uint64_t, 40> txs{};
    for (std::size_t i = 0; i < txs.size(); ++i) {
      auto tid = vol.tx_begin(500);
      KREQUIRE(tid.has_value());
      txs[i] = *tid;
    }

    // >16 KiB staged write inside one session tx (past old SESSION_TX_STAGE_BYTES = 16 KiB).
    auto big_f = vol.create_file(ROOT_INODE_ID, "bigtx.bin");
    KREQUIRE(big_f.has_value());
    constexpr std::size_t BIG_BYTES = 24 * 1024;
    auto* payload = new std::byte[BIG_BYTES];
    auto* actual = new std::byte[BIG_BYTES];
    KREQUIRE(payload != nullptr && actual != nullptr);
    fill_pattern({payload, BIG_BYTES}, 88);

    KREQUIRE(vol.tx_stage_write(500, txs[0], *big_f, 0, {payload, BIG_BYTES}).has_value());
    KREQUIRE(vol.tx_commit(500, txs[0]).has_value());
    KREQUIRE_EQ(*vol.read(*big_f, 0, {actual, BIG_BYTES}), BIG_BYTES);
    KEXPECT_EQ(std::memcmp(payload, actual, BIG_BYTES), 0);
    delete[] payload;
    delete[] actual;

    // Owner rollback discards all remaining 39 uncommitted transactions cleanly.
    KEXPECT_EQ(vol.tx_rollback_owner(500), 39u);

    // >64-level directory rename (past old MAX_STACK = 64 in is_descendant).
    std::uint64_t top_dir = 0;
    std::uint64_t cur_dir = ROOT_INODE_ID;
    for (int depth = 0; depth < 72; ++depth) {
      auto next = vol.mkdir(cur_dir, "d");
      KREQUIRE(next.has_value());
      if (depth == 0) {
        top_dir = *next;
      }
      cur_dir = *next;
    }

    KEXPECT_EQ(vol.rename(ROOT_INODE_ID, "d", cur_dir, "cycle").error(), FsError::InvalidArgument);
    KEXPECT_NE(top_dir, 0u);

    // Multi-shard WAL causal fsync_inode + power-loss replay.
    vol.set_active_wal_shard(0);
    auto wf = vol.create_file(ROOT_INODE_ID, "wal_shard.bin");
    KREQUIRE(wf.has_value());
    vol.set_active_wal_shard(2);
    std::array<std::byte, 4> wb{std::byte{'W'}, std::byte{'A'}, std::byte{'L'}, std::byte{'2'}};
    KREQUIRE_EQ(*vol.write(*wf, 0, wb), wb.size());
    KREQUIRE(vol.fsync_inode(*wf, 2).has_value());
    disk.simulate_power_loss();
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    auto wf = vol.lookup(ROOT_INODE_ID, "wal_shard.bin");
    KREQUIRE(wf.has_value());
    std::array<std::byte, 4> wb{};
    KREQUIRE_EQ(*vol.read(*wf, 0, wb), 4u);
    KEXPECT_EQ(std::memcmp(wb.data(), "WAL2", 4), 0);
    KEXPECT(vol.fsck().has_value());
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, lz4_roundtrip_gate_and_adversarial_rejection) {
  constexpr std::size_t N = 16 * 1024;
  std::unique_ptr<std::byte[]> src{new std::byte[N]};
  std::unique_ptr<std::byte[]> comp{new std::byte[N]};
  std::unique_ptr<std::byte[]> dec{new std::byte[N]};

  // Highly compressible repeating pattern.
  for (std::size_t i = 0; i < N; ++i) {
    src[i] = static_cast<std::byte>((i / 64) & 0x0Fu);
  }

  KEXPECT(lz4::passes_incompressibility_gate({src.get(), N}));
  auto csz = lz4::compress_block({src.get(), N}, {comp.get(), N});
  KREQUIRE(csz.has_value());
  KEXPECT(*csz < N / 4);

  auto dsz = lz4::decompress_block({comp.get(), *csz}, {dec.get(), N});
  KREQUIRE(dsz.has_value());
  KEXPECT_EQ(*dsz, N);
  KEXPECT_EQ(std::memcmp(src.get(), dec.get(), N), 0);

  // Incompressible pseudo-random data fails the 4 KiB (< 12.5%) gate.
  TestRuntime rt{};
  rt.fill_random({src.get(), N});
  KEXPECT(!lz4::passes_incompressibility_gate({src.get(), N}));

  // Truncated final sequence with non-zero match nibble must be rejected.
  const std::array<std::byte, 4> trunc_seq{
      std::byte{0x21},
      std::byte{'A'},
      std::byte{'B'},
      std::byte{0x00},
  };
  KEXPECT(!lz4::decompress_block(std::span{trunc_seq}.first(3), {dec.get(), 64}).has_value());

  // Zero match offset must be rejected.
  const std::array<std::byte, 4> zero_off{
      std::byte{0x10},
      std::byte{'X'},
      std::byte{0x00},
      std::byte{0x00},
  };
  KEXPECT(!lz4::decompress_block(zero_off, {dec.get(), 64}).has_value());

  // Out-of-bounds match offset must be rejected.
  const std::array<std::byte, 4> oob_off{
      std::byte{0x10},
      std::byte{'X'},
      std::byte{0x05},
      std::byte{0x00},
  };
  KEXPECT(!lz4::decompress_block(oob_off, {dec.get(), 64}).has_value());

  // Malicious 0xFF literal-length bomb must fail fast without overflow.
  std::array<std::byte, 32> bomb{};
  bomb.fill(std::byte{0xFF});
  bomb[0] = std::byte{0xF0};
  KEXPECT(!lz4::decompress_block(bomb, {dec.get(), 64}).has_value());

  // Output buffer too small must be rejected.
  KEXPECT(!lz4::decompress_block({comp.get(), *csz}, {dec.get(), 16}).has_value());
}

KTEST(Orbis, encryption_aad_locked_ops_and_zero_knowledge_fsck) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};

  VolumeKey kek{};
  VolumeKey wrong_kek{};
  for (std::size_t i = 0; i < kek.size(); ++i) {
    kek[i] = static_cast<std::byte>(0xA0u + i);
    wrong_kek[i] = static_cast<std::byte>(0x50u + i);
  }

  std::unique_ptr<std::byte[]> data{new std::byte[16 * 1024]};
  std::memset(data.get(), 0x42, 16 * 1024);

  std::uint64_t secret_ino = 0;
  std::uint32_t snap_id = 0;

  {
    TestVol vol{disk, cache, rt};
    FormatOptions opts{
        .label = "enc-vol",
        .enc_algo = EncAlgo::XChaCha20Poly1305,
        .compression = CompressionCodec::Lz4,
        .policy_flags = VolumePolicyFlags::StrictConfidential,
        .kek = kek,
    };
    KREQUIRE(vol.format(opts).has_value());
    KEXPECT(vol.is_encrypted());
    KEXPECT(vol.is_unlocked());

    auto f = vol.create_file(ROOT_INODE_ID, "secret.bin");
    KREQUIRE(f.has_value());
    secret_ino = *f;
    KREQUIRE_EQ(*vol.write(*f, 0, {data.get(), 16 * 1024}), 16 * 1024u);

    auto sid = vol.create_snapshot("s1");
    KREQUIRE(sid.has_value());
    snap_id = *sid;

    // Rollback must preserve monotonic next_extent_gen (no AEAD nonce reuse).
    KREQUIRE(vol.sync().has_value());
    std::uint64_t gen_before = vol.superblock().next_extent_gen;
    disk.io_fail_after = disk.write_ops;
    (void)vol.write(*f, 0, {data.get(), 4096});
    disk.clear_fault();
    KEXPECT(vol.superblock().next_extent_gen >= gen_before);
  }

  // Remount locked: verify locked rejection + zero-knowledge fsck + delete_snapshot.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.is_encrypted());
    KEXPECT(!vol.is_unlocked());

    KEXPECT_EQ(vol.unlock_volume(wrong_kek).error(), FsError::AuthFailed);
    KEXPECT(!vol.is_unlocked());

    std::array<std::byte, 64> tmp{};
    KEXPECT_EQ(vol.read(secret_ino, 0, tmp).error(), FsError::Locked);
    KEXPECT_EQ(vol.write(secret_ino, 0, tmp).error(), FsError::Locked);
    KEXPECT_EQ(vol.truncate(secret_ino, 0).error(), FsError::Locked);
    KEXPECT_EQ(vol.fallocate(secret_ino, 0, 4096).error(), FsError::Locked);
    KEXPECT_EQ(vol.compact_file(secret_ino).error(), FsError::Locked);
    KEXPECT_EQ(vol.verify_verity(secret_ino).error(), FsError::Locked);

    // Zero-knowledge locked fsck and snapshot deletion succeed without SMK.
    KEXPECT(vol.fsck().has_value());
    KEXPECT(vol.delete_snapshot(snap_id).has_value());
    KEXPECT(vol.fsck().has_value());

    KREQUIRE(vol.unlock_volume(kek).has_value());
    KEXPECT(vol.is_unlocked());

    std::unique_ptr<std::byte[]> out{new std::byte[16 * 1024]};
    KREQUIRE_EQ(*vol.read(secret_ino, 0, {out.get(), 16 * 1024}), 16 * 1024u);
    KEXPECT_EQ(std::memcmp(data.get(), out.get(), 16 * 1024), 0);

    // Reflink on encrypted volume re-seals under dst_ino.
    auto f2 = vol.create_file(ROOT_INODE_ID, "copy.bin");
    KREQUIRE(f2.has_value());
    KREQUIRE(vol.reflink(secret_ino, *f2).has_value());
    std::memset(out.get(), 0, 16 * 1024);
    KREQUIRE_EQ(*vol.read(*f2, 0, {out.get(), 16 * 1024}), 16 * 1024u);
    KEXPECT_EQ(std::memcmp(data.get(), out.get(), 16 * 1024), 0);
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, fsverity_sealing_length_binding_and_immutability) {
  TestDisk disk{};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  auto empty_f = vol.create_file(ROOT_INODE_ID, "empty.bin");
  KREQUIRE(empty_f.has_value());
  auto d_empty = vol.enable_verity(*empty_f);
  KREQUIRE(d_empty.has_value());
  KEXPECT(vol.verify_verity(*empty_f).has_value());
  KEXPECT_EQ(vol.measure_verity(*empty_f).value_or(Checksum256{}), *d_empty);

  auto f1 = vol.create_file(ROOT_INODE_ID, "a.bin");
  auto f2 = vol.create_file(ROOT_INODE_ID, "b.bin");
  KREQUIRE(f1.has_value());
  KREQUIRE(f2.has_value());

  const std::array<std::byte, 5> hello{
      std::byte{'h'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'},
  };
  const std::array<std::byte, 6> hello_nul{
      std::byte{'h'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'}, std::byte{0},
  };
  KREQUIRE_EQ(*vol.write(*f1, 0, hello), hello.size());
  KREQUIRE_EQ(*vol.write(*f2, 0, hello_nul), hello_nul.size());

  auto d1 = vol.enable_verity(*f1);
  auto d2 = vol.enable_verity(*f2);
  KREQUIRE(d1.has_value());
  KREQUIRE(d2.has_value());
  KEXPECT(*d1 != *d2);

  // Sealing enforces immutability and cannot be cleared.
  KEXPECT_EQ(vol.write(*f1, 0, hello).error(), FsError::Immutable);
  KEXPECT_EQ(vol.truncate(*f1, 0).error(), FsError::Immutable);
  KEXPECT_EQ(vol.set_flags(*f1, InodeFlags::None).error(), FsError::Immutable);
  KEXPECT(vol.verify_verity(*f1).has_value());
  KEXPECT(vol.verify_verity(*f2).has_value());
}

struct PressureTestRuntime {
  std::uint64_t clock_ns{1'000'000};
  std::uint64_t rng_state{0x123456789ABCDEF0ul};
  std::atomic<MemoryPressure> pressure{MemoryPressure::None};

  [[nodiscard]] std::uint64_t now_ns() noexcept { return clock_ns += 1000; }
  void fill_random(std::span<std::byte> out) noexcept {
    for (std::byte& b : out) {
      rng_state = rng_state * 6364136223846793005ul + 1442695040888963407ul;
      b = static_cast<std::byte>(rng_state >> 56);
    }
  }

  [[nodiscard]] MemoryPressure memory_pressure() const noexcept {
    return pressure.load(std::memory_order_acquire);
  }
};

KTEST(Orbis, memory_pressure_reclaim_and_dirty_throttle_policy) {
  using PVol = Volume<TestDisk, TrackingCache, PressureTestRuntime>;
  TestDisk disk{};
  TrackingCache cache{};
  PressureTestRuntime rt{};
  PVol vol{disk, cache, rt, 16};
  KREQUIRE(vol.format().has_value());

  DirtyThrottlePolicy policy{};
  policy.enabled = true;
  policy.auto_checkpoint = true;
  policy.soft_dirty_percent = 25;
  policy.hard_dirty_percent = 50;
  policy.max_epoch_age_ns = 10'000;
  vol.set_dirty_throttle_policy(policy);

  auto f = vol.create_file(ROOT_INODE_ID, "work.bin");
  KREQUIRE(f.has_value());
  std::unique_ptr<std::byte[]> buf{new std::byte[BLOCK_SIZE]};
  std::memset(buf.get(), 0x5A, BLOCK_SIZE);

  // Under Low pressure, dirty throttling must still run and epoch-age sync triggers.
  rt.pressure.store(MemoryPressure::Low, std::memory_order_release);
  KREQUIRE_EQ(*vol.write(*f, 0, {buf.get(), BLOCK_SIZE}), BLOCK_SIZE);
  rt.clock_ns += 20'000;
  KREQUIRE_EQ(*vol.write(*f, BLOCK_SIZE, {buf.get(), BLOCK_SIZE}), BLOCK_SIZE);
  KEXPECT(vol.writeback_stats().throttled_syncs >= 1u);

  // Medium pressure disables speculative prefetching.
  auto med = vol.handle_memory_pressure(MemoryPressure::Medium);
  KREQUIRE(med.has_value());

  // Critical pressure reports accurate non-reentrant reclaimed_clean_pages.
  std::array<std::byte, BLOCK_SIZE> rbuf{};
  KREQUIRE_EQ(*vol.read(*f, 0, rbuf), BLOCK_SIZE);
  auto crit = vol.handle_memory_pressure(MemoryPressure::Critical);
  KREQUIRE(crit.has_value());
  KEXPECT(crit->reclaimed_clean_pages >= 1u);

  // Returning pressure to None clears prefetch suppression cleanly.
  rt.pressure.store(MemoryPressure::None, std::memory_order_release);
  KREQUIRE(vol.poll_memory_pressure().has_value());
}

KTEST(Orbis, multi_temperature_stream_separation) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  auto base_st = vol.alloc_stats();
  KEXPECT(base_st.effective_segment_blocks >= SMALL_FILE_SLAB_BLOCKS);
  // Format placed metadata in the Hot stream.
  KEXPECT(base_st.stream_active[static_cast<std::size_t>(AllocStream::Hot)]);
  KEXPECT(base_st.stream_alloc_blocks[static_cast<std::size_t>(AllocStream::Hot)] > 0u);

  // Warm stream: medium file (> 16 KiB) at offset 0.
  auto f_warm = vol.create_file(ROOT_INODE_ID, "warm.bin");
  KREQUIRE(f_warm.has_value());
  std::array<std::byte, 8 * BLOCK_SIZE> warm_buf{};
  fill_pattern(warm_buf, 33);
  KREQUIRE_EQ(*vol.write(*f_warm, 0, warm_buf), warm_buf.size());

  // Cold stream: multi-chunk sequential write (>= 128 KiB, second 64 KiB chunk routes to Cold).
  auto f_cold = vol.create_file(ROOT_INODE_ID, "cold.bin");
  KREQUIRE(f_cold.has_value());
  std::array<std::byte, 2 * MAX_EXTENT_BYTES> cold_buf{};
  fill_pattern(cold_buf, 77);
  KREQUIRE_EQ(*vol.write(*f_cold, 0, cold_buf), cold_buf.size());

  auto st = vol.alloc_stats();
  KEXPECT(st.stream_active[static_cast<std::size_t>(AllocStream::Hot)]);
  KEXPECT(st.stream_active[static_cast<std::size_t>(AllocStream::Warm)]);
  KEXPECT(st.stream_active[static_cast<std::size_t>(AllocStream::Cold)]);

  // Hot, Warm, and Cold write heads must reside in physically distinct segments.
  std::uint64_t hot_seg = st.stream_active_seg[static_cast<std::size_t>(AllocStream::Hot)];
  std::uint64_t warm_seg = st.stream_active_seg[static_cast<std::size_t>(AllocStream::Warm)];
  std::uint64_t cold_seg = st.stream_active_seg[static_cast<std::size_t>(AllocStream::Cold)];
  KEXPECT(hot_seg != warm_seg);
  KEXPECT(hot_seg != cold_seg);
  KEXPECT(warm_seg != cold_seg);

  KREQUIRE(vol.sync().has_value());
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, small_file_64k_slab_coalescing) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  auto dir_a = vol.mkdir(ROOT_INODE_ID, "dir_a");
  auto dir_b = vol.mkdir(ROOT_INODE_ID, "dir_b");
  KREQUIRE(dir_a.has_value());
  KREQUIRE(dir_b.has_value());

  std::array<std::byte, 2 * BLOCK_SIZE> payload{};  // 8 KiB small file (2..16 KiB slab class)
  std::array<std::uint64_t, 6> inos_a{};
  for (std::size_t i = 0; i < inos_a.size(); ++i) {
    char name[16] = "a0.bin";
    name[1] = static_cast<char>('0' + i);
    auto f = vol.create_file(*dir_a, name);
    KREQUIRE(f.has_value());
    inos_a[i] = *f;
    fill_pattern(payload, static_cast<std::uint8_t>(10 + i));
    KREQUIRE_EQ(*vol.write(*f, 0, payload), payload.size());
  }

  // Interleave small files in dir_b; they must open a separate 64 KiB slab.
  for (std::size_t i = 0; i < 3; ++i) {
    char name[16] = "b0.bin";
    name[1] = static_cast<char>('0' + i);
    auto f = vol.create_file(*dir_b, name);
    KREQUIRE(f.has_value());
    fill_pattern(payload, static_cast<std::uint8_t>(90 + i));
    KREQUIRE_EQ(*vol.write(*f, 0, payload), payload.size());
  }

  auto st = vol.alloc_stats();
  KEXPECT_EQ(st.slab_opens, 2u);
  KEXPECT_EQ(st.slab_hits, 7u);  // 5 hits in dir_a + 2 hits in dir_b

  KREQUIRE(vol.sync().has_value());
  KEXPECT(vol.fsck().has_value());

  // Verify every coalesced small file reads back cleanly after remount.
  TestVol vol2{disk, cache, rt};
  KREQUIRE(vol2.mount().has_value());
  std::array<std::byte, 2 * BLOCK_SIZE> verify{};
  for (std::size_t i = 0; i < inos_a.size(); ++i) {
    fill_pattern(payload, static_cast<std::uint8_t>(10 + i));
    KREQUIRE_EQ(*vol2.read(inos_a[i], 0, verify), verify.size());
    KEXPECT_EQ(std::memcmp(payload.data(), verify.data(), payload.size()), 0);
  }
}

KTEST(Orbis, stream_and_slab_rollback_and_remount) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  auto f = vol.create_file(ROOT_INODE_ID, "rb.bin");
  KREQUIRE(f.has_value());
  KREQUIRE(vol.sync().has_value());

  auto before_fs = vol.statfs();
  KREQUIRE(before_fs.has_value());

  // Inject an I/O fault during a small-file slab write and verify TxGuard rolls back cleanly.
  std::array<std::byte, 2 * BLOCK_SIZE> buf{};
  fill_pattern(buf, 55);
  disk.io_fail_after = disk.write_ops;
  auto wr = vol.write(*f, 0, buf);
  KEXPECT(!wr.has_value());
  KEXPECT_EQ(wr.error(), FsError::IoError);
  disk.clear_fault();

  auto after_fs = vol.statfs();
  KREQUIRE(after_fs.has_value());
  KEXPECT_EQ(after_fs->free_blocks, before_fs->free_blocks);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, rmap_and_zero_knowledge_locked_gc) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};

  VolumeKey kek{};
  for (std::size_t i = 0; i < kek.size(); ++i) {
    kek[i] = static_cast<std::byte>(0xA0u + i);
  }

  std::uint64_t keep_ino = 0;
  std::array<std::byte, 8 * BLOCK_SIZE> keep_data{};
  fill_pattern(keep_data, 42);

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format({.enc_algo = EncAlgo::XChaCha20Poly1305,
                         .compression = CompressionCodec::Lz4,
                         .kek = kek})
                 .has_value());

    // Write several Warm files into the same segment, then delete half to fragment it.
    auto f1 = vol.create_file(ROOT_INODE_ID, "keep.enc");
    auto f2 = vol.create_file(ROOT_INODE_ID, "drop1.enc");
    auto f3 = vol.create_file(ROOT_INODE_ID, "drop2.enc");
    KREQUIRE(f1 && f2 && f3);
    keep_ino = *f1;

    KREQUIRE_EQ(*vol.write(*f1, 0, keep_data), keep_data.size());
    KREQUIRE_EQ(*vol.write(*f2, 0, keep_data), keep_data.size());
    KREQUIRE_EQ(*vol.write(*f3, 0, keep_data), keep_data.size());
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "drop1.enc").has_value());
    KREQUIRE(vol.unlink(ROOT_INODE_ID, "drop2.enc").has_value());
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.rmap_entry_count() >= 1u);
  }

  // Remount LOCKED (no unlock_volume) and run zero-knowledge GC on the fragmented segment.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.is_encrypted());
    KEXPECT(!vol.is_unlocked());
    KEXPECT(vol.rmap_entry_count() >= 1u);

    auto gc =
        vol.gc_segments({.max_segments = 4, .max_relocate_blocks = 128, .min_free_percent = 10});
    KREQUIRE(gc.has_value());
    KEXPECT(gc->segments_evacuated >= 1u);
    KEXPECT(gc->extents_relocated >= 1u);
    KEXPECT(vol.fsck().has_value());

    // Unlock and verify the relocated encrypted extent still authenticates and decrypts cleanly.
    KREQUIRE(vol.unlock_volume(kek).has_value());
    std::array<std::byte, 8 * BLOCK_SIZE> out{};
    KREQUIRE_EQ(*vol.read(keep_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(keep_data.data(), out.data(), keep_data.size()), 0);
  }
}

KTEST(Orbis, gc_qos_budget_and_reflink_relocation) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  auto src = vol.create_file(ROOT_INODE_ID, "src.bin");
  auto dst = vol.create_file(ROOT_INODE_ID, "dst.bin");
  KREQUIRE(src && dst);

  std::array<std::byte, 8 * BLOCK_SIZE> buf{};
  fill_pattern(buf, 99);
  KREQUIRE_EQ(*vol.write(*src, 0, buf), buf.size());
  KREQUIRE(vol.reflink(*src, *dst).has_value());
  KREQUIRE(vol.sync().has_value());

  // Identify the Warm segment holding the reflinked extent and evacuate it.
  auto st = vol.alloc_stats();
  std::uint64_t warm_seg = st.stream_active_seg[static_cast<std::size_t>(AllocStream::Warm)];
  KEXPECT_EQ(vol.rmap_entry_count(), 2u);
  KEXPECT_EQ(vol.segment_live_blocks(warm_seg), 8u);

  auto ev = vol.evacuate_segment(warm_seg, /*relocate_metadata=*/true, /*checkpoint=*/true);
  KREQUIRE(ev.has_value());
  // Both reflinked owners must have been repointed.
  KEXPECT(ev->extents_relocated >= 2u);
  KEXPECT_EQ(vol.segment_live_blocks(warm_seg), 0u);
  KEXPECT(vol.fsck().has_value());

  // Unlink src and verify dst still reads intact (refcount transferred to new LBA).
  KREQUIRE(vol.unlink(ROOT_INODE_ID, "src.bin").has_value());
  KREQUIRE(vol.sync().has_value());

  std::array<std::byte, 8 * BLOCK_SIZE> out{};
  KREQUIRE_EQ(*vol.read(*dst, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(buf.data(), out.data(), buf.size()), 0);
}

KTEST(Orbis, online_volume_shrink_and_remount) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};

  std::array<std::byte, 6 * BLOCK_SIZE> payload{};
  fill_pattern(payload, 61);
  std::uint64_t keep_ino = 0;

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    // Push allocations past block 600 by creating temporary files, then deleting them.
    for (int i = 0; i < 6; ++i) {
      char name[16] = "tmp0.bin";
      name[3] = static_cast<char>('0' + i);
      auto f = vol.create_file(ROOT_INODE_ID, name);
      KREQUIRE(f.has_value());
      KREQUIRE_EQ(*vol.write(*f, 0, payload), payload.size());
    }

    auto keep = vol.create_file(ROOT_INODE_ID, "survivor.bin");
    KREQUIRE(keep.has_value());
    keep_ino = *keep;
    KREQUIRE_EQ(*vol.write(*keep, 0, payload), payload.size());

    for (int i = 0; i < 6; ++i) {
      char name[16] = "tmp0.bin";
      name[3] = static_cast<char>('0' + i);
      KREQUIRE(vol.unlink(ROOT_INODE_ID, name).has_value());
    }

    KREQUIRE(vol.sync().has_value());

    auto sh = vol.shrink_volume(512);
    KREQUIRE_EQ(sh.has_value() ? 0 : static_cast<int>(sh.error()), 0);
    KEXPECT_EQ(sh->old_total_blocks, 1024u);
    KEXPECT_EQ(sh->new_total_blocks, 512u);
    KEXPECT(vol.fsck().has_value());
  }

  // Truncate the backing block device to 512 blocks and verify clean remount + full data integrity.
  disk.shrink_blocks(512);
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    auto st = vol.statfs();
    KREQUIRE(st.has_value());
    KEXPECT_EQ(st->total_blocks, 512u);
    KEXPECT(vol.fsck().has_value());

    std::array<std::byte, 6 * BLOCK_SIZE> out{};
    KREQUIRE_EQ(*vol.read(keep_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(payload.data(), out.data(), payload.size()), 0);
  }
}

KTEST(Orbis, storage_policy_inheritance_validation_and_immutability) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  std::uint64_t child_ino = 0;

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    auto dir = vol.mkdir(ROOT_INODE_ID, "cold_dir");
    KREQUIRE(dir.has_value());

    // Invalid policy version / unknown mask must be rejected.
    StoragePolicyVal bad{};
    bad.version = 2;
    KEXPECT_EQ(vol.set_storage_policy(*dir, bad).error(), FsError::InvalidArgument);

    StoragePolicyVal bad_mask{};
    bad_mask.mask = static_cast<PolicyFieldMask>(1u << 20);
    KEXPECT_EQ(vol.set_storage_policy(*dir, bad_mask).error(), FsError::InvalidArgument);

    StoragePolicyVal pol{};
    pol.mask = PolicyFieldMask::Stream | PolicyFieldMask::Compression | PolicyFieldMask::DedupOptIn;
    pol.preferred_stream = AllocStream::Cold;
    pol.compression = CompressionCodec::Lz4;
    pol.dedup_opt_in = 1;
    KREQUIRE(vol.set_storage_policy(*dir, pol).has_value());

    auto f = vol.create_file(*dir, "inherited.bin");
    KREQUIRE(f.has_value());
    child_ino = *f;

    auto got = vol.get_storage_policy(child_ino);
    KREQUIRE(got.has_value() && got->has_value());
    KEXPECT_EQ((*got)->preferred_stream, AllocStream::Cold);
    KEXPECT_EQ((*got)->compression, CompressionCodec::Lz4);
    KEXPECT_EQ((*got)->dedup_opt_in, 1u);

    // Immutable files reject policy changes.
    KREQUIRE(vol.set_flags(child_ino, InodeFlags::Immutable).has_value());
    KEXPECT_EQ(vol.clear_storage_policy(child_ino).error(), FsError::Immutable);
    KEXPECT_EQ(vol.set_storage_policy(child_ino, pol).error(), FsError::Immutable);
    KREQUIRE(vol.set_flags(child_ino, InodeFlags::None).has_value());
    KREQUIRE(vol.sync().has_value());
  }

  // Remount: policy persists and routes writes to Cold even before any in-memory hint is set.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    std::uint64_t cold_before =
        vol.alloc_stats().stream_alloc_blocks[static_cast<std::size_t>(AllocStream::Cold)];
    std::array<std::byte, 4 * BLOCK_SIZE> buf{};
    fill_pattern(buf, 55);
    KREQUIRE_EQ(*vol.write(child_ino, 0, buf), buf.size());
    std::uint64_t cold_after =
        vol.alloc_stats().stream_alloc_blocks[static_cast<std::size_t>(AllocStream::Cold)];
    KEXPECT(cold_after > cold_before);
    KEXPECT(vol.fsck().has_value());
  }
}

KTEST(Orbis, quota_accounting_cross_uid_reflink_chown_and_rollback) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  // Soft > hard must be rejected.
  KEXPECT_EQ(vol.set_quota(1000, 8192, 4096, 0).error(), FsError::InvalidArgument);

  KREQUIRE(vol.set_quota(VOLUME_QUOTA_ID, 0, 128 * 1024, 16).has_value());
  KREQUIRE(vol.set_quota(1000, 0, 64 * 1024, 8).has_value());
  KREQUIRE(vol.set_quota(2000, 0, 64 * 1024, 8).has_value());

  auto f1 = vol.create_file(ROOT_INODE_ID, "u1.bin");
  auto f2 = vol.create_file(ROOT_INODE_ID, "u2.bin");
  KREQUIRE(f1 && f2);
  KREQUIRE(vol.chown(*f1, 1000, 1000).has_value());
  KREQUIRE(vol.chown(*f2, 2000, 2000).has_value());

  // Inline write -> promote to extent -> overwrite -> verify exact match with recompute_quota.
  std::array<std::byte, 32> tiny{};
  tiny.fill(std::byte{0x11});
  KREQUIRE_EQ(*vol.write(*f1, 0, tiny), tiny.size());

  auto check_exact = [&](std::uint64_t qid) {
    auto cur = vol.get_quota(qid);
    auto rec = vol.recompute_quota(qid);
    KREQUIRE(cur.has_value() && cur->has_value() && rec.has_value());
    KEXPECT_EQ((*cur)->exclusive_bytes, rec->exclusive_bytes);
    KEXPECT_EQ((*cur)->shared_bytes, rec->shared_bytes);
    KEXPECT_EQ((*cur)->inode_count, rec->inode_count);
  };
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);
  check_exact(2000);

  std::array<std::byte, 4 * BLOCK_SIZE> data{};
  fill_pattern(data, 71);
  KREQUIRE_EQ(*vol.write(*f1, 0, data), data.size());
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);

  // Cross-UID reflink: f1's exclusive extent becomes shared on both UID 1000 and UID 2000.
  KREQUIRE(vol.reflink(*f1, *f2).has_value());
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);
  check_exact(2000);

  // Single-block overwrite on f1 + truncate on f2 must stay exact.
  std::array<std::byte, BLOCK_SIZE> patch{};
  fill_pattern(patch, 93);
  KREQUIRE_EQ(*vol.write(*f1, 0, patch), patch.size());
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);
  check_exact(2000);

  // Hard limit rejection + TxGuard rollback preserves exact quota state.
  auto big = std::unique_ptr<std::byte[]>{new std::byte[80 * 1024]};
  std::memset(big.get(), 0x22, 80 * 1024);
  KEXPECT_EQ(vol.write(*f2, 0, {big.get(), 80 * 1024}).error(), FsError::QuotaExceeded);
  check_exact(VOLUME_QUOTA_ID);
  check_exact(2000);

  // chown transfers inode + bytes atomically.
  KREQUIRE(vol.chown(*f2, 1000, 1000).has_value());
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);
  check_exact(2000);

  KREQUIRE(vol.truncate(*f2, 0).has_value());
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);

  KREQUIRE(vol.unlink(ROOT_INODE_ID, "u1.bin").has_value());
  KREQUIRE(vol.unlink(ROOT_INODE_ID, "u2.bin").has_value());
  check_exact(VOLUME_QUOTA_ID);
  check_exact(1000);
  check_exact(2000);
  KREQUIRE(vol.sync().has_value());

  // Remount verifies quota-enabled volumes mount read-write and pass fsck.
  TestVol vol2{disk, cache, rt};
  KREQUIRE(vol2.mount().has_value());
  KEXPECT(!vol2.is_read_only());
  KEXPECT(vol2.fsck().has_value());
}

KTEST(Orbis, dedup_opt_in_zero_pin_and_encrypted_skip) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());
  KREQUIRE(vol.set_quota(VOLUME_QUOTA_ID, 0, 0, 0).has_value());

  StoragePolicyVal pol{};
  pol.mask = PolicyFieldMask::DedupOptIn;
  pol.dedup_opt_in = 1;

  auto f1 = vol.create_file(ROOT_INODE_ID, "dup1.bin");
  auto f2 = vol.create_file(ROOT_INODE_ID, "dup2.bin");
  KREQUIRE(f1 && f2);
  KREQUIRE(vol.set_storage_policy(*f1, pol).has_value());
  KREQUIRE(vol.set_storage_policy(*f2, pol).has_value());

  std::array<std::byte, 4 * BLOCK_SIZE> payload{};
  fill_pattern(payload, 0x3C);
  KREQUIRE_EQ(*vol.write(*f1, 0, payload), payload.size());
  KREQUIRE_EQ(*vol.write(*f2, 0, payload), payload.size());
  KREQUIRE(vol.sync().has_value());

  auto ds = vol.dedup_scan_and_merge(32);
  KREQUIRE(ds.has_value());
  KEXPECT(ds->extents_deduped >= 1u);
  KEXPECT_EQ(ds->blocks_saved, 4u);

  auto q_cur = vol.get_quota(VOLUME_QUOTA_ID);
  auto q_rec = vol.recompute_quota(VOLUME_QUOTA_ID);
  KREQUIRE(q_cur.has_value() && q_cur->has_value() && q_rec.has_value());
  KEXPECT_EQ((*q_cur)->exclusive_bytes, q_rec->exclusive_bytes);
  KEXPECT_EQ((*q_cur)->shared_bytes, q_rec->shared_bytes);

  KREQUIRE(vol.unlink(ROOT_INODE_ID, "dup1.bin").has_value());
  KREQUIRE(vol.sync().has_value());
  std::array<std::byte, 4 * BLOCK_SIZE> out{};
  KREQUIRE_EQ(*vol.read(*f2, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(payload.data(), out.data(), payload.size()), 0);
  KEXPECT(vol.fsck().has_value());

  // Encrypted volumes must never cross-dedup ciphertext/StrictConfidential extents.
  TestDisk edisk{512};
  VolumeKey kek{};
  kek.fill(std::byte{0x77});
  TestVol evol{edisk, cache, rt};
  KREQUIRE(evol.format({.enc_algo = EncAlgo::XChaCha20Poly1305,
                        .policy_flags = VolumePolicyFlags::StrictConfidential,
                        .kek = kek})
               .has_value());
  auto ef1 = evol.create_file(ROOT_INODE_ID, "e1.bin");
  auto ef2 = evol.create_file(ROOT_INODE_ID, "e2.bin");
  KREQUIRE(ef1 && ef2);
  KREQUIRE(evol.set_storage_policy(*ef1, pol).has_value());
  KREQUIRE(evol.set_storage_policy(*ef2, pol).has_value());
  KREQUIRE_EQ(*evol.write(*ef1, 0, payload), payload.size());
  KREQUIRE_EQ(*evol.write(*ef2, 0, payload), payload.size());
  auto eds = evol.dedup_scan_and_merge(32);
  KREQUIRE(eds.has_value());
  KEXPECT_EQ(eds->extents_deduped, 0u);
}

KTEST(Orbis, dup_meta_self_healing_cache_coherency_and_shrink) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  std::uint64_t root_lba = 0;

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format({.meta_redundancy = RedundancyProfile::DupMeta}).has_value());
    KEXPECT(vol.dup_meta_enabled());

    // Unsynced reads must see dirty DUP_META nodes via BlockCache coherency.
    auto f = vol.create_file(ROOT_INODE_ID, "healed.txt");
    KREQUIRE(f.has_value());
    std::array<std::byte, 5> msg{std::byte{'D'}, std::byte{'U'}, std::byte{'P'}, std::byte{'2'},
                                 std::byte{'!'}};
    KREQUIRE_EQ(*vol.write(*f, 0, msg), msg.size());
    std::array<std::byte, 5> out{};
    KREQUIRE_EQ(*vol.read(*f, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(msg.data(), out.data(), msg.size()), 0);

    KREQUIRE(vol.sync().has_value());
    root_lba = vol.superblock().main_root.lba;
  }

  // Corrupt primary copy -> fsck heals transparently from mirror.
  disk.flip_bit(root_lba, 128, 0xFF);
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());
    KEXPECT(vol.meta_self_heal_count() >= 1u);
  }

  // Corrupt mirror copy -> fsck scrubs and heals mirror from healthy primary.
  disk.flip_bit(root_lba + 1, 128, 0xFF);
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.fsck().has_value());
    KEXPECT(vol.meta_self_heal_count() >= 1u);

    // Online shrink under DUP_META must relocate 2-block nodes & device_table_ptr cleanly.
    auto sh = vol.shrink_volume(512);
    KREQUIRE(sh.has_value());
    KEXPECT(vol.fsck().has_value());
  }

  // Double corruption (both primary and mirror) must fail loudly.
  {
    disk.shrink_blocks(512);
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    std::uint64_t new_root = vol.superblock().main_root.lba;
    disk.flip_bit(new_root, 128, 0xFF);
    disk.flip_bit(new_root + 1, 128, 0xFF);
    KEXPECT(!vol.fsck().has_value());
  }
}

struct FdpZnsTestDisk {
  TestDisk inner;
  std::uint64_t zone_secs{64};  // 32 KiB zones (8 blocks)
  bool fdp_on{true};
  std::uint64_t hinted_writes{0};
  std::uint64_t zone_resets{0};
  std::uint16_t last_ruh{0xFFFF};

  explicit FdpZnsTestDisk(std::uint64_t blocks = 1024) noexcept : inner{blocks} {}

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return inner.sector_size(); }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return inner.total_sectors(); }
  [[nodiscard]] Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                          std::span<std::byte> out) noexcept {
    return inner.read_sectors(lba, count, out);
  }
  [[nodiscard]] Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                           std::span<const std::byte> in, bool fua) noexcept {
    return inner.write_sectors(lba, count, in, fua);
  }
  [[nodiscard]] Result<void> flush() noexcept { return inner.flush(); }
  [[nodiscard]] Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    return inner.discard(lba, count);
  }
  [[nodiscard]] bool fdp_enabled() const noexcept { return fdp_on; }
  [[nodiscard]] Result<void> write_sectors_hinted(std::uint64_t lba, std::uint32_t count,
                                                  std::span<const std::byte> in, bool fua,
                                                  std::uint16_t placement_handle) noexcept {
    ++hinted_writes;
    last_ruh = placement_handle;
    return inner.write_sectors(lba, count, in, fua);
  }
  [[nodiscard]] std::uint64_t zns_zone_sectors() const noexcept { return zone_secs; }
  [[nodiscard]] Result<void> zone_reset(std::uint64_t zone_start_lba) noexcept {
    if (zone_secs == 0 || (zone_start_lba % zone_secs) != 0) {
      return std::unexpected(FsError::InvalidArgument);
    }

    ++zone_resets;
    return {};
  }
};

static_assert(FdpBlockTransport<FdpZnsTestDisk>);
static_assert(ZnsBlockTransport<FdpZnsTestDisk>);

KTEST(Orbis, device_table_routing_shrink_and_fdp_zns_hints) {
  FdpZnsTestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};

  {
    Volume<FdpZnsTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    // Device 0 cannot be marked Offline.
    KEXPECT_EQ(vol.set_device_state(0, DeviceState::Offline).error(), FsError::InvalidArgument);

    DeviceDescriptor cold_dev{};
    cold_dev.device_id = 1;
    cold_dev.tier = DeviceTier::CapacityHdd;
    cold_dev.state = DeviceState::Online;
    cold_dev.total_blocks = 2048;
    cold_dev.sector_size = BLOCK_SIZE;
    KREQUIRE(vol.register_device(cold_dev).has_value());
    KEXPECT_EQ(vol.select_device_for_tier(DeviceTier::CapacityHdd), 1u);

    KREQUIRE(vol.set_device_state(1, DeviceState::Draining).has_value());
    KEXPECT_EQ(vol.select_device_for_tier(DeviceTier::CapacityHdd), 0u);

    // Multi-block write routes through FDP hinted path.
    auto f = vol.create_file(ROOT_INODE_ID, "fdp.bin");
    KREQUIRE(f.has_value());
    std::array<std::byte, 4 * BLOCK_SIZE> buf{};
    fill_pattern(buf, 88);
    KREQUIRE_EQ(*vol.write(*f, 0, buf), buf.size());
    KEXPECT(disk.hinted_writes >= 1u);

    KREQUIRE(vol.sync().has_value());
    KREQUIRE(vol.shrink_volume(512).has_value());
  }

  disk.inner.shrink_blocks(512);
  {
    Volume<FdpZnsTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT_EQ(vol.device_count(), 2u);
    auto d0 = vol.device_descriptor(0);
    auto d1 = vol.device_descriptor(1);
    KREQUIRE(d0.has_value() && d1.has_value());
    KEXPECT_EQ(d0->total_blocks, 512u);
    KEXPECT_EQ(d1->state, DeviceState::Draining);
    KEXPECT(vol.fsck().has_value());
  }
}

KTEST(Orbis, deep_fsck_allocator_refcount_and_quota_checks) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  KREQUIRE(vol.set_quota(VOLUME_QUOTA_ID, 64 * 1024, 128 * 1024, 16).has_value());

  auto f1 = vol.create_file(ROOT_INODE_ID, "a.bin", 0644);
  auto f2 = vol.create_file(ROOT_INODE_ID, "b.bin", 0644);
  KREQUIRE(f1.has_value() && f2.has_value());

  std::array<std::byte, 16384> data{};
  fill_pattern(data, 29);

  KREQUIRE(vol.write(*f1, 0, data).has_value());
  KREQUIRE(vol.reflink(*f1, *f2).has_value());
  KREQUIRE(vol.create_snapshot("s1").has_value());
  KREQUIRE(vol.sync().has_value());

  // Deep fsck passes on a valid volume with active snapshots, reflinks, and quotas.
  KEXPECT(vol.fsck().has_value());

  // Online scrub reports zero checksum errors across main_root + snapshot.
  auto st = vol.scrub();
  KREQUIRE(st.has_value());
  KEXPECT(st->metadata_nodes_checked > 0u);
  KEXPECT(st->extents_checked >= 2u);
  KEXPECT_EQ(st->checksum_errors, 0u);
}

KTEST(Orbis, online_scrub_bitrot_detection_and_locked_volume) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};

  VolumeKey kek{};
  for (std::size_t i = 0; i < kek.size(); ++i) {
    kek[i] = static_cast<std::byte>(0xA0 + i);
  }

  FormatOptions opts{};
  opts.enc_algo = EncAlgo::XChaCha20Poly1305;
  opts.kek = kek;
  opts.meta_redundancy = RedundancyProfile::DupMeta;
  KREQUIRE(vol.format(opts).has_value());

  auto f = vol.create_file(ROOT_INODE_ID, "secret.bin", 0644);
  KREQUIRE(f.has_value());

  std::array<std::byte, 8192> plain{};
  fill_pattern(plain, 43);

  KREQUIRE(vol.write(*f, 0, plain).has_value());
  KREQUIRE(vol.sync().has_value());

  // Clean unlocked scrub verifies AEAD tags with 0 errors.
  auto ok_st = vol.scrub();
  KREQUIRE(ok_st.has_value());
  KEXPECT_EQ(ok_st->encrypted_extents_checked, 1u);
  KEXPECT_EQ(ok_st->checksum_errors, 0u);

  // Corrupt primary main_root (DUP_META self-heals) and scrub while locked.
  disk.flip_bit(vol.superblock().main_root.lba, 128, 0xFF);

  KREQUIRE(vol.mount().has_value());  // Mounted locked.
  auto locked_st = vol.scrub();
  KREQUIRE(locked_st.has_value());
  KEXPECT(locked_st->encrypted_extents_skipped_locked >= 1u);
  KEXPECT_EQ(locked_st->checksum_errors, 0u);

  // Unlock and inject bit-rot into a non-node data block; unlocked scrub must catch AEAD failure.
  KREQUIRE(vol.unlock_volume(kek).has_value());
  std::uint32_t spb = BLOCK_SIZE / disk.sector_size();
  std::array<std::byte, BLOCK_SIZE> blk{};
  bool corrupted = false;
  for (std::uint64_t lba =
           first_data_lba(vol.superblock().wal_ring_start_lba, vol.superblock().wal_ring_blocks);
       lba < vol.superblock().next_alloc_lba; ++lba) {
    if (!disk.read_sectors(lba * spb, spb, blk)) {
      continue;
    }

    std::uint32_t magic = 0;
    std::memcpy(&magic, blk.data(), sizeof(magic));
    if (magic == NODE_MAGIC) {
      continue;
    }

    bool any_nonzero = false;
    for (std::byte b : blk) {
      if (b != std::byte{0}) {
        any_nonzero = true;
        break;
      }
    }

    if (any_nonzero) {
      disk.flip_bit(lba, 64, 0x55);
      corrupted = true;
      break;
    }
  }
  KREQUIRE(corrupted);

  auto bad_st = vol.scrub();
  KREQUIRE(bad_st.has_value());
  KEXPECT(bad_st->checksum_errors >= 1u);
}

struct MultiDevTestDisk {
  TestDisk dev0;
  TestDisk dev1;
  std::uint64_t dev1_writes{0};
  std::uint64_t dev1_reads{0};

  MultiDevTestDisk(std::uint64_t b0 = 1024, std::uint64_t b1 = 1024) noexcept
      : dev0{b0}, dev1{b1} {}

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return dev0.sector_size(); }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return dev0.total_sectors(); }
  [[nodiscard]] Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                          std::span<std::byte> out) noexcept {
    return dev0.read_sectors(lba, count, out);
  }

  [[nodiscard]] Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                           std::span<const std::byte> in, bool fua) noexcept {
    return dev0.write_sectors(lba, count, in, fua);
  }

  [[nodiscard]] Result<void> flush() noexcept { return dev0.flush(); }
  [[nodiscard]] Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    return dev0.discard(lba, count);
  }

  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t id) const noexcept {
    return id == 1 ? dev1.sector_size() : dev0.sector_size();
  }
  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t id) const noexcept {
    return id == 1 ? dev1.total_sectors() : dev0.total_sectors();
  }
  [[nodiscard]] Result<void> read_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                 std::uint32_t count,
                                                 std::span<std::byte> out) noexcept {
    if (id == 1) {
      ++dev1_reads;
      return dev1.read_sectors(lba, count, out);
    }

    return dev0.read_sectors(lba, count, out);
  }
  [[nodiscard]] Result<void> write_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                  std::uint32_t count,
                                                  std::span<const std::byte> in,
                                                  bool fua) noexcept {
    if (id == 1) {
      ++dev1_writes;
      return dev1.write_sectors(lba, count, in, fua);
    }

    return dev0.write_sectors(lba, count, in, fua);
  }
  [[nodiscard]] Result<void> flush_device(std::uint16_t id) noexcept {
    return id == 1 ? dev1.flush() : dev0.flush();
  }
  [[nodiscard]] Result<void> discard_device(std::uint16_t id, std::uint64_t lba,
                                            std::uint32_t count) noexcept {
    return id == 1 ? dev1.discard(lba, count) : dev0.discard(lba, count);
  }
};
static_assert(MultiDeviceTransport<MultiDevTestDisk>);

KTEST(Orbis, data_redundancy_mirror_ecrs_and_persisted_rmap) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  std::uint64_t m2_ino = 0;
  std::uint64_t ec_ino = 0;
  std::array<std::byte, 16384> m2_data{};
  std::array<std::byte, 16384> ec_data{};
  fill_pattern(m2_data, 17);
  fill_pattern(ec_data, 63);

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    auto f_m2 = vol.create_file(ROOT_INODE_ID, "mirror2.bin", 0644);
    auto f_ec = vol.create_file(ROOT_INODE_ID, "ecrs.bin", 0644);
    KREQUIRE(f_m2.has_value() && f_ec.has_value());
    m2_ino = *f_m2;
    ec_ino = *f_ec;

    StoragePolicyVal p_m2{};
    p_m2.mask = PolicyFieldMask::Redundancy;
    p_m2.redundancy = RedundancyProfile::Mirror2;
    KREQUIRE(vol.set_storage_policy(m2_ino, p_m2).has_value());

    StoragePolicyVal p_ec{};
    p_ec.mask = PolicyFieldMask::Redundancy;
    p_ec.redundancy = RedundancyProfile::EcRs;
    KREQUIRE(vol.set_storage_policy(ec_ino, p_ec).has_value());

    KREQUIRE_EQ(*vol.write(m2_ino, 0, m2_data), m2_data.size());
    KREQUIRE_EQ(*vol.write(ec_ino, 0, ec_data), ec_data.size());
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.fsck().has_value());
  }

  // Remount loads RMAP directly from persisted rmap_root without walking main_root.
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.rmap_loaded_from_disk());
    KEXPECT(vol.rmap_entry_count() >= 2u);

    // Corrupt one non-node data block; Mirror2 / EcRs must self-heal transparently on read.
    std::uint32_t spb = BLOCK_SIZE / disk.sector_size();
    std::array<std::byte, BLOCK_SIZE> blk{};
    std::uint32_t flipped = 0;
    for (std::uint64_t lba =
             first_data_lba(vol.superblock().wal_ring_start_lba, vol.superblock().wal_ring_blocks);
         lba < vol.superblock().next_alloc_lba && flipped < 1; ++lba) {
      if (!disk.read_sectors(lba * spb, spb, blk)) {
        continue;
      }

      std::uint32_t magic = 0;
      std::memcpy(&magic, blk.data(), sizeof(magic));
      if (magic == NODE_MAGIC) {
        continue;
      }

      bool any_nz = false;
      for (std::byte b : blk) {
        if (b != std::byte{0}) {
          any_nz = true;
          break;
        }
      }

      if (any_nz) {
        disk.flip_bit(lba, 32, 0xFF);
        ++flipped;
      }
    }
    KREQUIRE_EQ(flipped, 1u);

    std::array<std::byte, 16384> out1{};
    std::array<std::byte, 16384> out2{};
    KREQUIRE_EQ(*vol.read(m2_ino, 0, out1), out1.size());
    KREQUIRE_EQ(*vol.read(ec_ino, 0, out2), out2.size());
    KEXPECT_EQ(std::memcmp(m2_data.data(), out1.data(), m2_data.size()), 0);
    KEXPECT_EQ(std::memcmp(ec_data.data(), out2.data(), ec_data.size()), 0);
    KEXPECT(vol.data_self_heal_count() >= 1u);
  }
}

KTEST(Orbis, multi_device_physical_io_dispatch) {
  MultiDevTestDisk disk{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 1024;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  auto f = vol.create_file(ROOT_INODE_ID, "tiered.bin", 0644);
  KREQUIRE(f.has_value());

  StoragePolicyVal pol{};
  pol.mask = PolicyFieldMask::Tier;
  pol.target_tier = DeviceTier::CapacityHdd;
  KREQUIRE(vol.set_storage_policy(*f, pol).has_value());

  std::array<std::byte, 8192> payload{};
  fill_pattern(payload, 91);
  KREQUIRE_EQ(*vol.write(*f, 0, payload), payload.size());
  KEXPECT(disk.dev1_writes >= 1u);

  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.mount().has_value());

  std::array<std::byte, 8192> out{};
  KREQUIRE_EQ(*vol.read(*f, 0, out), out.size());
  KEXPECT(disk.dev1_reads >= 1u);
  KEXPECT_EQ(std::memcmp(payload.data(), out.data(), payload.size()), 0);
}

KTEST(Orbis, shrink_relocates_persisted_rmap_root_and_remounts) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  std::array<std::byte, BLOCK_SIZE> buf{};
  std::array<std::uint64_t, 20> inos{};

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    for (std::size_t i = 0; i < inos.size(); ++i) {
      std::array<char, 16> name{};
      name[0] = 'r';
      name[1] = static_cast<char>('0' + (i / 10));
      name[2] = static_cast<char>('0' + (i % 10));
      auto f = vol.create_file(ROOT_INODE_ID, std::string_view{name.data(), 3}, 0644);
      KREQUIRE(f.has_value());
      inos[i] = *f;
      fill_pattern(buf, static_cast<std::uint8_t>(i + 1));
      KREQUIRE_EQ(*vol.write(*f, 0, buf), buf.size());
    }

    KREQUIRE(vol.sync().has_value());
    KREQUIRE(!vol.superblock().rmap_root.empty());

    auto sh = vol.shrink_volume(512);
    KREQUIRE(sh.has_value());
    auto new_slots = superblock_slot_lbas(512);
    KEXPECT(!vol.superblock().rmap_root.empty());
    KEXPECT(vol.superblock().rmap_root.lba < new_slots[2]);
    KEXPECT_NE(vol.superblock().rmap_root.lba, new_slots[1]);
    KEXPECT(vol.fsck().has_value());
  }

  disk.shrink_blocks(512);
  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.rmap_loaded_from_disk());
    KEXPECT_EQ(vol.rmap_entry_count(), inos.size());
    KEXPECT(vol.fsck().has_value());

    std::array<std::byte, BLOCK_SIZE> out{};
    for (std::size_t i = 0; i < inos.size(); ++i) {
      fill_pattern(buf, static_cast<std::uint8_t>(i + 1));
      KREQUIRE_EQ(*vol.read(inos[i], 0, out), out.size());
      KEXPECT_EQ(std::memcmp(buf.data(), out.data(), buf.size()), 0);
    }
  }
}

KTEST(Orbis, scrub_heals_redundant_and_verifies_multidevice_extents) {
  {
    TestDisk disk{1024};
    TrackingCache cache{};
    TestRuntime rt{};
    TestVol vol{disk, cache, rt};

    VolumeKey kek{};
    for (std::size_t i = 0; i < kek.size(); ++i) {
      kek[i] = static_cast<std::byte>(0x5A ^ i);
    }

    FormatOptions opts{};
    opts.enc_algo = EncAlgo::XChaCha20Poly1305;
    opts.kek = kek;
    opts.meta_redundancy = RedundancyProfile::DupMeta;
    KREQUIRE(vol.format(opts).has_value());

    auto f_m2 = vol.create_file(ROOT_INODE_ID, "enc_m2.bin", 0644);
    auto f_ec = vol.create_file(ROOT_INODE_ID, "enc_ec.bin", 0644);
    KREQUIRE(f_m2.has_value() && f_ec.has_value());

    StoragePolicyVal p_m2{};
    p_m2.mask = PolicyFieldMask::Redundancy;
    p_m2.redundancy = RedundancyProfile::Mirror2;
    KREQUIRE(vol.set_storage_policy(*f_m2, p_m2).has_value());

    StoragePolicyVal p_ec{};
    p_ec.mask = PolicyFieldMask::Redundancy;
    p_ec.redundancy = RedundancyProfile::EcRs;
    KREQUIRE(vol.set_storage_policy(*f_ec, p_ec).has_value());

    std::array<std::byte, 8192> d1{};
    std::array<std::byte, 8192> d2{};
    fill_pattern(d1, 31);
    fill_pattern(d2, 77);
    KREQUIRE_EQ(*vol.write(*f_m2, 0, d1), d1.size());
    KREQUIRE_EQ(*vol.write(*f_ec, 0, d2), d2.size());
    KREQUIRE(vol.sync().has_value());

    // Corrupt one non-node data block; zero-plaintext scrub must heal it transparently.
    std::uint32_t spb = BLOCK_SIZE / disk.sector_size();
    std::array<std::byte, BLOCK_SIZE> blk{};
    bool flipped = false;
    for (std::uint64_t lba =
             first_data_lba(vol.superblock().wal_ring_start_lba, vol.superblock().wal_ring_blocks);
         lba < vol.superblock().next_alloc_lba; ++lba) {
      if (!disk.read_sectors(lba * spb, spb, blk)) {
        continue;
      }

      std::uint32_t magic = 0;
      std::memcpy(&magic, blk.data(), sizeof(magic));
      if (magic == NODE_MAGIC) {
        continue;
      }

      bool any_nz = false;
      for (std::byte b : blk) {
        if (b != std::byte{0}) {
          any_nz = true;
          break;
        }
      }

      if (any_nz) {
        disk.flip_bit(lba, 16, 0xA5);
        flipped = true;
        break;
      }
    }
    KREQUIRE(flipped);

    auto st = vol.scrub();
    KREQUIRE(st.has_value());
    KEXPECT_EQ(st->checksum_errors, 0u);
    KEXPECT(st->encrypted_extents_checked >= 2u);
    KEXPECT(st->data_self_heals >= 1u);

    std::array<std::byte, 8192> o1{};
    std::array<std::byte, 8192> o2{};
    KREQUIRE_EQ(*vol.read(*f_m2, 0, o1), o1.size());
    KREQUIRE_EQ(*vol.read(*f_ec, 0, o2), o2.size());
    KEXPECT_EQ(std::memcmp(d1.data(), o1.data(), d1.size()), 0);
    KEXPECT_EQ(std::memcmp(d2.data(), o2.data(), d2.size()), 0);
  }

  {
    MultiDevTestDisk disk{1024, 1024};
    TrackingCache cache{};
    TestRuntime rt{};
    Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());

    DeviceDescriptor cold{};
    cold.device_id = 1;
    cold.tier = DeviceTier::CapacityHdd;
    cold.state = DeviceState::Online;
    cold.total_blocks = 1024;
    cold.sector_size = BLOCK_SIZE;
    KREQUIRE(vol.register_device(cold).has_value());

    auto f = vol.create_file(ROOT_INODE_ID, "md_scrub.bin", 0644);
    KREQUIRE(f.has_value());
    StoragePolicyVal pol{};
    pol.mask = PolicyFieldMask::Tier;
    pol.target_tier = DeviceTier::CapacityHdd;
    KREQUIRE(vol.set_storage_policy(*f, pol).has_value());

    std::array<std::byte, 8192> payload{};
    fill_pattern(payload, 53);
    KREQUIRE_EQ(*vol.write(*f, 0, payload), payload.size());
    KREQUIRE(vol.sync().has_value());

    auto st = vol.scrub();
    KREQUIRE(st.has_value());
    KEXPECT_EQ(st->checksum_errors, 0u);
    KEXPECT(st->extents_checked >= 1u);
  }
}

KTEST(Orbis, tx_rollback_rmap_undo_and_gc_cost_benefit) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  TestVol vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  // Verify O(tx_size) RMAP undo on QuotaExceeded rollback.
  KREQUIRE(vol.set_quota(1000, 0, 8192, 0).has_value());
  auto qf = vol.create_file(ROOT_INODE_ID, "q.bin", 0644);
  KREQUIRE(qf.has_value());
  KREQUIRE(vol.chown(*qf, 1000, 1000).has_value());

  std::array<std::byte, 4096> one_blk{};
  fill_pattern(one_blk, 11);
  KREQUIRE_EQ(*vol.write(*qf, 0, one_blk), one_blk.size());
  std::size_t rmap_before = vol.rmap_entry_count();

  std::array<std::byte, 16384> too_big{};
  fill_pattern(too_big, 22);
  auto failed = vol.write(*qf, 4096, too_big);
  KREQUIRE(!failed.has_value());
  KEXPECT_EQ(failed.error(), FsError::QuotaExceeded);
  KEXPECT_EQ(vol.rmap_entry_count(), rmap_before);
  KEXPECT(vol.fsck().has_value());

  // Clear quota and verify single-pass cost-benefit GC selects the highest free% segment.
  KREQUIRE(vol.clear_quota(1000).has_value());
  std::uint64_t seg_blks = vol.alloc_stats().effective_segment_blocks;
  KREQUIRE(seg_blks >= SMALL_FILE_SLAB_BLOCKS);

  // Fill a Warm segment and roll into a second segment, leaving unequal live counts.
  auto make_warm = [&](std::uint32_t idx, std::uint64_t blocks) {
    std::array<char, 16> name{};
    name[0] = 'g';
    name[1] = static_cast<char>('0' + (idx / 10));
    name[2] = static_cast<char>('0' + (idx % 10));
    auto f = vol.create_file(ROOT_INODE_ID, std::string_view{name.data(), 3}, 0644);
    KREQUIRE(f.has_value());
    StoragePolicyVal p{};
    p.mask = PolicyFieldMask::Stream;
    p.preferred_stream = AllocStream::Warm;
    KREQUIRE(vol.set_storage_policy(*f, p).has_value());
    std::array<std::byte, 8 * BLOCK_SIZE> wbuf{};
    fill_pattern(wbuf, static_cast<std::uint8_t>(idx + 3));
    std::uint64_t off = 0;
    for (std::uint64_t b = 0; b < blocks; b += 8) {
      std::size_t chunk =
          static_cast<std::size_t>(std::min<std::uint64_t>(8, blocks - b)) * BLOCK_SIZE;
      KREQUIRE_EQ(*vol.write(*f, off, std::span{wbuf.data(), chunk}), chunk);
      off += chunk;
    }
  };

  // Write enough Warm data to fill > 2 segments, then unlink most of segment A and less of B.
  make_warm(0, seg_blks / 2);
  make_warm(1, seg_blks / 2);
  make_warm(2, seg_blks / 4);
  make_warm(3, seg_blks / 4);
  make_warm(4, seg_blks / 2);
  // Write a third segment so the first two are no longer active write heads.
  make_warm(5, seg_blks);
  KREQUIRE(vol.unlink(ROOT_INODE_ID, "g01").has_value());
  KREQUIRE(vol.unlink(ROOT_INODE_ID, "g02").has_value());
  KREQUIRE(vol.sync().has_value());

  auto gc =
      vol.gc_segments({.max_segments = 1, .max_relocate_blocks = 256, .min_free_percent = 10});
  KREQUIRE(gc.has_value());
  KEXPECT_EQ(gc->segments_evacuated, 1u);
  KEXPECT(vol.fsck().has_value());
}

namespace {

struct CrashRng {
  std::uint64_t state{0x9E3779B97F4A7C15ul};

  explicit CrashRng(std::uint64_t seed) noexcept : state{seed ? seed : 0x9E3779B97F4A7C15ul} {}

  [[nodiscard]] std::uint64_t next() noexcept {
    std::uint64_t x = state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state = x;
    return x * 0x2545F4914F6CDD1Dul;
  }

  [[nodiscard]] std::size_t uniform(std::size_t bound) noexcept {
    return bound == 0 ? 0 : static_cast<std::size_t>(next() % bound);
  }
};

enum class CrashOpKind : std::uint8_t {
  Write = 0,
  Discard = 1,
  Flush = 2,
};

struct CrashOp {
  CrashOpKind kind{CrashOpKind::Write};
  std::uint16_t device_id{0};
  bool fua{false};
  std::uint64_t lba{0};
  std::uint32_t count{0};
  std::size_t payload_off{0};
  std::size_t payload_len{0};
};

// Deterministic multi-device power-loss recorder and crash-image synthesizer.
// Satisfies both BlockTransport and MultiDeviceTransport.
struct CrashDisk {
  static constexpr std::uint32_t SEC_SZ = TEST_SECTOR_SIZE;

  std::uint64_t blocks0{0};
  std::uint64_t blocks1{0};
  std::uint64_t secs0{0};
  std::uint64_t secs1{0};

  std::byte* live0{nullptr};
  std::byte* live1{nullptr};
  std::byte* base0{nullptr};
  std::byte* base1{nullptr};

  CrashOp* ops{nullptr};
  std::size_t op_count{0};
  std::size_t op_cap{0};

  std::byte* pool{nullptr};
  std::size_t pool_len{0};
  std::size_t pool_cap{0};

  bool recording{false};
  std::uint64_t dev1_writes{0};

  explicit CrashDisk(std::uint64_t b0 = 1024, std::uint64_t b1 = 0) noexcept
      : blocks0{b0},
        blocks1{b1},
        secs0{b0 * (BLOCK_SIZE / SEC_SZ)},
        secs1{b1 * (BLOCK_SIZE / SEC_SZ)} {
    live0 = new std::byte[bytes0()]{};
    base0 = new std::byte[bytes0()]{};
    if (bytes1() > 0) {
      live1 = new std::byte[bytes1()]{};
      base1 = new std::byte[bytes1()]{};
    }
  }

  ~CrashDisk() noexcept {
    delete[] live0;
    delete[] live1;
    delete[] base0;
    delete[] base1;
    delete[] ops;
    delete[] pool;
  }

  CrashDisk(const CrashDisk&) = delete;
  CrashDisk& operator=(const CrashDisk&) = delete;

  [[nodiscard]] std::size_t bytes0() const noexcept {
    return static_cast<std::size_t>(secs0) * SEC_SZ;
  }
  [[nodiscard]] std::size_t bytes1() const noexcept {
    return static_cast<std::size_t>(secs1) * SEC_SZ;
  }

  void begin_recording() noexcept {
    std::memcpy(base0, live0, bytes0());
    if (bytes1() > 0) {
      std::memcpy(base1, live1, bytes1());
    }
    op_count = 0;
    pool_len = 0;
    recording = true;
  }

  void stop_recording() noexcept { recording = false; }

  // BlockTransport (device 0)
  [[nodiscard]] std::uint32_t sector_size() const noexcept { return SEC_SZ; }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return secs0; }

  [[nodiscard]] Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                          std::span<std::byte> out) noexcept {
    return read_device_sectors(0, lba, count, out);
  }
  [[nodiscard]] Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                           std::span<const std::byte> in, bool fua) noexcept {
    return write_device_sectors(0, lba, count, in, fua);
  }
  [[nodiscard]] Result<void> flush() noexcept { return flush_device(0); }
  [[nodiscard]] Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    return discard_device(0, lba, count);
  }

  // MultiDeviceTransport
  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t) const noexcept { return SEC_SZ; }
  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t id) const noexcept {
    return id == 1 ? secs1 : secs0;
  }

  [[nodiscard]] Result<void> read_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                 std::uint32_t count,
                                                 std::span<std::byte> out) noexcept {
    const std::uint64_t total = (id == 1) ? secs1 : secs0;
    const std::byte* src = (id == 1) ? live1 : live0;
    const std::size_t len = static_cast<std::size_t>(count) * SEC_SZ;
    if (src == nullptr || lba > total || count > total - lba || len > out.size()) {
      return std::unexpected(FsError::OutOfBounds);
    }
    std::memcpy(out.data(), src + static_cast<std::size_t>(lba) * SEC_SZ, len);
    return {};
  }

  [[nodiscard]] Result<void> write_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                  std::uint32_t count,
                                                  std::span<const std::byte> in,
                                                  bool fua) noexcept {
    const std::uint64_t total = (id == 1) ? secs1 : secs0;
    std::byte* dst = (id == 1) ? live1 : live0;
    const std::size_t len = static_cast<std::size_t>(count) * SEC_SZ;
    if (dst == nullptr || lba > total || count > total - lba || len > in.size()) {
      return std::unexpected(FsError::OutOfBounds);
    }
    if (id == 1) {
      ++dev1_writes;
    }
    std::memcpy(dst + static_cast<std::size_t>(lba) * SEC_SZ, in.data(), len);
    if (recording) {
      record_write(id, lba, count, in.data(), len, fua);
    }
    return {};
  }

  [[nodiscard]] Result<void> flush_device(std::uint16_t id) noexcept {
    if (recording) {
      append_op(CrashOp{.kind = CrashOpKind::Flush, .device_id = id});
    }
    return {};
  }

  [[nodiscard]] Result<void> discard_device(std::uint16_t id, std::uint64_t lba,
                                            std::uint32_t count) noexcept {
    const std::uint64_t total = (id == 1) ? secs1 : secs0;
    std::byte* dst = (id == 1) ? live1 : live0;
    const std::size_t len = static_cast<std::size_t>(count) * SEC_SZ;
    if (dst == nullptr || lba > total || count > total - lba) {
      return std::unexpected(FsError::OutOfBounds);
    }
    std::memset(dst + static_cast<std::size_t>(lba) * SEC_SZ, 0, len);
    if (recording) {
      append_op(CrashOp{.kind = CrashOpKind::Discard, .device_id = id, .lba = lba, .count = count});
    }
    return {};
  }

  void apply_op(const CrashOp& op, std::byte* img0, std::byte* img1,
                std::uint32_t max_sectors = std::numeric_limits<std::uint32_t>::max(),
                bool half_tear_last = false, bool corrupt_tail = false) const noexcept {
    if (op.kind == CrashOpKind::Flush) {
      return;
    }
    std::byte* dst = (op.device_id == 1) ? img1 : img0;
    if (dst == nullptr) {
      return;
    }
    const std::uint32_t secs = (max_sectors < op.count) ? max_sectors : op.count;
    if (secs == 0) {
      return;
    }
    const std::size_t byte_off = static_cast<std::size_t>(op.lba) * SEC_SZ;
    const std::size_t full_bytes = static_cast<std::size_t>(secs) * SEC_SZ;

    if (op.kind == CrashOpKind::Discard) {
      std::memset(dst + byte_off, 0, full_bytes);
      return;
    }

    if (!half_tear_last) {
      std::memcpy(dst + byte_off, pool + op.payload_off, full_bytes);
    } else {
      // Tear the final sector at 256B: first half has new bytes, second half keeps
      // stale bytes or receives 0x5A corruption to exercise checksum/CRC rejection.
      const std::size_t prefix = (secs > 1) ? static_cast<std::size_t>(secs - 1) * SEC_SZ : 0;
      const std::size_t half = SEC_SZ / 2;
      if (prefix > 0) {
        std::memcpy(dst + byte_off, pool + op.payload_off, prefix);
      }
      std::memcpy(dst + byte_off + prefix, pool + op.payload_off + prefix, half);
      if (corrupt_tail) {
        std::memset(dst + byte_off + prefix + half, 0x5A, SEC_SZ - half);
      }
    }
  }

  // Synthesizes up to ~target_images deterministic crash images across all recorded
  // flush/FUA epochs and invokes fn(scratch_disk, image_index) on each.
  template <typename Fn>
  std::size_t for_each_crash_image(std::uint64_t seed, std::size_t target_images, Fn&& fn) const {
    CrashRng rng{seed};
    const std::uint64_t scratch_b1 = (blocks1 > 0) ? blocks1 : 64;
    MultiDevTestDisk scratch{blocks0, scratch_b1};

    auto* cur0 = new std::byte[bytes0()];
    auto* cur1 = (bytes1() > 0) ? new std::byte[bytes1()] : nullptr;
    std::memcpy(cur0, base0, bytes0());
    if (cur1 != nullptr) {
      std::memcpy(cur1, base1, bytes1());
    }

    auto sync_scratch = [&](const std::byte* src0, const std::byte* src1) noexcept {
      std::memcpy(scratch.dev0.volatile_img, src0, bytes0());
      std::memcpy(scratch.dev0.durable_img, src0, bytes0());
      if (src1 != nullptr && bytes1() > 0) {
        std::memcpy(scratch.dev1.volatile_img, src1, bytes1());
        std::memcpy(scratch.dev1.durable_img, src1, bytes1());
      }
    };

    // Count active barrier epochs so the target budget distributes evenly from start to end.
    std::size_t total_epochs = 0;
    std::size_t fua_only_epochs = 0;
    {
      std::size_t i = 0;
      while (i < op_count) {
        std::size_t j = i;
        while (j < op_count && ops[j].kind != CrashOpKind::Flush && !ops[j].fua) {
          ++j;
        }
        const bool has_barrier = (j < op_count);
        const bool barrier_is_fua = has_barrier && ops[j].fua;
        const std::size_t pending_n = j - i;
        if (pending_n > 0) {
          ++total_epochs;
        } else if (barrier_is_fua) {
          ++fua_only_epochs;
        }
        i = (j < op_count) ? (j + 1) : op_count;
      }
    }
    if (total_epochs == 0 && fua_only_epochs == 0) {
      delete[] cur0;
      delete[] cur1;
      return 0;
    }

    const std::size_t fua_only_reserve = std::min(fua_only_epochs * 4, target_images);
    const std::size_t remaining_budget =
        target_images > fua_only_reserve ? (target_images - fua_only_reserve) : 0;
    const std::size_t base_quota =
        total_epochs > 0 ? ((remaining_budget + total_epochs - 1) / total_epochs) : 0;
    std::size_t emitted = 0;

    auto emit_current = [&]() {
      std::memcpy(scratch.dev0.durable_img, scratch.dev0.volatile_img, bytes0());
      if (bytes1() > 0) {
        std::memcpy(scratch.dev1.durable_img, scratch.dev1.volatile_img, bytes1());
      }
      fn(scratch, emitted);
      ++emitted;
    };

    std::size_t pos = 0;
    while (pos < op_count) {
      std::size_t end = pos;
      while (end < op_count && ops[end].kind != CrashOpKind::Flush && !ops[end].fua) {
        ++end;
      }
      const bool has_barrier = (end < op_count);
      const bool barrier_is_fua = has_barrier && ops[end].fua;
      const std::size_t pending_n = end - pos;

      // Compute per-epoch sample budget (always at least 4 samples for active epochs).
      std::size_t quota = base_quota;
      if (quota < 4) {
        quota = 4;
      }
      if (pending_n == 0 && !barrier_is_fua) {
        quota = 0;
      } else if (pending_n == 0 && barrier_is_fua) {
        quota = 4;
      }

      // Scratch permutation buffer for reordered subsets (capped at 256 ops/epoch).
      std::array<std::size_t, 256> perm{};
      const std::size_t perm_n = (pending_n < perm.size()) ? pending_n : perm.size();

      std::size_t epoch_emitted = 0;

      // Mode 1: Clean pre-barrier drop (0 pending ops applied).
      if (epoch_emitted < quota) {
        sync_scratch(cur0, cur1);
        emit_current();
        ++epoch_emitted;
      }

      // Mode 2: Torn FUA write (e.g., torn superblock / WAL frame / DUP_META node)
      // with both dropped and applied pre-barrier pending writes.
      if (barrier_is_fua && epoch_emitted < quota) {
        const CrashOp& fua_op = ops[end];
        for (int variant = 0; variant < 3 && epoch_emitted < quota; ++variant) {
          sync_scratch(cur0, cur1);
          if (variant != 0) {
            for (std::size_t k = 0; k < pending_n; ++k) {
              apply_op(ops[pos + k], scratch.dev0.volatile_img, scratch.dev1.volatile_img);
            }
          }
          const std::uint32_t tear_secs =
              (fua_op.count > 1 && variant == 1)
                  ? static_cast<std::uint32_t>(1 + rng.uniform(fua_op.count - 1))
                  : 1;
          apply_op(fua_op, scratch.dev0.volatile_img, scratch.dev1.volatile_img, tear_secs,
                   /*half_tear_last=*/true, /*corrupt_tail=*/(variant == 2));
          emit_current();
          ++epoch_emitted;
        }
      }

      // Mode 3: Cross-device skew when both dev0 and dev1 have writes in this epoch.
      if (bytes1() > 0 && pending_n > 0 && epoch_emitted < quota) {
        bool has_d0 = false;
        bool has_d1 = false;
        for (std::size_t k = 0; k < pending_n; ++k) {
          if (ops[pos + k].device_id == 0) has_d0 = true;
          if (ops[pos + k].device_id == 1) has_d1 = true;
        }
        if (has_d0 && has_d1) {
          for (std::uint16_t keep_dev = 0; keep_dev < 2 && epoch_emitted < quota; ++keep_dev) {
            sync_scratch(cur0, cur1);
            for (std::size_t k = 0; k < pending_n; ++k) {
              if (ops[pos + k].device_id == keep_dev) {
                apply_op(ops[pos + k], scratch.dev0.volatile_img, scratch.dev1.volatile_img);
              }
            }
            emit_current();
            ++epoch_emitted;
          }
        }
      }

      // Mode 4: Prefix drops, reordered subsets, and torn pending writes.
      while (epoch_emitted < quota && pending_n > 0) {
        sync_scratch(cur0, cur1);
        const std::size_t mode = epoch_emitted % 3;

        if (mode == 0) {
          // Prefix drop: apply [0 .. k) in order.
          const std::size_t k = 1 + rng.uniform(pending_n);
          for (std::size_t t = 0; t < k; ++t) {
            apply_op(ops[pos + t], scratch.dev0.volatile_img, scratch.dev1.volatile_img);
          }
        } else if (mode == 1) {
          // Reordered subset: Fisher-Yates shuffle + random subset.
          for (std::size_t t = 0; t < perm_n; ++t) {
            perm[t] = pos + t;
          }
          for (std::size_t t = perm_n; t > 1; --t) {
            const std::size_t sw = rng.uniform(t);
            const std::size_t tmp = perm[t - 1];
            perm[t - 1] = perm[sw];
            perm[sw] = tmp;
          }
          const std::size_t pick = 1 + rng.uniform(perm_n);
          for (std::size_t t = 0; t < pick; ++t) {
            apply_op(ops[perm[t]], scratch.dev0.volatile_img, scratch.dev1.volatile_img);
          }
        } else {
          // Torn multi-sector or mid-512B-sector write on top of a random subset.
          const std::size_t victim = pos + rng.uniform(pending_n);
          for (std::size_t t = 0; t < pending_n; ++t) {
            const std::size_t idx = pos + t;
            if (idx != victim && (rng.next() & 1u) != 0u) {
              apply_op(ops[idx], scratch.dev0.volatile_img, scratch.dev1.volatile_img);
            }
          }
          const CrashOp& vop = ops[victim];
          const std::uint32_t tear_secs =
              (vop.count > 1) ? static_cast<std::uint32_t>(1 + rng.uniform(vop.count)) : 1;
          const bool half = (rng.next() & 1u) != 0u;
          const bool corrupt = (rng.next() & 1u) != 0u;
          apply_op(vop, scratch.dev0.volatile_img, scratch.dev1.volatile_img, tear_secs, half,
                   corrupt);
        }

        emit_current();
        ++epoch_emitted;
      }

      // Advance durable baseline through the entire epoch (including barrier op).
      const std::size_t advance_end = has_barrier ? (end + 1) : op_count;
      for (std::size_t k = pos; k < advance_end; ++k) {
        apply_op(ops[k], cur0, cur1);
      }

      pos = advance_end;
    }

    // Final post-workload durable image.
    sync_scratch(cur0, cur1);
    emit_current();

    delete[] cur0;
    delete[] cur1;
    return emitted;
  }

 private:
  void append_op(const CrashOp& op) noexcept {
    if (op_count == op_cap) {
      const std::size_t next_cap = op_cap == 0 ? 512 : op_cap * 2;
      auto* next = new CrashOp[next_cap];
      if (ops != nullptr) {
        std::memcpy(next, ops, op_count * sizeof(CrashOp));
        delete[] ops;
      }
      ops = next;
      op_cap = next_cap;
    }
    ops[op_count++] = op;
  }

  void record_write(std::uint16_t id, std::uint64_t lba, std::uint32_t count, const std::byte* data,
                    std::size_t len, bool fua) noexcept {
    if (pool_len + len > pool_cap) {
      std::size_t next_cap = pool_cap == 0 ? (256 * 1024) : pool_cap * 2;
      while (next_cap < pool_len + len) {
        next_cap *= 2;
      }
      auto* next = new std::byte[next_cap];
      if (pool != nullptr) {
        std::memcpy(next, pool, pool_len);
        delete[] pool;
      }
      pool = next;
      pool_cap = next_cap;
    }
    const std::size_t off = pool_len;
    std::memcpy(pool + off, data, len);
    pool_len += len;
    append_op(CrashOp{
        .kind = CrashOpKind::Write,
        .device_id = id,
        .fua = fua,
        .lba = lba,
        .count = count,
        .payload_off = off,
        .payload_len = len,
    });
  }
};
static_assert(MultiDeviceTransport<CrashDisk>);

using CrashVol = Volume<CrashDisk, TrackingCache, TestRuntime>;
using ReplayVol = Volume<MultiDevTestDisk, TrackingCache, TestRuntime>;

template <typename CheckFn>
void verify_crash_image(MultiDevTestDisk& scratch, CheckFn&& check_fn) {
  TrackingCache cache{};
  TestRuntime rt{};
  {
    ReplayVol vol{scratch, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KREQUIRE(vol.fsck().has_value());

    auto sc = vol.scrub(ScrubOptions{
        .max_extents = 0,
        .verify_data_checksums = true,
        .verify_snapshots = true,
        .bypass_cache = true,
    });
    KREQUIRE(sc.has_value());
    KREQUIRE_EQ(sc->checksum_errors, 0u);

    check_fn(vol);
  }
  KREQUIRE_EQ(cache.live_allocs, 0u);
  KREQUIRE_EQ(cache.live_bytes, 0u);
}

[[nodiscard]] bool matches_pattern(std::span<const std::byte> actual,
                                   std::span<const std::byte> expected) noexcept {
  return actual.size() == expected.size() &&
         std::memcmp(actual.data(), expected.data(), actual.size()) == 0;
}

}  // namespace

KTEST(Orbis, crash_disk_power_loss_matrix) {
  std::size_t total_crash_images = 0;

  // ---------------------------------------------------------------------------
  // 1. Multi-shard WAL: cross-shard writes, fsync_inode, flush_wal_shard, unlink
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 0};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, 8192> anchor_data{};
    std::array<std::byte, 8192> s0_v1{};
    std::array<std::byte, 8192> s0_v2{};
    std::array<std::byte, 8192> s2_data{};
    fill_pattern(anchor_data, 11);
    fill_pattern(s0_v1, 21);
    fill_pattern(s0_v2, 22);
    fill_pattern(s2_data, 33);

    std::uint64_t anchor_ino = 0;
    std::uint64_t f0_ino = 0;
    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{.label = "wal_crash"}).has_value());
      anchor_ino = *vol.create_file(ROOT_INODE_ID, "anchor.bin", 0644);
      f0_ino = *vol.create_file(ROOT_INODE_ID, "shard0.bin", 0644);
      KREQUIRE_EQ(*vol.write(anchor_ino, 0, anchor_data), anchor_data.size());
      KREQUIRE_EQ(*vol.write(f0_ino, 0, s0_v1), s0_v1.size());
      KREQUIRE(vol.sync().has_value());

      disk.begin_recording();
      vol.set_active_wal_shard(0);
      KREQUIRE_EQ(*vol.write(f0_ino, 0, s0_v2), s0_v2.size());
      KREQUIRE(vol.fsync_inode(f0_ino, 0).has_value());

      vol.set_active_wal_shard(2);
      auto f2 = vol.create_file(ROOT_INODE_ID, "shard2.bin", 0644);
      KREQUIRE(f2.has_value());
      KREQUIRE_EQ(*vol.write(*f2, 0, s2_data), s2_data.size());
      KREQUIRE(vol.fsync_inode(*f2, 2).has_value());

      vol.set_active_wal_shard(3);
      auto tmp = vol.create_file(ROOT_INODE_ID, "ephemeral.bin", 0644);
      KREQUIRE(tmp.has_value());
      KREQUIRE_EQ(*vol.write(*tmp, 0, s0_v1), s0_v1.size());
      KREQUIRE(vol.flush_wal_shard(3).has_value());
      KREQUIRE(vol.unlink(ROOT_INODE_ID, "ephemeral.bin").has_value());
      KREQUIRE(vol.sync().has_value());
      disk.stop_recording();
    }

    total_crash_images +=
        disk.for_each_crash_image(0x1001ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            std::array<std::byte, 8192> out{};
            KREQUIRE_EQ(*v.read(anchor_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, anchor_data));

            KREQUIRE_EQ(*v.read(f0_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, s0_v1) || matches_pattern(out, s0_v2));

            if (auto f2 = v.lookup(ROOT_INODE_ID, "shard2.bin"); f2.has_value()) {
              auto st = v.stat(*f2);
              KREQUIRE(st.has_value());
              if (st->size == s2_data.size()) {
                KREQUIRE_EQ(*v.read(*f2, 0, out), out.size());
                KREQUIRE(matches_pattern(out, s2_data));
              } else {
                KREQUIRE_EQ(st->size, 0u);
              }
            }
          });
        });
  }

  // ---------------------------------------------------------------------------
  // 2. Snapshots: create_snapshot, CoW overwrite, nested snapshot, delete_snapshot
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 0};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, 8192> v1{};
    std::array<std::byte, 8192> v2{};
    std::array<std::byte, 8192> v3{};
    fill_pattern(v1, 41);
    fill_pattern(v2, 42);
    fill_pattern(v3, 43);

    std::uint64_t base_ino = 0;
    std::uint32_t snap1_id = 0;
    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{.label = "snap_crash"}).has_value());
      base_ino = *vol.create_file(ROOT_INODE_ID, "base.bin", 0644);
      KREQUIRE_EQ(*vol.write(base_ino, 0, v1), v1.size());
      KREQUIRE(vol.sync().has_value());
      snap1_id = *vol.create_snapshot("snap1");
      KREQUIRE(vol.sync().has_value());

      disk.begin_recording();
      KREQUIRE_EQ(*vol.write(base_ino, 0, v2), v2.size());
      auto snap2 = vol.create_snapshot("snap2", snap1_id);
      KREQUIRE(snap2.has_value());
      KREQUIRE_EQ(*vol.write(base_ino, 0, v3), v3.size());
      KREQUIRE(vol.sync().has_value());
      KREQUIRE(vol.delete_snapshot(*snap2).has_value());
      KREQUIRE(vol.sync().has_value());
      disk.stop_recording();
    }

    total_crash_images +=
        disk.for_each_crash_image(0x2002ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            std::array<std::byte, 8192> out{};
            // snap1 was durable before recording; it must always return exact v1 bytes.
            KREQUIRE_EQ(*v.read_in_snapshot(snap1_id, base_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, v1));

            // Live file must be one of {v1, v2, v3} — never mixed.
            KREQUIRE_EQ(*v.read(base_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, v1) || matches_pattern(out, v2) ||
                     matches_pattern(out, v3));
          });
        });
  }

  // ---------------------------------------------------------------------------
  // 3. GC & online shrink (with rmap_root relocation)
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 0};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, BLOCK_SIZE> buf{};
    std::array<std::uint64_t, 12> keep_inos{};

    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{
                              .label = "gc_shrink",
                              .segment_bytes = MIN_SEGMENT_BYTES,
                          })
                   .has_value());

      for (std::size_t i = 0; i < keep_inos.size(); ++i) {
        std::array<char, 8> name{'k', static_cast<char>('0' + i / 10),
                                 static_cast<char>('0' + i % 10), '\0'};
        keep_inos[i] = *vol.create_file(ROOT_INODE_ID, std::string_view{name.data(), 3}, 0644);
        fill_pattern(buf, static_cast<std::uint8_t>(50 + i));
        KREQUIRE_EQ(*vol.write(keep_inos[i], 0, buf), buf.size());
      }
      for (std::size_t i = 0; i < 16; ++i) {
        std::array<char, 8> name{'t', static_cast<char>('0' + i / 10),
                                 static_cast<char>('0' + i % 10), '\0'};
        auto tf = *vol.create_file(ROOT_INODE_ID, std::string_view{name.data(), 3}, 0644);
        fill_pattern(buf, static_cast<std::uint8_t>(100 + i));
        KREQUIRE_EQ(*vol.write(tf, 0, buf), buf.size());
      }
      KREQUIRE(vol.sync().has_value());

      disk.begin_recording();
      for (std::size_t i = 0; i < 16; ++i) {
        std::array<char, 8> name{'t', static_cast<char>('0' + i / 10),
                                 static_cast<char>('0' + i % 10), '\0'};
        KREQUIRE(vol.unlink(ROOT_INODE_ID, std::string_view{name.data(), 3}).has_value());
      }
      KREQUIRE(vol.sync().has_value());
      KREQUIRE(vol.gc_segments(GcOptions{
                                   .max_segments = 4,
                                   .max_relocate_blocks = 256,
                                   .min_free_percent = 10,
                                   .relocate_metadata = true,
                                   .checkpoint = true,
                               })
                   .has_value());
      KREQUIRE(vol.shrink_volume(512).has_value());
      disk.stop_recording();
    }

    total_crash_images +=
        disk.for_each_crash_image(0x3003ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            std::array<std::byte, BLOCK_SIZE> out{};
            std::array<std::byte, BLOCK_SIZE> exp{};
            for (std::size_t i = 0; i < keep_inos.size(); ++i) {
              fill_pattern(exp, static_cast<std::uint8_t>(50 + i));
              KREQUIRE_EQ(*v.read(keep_inos[i], 0, out), out.size());
              KREQUIRE(matches_pattern(out, exp));
            }
          });
        });
  }

  // ---------------------------------------------------------------------------
  // 4. DUP_META: metadata-heavy splits, renames, unlinks + torn FUA nodes
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 0};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, BLOCK_SIZE> anchor_data{};
    fill_pattern(anchor_data, 77);
    std::uint64_t anchor_ino = 0;

    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{
                              .label = "dup_meta",
                              .meta_redundancy = RedundancyProfile::DupMeta,
                          })
                   .has_value());
      anchor_ino = *vol.create_file(ROOT_INODE_ID, "dup_anchor.bin", 0644);
      KREQUIRE_EQ(*vol.write(anchor_ino, 0, anchor_data), anchor_data.size());
      KREQUIRE(vol.sync().has_value());

      disk.begin_recording();
      auto dir = vol.mkdir(ROOT_INODE_ID, "sub", 0755);
      KREQUIRE(dir.has_value());
      for (std::size_t i = 0; i < 16; ++i) {
        std::array<char, 8> name{'d', static_cast<char>('0' + i / 10),
                                 static_cast<char>('0' + i % 10), '\0'};
        auto f = vol.create_file(*dir, std::string_view{name.data(), 3}, 0644);
        KREQUIRE(f.has_value());
        std::array<std::byte, BLOCK_SIZE> p{};
        fill_pattern(p, static_cast<std::uint8_t>(80 + i));
        KREQUIRE_EQ(*vol.write(*f, 0, p), p.size());
        if ((i % 4) == 3) {
          KREQUIRE(vol.sync().has_value());
        }
      }
      KREQUIRE(vol.rename(*dir, "d00", ROOT_INODE_ID, "moved00").has_value());
      KREQUIRE(vol.unlink(*dir, "d01").has_value());
      KREQUIRE(vol.sync().has_value());
      disk.stop_recording();
    }

    total_crash_images +=
        disk.for_each_crash_image(0x4004ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            std::array<std::byte, BLOCK_SIZE> out{};
            KREQUIRE_EQ(*v.read(anchor_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, anchor_data));
          });
        });
  }

  // ---------------------------------------------------------------------------
  // 5. Mirror2 & EcRs: redundant data stripes across overwrites and syncs
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 0};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, 16384> m2_v1{};
    std::array<std::byte, 16384> m2_v2{};
    std::array<std::byte, 16384> ec_v1{};
    std::array<std::byte, 16384> ec_v2{};
    fill_pattern(m2_v1, 17);
    fill_pattern(m2_v2, 18);
    fill_pattern(ec_v1, 63);
    fill_pattern(ec_v2, 64);

    std::uint64_t m2_ino = 0;
    std::uint64_t ec_ino = 0;
    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{.label = "raid_crash"}).has_value());
      m2_ino = *vol.create_file(ROOT_INODE_ID, "mirror2.bin", 0644);
      ec_ino = *vol.create_file(ROOT_INODE_ID, "ecrs.bin", 0644);

      StoragePolicyVal p_m2{};
      p_m2.mask = PolicyFieldMask::Redundancy;
      p_m2.redundancy = RedundancyProfile::Mirror2;
      KREQUIRE(vol.set_storage_policy(m2_ino, p_m2).has_value());

      StoragePolicyVal p_ec{};
      p_ec.mask = PolicyFieldMask::Redundancy;
      p_ec.redundancy = RedundancyProfile::EcRs;
      KREQUIRE(vol.set_storage_policy(ec_ino, p_ec).has_value());

      KREQUIRE_EQ(*vol.write(m2_ino, 0, m2_v1), m2_v1.size());
      KREQUIRE_EQ(*vol.write(ec_ino, 0, ec_v1), ec_v1.size());
      KREQUIRE(vol.sync().has_value());

      disk.begin_recording();
      KREQUIRE_EQ(*vol.write(m2_ino, 0, m2_v2), m2_v2.size());
      KREQUIRE(vol.sync().has_value());
      KREQUIRE_EQ(*vol.write(ec_ino, 0, ec_v2), ec_v2.size());
      KREQUIRE(vol.sync().has_value());
      disk.stop_recording();
    }

    total_crash_images +=
        disk.for_each_crash_image(0x5005ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            std::array<std::byte, 16384> out{};
            KREQUIRE_EQ(*v.read(m2_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, m2_v1) || matches_pattern(out, m2_v2));

            KREQUIRE_EQ(*v.read(ec_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, ec_v1) || matches_pattern(out, ec_v2));
          });
        });
  }

  // ---------------------------------------------------------------------------
  // 6. rmap_root persistence: multi-epoch RMAP checkpoints + crash recovery
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 0};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, BLOCK_SIZE> p1{};
    std::array<std::byte, BLOCK_SIZE> p2{};
    fill_pattern(p1, 91);
    fill_pattern(p2, 92);
    std::array<std::uint64_t, 8> inos{};

    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{.label = "rmap_crash"}).has_value());
      for (std::size_t i = 0; i < inos.size(); ++i) {
        std::array<char, 8> name{'m', static_cast<char>('0' + i), '\0'};
        inos[i] = *vol.create_file(ROOT_INODE_ID, std::string_view{name.data(), 2}, 0644);
        KREQUIRE_EQ(*vol.write(inos[i], 0, p1), p1.size());
      }
      KREQUIRE(vol.sync().has_value());
      KREQUIRE(!vol.superblock().rmap_root.empty());

      disk.begin_recording();
      for (std::size_t i = 0; i < 4; ++i) {
        KREQUIRE_EQ(*vol.write(inos[i], 0, p2), p2.size());
      }
      KREQUIRE(vol.sync().has_value());
      for (std::size_t i = 4; i < inos.size(); ++i) {
        KREQUIRE_EQ(*vol.write(inos[i], 0, p2), p2.size());
      }
      KREQUIRE(vol.sync().has_value());
      disk.stop_recording();
    }

    bool saw_loaded_from_disk = false;
    total_crash_images +=
        disk.for_each_crash_image(0x6006ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            KREQUIRE(v.rmap_entry_count() >= inos.size());
            if (v.rmap_loaded_from_disk()) {
              saw_loaded_from_disk = true;
            }
            std::array<std::byte, BLOCK_SIZE> out{};
            for (std::size_t i = 0; i < inos.size(); ++i) {
              KREQUIRE_EQ(*v.read(inos[i], 0, out), out.size());
              KREQUIRE(matches_pattern(out, p1) || matches_pattern(out, p2));
            }
          });
        });
    KEXPECT(saw_loaded_from_disk);
  }

  // ---------------------------------------------------------------------------
  // 7. Multi-device pool commits: dev0 + dev1 tiering & cross-device skew
  // ---------------------------------------------------------------------------
  {
    CrashDisk disk{1024, 512};
    TrackingCache cache{};
    TestRuntime rt{};
    std::array<std::byte, 8192> hot_v1{};
    std::array<std::byte, 8192> hot_v2{};
    std::array<std::byte, 8192> cold_v1{};
    std::array<std::byte, 8192> cold_v2{};
    fill_pattern(hot_v1, 111);
    fill_pattern(hot_v2, 112);
    fill_pattern(cold_v1, 121);
    fill_pattern(cold_v2, 122);

    std::uint64_t hot_ino = 0;
    std::uint64_t cold_ino = 0;
    {
      CrashVol vol{disk, cache, rt};
      KREQUIRE(vol.format(FormatOptions{.label = "pool_crash"}).has_value());

      DeviceDescriptor cold_dev{};
      cold_dev.device_id = 1;
      cold_dev.tier = DeviceTier::CapacityHdd;
      cold_dev.state = DeviceState::Online;
      cold_dev.total_blocks = 512;
      cold_dev.sector_size = BLOCK_SIZE;
      KREQUIRE(vol.register_device(cold_dev).has_value());

      hot_ino = *vol.create_file(ROOT_INODE_ID, "hot.bin", 0644);
      cold_ino = *vol.create_file(ROOT_INODE_ID, "cold.bin", 0644);

      StoragePolicyVal pol{};
      pol.mask = PolicyFieldMask::Tier;
      pol.target_tier = DeviceTier::CapacityHdd;
      KREQUIRE(vol.set_storage_policy(cold_ino, pol).has_value());

      KREQUIRE_EQ(*vol.write(hot_ino, 0, hot_v1), hot_v1.size());
      KREQUIRE_EQ(*vol.write(cold_ino, 0, cold_v1), cold_v1.size());
      KREQUIRE(vol.sync().has_value());
      KREQUIRE(disk.dev1_writes >= 1u);

      disk.begin_recording();
      KREQUIRE_EQ(*vol.write(hot_ino, 0, hot_v2), hot_v2.size());
      KREQUIRE_EQ(*vol.write(cold_ino, 0, cold_v2), cold_v2.size());
      KREQUIRE(vol.sync().has_value());

      auto extra = vol.create_file(ROOT_INODE_ID, "cold_extra.bin", 0644);
      KREQUIRE(extra.has_value());
      KREQUIRE(vol.set_storage_policy(*extra, pol).has_value());
      KREQUIRE_EQ(*vol.write(*extra, 0, cold_v1), cold_v1.size());
      KREQUIRE(vol.sync().has_value());
      KREQUIRE(vol.unlink(ROOT_INODE_ID, "cold_extra.bin").has_value());
      KREQUIRE(vol.sync().has_value());
      disk.stop_recording();
    }

    total_crash_images +=
        disk.for_each_crash_image(0x7007ul, 160, [&](MultiDevTestDisk& img, std::size_t) {
          verify_crash_image(img, [&](ReplayVol& v) {
            std::array<std::byte, 8192> out{};
            KREQUIRE_EQ(*v.read(hot_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, hot_v1) || matches_pattern(out, hot_v2));

            KREQUIRE_EQ(*v.read(cold_ino, 0, out), out.size());
            KREQUIRE(matches_pattern(out, cold_v1) || matches_pattern(out, cold_v2));
          });
        });
  }

  KEXPECT(total_crash_images >= 1000u);
}

KTEST(Orbis, reflink_secondary_device_no_refcount_collision_or_double_free) {
  MultiDevTestDisk disk{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  KREQUIRE(vol.set_quota(VOLUME_QUOTA_ID, 512 * 1024, 1024 * 1024, 64).has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 1024;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  StoragePolicyVal cold_pol{};
  cold_pol.mask = PolicyFieldMask::Tier;
  cold_pol.target_tier = DeviceTier::CapacityHdd;

  auto src = vol.create_file(ROOT_INODE_ID, "src_cold.bin", 0644);
  auto dst = vol.create_file(ROOT_INODE_ID, "dst_clone.bin", 0644);
  auto d0_a = vol.create_file(ROOT_INODE_ID, "d0_a.bin", 0644);
  auto d0_b = vol.create_file(ROOT_INODE_ID, "d0_b.bin", 0644);
  KREQUIRE(src.has_value() && dst.has_value() && d0_a.has_value() && d0_b.has_value());

  KREQUIRE(vol.set_storage_policy(*src, cold_pol).has_value());

  std::array<std::byte, 2 * BLOCK_SIZE> orig{};
  std::array<std::byte, 2 * BLOCK_SIZE> updated{};
  fill_pattern(orig, 0x3A);
  fill_pattern(updated, 0xC5);

  KREQUIRE_EQ(*vol.write(*src, 0, orig), orig.size());
  KREQUIRE_EQ(*vol.write(*d0_a, 0, orig), orig.size());
  KREQUIRE(vol.reflink(*d0_a, *d0_b).has_value());
  KREQUIRE(vol.reflink(*src, *dst).has_value());
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.fsck().has_value());

  // Overwrite and unlink the secondary-device source; clone must retain intact data.
  KREQUIRE_EQ(*vol.write(*src, 0, updated), updated.size());
  std::array<std::byte, 2 * BLOCK_SIZE> out{};
  KREQUIRE_EQ(*vol.read(*dst, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(orig.data(), out.data(), orig.size()), 0);

  KREQUIRE(vol.unlink(ROOT_INODE_ID, "src_cold.bin").has_value());
  KREQUIRE(vol.sync().has_value());
  KREQUIRE_EQ(*vol.read(*dst, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(orig.data(), out.data(), orig.size()), 0);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, chown_secondary_device_lba_collision_quota) {
  MultiDevTestDisk disk{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  constexpr std::uint32_t UID_A = 1000;
  constexpr std::uint32_t UID_B = 2000;
  KREQUIRE(vol.set_quota(UID_A, 1024 * 1024, 2048 * 1024, 128).has_value());
  KREQUIRE(vol.set_quota(UID_B, 1024 * 1024, 2048 * 1024, 128).has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 1024;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  // Create shared (refcount > 1) dev0 extents occupying low LBAs.
  auto d0_a = vol.create_file(ROOT_INODE_ID, "shared_a.bin", 0644);
  auto d0_b = vol.create_file(ROOT_INODE_ID, "shared_b.bin", 0644);
  KREQUIRE(d0_a.has_value() && d0_b.has_value());
  std::array<std::byte, 4 * BLOCK_SIZE> buf4{};
  fill_pattern(buf4, 0x55);
  KREQUIRE_EQ(*vol.write(*d0_a, 0, buf4), buf4.size());
  KREQUIRE(vol.reflink(*d0_a, *d0_b).has_value());

  StoragePolicyVal cold_pol{};
  cold_pol.mask = PolicyFieldMask::Tier;
  cold_pol.target_tier = DeviceTier::CapacityHdd;

  // Fill dev1 LBAs 1..320 so secondary extents numerically collide with shared dev0 LBAs.
  std::array<std::byte, 16 * BLOCK_SIZE> chunk{};
  fill_pattern(chunk, 0x77);
  std::array<std::uint64_t, 20> cold_inos{};
  for (std::size_t i = 0; i < cold_inos.size(); ++i) {
    std::array<char, 16> name{};
    name[0] = 'c';
    name[1] = static_cast<char>('0' + (i / 10));
    name[2] = static_cast<char>('0' + (i % 10));
    auto f = vol.create_file(ROOT_INODE_ID, std::string_view{name.data(), 3}, 0644);
    KREQUIRE(f.has_value());
    cold_inos[i] = *f;
    KREQUIRE(vol.set_storage_policy(*f, cold_pol).has_value());
    KREQUIRE(vol.chown(*f, UID_A, UID_A).has_value());
    KREQUIRE_EQ(*vol.write(*f, 0, chunk), chunk.size());
  }

  for (std::uint64_t ino : cold_inos) {
    KREQUIRE(vol.chown(ino, UID_B, UID_B).has_value());
  }

  KREQUIRE(vol.sync().has_value());
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, delete_snapshot_reclaims_secondary_device_blocks) {
  MultiDevTestDisk disk{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 64;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  StoragePolicyVal cold_pol{};
  cold_pol.mask = PolicyFieldMask::Tier;
  cold_pol.target_tier = DeviceTier::CapacityHdd;

  auto f1 = vol.create_file(ROOT_INODE_ID, "snap_c1.bin", 0644);
  auto f2 = vol.create_file(ROOT_INODE_ID, "snap_c2.bin", 0644);
  KREQUIRE(f1.has_value() && f2.has_value());
  KREQUIRE(vol.set_storage_policy(*f1, cold_pol).has_value());
  KREQUIRE(vol.set_storage_policy(*f2, cold_pol).has_value());

  std::array<std::byte, 2 * BLOCK_SIZE> buf{};
  fill_pattern(buf, 0x42);
  KREQUIRE_EQ(*vol.write(*f1, 0, buf), buf.size());
  KREQUIRE_EQ(*vol.write(*f2, 0, buf), buf.size());
  KREQUIRE(vol.sync().has_value());

  auto d_init = vol.device_descriptor(1);
  KREQUIRE(d_init.has_value());
  KEXPECT_EQ(d_init->allocated_blocks, 4u);

  auto s1 = vol.create_snapshot("s1");
  KREQUIRE(s1.has_value());

  // Unlink f1 while s1 is alive; blocks must stay pinned.
  KREQUIRE(vol.unlink(ROOT_INODE_ID, "snap_c1.bin").has_value());
  KREQUIRE(vol.sync().has_value());
  auto d_pinned = vol.device_descriptor(1);
  KREQUIRE(d_pinned.has_value());
  KEXPECT_EQ(d_pinned->allocated_blocks, 4u);

  auto s2 = vol.create_snapshot("s2");
  KREQUIRE(s2.has_value());

  // Deleting s1 frees f1's exclusive secondary blocks immediately without remount,
  // while f2 remains pinned by live main_root and s2.
  KREQUIRE(vol.delete_snapshot(*s1).has_value());
  auto d_after_s1 = vol.device_descriptor(1);
  KREQUIRE(d_after_s1.has_value());
  KEXPECT_EQ(d_after_s1->allocated_blocks, 2u);
  KEXPECT(vol.fsck().has_value());

  KREQUIRE(vol.unlink(ROOT_INODE_ID, "snap_c2.bin").has_value());
  KREQUIRE(vol.sync().has_value());
  auto d_f2_pinned = vol.device_descriptor(1);
  KREQUIRE(d_f2_pinned.has_value());
  KEXPECT_EQ(d_f2_pinned->allocated_blocks, 2u);

  KREQUIRE(vol.delete_snapshot(*s2).has_value());
  auto d_empty = vol.device_descriptor(1);
  KREQUIRE(d_empty.has_value());
  KEXPECT_EQ(d_empty->allocated_blocks, 0u);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, fsck_detects_secondary_extent_out_of_bounds) {
  MultiDevTestDisk disk{1024, 128};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 128;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  StoragePolicyVal cold_pol{};
  cold_pol.mask = PolicyFieldMask::Tier;
  cold_pol.target_tier = DeviceTier::CapacityHdd;

  auto f = vol.create_file(ROOT_INODE_ID, "oob.bin", 0644);
  KREQUIRE(f.has_value());
  KREQUIRE(vol.set_storage_policy(*f, cold_pol).has_value());

  std::array<std::byte, 8 * BLOCK_SIZE> buf{};
  fill_pattern(buf, 0x99);
  KREQUIRE_EQ(*vol.write(*f, 0, buf), buf.size());
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.fsck().has_value());

  // Shrink reported capacity below the live secondary extent's end; fsck must reject it.
  cold.total_blocks = 4;
  KREQUIRE(vol.register_device(cold).has_value());
  auto bad = vol.fsck();
  KEXPECT(!bad.has_value());
  KEXPECT_EQ(bad.error(), FsError::CorruptNode);
}

namespace {
struct Pool3TestDisk {
  std::array<TestDisk, 3> devs;
  std::array<std::uint64_t, 3> writes{};
  std::array<std::uint64_t, 3> reads{};

  Pool3TestDisk(std::uint64_t b0, std::uint64_t b1, std::uint64_t b2) noexcept
      : devs{{TestDisk{b0}, TestDisk{b1}, TestDisk{b2}}} {}

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return devs[0].sector_size(); }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return devs[0].total_sectors(); }
  [[nodiscard]] Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                          std::span<std::byte> out) noexcept {
    ++reads[0];
    return devs[0].read_sectors(lba, count, out);
  }
  [[nodiscard]] Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                           std::span<const std::byte> in, bool fua) noexcept {
    ++writes[0];
    return devs[0].write_sectors(lba, count, in, fua);
  }
  [[nodiscard]] Result<void> flush() noexcept { return devs[0].flush(); }
  [[nodiscard]] Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    return devs[0].discard(lba, count);
  }

  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t id) const noexcept {
    return id < devs.size() ? devs[id].sector_size() : 0;
  }
  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t id) const noexcept {
    return id < devs.size() ? devs[id].total_sectors() : 0;
  }
  [[nodiscard]] Result<void> read_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                 std::uint32_t count,
                                                 std::span<std::byte> out) noexcept {
    if (id >= devs.size()) return std::unexpected(FsError::NotFound);
    ++reads[id];
    return devs[id].read_sectors(lba, count, out);
  }
  [[nodiscard]] Result<void> write_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                  std::uint32_t count,
                                                  std::span<const std::byte> in,
                                                  bool fua) noexcept {
    if (id >= devs.size()) return std::unexpected(FsError::NotFound);
    ++writes[id];
    return devs[id].write_sectors(lba, count, in, fua);
  }
  [[nodiscard]] Result<void> flush_device(std::uint16_t id) noexcept {
    return id < devs.size() ? devs[id].flush() : std::unexpected(FsError::NotFound);
  }
  [[nodiscard]] Result<void> discard_device(std::uint16_t id, std::uint64_t lba,
                                            std::uint32_t count) noexcept {
    return id < devs.size() ? devs[id].discard(lba, count) : std::unexpected(FsError::NotFound);
  }
};
static_assert(MultiDeviceTransport<Pool3TestDisk>);
}  // namespace

KTEST(Orbis, secondary_device_reflink_dedup_and_gc) {
  MultiDevTestDisk disk{1024, 512};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());
  KREQUIRE(vol.set_quota(VOLUME_QUOTA_ID, 1024 * 1024, 2048 * 1024, 128).has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 512;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  StoragePolicyVal cold_pol{};
  cold_pol.mask = PolicyFieldMask::Tier | PolicyFieldMask::DedupOptIn;
  cold_pol.target_tier = DeviceTier::CapacityHdd;
  cold_pol.dedup_opt_in = 1;

  auto a = vol.create_file(ROOT_INODE_ID, "d1_a.bin", 0644);
  auto b = vol.create_file(ROOT_INODE_ID, "d1_b.bin", 0644);
  auto c = vol.create_file(ROOT_INODE_ID, "d1_c.bin", 0644);
  KREQUIRE(a.has_value() && b.has_value() && c.has_value());
  KREQUIRE(vol.set_storage_policy(*a, cold_pol).has_value());
  KREQUIRE(vol.set_storage_policy(*c, cold_pol).has_value());

  std::array<std::byte, 4 * BLOCK_SIZE> data{};
  fill_pattern(data, 0x61);
  KREQUIRE_EQ(*vol.write(*a, 0, data), data.size());
  KREQUIRE_EQ(*vol.write(*c, 0, data), data.size());

  auto d_before = vol.device_descriptor(1);
  KREQUIRE(d_before.has_value());
  std::uint64_t alloc_before = d_before->allocated_blocks;
  KEXPECT_EQ(alloc_before, 8u);

  // O(1) zero-copy reflink on dev1 must not allocate new dev1 blocks.
  KREQUIRE(vol.reflink(*a, *b).has_value());
  auto d_after_ref = vol.device_descriptor(1);
  KREQUIRE(d_after_ref.has_value());
  KEXPECT_EQ(d_after_ref->allocated_blocks, alloc_before);
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.fsck().has_value());

  // Opt-in dedup merges identical dev1 extents and saves 4 blocks.
  auto ds = vol.dedup_scan_and_merge(64);
  KREQUIRE(ds.has_value());
  KEXPECT(ds->extents_deduped >= 1u);
  KEXPECT(ds->blocks_saved >= 4u);
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.fsck().has_value());

  // Fragment dev1 and run secondary-device segment GC.
  for (int i = 0; i < 6; ++i) {
    std::array<char, 16> nm{};
    nm[0] = 'g';
    nm[1] = static_cast<char>('0' + i);
    auto f = vol.create_file(ROOT_INODE_ID, std::string_view{nm.data(), 2}, 0644);
    KREQUIRE(f.has_value());
    KREQUIRE(vol.set_storage_policy(*f, cold_pol).has_value());
    KREQUIRE_EQ(*vol.write(*f, 0, data), data.size());
  }
  for (int i = 0; i < 6; i += 2) {
    std::array<char, 16> nm{};
    nm[0] = 'g';
    nm[1] = static_cast<char>('0' + i);
    KREQUIRE(vol.unlink(ROOT_INODE_ID, std::string_view{nm.data(), 2}).has_value());
  }
  KREQUIRE(vol.sync().has_value());

  auto gc = vol.gc_segments(GcOptions{
      .max_segments = 2,
      .max_relocate_blocks = 128,
      .min_free_percent = 10,
      .relocate_metadata = false,
      .checkpoint = true,
      .device_id = 1,
  });
  KREQUIRE(gc.has_value());
  KEXPECT(gc->segments_scanned >= 1u);
  KREQUIRE(vol.fsck().has_value());

  std::array<std::byte, 4 * BLOCK_SIZE> out{};
  KREQUIRE_EQ(*vol.read(*b, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(data.data(), out.data(), data.size()), 0);
}

KTEST(Orbis, cross_device_mirror_and_ecrs_whole_device_failure) {
  Pool3TestDisk disk{1024, 512, 512};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<Pool3TestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  for (std::uint16_t id = 1; id <= 2; ++id) {
    DeviceDescriptor desc{};
    desc.device_id = id;
    desc.tier = DeviceTier::CapacityHdd;
    desc.state = DeviceState::Online;
    desc.total_blocks = 512;
    desc.sector_size = BLOCK_SIZE;
    KREQUIRE(vol.register_device(desc).has_value());
  }

  auto fm2 = vol.create_file(ROOT_INODE_ID, "mir2.bin", 0644);
  auto fm3 = vol.create_file(ROOT_INODE_ID, "mir3.bin", 0644);
  auto fe = vol.create_file(ROOT_INODE_ID, "ecrs.bin", 0644);
  KREQUIRE(fm2.has_value() && fm3.has_value() && fe.has_value());

  StoragePolicyVal p2{.mask = PolicyFieldMask::Redundancy,
                      .redundancy = RedundancyProfile::Mirror2};
  StoragePolicyVal p3{.mask = PolicyFieldMask::Redundancy,
                      .redundancy = RedundancyProfile::Mirror3};
  StoragePolicyVal pe{.mask = PolicyFieldMask::Redundancy, .redundancy = RedundancyProfile::EcRs};
  KREQUIRE(vol.set_storage_policy(*fm2, p2).has_value());
  KREQUIRE(vol.set_storage_policy(*fm3, p3).has_value());
  KREQUIRE(vol.set_storage_policy(*fe, pe).has_value());

  std::array<std::byte, 4096> b2{}, b3{}, be{};
  fill_pattern(b2, 0x22);
  fill_pattern(b3, 0x33);
  fill_pattern(be, 0xEE);

  KREQUIRE_EQ(*vol.write(*fm2, 0, b2), b2.size());
  KREQUIRE_EQ(*vol.write(*fm3, 0, b3), b3.size());
  KREQUIRE_EQ(*vol.write(*fe, 0, be), be.size());
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.fsck().has_value());

  // Replicas must have been placed across distinct devices.
  KEXPECT(disk.writes[1] > 0u);
  KEXPECT(disk.writes[2] > 0u);

  // Simulate whole-device loss of dev1 (primary mirror/parity peer remains on dev2).
  KREQUIRE(vol.set_device_state(1, DeviceState::Offline).has_value());
  std::array<std::byte, 4096> out{};
  KREQUIRE_EQ(*vol.read(*fm2, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(b2.data(), out.data(), b2.size()), 0);
  KREQUIRE_EQ(*vol.read(*fm3, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(b3.data(), out.data(), b3.size()), 0);
  KREQUIRE_EQ(*vol.read(*fe, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(be.data(), out.data(), be.size()), 0);

  // Bring dev1 back online; remount and fsck must succeed.
  KREQUIRE(vol.set_device_state(1, DeviceState::Online).has_value());
  KREQUIRE(vol.sync().has_value());
  KREQUIRE(vol.mount().has_value());
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, evacuate_and_remove_secondary_device) {
  Pool3TestDisk disk{1024, 512, 512};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<Pool3TestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  DeviceDescriptor d1{};
  d1.device_id = 1;
  d1.tier = DeviceTier::CapacityHdd;
  d1.state = DeviceState::Online;
  d1.total_blocks = 512;
  d1.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(d1).has_value());

  StoragePolicyVal cold_pol{};
  cold_pol.mask = PolicyFieldMask::Tier;
  cold_pol.target_tier = DeviceTier::CapacityHdd;

  auto f1 = vol.create_file(ROOT_INODE_ID, "ev1.bin", 0644);
  auto f2 = vol.create_file(ROOT_INODE_ID, "ev2.bin", 0644);
  KREQUIRE(f1.has_value() && f2.has_value());
  KREQUIRE(vol.set_storage_policy(*f1, cold_pol).has_value());

  std::array<std::byte, 2 * BLOCK_SIZE> data{};
  fill_pattern(data, 0x7E);
  KREQUIRE_EQ(*vol.write(*f1, 0, data), data.size());
  KREQUIRE(vol.reflink(*f1, *f2).has_value());
  KREQUIRE(vol.sync().has_value());

  // Cannot remove while live extents remain.
  KEXPECT_EQ(vol.remove_device(1).error(), FsError::DirectoryNotEmpty);

  auto ev = vol.evacuate_device(1);
  KREQUIRE(ev.has_value());
  KEXPECT(ev->completed);
  KEXPECT_EQ(ev->remaining_extents, 0u);
  KEXPECT(ev->blocks_relocated >= 2u);

  KREQUIRE(vol.remove_device(1).has_value());
  KEXPECT_EQ(vol.device_count(), 1u);

  std::array<std::byte, 2 * BLOCK_SIZE> out{};
  KREQUIRE_EQ(*vol.read(*f1, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(data.data(), out.data(), data.size()), 0);
  KREQUIRE_EQ(*vol.read(*f2, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(data.data(), out.data(), data.size()), 0);

  KREQUIRE(vol.mount().has_value());
  KEXPECT_EQ(vol.device_count(), 1u);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, hot_cold_tier_migration) {
  MultiDevTestDisk disk{1024, 512};
  TrackingCache cache{};
  TestRuntime rt{};
  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  KREQUIRE(vol.format().has_value());

  DeviceDescriptor cold{};
  cold.device_id = 1;
  cold.tier = DeviceTier::CapacityHdd;
  cold.state = DeviceState::Online;
  cold.total_blocks = 512;
  cold.sector_size = BLOCK_SIZE;
  KREQUIRE(vol.register_device(cold).has_value());

  StoragePolicyVal hot_pol{.mask = PolicyFieldMask::Tier, .target_tier = DeviceTier::NvmeFast};
  StoragePolicyVal cold_pol{.mask = PolicyFieldMask::Tier, .target_tier = DeviceTier::CapacityHdd};

  auto f_promote = vol.create_file(ROOT_INODE_ID, "promote.bin", 0644);
  auto f_demote = vol.create_file(ROOT_INODE_ID, "demote.bin", 0644);
  KREQUIRE(f_promote.has_value() && f_demote.has_value());

  // Place f_promote on cold dev1, f_demote on fast dev0.
  KREQUIRE(vol.set_storage_policy(*f_promote, cold_pol).has_value());
  KREQUIRE(vol.set_storage_policy(*f_demote, hot_pol).has_value());

  std::array<std::byte, 2 * BLOCK_SIZE> pdata{}, ddata{};
  fill_pattern(pdata, 0xA1);
  fill_pattern(ddata, 0xB2);
  KREQUIRE_EQ(*vol.write(*f_promote, 0, pdata), pdata.size());
  KREQUIRE_EQ(*vol.write(*f_demote, 0, ddata), ddata.size());

  // Flip policies so migrate_tiers must promote one and demote the other.
  KREQUIRE(vol.set_storage_policy(*f_promote, hot_pol).has_value());
  KREQUIRE(vol.set_storage_policy(*f_demote, cold_pol).has_value());
  KREQUIRE(vol.sync().has_value());

  auto ms = vol.migrate_tiers(TierMigrateOptions{.max_extents = 64, .max_blocks = 256});
  KREQUIRE(ms.has_value());
  KEXPECT_EQ(ms->extents_promoted, 1u);
  KEXPECT_EQ(ms->extents_demoted, 1u);
  KEXPECT(ms->blocks_migrated >= 4u);

  std::array<std::byte, 2 * BLOCK_SIZE> out{};
  KREQUIRE_EQ(*vol.read(*f_promote, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(pdata.data(), out.data(), pdata.size()), 0);
  KREQUIRE_EQ(*vol.read(*f_demote, 0, out), out.size());
  KEXPECT_EQ(std::memcmp(ddata.data(), out.data(), ddata.size()), 0);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, grow_volume_partial_and_full_with_remount) {
  TestDisk disk{1024};
  TrackingCache cache{};
  TestRuntime rt{};
  std::uint64_t saved_total_secs = disk.total_secs;
  disk.total_secs = 512 * (BLOCK_SIZE / TEST_SECTOR_SIZE);

  std::array<std::byte, 4096> payload{};
  fill_pattern(payload, 0x5E);
  std::uint64_t ino = 0;

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format().has_value());
    auto f = vol.create_file(ROOT_INODE_ID, "grow.bin", 0644);
    KREQUIRE(f.has_value());
    ino = *f;
    KREQUIRE_EQ(*vol.write(ino, 0, payload), payload.size());
    KREQUIRE(vol.sync().has_value());

    // Partial grow from 512 -> 768 blocks (relocates midpoint SB slot).
    disk.total_secs = 768 * (BLOCK_SIZE / TEST_SECTOR_SIZE);
    auto g1 = vol.grow_volume(768);
    KREQUIRE(g1.has_value());
    KEXPECT_EQ(g1->old_total_blocks, 512u);
    KEXPECT_EQ(g1->new_total_blocks, 768u);
    KEXPECT_EQ(g1->blocks_added, 256u);
    KEXPECT(vol.fsck().has_value());
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT_EQ(vol.statfs()->total_blocks, 768u);

    // Auto-fill grow from 768 -> 1024 blocks.
    disk.total_secs = saved_total_secs;
    auto g2 = vol.grow_volume(0);
    KREQUIRE(g2.has_value());
    KEXPECT_EQ(g2->old_total_blocks, 768u);
    KEXPECT_EQ(g2->new_total_blocks, 1024u);
    KEXPECT(vol.fsck().has_value());

    std::array<std::byte, 4096> out{};
    KREQUIRE_EQ(*vol.read(ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(payload.data(), out.data(), payload.size()), 0);
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT_EQ(vol.statfs()->total_blocks, 1024u);
    KEXPECT(vol.fsck().has_value());
  }
}

KTEST(Orbis, rotate_kek_preserves_data_and_invalidates_old_kek) {
  TestDisk disk{512};
  TrackingCache cache{};
  TestRuntime rt{};
  VolumeKey kek1{}, kek2{};
  kek1.fill(std::byte{0x11});
  kek2.fill(std::byte{0x22});

  std::array<std::byte, 4096> secret{};
  fill_pattern(secret, 0xD4);
  std::uint64_t ino = 0;

  {
    TestVol vol{disk, cache, rt};
    FormatOptions opts{};
    opts.enc_algo = EncAlgo::XChaCha20Poly1305;
    opts.kek = kek1;
    KREQUIRE(vol.format(opts).has_value());

    auto f = vol.create_file(ROOT_INODE_ID, "secret.bin", 0644);
    KREQUIRE(f.has_value());
    ino = *f;
    KREQUIRE_EQ(*vol.write(ino, 0, secret), secret.size());
    KREQUIRE(vol.sync().has_value());

    // Wrong old KEK must fail without altering volume state.
    KEXPECT_EQ(vol.rotate_kek(kek2, kek2).error(), FsError::AuthFailed);
    KREQUIRE(vol.rotate_kek(kek1, kek2).has_value());
    KEXPECT_EQ(vol.superblock().crypto.kek_epoch, 1u);

    // Existing encrypted data reads cleanly without re-encryption.
    std::array<std::byte, 4096> out{};
    KREQUIRE_EQ(*vol.read(ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(secret.data(), out.data(), secret.size()), 0);
  }

  {
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT_EQ(vol.unlock_volume(kek1).error(), FsError::AuthFailed);
    KREQUIRE(vol.unlock_volume(kek2).has_value());

    std::array<std::byte, 4096> out{};
    KREQUIRE_EQ(*vol.read(ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(secret.data(), out.data(), secret.size()), 0);
    KEXPECT(vol.fsck().has_value());
  }
}

namespace {
struct KillableMultiDevDisk {
  TestDisk dev0;
  TestDisk dev1;
  bool dev0_dead{false};

  KillableMultiDevDisk(std::uint64_t b0 = 1024, std::uint64_t b1 = 1024) noexcept
      : dev0{b0}, dev1{b1} {}

  void wipe_dev0() noexcept {
    std::memset(dev0.volatile_img, 0, dev0.byte_size());
    std::memset(dev0.durable_img, 0, dev0.byte_size());
    dev0_dead = true;
  }

  [[nodiscard]] std::uint32_t sector_size() const noexcept { return dev0.sector_size(); }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return dev0.total_sectors(); }
  [[nodiscard]] Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                          std::span<std::byte> out) noexcept {
    if (dev0_dead) {
      return std::unexpected(FsError::IoError);
    }

    return dev0.read_sectors(lba, count, out);
  }

  [[nodiscard]] Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                           std::span<const std::byte> in, bool fua) noexcept {
    if (dev0_dead) {
      return std::unexpected(FsError::IoError);
    }

    return dev0.write_sectors(lba, count, in, fua);
  }

  [[nodiscard]] Result<void> flush() noexcept {
    if (dev0_dead) {
      return std::unexpected(FsError::IoError);
    }

    return dev0.flush();
  }

  [[nodiscard]] Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    if (dev0_dead) {
      return std::unexpected(FsError::IoError);
    }

    return dev0.discard(lba, count);
  }

  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t id) const noexcept {
    return id == 1 ? dev1.sector_size() : dev0.sector_size();
  }

  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t id) const noexcept {
    return id == 1 ? dev1.total_sectors() : dev0.total_sectors();
  }

  [[nodiscard]] Result<void> read_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                 std::uint32_t count,
                                                 std::span<std::byte> out) noexcept {
    if (id == 1) {
      return dev1.read_sectors(lba, count, out);
    }

    return read_sectors(lba, count, out);
  }

  [[nodiscard]] Result<void> write_device_sectors(std::uint16_t id, std::uint64_t lba,
                                                  std::uint32_t count,
                                                  std::span<const std::byte> in,
                                                  bool fua) noexcept {
    if (id == 1) {
      return dev1.write_sectors(lba, count, in, fua);
    }

    return write_sectors(lba, count, in, fua);
  }

  [[nodiscard]] Result<void> flush_device(std::uint16_t id) noexcept {
    return id == 1 ? dev1.flush() : flush();
  }

  [[nodiscard]] Result<void> discard_device(std::uint16_t id, std::uint64_t lba,
                                            std::uint32_t count) noexcept {
    return id == 1 ? dev1.discard(lba, count) : discard(lba, count);
  }
};
static_assert(MultiDeviceTransport<KillableMultiDevDisk>);

[[nodiscard]] DeviceDescriptor make_sec_desc(std::uint16_t id, std::uint64_t blocks) noexcept {
  DeviceDescriptor desc{};
  desc.device_id = id;
  desc.tier = DeviceTier::CapacityHdd;
  desc.state = DeviceState::Online;
  desc.sector_size = TEST_SECTOR_SIZE;
  desc.total_blocks = blocks;
  return desc;
}
}  // namespace

KTEST(Orbis, cross_dev_dup_meta_upgrade_and_full_dev0_loss_recovery) {
  KillableMultiDevDisk disk{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};

  std::array<std::byte, 4096> data{};
  fill_pattern(data, 0x5A);
  std::array<std::byte, 4096> snap_data{};
  fill_pattern(snap_data, 0xA5);
  std::uint64_t file_ino = 0;
  std::uint32_t snap_id = 0;

  {
    Volume<KillableMultiDevDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
    FormatOptions opts{};
    opts.label = "cross-dup";
    opts.meta_redundancy = RedundancyProfile::DupMeta;
    KREQUIRE(vol.format(opts).has_value());

    // Create a file before dev1 exists; initial root uses same-device DUP_META.
    auto pre = vol.create_file(ROOT_INODE_ID, "pre.bin", 0644);
    KREQUIRE(pre.has_value());
    KREQUIRE(vol.sync().has_value());
    KEXPECT(!vol.superblock().main_root.is_cross_dev_dup());

    // Register dev1 and sync; live trees must upgrade to cross-device DUP_META.
    KREQUIRE(vol.register_device(make_sec_desc(1, 1024)).has_value());
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.superblock().main_root.is_cross_dev_dup());
    KEXPECT_EQ(vol.superblock().main_root.mirror_device_id, 1u);

    // Enable Mirror2 data policy so file data also survives full dev0 loss.
    StoragePolicyVal pol{};
    pol.mask = PolicyFieldMask::Redundancy;
    pol.redundancy = RedundancyProfile::Mirror2;
    KREQUIRE(vol.set_storage_policy(ROOT_INODE_ID, pol).has_value());

    auto dir = vol.mkdir(ROOT_INODE_ID, "sub", 0755);
    KREQUIRE(dir.has_value());
    auto f = vol.create_file(*dir, "mirror.bin", 0644);
    KREQUIRE(f.has_value());
    file_ino = *f;
    KREQUIRE_EQ(*vol.write(file_ino, 0, snap_data), snap_data.size());
    const std::string_view tag = "survives-dev0-loss";
    KREQUIRE(vol.setxattr(file_ino, "user.tag", std::as_bytes(std::span{tag.data(), tag.size()}))
                 .has_value());
    KREQUIRE(vol.sync().has_value());

    auto s = vol.create_snapshot("snap-before-loss");
    KREQUIRE(s.has_value());
    snap_id = *s;

    // Overwrite live file after snapshot, then sync.
    KREQUIRE_EQ(*vol.write(file_ino, 0, data), data.size());
    KREQUIRE(vol.sync().has_value());
    KEXPECT(vol.superblock().main_root.is_cross_dev_dup());
    KEXPECT(vol.superblock().snap_root.is_cross_dev_dup());
    KEXPECT(vol.fsck().has_value());

    // Destroy every block of device 0 and make all dev0 I/O fail.
    disk.wipe_dev0();
    vol.drop_caches();

    // Live volume must still read directories, xattrs, snapshot data, and Mirror2 file data.
    std::uint64_t healed_before = vol.meta_self_heal_count();
    auto sub_ino = vol.lookup(ROOT_INODE_ID, "sub");
    KREQUIRE(sub_ino.has_value());
    auto looked = vol.lookup(*sub_ino, "mirror.bin");
    KREQUIRE(looked.has_value());
    KEXPECT_EQ(*looked, file_ino);
    KEXPECT(vol.meta_self_heal_count() > healed_before);

    std::array<std::byte, 64> xbuf{};
    auto xlen = vol.getxattr(file_ino, "user.tag", xbuf);
    KREQUIRE(xlen.has_value());
    KEXPECT_EQ(*xlen, tag.size());
    KEXPECT_EQ(std::memcmp(xbuf.data(), tag.data(), tag.size()), 0);

    std::array<std::byte, 4096> out{};
    KREQUIRE_EQ(*vol.read(file_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), data.data(), data.size()), 0);

    auto s_out = std::array<std::byte, 4096>{};
    auto s_rd = vol.read_in_snapshot(snap_id, file_ino, 0, s_out);
    KREQUIRE(s_rd.has_value());
    KEXPECT_EQ(*s_rd, s_out.size());
    KEXPECT_EQ(std::memcmp(s_out.data(), snap_data.data(), snap_data.size()), 0);
  }

  // Cold mount recovery with dev0 completely wiped and returning IoError.
  {
    Volume<KillableMultiDevDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
    auto m = vol.mount();
    KREQUIRE(m.has_value());
    KEXPECT(vol.is_read_only());

    auto sub_ino = vol.lookup(ROOT_INODE_ID, "sub");
    KREQUIRE(sub_ino.has_value());
    auto looked = vol.lookup(*sub_ino, "mirror.bin");
    KREQUIRE(looked.has_value());
    KEXPECT_EQ(*looked, file_ino);

    std::array<std::byte, 4096> out{};
    KREQUIRE_EQ(*vol.read(file_ino, 0, out), out.size());
    KEXPECT_EQ(std::memcmp(out.data(), data.data(), data.size()), 0);

    std::array<std::byte, 4096> s_out{};
    auto s_rd = vol.read_in_snapshot(snap_id, file_ino, 0, s_out);
    KREQUIRE(s_rd.has_value());
    KEXPECT_EQ(*s_rd, s_out.size());
    KEXPECT_EQ(std::memcmp(s_out.data(), snap_data.data(), snap_data.size()), 0);

    std::array<std::byte, 64> xbuf{};
    auto xlen = vol.getxattr(file_ino, "user.tag", xbuf);
    KREQUIRE(xlen.has_value());
    KEXPECT_EQ(std::string_view(reinterpret_cast<const char*>(xbuf.data()), *xlen),
               std::string_view("survives-dev0-loss"));
  }
}

KTEST(Orbis, cross_dev_dup_meta_fsck_scrub_and_evacuate_remove) {
  MultiDevTestDisk disk{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};

  Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{disk, cache, rt};
  FormatOptions opts{};
  opts.label = "cross-scrub";
  opts.meta_redundancy = RedundancyProfile::DupMeta;
  KREQUIRE(vol.format(opts).has_value());
  KREQUIRE(vol.register_device(make_sec_desc(1, 1024)).has_value());

  auto f = vol.create_file(ROOT_INODE_ID, "data.bin", 0644);
  KREQUIRE(f.has_value());
  std::array<std::byte, 4096> payload{};
  fill_pattern(payload, 0x3C);
  KREQUIRE_EQ(*vol.write(*f, 0, payload), payload.size());
  KREQUIRE(vol.sync().has_value());

  auto snap = vol.create_snapshot("s1");
  KREQUIRE(snap.has_value());
  KREQUIRE(vol.sync().has_value());

  TreePtr root_ptr = vol.superblock().main_root;
  KREQUIRE(root_ptr.is_cross_dev_dup());
  KEXPECT_EQ(root_ptr.mirror_device_id, 1u);

  // Corrupt the cross-device mirror block on dev1; fsck() must scrub and heal it.
  std::uint64_t mirror_byte_off = root_ptr.mirror_lba * BLOCK_SIZE;
  disk.dev1.volatile_img[mirror_byte_off] ^= std::byte{0xFF};
  disk.dev1.durable_img[mirror_byte_off] ^= std::byte{0xFF};
  std::uint64_t healed_before = vol.meta_self_heal_count();
  KREQUIRE(vol.fsck().has_value());
  KEXPECT(vol.meta_self_heal_count() > healed_before);

  // Evacuate and remove dev1 while snapshot s1 is active; mirrors migrate off dev1 cleanly.
  auto ev = vol.evacuate_device(1);
  KREQUIRE(ev.has_value());
  KEXPECT(ev->completed);
  KEXPECT(!vol.superblock().main_root.is_cross_dev_dup());
  KREQUIRE(vol.remove_device(1).has_value());

  std::array<std::byte, 4096> s_out{};
  auto s_rd = vol.read_in_snapshot(*snap, *f, 0, s_out);
  KREQUIRE(s_rd.has_value());
  KEXPECT_EQ(*s_rd, s_out.size());
  KEXPECT_EQ(std::memcmp(s_out.data(), payload.data(), payload.size()), 0);
  KEXPECT(vol.fsck().has_value());
}

KTEST(Orbis, aes256_gcm_siv_end_to_end_aad_scrub_ecrs_and_kek_rotation) {
  MultiDevTestDisk pool{1024, 1024};
  TrackingCache cache{};
  TestRuntime rt{};

  VolumeKey kek1{};
  VolumeKey kek2{};
  VolumeKey wrong_kek{};
  for (std::size_t i = 0; i < kek1.size(); ++i) {
    kek1[i] = static_cast<std::byte>(0x11u + i);
    kek2[i] = static_cast<std::byte>(0x77u + i);
    wrong_kek[i] = static_cast<std::byte>(0xE0u + i);
  }

  constexpr std::size_t kDataLen = 16 * 1024;
  std::unique_ptr<std::byte[]> data{new std::byte[kDataLen]};
  for (std::size_t i = 0; i < kDataLen; ++i) {
    data[i] = static_cast<std::byte>((i * 53u + 19u) & 0xFFu);
  }

  std::uint64_t secret_ino = 0;
  std::uint64_t ec_ino = 0;
  std::uint32_t snap_id = 0;
  std::uint64_t secret_lba = 0;
  std::uint64_t ec_lba = 0;

  auto is_data_block = [](TestDisk& disk, std::uint64_t lba) noexcept -> bool {
    std::uint32_t spb = BLOCK_SIZE / disk.sector_size();
    std::array<std::byte, BLOCK_SIZE> blk{};
    if (!disk.read_sectors(lba * spb, spb, blk)) {
      return false;
    }

    std::uint32_t magic = 0;
    std::memcpy(&magic, blk.data(), sizeof(magic));
    if (magic == NODE_MAGIC) {
      return false;
    }

    for (std::byte b : blk) {
      if (b != std::byte{0}) {
        return true;
      }
    }

    return false;
  };

  {
    Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{pool, cache, rt};
    FormatOptions opts{
        .label = "siv-vol",
        .enc_algo = EncAlgo::Aes256GcmSiv,
        .compression = CompressionCodec::Lz4,
        .policy_flags = VolumePolicyFlags::StrictConfidential,
        .kek = kek1,
    };
    KREQUIRE(vol.format(opts).has_value());
    KEXPECT(vol.is_encrypted());
    KEXPECT(vol.is_unlocked());
    KEXPECT_EQ(vol.superblock().default_enc_algo, EncAlgo::Aes256GcmSiv);

    DeviceDescriptor d1{};
    d1.device_id = 1;
    d1.tier = DeviceTier::NvmeFast;
    d1.state = DeviceState::Online;
    d1.sector_size = 512;
    d1.total_blocks = 1024;
    KREQUIRE(vol.register_device(d1).has_value());

    auto f = vol.create_file(ROOT_INODE_ID, "secret.bin");
    KREQUIRE(f.has_value());
    secret_ino = *f;
    KREQUIRE_EQ(*vol.write(*f, 0, {data.get(), kDataLen}), kDataLen);
    KREQUIRE(vol.sync().has_value());
    const std::uint64_t dstart =
        first_data_lba(vol.superblock().wal_ring_start_lba, vol.superblock().wal_ring_blocks);
    const std::uint64_t secret_end = vol.superblock().next_alloc_lba;
    std::array<bool, 1024> was_data{};
    for (std::uint64_t lba = dstart; lba < secret_end && lba < was_data.size(); ++lba) {
      if (is_data_block(pool.dev0, lba)) {
        was_data[lba] = true;
        if (secret_lba == 0) {
          secret_lba = lba;
        }
      }
    }

    KREQUIRE(secret_lba != 0);

    auto ec_f = vol.create_file(ROOT_INODE_ID, "ec.bin");
    KREQUIRE(ec_f.has_value());
    ec_ino = *ec_f;
    StoragePolicyVal pol{};
    pol.mask = PolicyFieldMask::Redundancy;
    pol.redundancy = RedundancyProfile::EcRs;
    KREQUIRE(vol.set_storage_policy(*ec_f, pol).has_value());
    KREQUIRE_EQ(*vol.write(*ec_f, 0, {data.get(), kDataLen}), kDataLen);
    KREQUIRE(vol.sync().has_value());
    for (std::uint64_t lba = dstart; lba < vol.superblock().next_alloc_lba; ++lba) {
      const bool prev = (lba < was_data.size()) && was_data[lba];
      if (!prev && is_data_block(pool.dev0, lba)) {
        ec_lba = lba;
        break;
      }
    }

    KREQUIRE(ec_lba != 0);

    auto sid = vol.create_snapshot("s1");
    KREQUIRE(sid.has_value());
    snap_id = *sid;

    KREQUIRE(vol.sync().has_value());
    std::uint64_t gen_before = vol.superblock().next_extent_gen;
    pool.dev0.io_fail_after = pool.dev0.write_ops;
    (void)vol.write(*f, 0, {data.get(), 4096});
    pool.dev0.clear_fault();
    KEXPECT(vol.superblock().next_extent_gen >= gen_before);
  }

  // Locked remount checks, zero-knowledge fsck/delete_snapshot/scrub, KEK rotation, EcRs heal.
  {
    Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{pool, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KEXPECT(vol.is_encrypted());
    KEXPECT(!vol.is_unlocked());

    KEXPECT_EQ(vol.unlock_volume(wrong_kek).error(), FsError::AuthFailed);
    KEXPECT(!vol.is_unlocked());

    std::array<std::byte, 64> tmp{};
    KEXPECT_EQ(vol.read(secret_ino, 0, tmp).error(), FsError::Locked);
    KEXPECT_EQ(vol.write(secret_ino, 0, tmp).error(), FsError::Locked);
    KEXPECT(vol.fsck().has_value());
    auto locked_sc = vol.scrub({});
    KREQUIRE(locked_sc.has_value());
    KEXPECT(locked_sc->encrypted_extents_skipped_locked >= 2u);
    KEXPECT(vol.delete_snapshot(snap_id).has_value());
    KEXPECT(vol.fsck().has_value());

    KREQUIRE(vol.unlock_volume(kek1).has_value());
    std::unique_ptr<std::byte[]> out{new std::byte[kDataLen]};
    KREQUIRE_EQ(*vol.read(secret_ino, 0, {out.get(), kDataLen}), kDataLen);
    KEXPECT_EQ(std::memcmp(data.get(), out.get(), kDataLen), 0);

    // Reflink re-seals under dst_ino with distinct AAD.
    auto f2 = vol.create_file(ROOT_INODE_ID, "copy.bin");
    KREQUIRE(f2.has_value());
    KREQUIRE(vol.reflink(secret_ino, *f2).has_value());
    std::memset(out.get(), 0, kDataLen);
    KREQUIRE_EQ(*vol.read(*f2, 0, {out.get(), kDataLen}), kDataLen);
    KEXPECT_EQ(std::memcmp(data.get(), out.get(), kDataLen), 0);

    // Unlocked scrub passes cleanly before fault injection.
    auto ok_sc = vol.scrub({});
    KREQUIRE(ok_sc.has_value());
    KEXPECT_EQ(ok_sc->checksum_errors, 0u);
    KEXPECT(ok_sc->encrypted_extents_checked >= 2u);

    // Rotate KEK and confirm old KEK fails while new KEK unlocks and reads cleanly.
    KEXPECT_EQ(vol.rotate_kek(wrong_kek, kek2).error(), FsError::AuthFailed);
    KREQUIRE(vol.rotate_kek(kek1, kek2).has_value());
    KEXPECT_EQ(vol.superblock().crypto.kek_epoch, 1u);
    vol.lock_volume();
    KEXPECT_EQ(vol.unlock_volume(kek1).error(), FsError::AuthFailed);
    KREQUIRE(vol.unlock_volume(kek2).has_value());
    std::memset(out.get(), 0, kDataLen);
    KREQUIRE_EQ(*vol.read(secret_ino, 0, {out.get(), kDataLen}), kDataLen);
    KEXPECT_EQ(std::memcmp(data.get(), out.get(), kDataLen), 0);
  }

  // Deterministically corrupt one ec.bin ciphertext block and confirm EcRs heals it.
  pool.dev0.flip_bit(ec_lba, 17, 0xFF);
  {
    Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{pool, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KREQUIRE(vol.unlock_volume(kek2).has_value());
    std::unique_ptr<std::byte[]> out{new std::byte[kDataLen]};
    KREQUIRE_EQ(*vol.read(ec_ino, 0, {out.get(), kDataLen}), kDataLen);
    KEXPECT_EQ(std::memcmp(data.get(), out.get(), kDataLen), 0);
    KEXPECT(vol.data_self_heal_count() >= 1u);
  }

  // Deterministically corrupt one single-copy secret.bin ciphertext block and confirm AuthFailed.
  pool.dev0.flip_bit(secret_lba, 5, 0x01);
  {
    Volume<MultiDevTestDisk, TrackingCache, TestRuntime> vol{pool, cache, rt};
    KREQUIRE(vol.mount().has_value());
    KREQUIRE(vol.unlock_volume(kek2).has_value());
    std::unique_ptr<std::byte[]> out{new std::byte[kDataLen]};
    std::memset(out.get(), 0xCC, kDataLen);
    KEXPECT_EQ(vol.read(secret_ino, 0, {out.get(), kDataLen}).error(), FsError::AuthFailed);
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}

KTEST(Orbis, zstd_roundtrip_edge_cases_and_differential_vectors) {
  auto check_rt = [](std::span<const std::byte> src, bool emit_csum) {
    std::size_t comp_cap = src.size() + (src.size() / 64) + 128;
    std::unique_ptr<std::byte[]> comp{new std::byte[comp_cap]};
    auto csz = zstd::compress_block(src, {comp.get(), comp_cap}, emit_csum);
    KREQUIRE(csz.has_value());
    KEXPECT(*csz <= comp_cap);

    std::size_t dec_cap = src.size() + 16;
    std::unique_ptr<std::byte[]> dec{new std::byte[dec_cap]};
    std::memset(dec.get(), 0xCC, dec_cap);
    auto dsz = zstd::decompress_block({comp.get(), *csz}, {dec.get(), dec_cap});
    KREQUIRE(dsz.has_value());
    KEXPECT_EQ(*dsz, src.size());
    if (!src.empty()) {
      KEXPECT_EQ(std::memcmp(src.data(), dec.get(), src.size()), 0);
    }

    for (std::size_t i = src.size(); i < dec_cap; ++i) {
      KEXPECT_EQ(dec[i], std::byte{0xCC});
    }

    if (emit_csum && *csz >= 4) {
      comp[*csz - 1] ^= std::byte{0x01};
      KEXPECT(!zstd::decompress_block({comp.get(), *csz}, {dec.get(), dec_cap}).has_value());
    }
  };

  // Empty and tiny inputs (1..16 B).
  check_rt({}, false);
  check_rt({}, true);
  std::array<std::byte, 16> tiny{};
  for (std::size_t n = 1; n <= 16; ++n) {
    tiny[n - 1] = static_cast<std::byte>('A' + ((n - 1) % 7));
    check_rt(std::span{tiny}.first(n), false);
    check_rt(std::span{tiny}.first(n), true);
  }

  // RLE, skewed Huffman 1-stream & 4-stream, multi-block, and 64 KiB chunk boundary.
  {
    constexpr std::size_t N = zstd::CHUNK_BYTES;
    std::unique_ptr<std::byte[]> src{new std::byte[N]};
    std::memset(src.get(), 0x5A, N);
    check_rt({src.get(), 32}, true);
    check_rt({src.get(), 4096}, true);
    check_rt({src.get(), N}, false);
    check_rt({src.get(), N}, true);

    for (std::size_t i = 0; i < N; ++i) {
      src[i] = static_cast<std::byte>((i / 64) & 0x0Fu);
    }

    KEXPECT(zstd::passes_incompressibility_gate({src.get(), N}));
    check_rt({src.get(), N}, false);
    check_rt({src.get(), N}, true);

    // Skewed ASCII exercising 1-stream and 4-stream Huffman encoding.
    for (std::size_t i = 0; i < 2048; ++i) {
      src[i] = static_cast<std::byte>((i % 16 < 8) ? 'A' : (i % 16 < 12 ? 'B' : 'C' + (i % 4)));
    }

    check_rt({src.get(), 512}, true);
    check_rt({src.get(), 2048}, true);

    // Exact MAX_BLK_LITS (4096) boundary regression followed by uncompressible literal.
    std::uint32_t rng = 0x12345678u;
    for (std::size_t i = 0; i < 5000; ++i) {
      rng = rng * 1664525u + 1013904223u;
      src[i] = static_cast<std::byte>((rng >> 24) & 0xFFu);
    }

    std::memcpy(src.get() + 4092, src.get() + 100, 4);
    check_rt({src.get(), 5000}, false);
    check_rt({src.get(), 5000}, true);

    // Incompressible random data fails the 4 KiB gate.
    TestRuntime rt{};
    rt.fill_random({src.get(), 16384});
    KEXPECT(!zstd::passes_incompressibility_gate({src.get(), 16384}));
  }

  // RFC 8878 reference vectors from Python 3.14 compression.zstd (libzstd 1.6.0).
  auto as_b = [](const std::uint8_t* p, std::size_t n) noexcept {
    return std::as_bytes(std::span<const std::uint8_t>{p, n});
  };
  std::unique_ptr<std::byte[]> out{new std::byte[2048]};

  static constexpr std::uint8_t VEC_EMPTY_NO_CSUM[] = {
      0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x00, 0x01, 0x00, 0x00,
  };
  auto r =
      zstd::decompress_block(as_b(VEC_EMPTY_NO_CSUM, sizeof(VEC_EMPTY_NO_CSUM)), {out.get(), 2048});
  KREQUIRE(r.has_value());
  KEXPECT_EQ(*r, 0u);

  static constexpr std::uint8_t VEC_EMPTY_CSUM[] = {
      0x28, 0xB5, 0x2F, 0xFD, 0x24, 0x00, 0x01, 0x00, 0x00, 0x99, 0xE9, 0xD8, 0x51,
  };
  r = zstd::decompress_block(as_b(VEC_EMPTY_CSUM, sizeof(VEC_EMPTY_CSUM)), {out.get(), 2048});
  KREQUIRE(r.has_value());
  KEXPECT_EQ(*r, 0u);

  static constexpr std::uint8_t VEC_RAW[] = {
      0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x14, 0xA1, 0x00, 0x00, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35,
      0x36, 0x37, 0x38, 0x39, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x58, 0x59, 0x5A, 0x21,
  };
  r = zstd::decompress_block(as_b(VEC_RAW, sizeof(VEC_RAW)), {out.get(), 2048});
  KREQUIRE(r.has_value());
  KEXPECT_EQ(*r, 20u);
  KEXPECT_EQ(std::memcmp(out.get(), "0123456789abcdefXYZ!", 20), 0);

  static constexpr std::uint8_t VEC_RLE[] = {
      0x28, 0xB5, 0x2F, 0xFD, 0x24, 0x80, 0x45, 0x00, 0x00, 0x10, 0x5A,
      0x5A, 0x01, 0x00, 0x3B, 0x05, 0x58, 0x86, 0x17, 0x36, 0x0C,
  };
  r = zstd::decompress_block(as_b(VEC_RLE, sizeof(VEC_RLE)), {out.get(), 2048});
  KREQUIRE(r.has_value());
  KEXPECT_EQ(*r, 128u);
  for (std::size_t i = 0; i < 128; ++i) {
    KEXPECT_EQ(out[i], std::byte{'Z'});
  }

  static constexpr std::uint8_t VEC_REPEAT[] = {
      0x28, 0xB5, 0x2F, 0xFD, 0x64, 0xD4, 0x02, 0x35, 0x03, 0x00, 0x44, 0x04, 0x41, 0x4C, 0x50,
      0x48, 0x41, 0x5F, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x42, 0x45,
      0x54, 0x41, 0x5F, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x47,
      0x41, 0x4D, 0x4D, 0x41, 0x5F, 0x21, 0x40, 0x23, 0x24, 0x25, 0x5E, 0x26, 0x2A, 0x28, 0x29,
      0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F,
      0x50, 0x51, 0x52, 0x53, 0x54, 0x13, 0x04, 0x25, 0x01, 0x09, 0x5C, 0x80, 0x05, 0x24, 0x70,
      0x01, 0x16, 0x90, 0xC0, 0x05, 0x58, 0x40, 0x02, 0x17, 0x60, 0x01, 0x09, 0x5C, 0x80, 0x05,
      0x24, 0x70, 0x01, 0x16, 0x51, 0xB5, 0x07, 0xDB, 0x3B, 0xC8, 0x85,
  };
  r = zstd::decompress_block(as_b(VEC_REPEAT, sizeof(VEC_REPEAT)), {out.get(), 2048});
  KREQUIRE(r.has_value());
  KEXPECT_EQ(*r, 980u);
}

KTEST(Orbis, zstd_adversarial_decompression_hardening) {
  std::unique_ptr<std::byte[]> out{new std::byte[256]};
  std::memset(out.get(), 0xAA, 256);

  auto reject = [&](std::initializer_list<std::uint8_t> bytes) {
    std::array<std::byte, 64> in{};
    std::size_t n = 0;
    for (std::uint8_t b : bytes) {
      KREQUIRE(n < in.size());
      in[n++] = static_cast<std::byte>(b);
    }

    KEXPECT(!zstd::decompress_block(std::span{in}.first(n), {out.get(), 256}).has_value());
  };

  // Wrong magic, truncated header, reserved FHD bits, non-zero dict ID, window bomb, btype 3,
  // trailing garbage.
  reject({0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x01, 0x00, 0x00});
  reject({0x28, 0xB5, 0x2F, 0xFD});
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x28, 0x00, 0x01, 0x00, 0x00});
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x30, 0x00, 0x01, 0x00, 0x00});
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x21, 0x01, 0x00, 0x01, 0x00, 0x00});
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x00, 0xA0, 0x01, 0x00, 0x00});
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x00, 0x07, 0x00, 0x00});
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x00, 0x01, 0x00, 0x00, 0xFF});
  // Treeless literals without prior Huffman table.
  reject({0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x10, 0x1D, 0x00, 0x00, 0x03, 0x00, 0x00});
  // Header rejections must leave caller buffer untouched.
  for (std::size_t i = 0; i < 256; ++i) {
    KEXPECT_EQ(out[i], std::byte{0xAA});
  }

  // Bad XXH64 checksum must fail and wipe the written prefix.
  std::uint8_t bad_csum[] = {
      0x28, 0xB5, 0x2F, 0xFD, 0x24, 0x80, 0x45, 0x00, 0x00, 0x10, 0x5A,
      0x5A, 0x01, 0x00, 0x3B, 0x05, 0x58, 0x86, 0x17, 0x36, 0x0D,
  };
  KEXPECT(
      !zstd::decompress_block(std::as_bytes(std::span{bad_csum}), {out.get(), 256}).has_value());
  for (std::size_t i = 0; i < 128; ++i) {
    KEXPECT_EQ(out[i], std::byte{0});
  }
}

KTEST(Orbis, zstd_volume_e2e_crypto_snapshots_verity_rollback_and_fallback) {
  TrackingCache cache{};
  TestRuntime rt{};
  VolumeKey kek{};
  for (std::size_t i = 0; i < kek.size(); ++i) {
    kek[i] = static_cast<std::byte>(0x70u + i);
  }

  constexpr std::size_t N = 16 * 1024;
  std::unique_ptr<std::byte[]> comp_data{new std::byte[N]};
  std::unique_ptr<std::byte[]> rand_data{new std::byte[N]};
  std::unique_ptr<std::byte[]> read_buf{new std::byte[N]};
  for (std::size_t i = 0; i < N; ++i) {
    comp_data[i] = static_cast<std::byte>('A' + ((i / 64) % 26));
  }

  rt.fill_random({rand_data.get(), N});

  // 1. Plain Zstd volume: compression, incompressible fallback, snapshot, verity, rollback.
  {
    TestDisk disk{512};
    std::uint64_t f_comp = 0;
    std::uint64_t f_rand = 0;
    std::uint32_t sid = 0;
    {
      TestVol vol{disk, cache, rt};
      KREQUIRE(
          vol.format({.label = "zstd-plain", .compression = CompressionCodec::Zstd}).has_value());
      KEXPECT_EQ(vol.set_volume_compression(static_cast<CompressionCodec>(9)).error(),
                 FsError::Unsupported);

      auto fc = vol.create_file(ROOT_INODE_ID, "comp.bin");
      auto fr = vol.create_file(ROOT_INODE_ID, "rand.bin");
      KREQUIRE(fc.has_value() && fr.has_value());
      f_comp = *fc;
      f_rand = *fr;

      KREQUIRE_EQ(*vol.write(f_comp, 0, {comp_data.get(), N}), N);
      KREQUIRE_EQ(*vol.write(f_rand, 0, {rand_data.get(), N}), N);

      auto vhash = vol.enable_verity(f_comp);
      KREQUIRE(vhash.has_value());
      KEXPECT(vol.verify_verity(f_comp).has_value());

      auto snap = vol.create_snapshot("snap1");
      KREQUIRE(snap.has_value());
      sid = *snap;

      KREQUIRE(vol.sync().has_value());

      // Overwrite rand.bin with fresh incompressible data (4 blocks, bypasses 1-block cache
      // writeback) while injecting an I/O fault to deterministically exercise TxGuard rollback.
      std::unique_ptr<std::byte[]> rand_data2{new std::byte[N]};
      rt.fill_random({rand_data2.get(), N});
      disk.io_fail_after = disk.write_ops;
      auto fault_wr = vol.write(f_rand, 0, {rand_data2.get(), N});
      disk.clear_fault();
      KEXPECT(!fault_wr.has_value());

      KREQUIRE_EQ(*vol.read(f_rand, 0, {read_buf.get(), N}), N);
      KEXPECT_EQ(std::memcmp(rand_data.get(), read_buf.get(), N), 0);

      // Verify snapshot read matches sealed compressed file.
      std::memset(read_buf.get(), 0, N);
      KREQUIRE_EQ(*vol.read_in_snapshot(sid, f_comp, 0, {read_buf.get(), N}), N);
      KEXPECT_EQ(std::memcmp(comp_data.get(), read_buf.get(), N), 0);
      KREQUIRE(vol.fsck().has_value());
    }

    // Remount and verify persistence & partial unaligned read.
    {
      TestVol vol{disk, cache, rt};
      KREQUIRE(vol.mount().has_value());
      std::memset(read_buf.get(), 0, N);
      KREQUIRE_EQ(*vol.read(f_comp, 137, {read_buf.get(), 5000}), 5000u);
      KEXPECT_EQ(std::memcmp(comp_data.get() + 137, read_buf.get(), 5000), 0);
      KEXPECT(vol.verify_verity(f_comp).has_value());
      KREQUIRE(vol.delete_snapshot(sid).has_value());
      KREQUIRE(vol.fsck().has_value());
    }
  }

  // 2. Zstd + Encryption (XChaCha20Poly1305 and Aes256GcmSiv) + locked zero-knowledge fsck.
  for (EncAlgo algo : {EncAlgo::XChaCha20Poly1305, EncAlgo::Aes256GcmSiv}) {
    TestDisk disk{512};
    TestVol vol{disk, cache, rt};
    KREQUIRE(vol.format({.label = "zstd-enc",
                         .enc_algo = algo,
                         .compression = CompressionCodec::Zstd,
                         .kek = kek})
                 .has_value());

    auto f = vol.create_file(ROOT_INODE_ID, "secret.bin");
    KREQUIRE(f.has_value());
    KREQUIRE_EQ(*vol.write(*f, 0, {comp_data.get(), N}), N);
    KREQUIRE(vol.enable_verity(*f).has_value());
    KREQUIRE(vol.verify_verity(*f).has_value());
    KREQUIRE(vol.sync().has_value());

    std::memset(read_buf.get(), 0, N);
    KREQUIRE_EQ(*vol.read(*f, 0, {read_buf.get(), N}), N);
    KEXPECT_EQ(std::memcmp(comp_data.get(), read_buf.get(), N), 0);

    vol.lock_volume();
    KREQUIRE(vol.fsck().has_value());
    KREQUIRE(vol.unlock_volume(kek).has_value());
  }

  KEXPECT_EQ(cache.live_allocs, 0u);
  KEXPECT_EQ(cache.live_bytes, 0u);
}
}  // namespace user::testing
