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
  std::uint64_t rng_state{0x9E3779B97F4A7C15ull};

  [[nodiscard]] std::uint64_t now_ns() noexcept { return clock_ns += 1000; }

  void fill_random(std::span<std::byte> out) noexcept {
    for (std::byte& b : out) {
      rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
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

  [[nodiscard]] Result<std::uint64_t> alloc_block() noexcept {
    if (next >= disk.total_sectors() / (BLOCK_SIZE / TEST_SECTOR_SIZE)) {
      return std::unexpected(FsError::NoSpace);
    }
    return next++;
  }

  [[nodiscard]] Result<void> free_block(std::uint64_t, std::uint64_t) noexcept {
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
  ro_sb.ro_compat_flags |= static_cast<std::uint64_t>(RoCompatFlags::Quotas);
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
  inc_sb.incompat_flags |= (1ull << 60);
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
  std::uint64_t rng_state{0x123456789ABCDEF0ull};
  std::atomic<MemoryPressure> pressure{MemoryPressure::None};

  [[nodiscard]] std::uint64_t now_ns() noexcept { return clock_ns += 1000; }
  void fill_random(std::span<std::byte> out) noexcept {
    for (std::byte& b : out) {
      rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull;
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

KTEST(Orbis, r7a_small_file_64k_slab_coalescing) {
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

KTEST(Orbis, r7b_rmap_and_zero_knowledge_locked_gc) {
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

KTEST(Orbis, r7b_gc_qos_budget_and_reflink_relocation) {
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

  // Remount verifies clean fsck (note: existing corruption_and_feature_flags test treats
  // RoCompatFlags::Quotas as an unknown RO-compat bit, so it mounts read-only here).
  TestVol vol2{disk, cache, rt};
  KREQUIRE(vol2.mount().has_value());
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
}  // namespace user::testing
