#!/usr/bin/env bash
set -euo pipefail

ORBIS="${1:?usage: test_cli.sh <orbis-bin> <golden-dir> <make-orbis-image.py>}"
GOLDEN_DIR="${2:?missing golden dir}"
MAKE_GPT="${3:?missing make_orbis_image.py}"
ORBIS_DIR="$(dirname "${ORBIS}")"

TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT

PASS=0
fail() {
  echo "FAIL: $*" >&2
  exit 1
}

expect_rc() {
  local want="$1"
  shift
  set +e
  "$@" >"${TMP}/out" 2>"${TMP}/err"
  local got=$?
  set -e
  if [[ "${got}" -ne "${want}" ]]; then
    echo "STDOUT:" >&2
    cat "${TMP}/out" >&2
    echo "STDERR:" >&2
    cat "${TMP}/err" >&2
    fail "expected rc=${want}, got rc=${got} for: $*"
  fi
  PASS=$((PASS + 1))
}

expect_json() {
  expect_rc 0 "$@"
  python3 -m json.tool "${TMP}/out" >/dev/null || fail "invalid JSON from: $*"
}

echo "=== 1. mkfs --populate, aliases, fsck, extract, tree ops ==="
mkdir -p "${TMP}/src/sub/deep"
printf 'hello orbis world\n' > "${TMP}/src/hello.txt"
python3 -c 'import pathlib; pathlib.Path("'"${TMP}"'/src/big.bin").write_bytes(bytes((i * 37) & 0xFF for i in range(70000)))'
printf 'nested data\n' > "${TMP}/src/sub/deep/file.txt"
ln -s "../hello.txt" "${TMP}/src/sub/link_to_hello"

expect_json "${ORBIS_DIR}/mkfs.orbis" "${TMP}/basic.img" --size 8M --label test-basic --compress lz4 --dup-meta --populate "${TMP}/src" --json
expect_json "${ORBIS_DIR}/fsck.orbis" "${TMP}/basic.img" --json
expect_rc 0 "${ORBIS}" extract "${TMP}/basic.img" "${TMP}/ext"
diff -r --no-dereference "${TMP}/src" "${TMP}/ext" || fail "extract diff mismatch"
[[ "$(readlink "${TMP}/ext/sub/link_to_hello")" == "../hello.txt" ]] || fail "symlink target mismatch"
PASS=$((PASS + 1))

expect_json "${ORBIS}" info "${TMP}/basic.img" --json
expect_json "${ORBIS}" ls -l -r "${TMP}/basic.img" --json
expect_json "${ORBIS}" stat "${TMP}/basic.img:/hello.txt" --json
expect_rc 0 "${ORBIS}" readlink "${TMP}/basic.img:/sub/link_to_hello"
grep -q '^\.\./hello\.txt$' "${TMP}/out" || fail "readlink output mismatch"
expect_rc 0 "${ORBIS}" cat "${TMP}/basic.img:/hello.txt"
grep -q '^hello orbis world$' "${TMP}/out" || fail "cat output mismatch"

expect_rc 0 "${ORBIS}" mkdir -p "${TMP}/basic.img:/a/b/c"
expect_rc 0 "${ORBIS}" cp --reflink "${TMP}/basic.img:/big.bin" /a/b/c/big_clone.bin
expect_rc 0 "${ORBIS}" mv "${TMP}/basic.img:/a/b/c/big_clone.bin" /a/b/c/moved.bin
expect_rc 0 "${ORBIS}" ln "${TMP}/basic.img" /a/b/c/moved.bin /a/b/c/hard.bin
expect_rc 0 "${ORBIS}" ln -s "${TMP}/basic.img" /hello.txt /abs_link
expect_rc 0 "${ORBIS}" import "${TMP}/src/hello.txt" "${TMP}/basic.img:/imported.txt"
expect_rc 0 "${ORBIS}" rm -r "${TMP}/basic.img:/a"
expect_rc 0 "${ORBIS}" fsck "${TMP}/basic.img"

echo "=== 2. Extract path sanitization ==="
expect_rc 1 "${ORBIS}" extract "${TMP}/basic.img" "${TMP}/ext_unsafe"
expect_rc 0 "${ORBIS}" rm "${TMP}/basic.img:/abs_link"

echo "=== 3. Usage / unknown flag exit code 1 ==="
expect_rc 1 "${ORBIS}" info "${TMP}/basic.img" --no-such-flag
expect_rc 1 "${ORBIS}" no-such-cmd

