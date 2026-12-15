#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The metadata of the data disk the Steam launcher makes, as a golden file.

`tools/rootfs/steam-x86_64/boot.py` creates the persistent data disk of the
image with sgdisk. The runtime makes the same disk (darwin/device/block/
image_data_disk.cpp), and its unit test compares the metadata it builds with a
golden file generated here from boot.py's own writer. A golden file is the
first 34 sectors of the disk (protective MBR, primary header, 128 entries), its
last sector (the backup header) and the marker 1 KiB into the partition. The
identifiers sgdisk makes at random are part of the file; the unit test builds
the metadata with them.

    steam_data_disk_golden.py --output tests/unit/block/data-disk-golden

rewrites the committed files; the tooling test that imports this module checks
they still describe what boot.py writes.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
BOOT = ROOT / "tools/rootfs/steam-x86_64/boot.py"
# The default (32), the smallest (4), the sizes around the protective MBR's
# cylinder/head/sector limit (7, 8) and the largest (2047, 2048).
SIZES_GIB = (4, 7, 8, 32, 2047, 2048)
SECTOR = 512
HEAD_SECTORS = 34
MARKER_OFFSET = 2048 * SECTOR + 1024


def golden_name(size_gib: int) -> str:
    return f"steam-{size_gib}gib.bin"


def load_boot():
    spec = importlib.util.spec_from_file_location("steam_x86_boot_golden", BOOT)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def generate(size_gib: int) -> bytes:
    """The golden file of a `size_gib` disk, made by boot.py's own writer."""
    boot = load_boot()
    with tempfile.TemporaryDirectory(prefix="steam-data-disk-") as directory:
        disk = Path(directory) / "data.img"
        boot.prepare_disk(disk, size_gib)
        assert disk.stat().st_size == size_gib << 30
        with disk.open("rb") as stream:
            head = stream.read(HEAD_SECTORS * SECTOR)
            stream.seek((size_gib << 30) - SECTOR)
            backup_header = stream.read(SECTOR)
            stream.seek(MARKER_OFFSET)
            marker = stream.read(len(boot.NEW_DISK))
        assert marker == boot.NEW_DISK
    return head + backup_header + marker


# The fields that differ between two disks of one size: both headers' CRCs and
# identifiers, the entries' CRC, and the partition's identifier.
MASKED = (
    (SECTOR + 16, 4),
    (SECTOR + 56, 16),
    (SECTOR + 88, 4),
    (2 * SECTOR + 16, 16),
    (HEAD_SECTORS * SECTOR + 16, 4),
    (HEAD_SECTORS * SECTOR + 56, 16),
    (HEAD_SECTORS * SECTOR + 88, 4),
)


def masked(golden: bytes) -> bytes:
    """The golden file with the fields that differ between disks zeroed."""
    result = bytearray(golden)
    for offset, length in MASKED:
        result[offset : offset + length] = bytes(length)
    return bytes(result)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--output", required=True, type=Path)
    arguments = parser.parse_args()
    if shutil.which("sgdisk") is None:
        print("steam_data_disk_golden: sgdisk is required", file=sys.stderr)
        return 1
    arguments.output.mkdir(parents=True, exist_ok=True)
    for size in SIZES_GIB:
        (arguments.output / golden_name(size)).write_bytes(generate(size))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
