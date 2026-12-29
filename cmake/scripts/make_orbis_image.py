#!/usr/bin/env python3
"""Create or partition a raw disk image with a blank GPT Orbis partition."""

from __future__ import annotations

import argparse
import pathlib
import struct
import sys
import uuid
import zlib

ORBIS_GPT_TYPE_GUID = uuid.UUID("8B88EDE5-601E-5085-B29E-428CB6B5917F").bytes_le
GPT_SIGNATURE = b"EFI PART"
GPT_REVISION = 0x00010000
GPT_HEADER_SIZE = 92
GPT_ENTRY_SIZE = 128
GPT_ENTRY_COUNT = 128
ORBIS_BLOCK_SIZE = 4096
ORBIS_MIN_BLOCKS = 128
PARTITION_ALIGN_BYTES = 1024 * 1024  # 1 MiB


def parse_size(spec: str) -> int:
    s = spec.strip().upper()
    multipliers = {"K": 1024, "M": 1024**2, "G": 1024**3, "T": 1024**4}
    if s and s[-1] in multipliers:
        return int(s[:-1]) * multipliers[s[-1]]
    return int(s)


def align_up(value: int, alignment: int) -> int:
    return ((value + alignment - 1) // alignment) * alignment


def align_down(value: int, alignment: int) -> int:
    return (value // alignment) * alignment


def build_protective_mbr(total_sectors: int) -> bytes:
    mbr = bytearray(512)
    lba_count = min(total_sectors - 1, 0xFFFFFFFF)
    # Bootable=0x00, CHS start=00/02/00, type=0xEE (GPT protective), CHS end=FF/FF/FF
    entry = struct.pack("<B3sB3sII", 0x00, b"\x00\x02\x00", 0xEE, b"\xff\xff\xff", 1, lba_count)
    mbr[446:462] = entry
    mbr[510:512] = b"\x55\xaa"
    return bytes(mbr)


def build_gpt_entries(first_lba: int, last_lba: int, name: str) -> bytes:
    table = bytearray(GPT_ENTRY_COUNT * GPT_ENTRY_SIZE)
    encoded_name = name[:35].encode("utf-16-le").ljust(72, b"\x00")
    entry = struct.pack(
        "<16s16sQQQ72s",
        ORBIS_GPT_TYPE_GUID,
        uuid.uuid4().bytes_le,
        first_lba,
        last_lba,
        0,
        encoded_name,
    )
    table[0:GPT_ENTRY_SIZE] = entry
    return bytes(table)


def build_gpt_header(
    *,
    sector_size: int,
    my_lba: int,
    alternate_lba: int,
    first_usable_lba: int,
    last_usable_lba: int,
    disk_guid: bytes,
    entry_lba: int,
    entries_crc32: int,
) -> bytes:
    hdr_no_crc = struct.pack(
        "<8sIIIIQQQQ16sQIII",
        GPT_SIGNATURE,
        GPT_REVISION,
        GPT_HEADER_SIZE,
        0,
        0,
        my_lba,
        alternate_lba,
        first_usable_lba,
        last_usable_lba,
        disk_guid,
        entry_lba,
        GPT_ENTRY_COUNT,
        GPT_ENTRY_SIZE,
        entries_crc32,
    )
    hdr_crc = zlib.crc32(hdr_no_crc) & 0xFFFFFFFF
    hdr = hdr_no_crc[:16] + struct.pack("<I", hdr_crc) + hdr_no_crc[20:]
    return hdr.ljust(sector_size, b"\x00")


def format_image(path: pathlib.Path, size_bytes: int | None, sector_size: int, label: str,
                 quiet: bool = False) -> None:
    if sector_size < 512 or (sector_size & (sector_size - 1)) != 0 or sector_size > ORBIS_BLOCK_SIZE:
        raise ValueError(f"unsupported sector size: {sector_size}")

    if size_bytes is None:
        if not path.exists():
            raise ValueError("image does not exist; pass --size to create it")
        size_bytes = path.stat().st_size

    if size_bytes % sector_size != 0:
        size_bytes = align_up(size_bytes, sector_size)

    total_sectors = size_bytes // sector_size
    entry_array_bytes = GPT_ENTRY_COUNT * GPT_ENTRY_SIZE
    entry_sectors = align_up(entry_array_bytes, sector_size) // sector_size

    first_usable_lba = 2 + entry_sectors
    backup_entry_lba = total_sectors - 1 - entry_sectors
    last_usable_lba = backup_entry_lba - 1

    align_sectors = max(PARTITION_ALIGN_BYTES // sector_size, ORBIS_BLOCK_SIZE // sector_size)
    blk_sectors = ORBIS_BLOCK_SIZE // sector_size

    part_first_lba = align_up(first_usable_lba, align_sectors)
    part_end_excl = align_down(last_usable_lba + 1, blk_sectors)
    part_last_lba = part_end_excl - 1
    part_sectors = part_last_lba - part_first_lba + 1

    if part_first_lba > part_last_lba or (part_sectors // blk_sectors) < ORBIS_MIN_BLOCKS:
        raise ValueError(f"image too small ({size_bytes} bytes) for an Orbis GPT partition")

    disk_guid = uuid.uuid4().bytes_le
    entries = build_gpt_entries(part_first_lba, part_last_lba, label)
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    primary_hdr = build_gpt_header(
        sector_size=sector_size,
        my_lba=1,
        alternate_lba=total_sectors - 1,
        first_usable_lba=first_usable_lba,
        last_usable_lba=last_usable_lba,
        disk_guid=disk_guid,
        entry_lba=2,
        entries_crc32=entries_crc,
    )
    backup_hdr = build_gpt_header(
        sector_size=sector_size,
        my_lba=total_sectors - 1,
        alternate_lba=1,
        first_usable_lba=first_usable_lba,
        last_usable_lba=last_usable_lba,
        disk_guid=disk_guid,
        entry_lba=backup_entry_lba,
        entries_crc32=entries_crc,
    )

    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w+b") as f:
        f.truncate(size_bytes)

        # LBA 0: Protective MBR
        f.seek(0)
        f.write(build_protective_mbr(total_sectors).ljust(sector_size, b"\x00"))

        # LBA 1: Primary GPT header + LBA 2..: Partition entry array
        f.seek(sector_size)
        f.write(primary_hdr)
        f.seek(2 * sector_size)
        f.write(entries)

        # Ensure Orbis header/superblock slots (first 128 KiB of partition) are zeroed.
        f.seek(part_first_lba * sector_size)
        f.write(bytes(min(128 * 1024, part_sectors * sector_size)))

        # Backup partition entry array + backup GPT header at end of disk
        f.seek(backup_entry_lba * sector_size)
        f.write(entries)
        f.seek((total_sectors - 1) * sector_size)
        f.write(backup_hdr)

    if not quiet:
        print(
            f"Prepared Orbis GPT image: {path} ({size_bytes // (1024 * 1024)} MiB, "
            f"LBA {part_first_lba}..{part_last_lba}, {part_sectors // blk_sectors} x 4 KiB blocks)"
        )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Create or GPT-partition an Orbis test image.")
    parser.add_argument("image", type=pathlib.Path, help="Path to raw disk image (e.g. erebus_nvme.img)")
    parser.add_argument("--size", type=parse_size, default=None, help="Image size (e.g. 64M, 128M)")
    parser.add_argument("--sector-size", type=int, default=512, help="Logical sector size (512 or 4096)")
    parser.add_argument("--label", default="orbis-data", help="GPT partition name")
    args = parser.parse_args(argv)

    if args.size is None and not args.image.exists():
        args.size = 64 * 1024 * 1024

    format_image(args.image, args.size, args.sector_size, args.label)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
