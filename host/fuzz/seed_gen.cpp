#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

import std;
import erebus.orbis;

namespace fs = std::filesystem;

namespace {
void write_seed(const fs::path& dir, const char* name, std::span<const std::byte> data) {
  fs::create_directories(dir);
  std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

void write_bytes(const fs::path& dir, const char* name, std::initializer_list<std::uint8_t> bytes) {
  std::vector<std::byte> buf;
  buf.reserve(bytes.size());
  for (std::uint8_t b : bytes) {
    buf.push_back(static_cast<std::byte>(b));
  }

  write_seed(dir, name, buf);
}
}  // namespace

int main(int argc, char** argv) {
  fs::path base = argc > 1 ? fs::path{argv[1]} : fs::path{"host/fuzz/corpus"};

  // fuzz_orbis_disk: template mutation + raw superblock header seeds.
  {
    fs::path d = base / "fuzz_orbis_disk";
    write_bytes(d, "tmpl_std", {1, 0, 0, 1, 1, 0, 5, 0, 10, 0, 16, 0, 0xFF});
    write_bytes(d, "tmpl_dup_meta", {1, 1, 0, 1, 1, 1, 1, 0, 0, 1, 0xAA, 0x55});
    write_bytes(d, "tmpl_enc_locked", {1, 2, 1, 1, 0, 1, 4, 0, 1, 0, 0x42});
    write_bytes(d, "tmpl_multidev", {1, 3, 0, 1, 1, 1, 12, 0, 1, 0, 0x01});

    orbis::SuperBlock sb{};
    sb.magic = orbis::SUPERBLOCK_MAGIC;
    sb.version = orbis::FORMAT_VERSION;
    sb.sector_size = orbis::BLOCK_SIZE;
    sb.node_size_bytes = orbis::BLOCK_SIZE;
    sb.default_csum_algo = orbis::CsumAlgo::Blake3;
    sb.sb_checksum = orbis::compute_superblock_checksum(sb);
    std::vector<std::byte> raw(2 + sizeof(orbis::SuperBlock), std::byte{0});
    raw[0] = std::byte{0};  // raw hostile mode
    raw[1] = std::byte{1};  // fix_sb
    std::memcpy(raw.data() + 2, &sb, sizeof(sb));
    write_seed(d, "raw_valid_sb", raw);
  }

  // fuzz_orbis_btree: hostile pages + stateful differential seeds.
  {
    fs::path d = base / "fuzz_orbis_btree";
    write_bytes(d, "hostile_leaf", {1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 0xFF});
    write_bytes(d, "hostile_deep", {1, 1, 1, 18, 1, 0, 1, 0, 1, 0, 0x55});
    write_bytes(d, "diff_plain", {0, 0, 0, 20, 0, 1, 1, 1, 4, 0x41, 0x42, 0x43, 0x44});
    write_bytes(d, "diff_dup_fault", {0, 1, 1, 20, 0, 1, 1, 1, 4, 0x11, 0x22, 0x33, 0x44});
  }

  // fuzz_orbis_lz4: valid LZ4 blocks, RLE overlap, extended lengths, 4 KiB gate, framing.
  {
    fs::path d = base / "fuzz_orbis_lz4";
    // Valid literal-only stream ("hello").
    write_bytes(d, "lit_only", {0, 4, 0x50, 'h', 'e', 'l', 'l', 'o'});
    // Overlapping RLE offset == 1 ("aaaaaaa...").
    write_bytes(d, "rle_overlap", {0, 5, 0x1F, 'a', 0x01, 0x00, 0x20});
    // Extended length chain bomb.
    write_bytes(d, "ext_len_bomb", {0, 6, 0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0x00});
    // Round-trip compressible input.
    std::vector<std::byte> comp_in(2 + 4096, std::byte{'A'});
    comp_in[0] = std::byte{1};
    comp_in[1] = std::byte{0};
    write_seed(d, "roundtrip_4k", comp_in);
    // 4 KiB gate boundary input.
    std::vector<std::byte> gate_in(1 + 8192, std::byte{'Q'});
    gate_in[0] = std::byte{2};
    write_seed(d, "gate_8k", gate_in);
    // Volume compressed extent framing mutation.
    write_bytes(d, "vol_framing", {3, 0, 1, 0, 0, 0x20, 0, 0, 0, 0x10, 0, 0, 0});
  }

  // fuzz_crypto: empty, misaligned, 4 KiB fast path, AEAD + counter wraparound.
  {
    fs::path d = base / "fuzz_crypto";
    write_bytes(d, "aead_empty", {1, 0, 0, 0, 0});
    std::vector<std::byte> aead_big(512, std::byte{0x3C});
    aead_big[0] = std::byte{1};
    write_seed(d, "aead_mixed", aead_big);
    std::vector<std::byte> b3_4k(128, std::byte{0x5A});
    b3_4k[0] = std::byte{0};
    b3_4k[40] = std::byte{1};  // force_4k hint
    write_seed(d, "blake3_4k", b3_4k);
  }

  // fuzz_orbis_verity: empty, inline, exact 4 KiB, partial final block, encrypted, compressed.
  {
    fs::path d = base / "fuzz_orbis_verity";
    write_bytes(d, "empty_plain", {0, 0, 1, 0, 0, 0, 0, 0});
    write_bytes(d, "inline_plain", {0, 0, 1, 2, 0, 1, 1, 0x42});
    write_bytes(d, "exact_4k_lz4", {1, 0, 1, 6, 0, 1, 1, 0x11});
    write_bytes(d, "partial_enc", {0, 1, 1, 7, 1, 1, 1, 0xFF});
    write_bytes(d, "multi_ext_comp", {1, 0, 1, 9, 0, 0, 1, 0x7F});
  }

  // fuzz_orbis_stateful: basic CRUD, snapshots, fragmentation, fault injection.
  {
    fs::path d = base / "fuzz_orbis_stateful";
    write_bytes(d, "basic_seq", {0, 0, 0, 1, 0, 0, 1, 0, 5, 0, 19, 0, 23, 0, 32});
    write_bytes(d, "enc_dup_seq", {1, 1, 1, 0, 0, 0, 5, 0, 18, 0, 29, 0, 33});
    write_bytes(d, "frag_and_fault", {0, 1, 0, 0, 0, 30, 0, 24, 0, 27, 0, 32});
  }

  // fuzz_ipc_vfs: path canonicalizer, VfsService, TmpFs, Orbis Backend.
  {
    fs::path d = base / "fuzz_ipc_vfs";
    const char* p = "/a/../b/./c//d";
    std::vector<std::byte> path_seed(1 + std::strlen(p));
    path_seed[0] = std::byte{0};
    std::memcpy(path_seed.data() + 1, p, std::strlen(p));
    write_seed(d, "path_trav", path_seed);
    write_bytes(d, "vfs_mgr", {1, 0, 1, 1, 0, 0, 0});
    write_bytes(d, "tmpfs_ipc", {2, 10, 0, 1, 1, 2, 3, 4, 5, 9});
    write_bytes(d, "orbis_ipc", {3, 10, 0, 1, 1, 2, 3, 4, 5, 9});
  }

  // fuzz_ipc_orbis_admin: admin opcodes, pager denial checks, maintenance tick.
  {
    fs::path d = base / "fuzz_ipc_orbis_admin";
    write_bytes(d, "admin_plain", {0, 12, 0, 1, 1, 1, 2, 15, 3, 4, 1, 26});
    write_bytes(d, "admin_enc", {1, 12, 0, 1, 1, 21, 2, 0, 1, 4, 22, 15});
  }

  std::printf("Generated seed corpora under %s\n", base.string().c_str());
  return 0;
}