echo "=== 4. Encryption, wrong key (rc=3), rotate-kek ==="
python3 -c 'print("01" * 32)' > "${TMP}/key1.hex"
python3 -c 'print("02" * 32)' > "${TMP}/key2.hex"
python3 -c 'print("ff" * 32)' > "${TMP}/bad.hex"

expect_json "${ORBIS}" mkfs "${TMP}/enc.img" --size 8M --label test-enc --encrypt --key-file "${TMP}/key1.hex" --populate "${TMP}/src" --json
expect_json "${ORBIS}" info "${TMP}/enc.img" --json
expect_json "${ORBIS}" fsck "${TMP}/enc.img" --json
expect_json "${ORBIS}" scrub "${TMP}/enc.img" --json
expect_rc 3 "${ORBIS}" cat "${TMP}/enc.img:/hello.txt" --key-file "${TMP}/bad.hex"
expect_rc 0 "${ORBIS}" cat "${TMP}/enc.img:/hello.txt" --key-file "${TMP}/key1.hex"
grep -q '^hello orbis world$' "${TMP}/out" || fail "encrypted cat mismatch"
expect_json "${ORBIS}" rotate-kek "${TMP}/enc.img" --old-key-file "${TMP}/key1.hex" --new-key-file "${TMP}/key2.hex" --json
expect_rc 3 "${ORBIS}" cat "${TMP}/enc.img:/hello.txt" --key-file "${TMP}/key1.hex"
expect_rc 0 "${ORBIS}" cat "${TMP}/enc.img:/hello.txt" --key-file "${TMP}/key2.hex"
expect_json "${ORBIS}" scrub "${TMP}/enc.img" --key-file "${TMP}/key2.hex" --json
grep -q '"checksum_errors":0' "${TMP}/out" || fail "encrypted scrub had errors"

echo "=== 4b. AES-256-GCM-SIV encryption, wrong key (rc=3), rotate-kek, tamper ==="
expect_rc 1 "${ORBIS}" mkfs "${TMP}/bad_cipher.img" --size 8M --encrypt --cipher none --key-file "${TMP}/key1.hex"
expect_json "${ORBIS}" mkfs "${TMP}/siv.img" --size 8M --label test-siv --cipher aes-256-gcm-siv --key-file "${TMP}/key1.hex" --populate "${TMP}/src" --json
grep -q '"enc_algo":"aes-256-gcm-siv"' "${TMP}/out" || fail "mkfs did not report aes-256-gcm-siv"
expect_json "${ORBIS}" info "${TMP}/siv.img" --json
grep -q '"enc_algo":"aes-256-gcm-siv"' "${TMP}/out" || fail "info did not report aes-256-gcm-siv"
expect_json "${ORBIS}" fsck "${TMP}/siv.img" --json
expect_json "${ORBIS}" scrub "${TMP}/siv.img" --json
expect_rc 3 "${ORBIS}" cat "${TMP}/siv.img:/hello.txt" --key-file "${TMP}/bad.hex"
expect_rc 0 "${ORBIS}" cat "${TMP}/siv.img:/hello.txt" --key-file "${TMP}/key1.hex"
grep -q '^hello orbis world$' "${TMP}/out" || fail "aes-gcm-siv cat mismatch"
expect_rc 0 "${ORBIS}" extract "${TMP}/siv.img" "${TMP}/siv_ext" --key-file "${TMP}/key1.hex"
diff -r --no-dereference "${TMP}/src" "${TMP}/siv_ext" || fail "aes-gcm-siv extract diff mismatch"
expect_json "${ORBIS}" rotate-kek "${TMP}/siv.img" --old-key-file "${TMP}/key1.hex" --new-key-file "${TMP}/key2.hex" --json
expect_rc 3 "${ORBIS}" cat "${TMP}/siv.img:/hello.txt" --key-file "${TMP}/key1.hex"
expect_rc 0 "${ORBIS}" cat "${TMP}/siv.img:/hello.txt" --key-file "${TMP}/key2.hex"
expect_json "${ORBIS}" scrub "${TMP}/siv.img" --key-file "${TMP}/key2.hex" --json
grep -q '"checksum_errors":0' "${TMP}/out" || fail "aes-gcm-siv scrub had errors"
expect_json "${ORBIS}" mkfs "${TMP}/siv_alias.img" --size 8M --cipher aes-gcm-siv --key-file "${TMP}/key1.hex" --json
grep -q '"enc_algo":"aes-256-gcm-siv"' "${TMP}/out" || fail "aes-gcm-siv alias failed"

