// Orbis filesystem tests: format/mount, inline/multi-block/shadow extents, truncate, dirs,
// symlink/rename, CowBTree splits/collapse, epoch-deferred reclamation, ENOSPC reserve,
// WAL/superblock crash recovery, rollback atomicity, corruption detection, and feature flags.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <string_view>

#include "ktest.hpp"
#include "orbis/bplus_tree.hpp"
#include "orbis/concepts.hpp"
#include "orbis/format.hpp"
#include "orbis/volume.hpp"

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
    const std::size_t bytes = static_cast<std::size_t>(total_secs) * sec_sz;
    volatile_img = new (std::nothrow_t{}) std::byte[bytes]{};
    durable_img = new (std::nothrow_t{}) std::byte[bytes]{};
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
    const std::size_t byte_len = static_cast<std::size_t>(count) * sec_sz;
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
    const std::size_t byte_len = static_cast<std::size_t>(count) * sec_sz;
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
    const std::size_t off = static_cast<std::size_t>(block_lba) * BLOCK_SIZE + byte_off;
    volatile_img[off] ^= std::byte{mask};
    durable_img[off] ^= std::byte{mask};
  }

  void clear_fault() noexcept { io_fail_after = std::numeric_limits<std::uint64_t>::max(); }

  template <typename T>
  void write_struct_durable(std::uint64_t block_lba, const T& obj) noexcept {
    const std::size_t off = static_cast<std::size_t>(block_lba) * BLOCK_SIZE;
    std::memcpy(volatile_img + off, &obj, sizeof(obj));
    std::memcpy(durable_img + off, &obj, sizeof(obj));
  }

  template <typename T>
  [[nodiscard]] T read_struct(std::uint64_t block_lba) const noexcept {
    T obj{};
    std::memcpy(&obj, volatile_img + static_cast<std::size_t>(block_lba) * BLOCK_SIZE, sizeof(obj));
    return obj;
  }
};

struct TrackingCache {
  std::size_t live_allocs{0};
  std::size_t live_bytes{0};

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept {
    auto* p = new (std::align_val_t{BLOCK_SIZE}, std::nothrow_t{}) std::byte[bytes];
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

    const auto slots = superblock_slot_lbas(TEST_BLOCKS);
    for (std::uint64_t slot : slots) {
      const auto sb = disk.read_struct<SuperBlock>(slot);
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
  auto* big_in = new (std::nothrow_t{}) std::byte[BIG_SIZE];
  auto* big_out = new (std::nothrow_t{}) std::byte[BIG_SIZE];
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
  auto* buf = new (std::nothrow_t{}) std::byte[SIZE];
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

  auto* readback = new (std::nothrow_t{}) std::byte[SIZE];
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
    const Key k{FIRST_USER_INODE_ID + i, 0, 0, 0, RecordType::InlineData, KeyFlags::None};
    auto next = tree.put(*root, k, payload, 1, alloc);
    KREQUIRE(next.has_value());
    root = *next;
  }
  KEXPECT(root->level >= 1u);
  KEXPECT(tree.verify_tree(*root).has_value());

  // Erase every key and verify the root collapses back to level 0.
  for (std::uint64_t i = 0; i < N; ++i) {
    const Key k{FIRST_USER_INODE_ID + i, 0, 0, 0, RecordType::InlineData, KeyFlags::None};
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

    const std::uint64_t wal2_lba = vol.superblock().wal_ring_start_lba + 1;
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
    const std::uint64_t prev_gen = vol.superblock().generation;
    auto f3 = vol.create_file(ROOT_INODE_ID, "after_wal");
    KREQUIRE(f3.has_value());
    const auto slots = superblock_slot_lbas(512);
    const std::uint64_t next_slot = slots[(prev_gen + 1) % 3];
    std::byte* pre_sync_durable = new (std::nothrow_t{}) std::byte[disk.byte_size()];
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
    const std::uint64_t start =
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
  const auto slots = superblock_slot_lbas(512);
  SuperBlock sb = disk.read_struct<SuperBlock>(slots[0]);
  SuperBlock best = sb;
  for (std::uint64_t slot : slots) {
    const SuperBlock cand = disk.read_struct<SuperBlock>(slot);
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
    const std::uint64_t reads_after_warm = disk.read_ops;
    const std::uint64_t hits_after_warm = vol.cache_stats().hits;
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
    const auto st_evict = vol.cache_stats();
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
  auto* expected = new (std::nothrow_t{}) std::byte[FILE_BYTES];
  auto* actual = new (std::nothrow_t{}) std::byte[FILE_BYTES];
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
}  // namespace user::testing
