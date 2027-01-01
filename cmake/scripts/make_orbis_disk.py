#!/usr/bin/env python3
"""Create a GPT-partitioned Orbis disk image populated with staged files."""

from __future__ import annotations

import argparse
import os
import pathlib
import posixpath
import shutil
import subprocess
import sys
import tempfile

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import make_orbis_image  # noqa: E402


def validate_rel_dest(dest: str) -> pathlib.PurePosixPath:
    if not dest or dest.startswith("/") or "\\" in dest or "\x00" in dest:
        raise ValueError(f"invalid relative disk destination: {dest!r}")
    norm = posixpath.normpath(dest)
    parts = norm.split("/")
    if norm in ("", ".") or any(p in ("", ".", "..") for p in parts):
        raise ValueError(f"unsafe relative disk destination: {dest!r}")
    return pathlib.PurePosixPath(*parts)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--size", required=True)
    parser.add_argument("--orbis", required=True, type=pathlib.Path)
    parser.add_argument("--label", default="orbis-data")
    parser.add_argument("--sector-size", type=int, default=512)
    parser.add_argument("entries", nargs="*", help="<src>=<relative-dest> pairs")
    args = parser.parse_args()

    size_bytes = make_orbis_image.parse_size(args.size)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    tmp_img = args.output.with_name(args.output.name + ".tmp")

    try:
        make_orbis_image.format_image(tmp_img, size_bytes, args.sector_size, args.label, quiet=True)
        with tempfile.TemporaryDirectory(prefix="orbis-stage-") as stage_raw:
            stage_dir = pathlib.Path(stage_raw)
            for spec in args.entries:
                if "=" not in spec:
                    raise ValueError(f"expected <src>=<dest>, got: {spec!r}")
                src_s, dest_s = spec.split("=", 1)
                src = pathlib.Path(src_s)
                rel = validate_rel_dest(dest_s)
                dst = stage_dir.joinpath(*rel.parts)
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)

            mkfs_cmd = [str(args.orbis), "mkfs", str(tmp_img), "--label", args.label]
            if args.entries:
                mkfs_cmd.extend(["--populate", str(stage_dir)])
            subprocess.run(mkfs_cmd, check=True)
            subprocess.run([str(args.orbis), "fsck", str(tmp_img)], check=True)

        os.replace(tmp_img, args.output)
    finally:
        if tmp_img.exists():
            tmp_img.unlink()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