# Flip one byte in encrypted big.bin ciphertext (largest non-metadata data block run).
expect_rc 0 "${ORBIS}" cat "${TMP}/siv.img:/big.bin" --key-file "${TMP}/key2.hex"
python3 -c '
import struct
p = "'"${TMP}"'/siv.img"
data = bytearray(open(p, "rb").read())
best_off = -1
best_run = 0
cur_off = -1
cur_run = 0
for off in range(20 * 4096, len(data) - 16 * 4096, 4096):
    blk = data[off:off + 4096]
    magic = struct.unpack_from("<I", blk, 0)[0]
    if any(blk) and magic != 0x4E42524F:  # skip ORBN metadata nodes
        if cur_run == 0:
            cur_off = off
        cur_run += 1
        if cur_run > best_run:
            best_run = cur_run
            best_off = cur_off
    else:
        cur_run = 0
assert best_off >= 0, "no encrypted data block found"
data[best_off + 2048] ^= 0x55
open(p, "wb").write(data)
'
expect_rc 2 "${ORBIS}" scrub "${TMP}/siv.img" --key-file "${TMP}/key2.hex" --json
expect_rc 3 "${ORBIS}" cat "${TMP}/siv.img:/big.bin" --key-file "${TMP}/key2.hex"

echo "=== 5. Snapshots ==="
expect_json "${ORBIS}" snap create "${TMP}/basic.img" s1 --json
expect_json "${ORBIS}" snap list "${TMP}/basic.img" --json
expect_json "${ORBIS}" snap stat "${TMP}/basic.img" s1 --json
printf 'modified content\n' > "${TMP}/mod.txt"
expect_rc 0 "${ORBIS}" import "${TMP}/mod.txt" "${TMP}/basic.img:/hello.txt"
expect_rc 0 "${ORBIS}" snap extract "${TMP}/basic.img" s1 / "${TMP}/snap_ext"
diff -q "${TMP}/src/hello.txt" "${TMP}/snap_ext/hello.txt" || fail "snapshot extract did not preserve original content"
expect_json "${ORBIS}" snap delete "${TMP}/basic.img" s1 --json
expect_rc 0 "${ORBIS}" fsck "${TMP}/basic.img"

echo "=== 6. Metadata: policy, quota (rc=4), verity, xattr, acl ==="
expect_rc 0 "${ORBIS}" policy set "${TMP}/basic.img" /sub --profile bulk --compress lz4 --stream cold --dedup on
expect_json "${ORBIS}" policy get "${TMP}/basic.img" /sub --json
grep -q '"dedup_opt_in":true' "${TMP}/out" || fail "policy dedup_opt_in missing"

expect_rc 0 "${ORBIS}" xattr set "${TMP}/basic.img" /hello.txt user.tag value123
expect_json "${ORBIS}" xattr ls "${TMP}/basic.img" /hello.txt --json
expect_json "${ORBIS}" xattr get "${TMP}/basic.img" /hello.txt user.tag --json
grep -q 'value123' "${TMP}/out" || fail "xattr value mismatch"
expect_rc 0 "${ORBIS}" xattr rm "${TMP}/basic.img" /hello.txt user.tag

expect_rc 0 "${ORBIS}" acl set "${TMP}/basic.img" /hello.txt owner:allow:rwx everyone:allow:r user:1000:deny:w
expect_json "${ORBIS}" acl get "${TMP}/basic.img" /hello.txt --json
expect_rc 0 "${ORBIS}" acl rm "${TMP}/basic.img" /hello.txt

expect_json "${ORBIS}" verity seal "${TMP}/basic.img" /imported.txt --json
expect_json "${ORBIS}" verity verify "${TMP}/basic.img" /imported.txt --json
expect_json "${ORBIS}" verity measure "${TMP}/basic.img" /imported.txt --json

