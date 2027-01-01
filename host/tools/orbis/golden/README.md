# Orbis Golden Format Images

Frozen v1 disk images used by `host/tools/orbis/test_cli.sh` to lock on-disk compatibility across format changes.

- `v1_compat_basic.img.gz`: clean v1 volume (1 MiB) containing `/hello.txt`, `/sub/deep/file.txt`, relative symlink `/sub/link_to_hello`, an xattr, an ACL, and snapshot `s1`.
- `v1_ro_compat_unknown.img.gz`: identical layout with unknown `ro_compat_flags` bit `1 << 63` set and valid recomputed BLAKE3 `sb_checksum` across all 3 superblock slots. Must mount read-only, pass `fsck` and `cat`, and reject mutations.
- `v1_incompat_unknown.img.gz`: identical layout with unknown `incompat_flags` bit `1 << 63` set and valid recomputed `sb_checksum`. Must reject mount with `IncompatibleFeature` (exit code `2`).
- `v1_pre_rmap_root.img.gz`: identical layout with `rmap_root` zeroed and valid recomputed `sb_checksum`. Must mount with in-memory RMAP rebuild (`rmap_loaded_from_disk: false`) and pass `fsck` and `cat`.
