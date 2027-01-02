#!/usr/bin/env bash
set -euo pipefail

BUILD_DIR="${BUILD_DIR:-build-fuzz}"
if [[ ! -x "${BUILD_DIR}/seed_gen" && -x "${BUILD_DIR}/fuzz/seed_gen" ]]; then
  BUILD_DIR="${BUILD_DIR}/fuzz"
fi
CORPUS_DIR="${CORPUS_DIR:-host/fuzz/corpus}"
MAX_TIME="${MAX_TIME:-10}"
CRASH_DIR="${CRASH_DIR:-${BUILD_DIR}/crashes}"

mkdir -p "${CRASH_DIR}"

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:symbolize=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

TARGETS=(
  "fuzz_crypto:4096:"
  "fuzz_entropy:4096:"
  "fuzz_orbis_lz4:16384:host/fuzz/dict/orbis_disk.dict"
  "fuzz_orbis_zstd:16384:host/fuzz/dict/orbis_disk.dict"
  "fuzz_orbis_btree:8192:host/fuzz/dict/orbis_disk.dict"
  "fuzz_orbis_disk:16384:host/fuzz/dict/orbis_disk.dict"
  "fuzz_orbis_verity:8192:host/fuzz/dict/orbis_disk.dict"
  "fuzz_orbis_stateful:8192:host/fuzz/dict/orbis_disk.dict"
  "fuzz_ipc_vfs:4096:host/fuzz/dict/vfs_ipc.dict"
  "fuzz_ipc_orbis_admin:4096:host/fuzz/dict/vfs_ipc.dict"
)

if [[ -x "${BUILD_DIR}/seed_gen" ]]; then
  "${BUILD_DIR}/seed_gen" "${CORPUS_DIR}"
fi

for entry in "${TARGETS[@]}"; do
  IFS=: read -r target max_len dict <<< "${entry}"
  cdir="${CORPUS_DIR}/${target}"
  mkdir -p "${cdir}"
  args=(
    "${cdir}"
    "-max_total_time=${MAX_TIME}"
    "-len_control=1"
    "-max_len=${max_len}"
    "-timeout=10"
    "-artifact_prefix=${CRASH_DIR}/${target}_"
    "-print_final_stats=1"
  )
  if [[ -n "${dict}" && -f "${dict}" ]]; then
    args+=("-dict=${dict}")
  fi
  echo "=== Running ${target} (${MAX_TIME}s, max_len=${max_len}) ==="
  "${BUILD_DIR}/${target}" "${args[@]}"
done