expect_json "${ORBIS}" quota set "${TMP}/basic.img" 0 --hard 4096 --inodes 1000 --recompute --json
expect_json "${ORBIS}" quota get "${TMP}/basic.img" 0 --json
python3 -c 'import pathlib; pathlib.Path("'"${TMP}"'/over_quota.bin").write_bytes(b"Q" * 32768)'
expect_rc 4 "${ORBIS}" import "${TMP}/over_quota.bin" "${TMP}/basic.img:/over_quota.bin"
expect_rc 0 "${ORBIS}" quota set "${TMP}/basic.img" 0 --clear

echo "=== 7. Multi-device pool, Mirror2/EcRs scrub self-heal, dev lifecycle, gc/dedup/tiers ==="
expect_json "${ORBIS}" mkfs "${TMP}/p0.img" --size 8M --label pool --json
expect_json "${ORBIS}" dev add "${TMP}/p0.img" "${TMP}/p1.img" --size 8M --tier hdd --json
expect_json "${ORBIS}" dev add "${TMP}/p0.img" "${TMP}/p2.img" --dev "${TMP}/p1.img" --size 8M --tier hdd --json
expect_json "${ORBIS}" dev list "${TMP}/p0.img" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json

expect_rc 0 "${ORBIS}" mkdir "${TMP}/p0.img:/m2" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img"
expect_rc 0 "${ORBIS}" policy set "${TMP}/p0.img" /m2 --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --redundancy mirror2
expect_rc 0 "${ORBIS}" mkdir "${TMP}/p0.img:/ec" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img"
expect_rc 0 "${ORBIS}" policy set "${TMP}/p0.img" /ec --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --redundancy ec-rs

python3 -c 'import pathlib; pathlib.Path("'"${TMP}"'/m2.bin").write_bytes(b"M" * 8192); pathlib.Path("'"${TMP}"'/ec.bin").write_bytes(b"E" * 16384)'
expect_rc 0 "${ORBIS}" import "${TMP}/m2.bin" "${TMP}/p0.img:/m2/data.bin" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img"
expect_rc 0 "${ORBIS}" import "${TMP}/ec.bin" "${TMP}/p0.img:/ec/data.bin" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img"

# Flip one byte inside the first Mirror2 and EcRs extent copies on p1/p2 (data sits above 64 KiB).
python3 -c '
for name, marker in [("p1.img", b"M" * 64), ("p2.img", b"M" * 64), ("p0.img", b"M" * 64)]:
    p = "'"${TMP}"'/" + name
    data = bytearray(open(p, "rb").read())
    idx = data.find(marker)
    if idx >= 0:
        data[idx + 7] ^= 0xFF
        open(p, "wb").write(data)
        print("corrupted m2 in", name, "at", idx)
        break
for name, marker in [("p1.img", b"E" * 64), ("p2.img", b"E" * 64), ("p0.img", b"E" * 64)]:
    p = "'"${TMP}"'/" + name
    data = bytearray(open(p, "rb").read())
    idx = data.find(marker)
    if idx >= 0:
        data[idx + 9] ^= 0xFF
        open(p, "wb").write(data)
        print("corrupted ec in", name, "at", idx)
        break
'
expect_json "${ORBIS}" scrub "${TMP}/p0.img" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json
python3 -c '
import json, sys
s = json.load(open("'"${TMP}"'/out"))
assert s["checksum_errors"] == 0, s
assert s["data_self_heals"] >= 2, s
' || fail "expected Mirror2 + EcRs self-heal"
expect_rc 0 "${ORBIS}" cat "${TMP}/p0.img:/m2/data.bin" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img"
cmp -s "${TMP}/m2.bin" "${TMP}/out" || fail "m2 data corrupted after self-heal"
expect_rc 0 "${ORBIS}" cat "${TMP}/p0.img:/ec/data.bin" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img"
cmp -s "${TMP}/ec.bin" "${TMP}/out" || fail "ec data corrupted after self-heal"

expect_json "${ORBIS}" gc "${TMP}/p0.img" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --min-free 0 --json
expect_json "${ORBIS}" dedup "${TMP}/p0.img" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json
expect_json "${ORBIS}" migrate-tiers "${TMP}/p0.img" --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json
expect_json "${ORBIS}" dev state "${TMP}/p0.img" 2 draining --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json
expect_json "${ORBIS}" dev evacuate "${TMP}/p0.img" 2 --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json
expect_json "${ORBIS}" dev remove "${TMP}/p0.img" 2 --dev "${TMP}/p1.img" --dev "${TMP}/p2.img" --json
expect_json "${ORBIS}" fsck "${TMP}/p0.img" --dev "${TMP}/p1.img" --json

