# SPDX-License-Identifier: GPL-2.0-or-later
"""The VP9 and AV1 decode rows and their diagnostics entry evidence."""

from __future__ import annotations

import hashlib
import json
import pathlib
import re
from typing import NamedTuple

PROGRAM = "/data/local/tmp/libaotmedia.so"
SWCODEC = "/apex/com.android.media.swcodec/lib64/"


class MediaError(RuntimeError):
    pass


class Row(NamedTuple):
    name: str
    clip: str
    component: str
    library: str


ROWS = (
    Row("media_vp9", "vp9.ivf", "c2.android.vp9.decoder", SWCODEC + "libvpx.so"),
    Row(
        "media_av1",
        "av1.ivf",
        "c2.android.av1-dav1d.decoder",
        SWCODEC + "libcodec2_soft_av1dec_dav1d.so",
    ),
)


class Watch(NamedTuple):
    row: str
    library: int
    symbol: str
    start: int
    end: int


def load_watches(manifest: pathlib.Path, table: pathlib.Path) -> list[Watch]:
    """Use sized symbol ranges from the exact two codec ELFs under test."""
    paths = {row.library: row.name for row in ROWS}
    libraries = {
        entry["path"]: (index, entry["elf_sha256"])
        for index, entry in enumerate(json.loads(manifest.read_text())["libraries"])
        if entry["path"] in paths
    }
    watches = []
    for line in table.read_text().splitlines():
        if not line or line.startswith("#"):
            continue
        filename, digest, symbol, low, high = line.split()
        path = SWCODEC + filename
        library = libraries.get(path)
        if library is not None and digest == library[1]:
            watches.append(Watch(paths[path], library[0], symbol, int(low, 16), int(high, 16)))
    for row in ROWS:
        if not any(watch.row == row.name for watch in watches):
            raise MediaError(f"no counterpart ranges for {row.library} in this release")
    return watches


def command(row: Row) -> str:
    mode = "AOT_MEDIA_AV1=1 " if row.name == "media_av1" else ""
    return (
        f"cd /data/local/tmp && {mode}AOT_MEDIA_CLIP={row.clip} "
        f"LD_PRELOAD={PROGRAM} /system/bin/toybox true"
    )


def verify_output(row: Row, clip: pathlib.Path, output: str, hwcap: int) -> str:
    with clip.open("rb") as stream:
        header = stream.read(32)
    frames = int.from_bytes(header[24:28], "little")
    lines = output.splitlines()
    if not (
        1 <= frames <= 120
        and len(lines) == frames + 3
        and lines[:2] == [f"component {row.component}", f"hwcap2_i8mm={hwcap}"]
        and lines[-1] == f"frames in={frames} out={frames}"
        and all(
            re.fullmatch(rf"frame {index} [0-9a-f]{{16}}", line)
            for index, line in enumerate(lines[2:-1])
        )
    ):
        raise MediaError(f"{row.name}: invalid decode output:\n{output}")
    return hashlib.sha256(output.encode()).hexdigest()


def verify_entry(
    row: Row, watches: list[Watch], before: dict[str, int], after: dict[str, int]
) -> str:
    # libvpx's setup_rtcd_internal uses one arm_cpu_caps I8MM bit for all six
    # selects. dav1d's motion-compensation init uses one masked CPU flag to
    # guard every I8MM store. A call into one counterpart exercises that
    # library's runtime choice.
    for index, watch in enumerate(watches):
        if watch.row != row.name:
            continue
        key = f"entry_watch.{index}"
        count = after.get(f"{key}.enters", 0) - before.get(f"{key}.enters", 0)
        offset = after.get(f"{key}.offset", 0)
        if count > 0 and watch.start <= offset < watch.end:
            return f"{watch.symbol}+0x{offset - watch.start:x} ({count} entries)"
    raise MediaError(f"{row.name}: no DotProd counterpart entered during decode")
