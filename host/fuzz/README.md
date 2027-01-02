# Host Fuzzing Suite (libFuzzer + ASan + UBSan)

Host build for fuzzing Orbis (`liborbis`), `common/crypto`, LZ4, `FsVerity`, `libvfs-server`, `user/vfs`, and `user/orbis`.
Sanitizer and libFuzzer flags are scoped strictly to `host/fuzz/` and never leak to non-fuzz host or bare-metal targets.

## Targets

- `fuzz_crypto`: `hchacha20`, `chacha20`, `ChaChaRng`, `poly1305`, `chacha20_poly1305`, `xchacha20_poly1305`, `Blake3` (including 4 KiB fast path), `Blake2b`, `SipHash24`, plus SIMD vs scalar differential checks.
- `fuzz_entropy`: RFC 8878 FSE (NCount header, 1x/2x codecs), Canonical Huffman (direct & FSE weight headers, 1x/4x lockstep decode, 0..255 alphabet), and histogram/uniform SIMD vs scalar differential checks.
- `fuzz_orbis_lz4`: LZ4 block decompression, round-trip checks, 4 KiB incompressibility gate boundary, and hostile `CompressedExtentHeader` framing inside `orbis::Volume`.
- `fuzz_orbis_zstd`: RFC 8878 Zstd frame decompression, round-trip checks (with/without XXH64 checksum), 4 KiB incompressibility gate boundary, central codec dispatch, and hostile `CompressedExtentHeader` / `codec_and_crypto` framing inside `orbis::Volume`.
- `fuzz_orbis_btree`: hostile `TreePtr` / `NodeHeader` / slot decoding (`DUP_META` included) and stateful `CowBTree` differential fuzzing against `std::map`.
- `fuzz_orbis_disk`: superblock validation, `DUP_META` mirror corruption, all metadata record types, locked zero-knowledge `fsck`, `scrub`, and `delete_snapshot` on corrupted images.
- `fuzz_orbis_verity`: `InodeFlags::FsVerity` sealing, immutability checks, and adversarial tampering across plain, LZ4, and encrypted volumes.
- `fuzz_orbis_stateful`: `FuzzedDataProvider` operation sequences covering CRUD, slabs, extent compaction, >256 free-extent fragmentation, snapshots, transactions, GC/shrink/grow, and I/O fault injection (`TxGuard` rollback).
- `fuzz_ipc_vfs`: `rt::vfs` path canonicalizer, `VfsService`/`DevTmpFs`, and `FsServer` over both `TmpFs` and `orbis_srv::Backend` (all `FsOp`/`VfsOp` opcodes, malformed frames, cross-client IDs, IoRing corruption, preemption, `ReleaseOwner`).
- `fuzz_ipc_orbis_admin`: `OrbisDispatcher` general, isolated pager (strict denial checks), admin (all 49 `AdminOp` opcodes + invalid opcodes), doorbell, maintenance ticks, and memory pressure.

## Configure and Build

Standalone (`build-fuzz/`):

```bash
cmake -S host/fuzz -B build-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++
ninja -C build-fuzz
```

Via `host/` (binaries in `build-host/fuzz/`):

```bash
cmake -S host -B build-host -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DHOST_FUZZ=ON
ninja -C build-host
```

Via the root build (binaries in `build/host/fuzz/`):

```bash
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/ToolchainClang.cmake -DHOST_FUZZ=ON
ninja -C build
```

Optional cached flags:

- `-DHOST_ARCH_LEVEL=x86-64-v2` (default; exercises SSSE3 crypto paths)
- `-DHOST_OPT_LEVEL=O2` (or `O1`)
- `-DHOST_STDLIB=auto` (auto-detects `libstdc++.modules.json` from GCC 15+ or `libc++.modules.json` from `libc++-dev`)

## Seed and Run

```bash
./build-fuzz/seed_gen host/fuzz/corpus
MAX_TIME=15 ./host/fuzz/run_all.sh
```

If built via `host/` or root with `-DHOST_FUZZ=ON`, pass `BUILD_DIR=build-host/fuzz` or `BUILD_DIR=build/host/fuzz` to `host/fuzz/run_all.sh`.

Run a single target:

```bash
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
./build-fuzz/fuzz_orbis_disk host/fuzz/corpus/fuzz_orbis_disk -dict=host/fuzz/dict/orbis_disk.dict -max_len=16384 -max_total_time=30
```

Reproduce a crash artifact:

```bash
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
./build-fuzz/<target> path/to/crash-file
```