echo "=== 8. Single-copy corruption -> exit code 2 ==="
expect_json "${ORBIS}" mkfs "${TMP}/bad.img" --size 8M --json
expect_rc 0 "${ORBIS}" import "${TMP}/src/big.bin" "${TMP}/bad.img:/big.bin"
python3 -c '
p = "'"${TMP}"'/bad.img"
data = bytearray(open(p, "rb").read())
needle = bytes((i * 37) & 0xFF for i in range(64))
idx = data.find(needle)
assert idx >= 0, "needle not found"
data[idx + 5] ^= 0xFF
open(p, "wb").write(data)
'
expect_rc 2 "${ORBIS}" scrub "${TMP}/bad.img" --json

echo "=== 9. Grow and shrink ==="
expect_json "${ORBIS}" mkfs "${TMP}/rsz.img" --size 8M --json
expect_json "${ORBIS}" grow "${TMP}/rsz.img" --size 16M --json
expect_json "${ORBIS}" fsck "${TMP}/rsz.img" --json
expect_json "${ORBIS}" shrink "${TMP}/rsz.img" --size 8M --truncate --json
expect_json "${ORBIS}" fsck "${TMP}/rsz.img" --json

echo "=== 10. Direct GPT partition access (auto-detect + explicit --offset/--size) ==="
python3 "${MAKE_GPT}" "${TMP}/gpt.img" --size 16M >/dev/null
expect_json "${ORBIS}" mkfs "${TMP}/gpt.img" --label gpt-test --populate "${TMP}/src" --json
expect_json "${ORBIS}" fsck "${TMP}/gpt.img" --json
expect_rc 0 "${ORBIS}" cat "${TMP}/gpt.img:/hello.txt"
grep -q '^hello orbis world$' "${TMP}/out" || fail "GPT auto-detect cat mismatch"
GPT_OFF_SZ="$(python3 -c '
import struct
with open("'"${TMP}"'/gpt.img", "rb") as f:
    f.seek(2 * 512)
    e = f.read(128)
_, _, first, last = struct.unpack_from("<16s16sQQ", e, 0)
print(first * 512, (last - first + 1) * 512)
')"
read -r GPT_OFF GPT_SZ <<<"${GPT_OFF_SZ}"
expect_json "${ORBIS}" info "${TMP}/gpt.img" --offset "${GPT_OFF}" --size "${GPT_SZ}" --json

echo "=== 11. Frozen golden CI images ==="
if [[ -d "${GOLDEN_DIR}" ]]; then
  for gz in "${GOLDEN_DIR}"/*.img.gz; do
    [[ -f "${gz}" ]] || continue
    base="$(basename "${gz}" .img.gz)"
    img="${TMP}/${base}.img"
    gzip -dc "${gz}" > "${img}"
    case "${base}" in
      v1_compat_basic)
        expect_json "${ORBIS}" info "${img}" --json
        expect_json "${ORBIS}" fsck "${img}" --json
        expect_rc 0 "${ORBIS}" cat "${img}:/hello.txt"
        grep -q '^hello orbis world$' "${TMP}/out" || fail "golden ${base} cat mismatch"
        expect_json "${ORBIS}" snap list "${img}" --json
        ;;
      v1_ro_compat_unknown)
        expect_json "${ORBIS}" info "${img}" --json
        grep -q '"read_only":true' "${TMP}/out" || fail "golden ${base} did not mount RO"
        expect_json "${ORBIS}" fsck "${img}" --json
        expect_rc 0 "${ORBIS}" cat "${img}:/hello.txt"
        expect_rc 1 "${ORBIS}" mkdir "${img}:/should_fail"
        ;;
      v1_incompat_unknown)
        expect_rc 2 "${ORBIS}" info "${img}"
        expect_rc 2 "${ORBIS}" fsck "${img}"
        ;;
      v1_pre_rmap_root)
        expect_json "${ORBIS}" info "${img}" --json
        grep -q '"rmap_loaded_from_disk":false' "${TMP}/out" || fail "golden ${base} did not fall back to in-memory RMAP"
        expect_json "${ORBIS}" fsck "${img}" --json
        expect_rc 0 "${ORBIS}" cat "${img}:/hello.txt"
        ;;
    esac
  done
fi

echo "ALL ORBIS CLI TESTS PASSED (${PASS} checks)"
