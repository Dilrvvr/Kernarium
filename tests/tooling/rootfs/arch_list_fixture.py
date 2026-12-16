# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthetic Arch repository lists for the Steam x86-64 image tests."""

from __future__ import annotations

import base64
import gzip
import io
import tarfile
from pathlib import Path


def signature(name: str) -> str:
    return base64.b64encode(f"signature of {name}".encode()).decode()


def desc(
    name: str,
    version: str = "1-1",
    *,
    depends: tuple[str, ...] = (),
    provides: tuple[str, ...] = (),
    conflicts: tuple[str, ...] = (),
    licences: tuple[str, ...] = ("MIT",),
    arch: str = "x86_64",
    csize: int = 1000,
    isize: int = 3000,
    sha256: str | None = None,
    pgpsig: str | None = None,
) -> tuple[str, str]:
    """A list row: (directory name, desc text). The SHA-256 is derived from the name unless one is given;
    so is the signature (base64) unless `pgpsig` is."""
    fields = [
        ("FILENAME", [f"{name}-{version}-{arch}.pkg.tar.zst"]),
        ("NAME", [name]),
        ("BASE", [name]),
        ("VERSION", [version]),
        ("CSIZE", [str(csize)]),
        ("ISIZE", [str(isize)]),
        ("SHA256SUM", [sha256 or ("%02x" % (sum(name.encode()) % 256)) * 32]),
        ("PGPSIG", [pgpsig or signature(name)]),
        ("ARCH", [arch]),
        ("LICENSE", list(licences)),
        ("DEPENDS", list(depends)),
        ("PROVIDES", list(provides)),
        ("CONFLICTS", list(conflicts)),
    ]
    text = "".join(f"%{key}%\n" + "\n".join(values) + "\n\n" for key, values in fields if values)
    return f"{name}-{version}", text


def write_list(
    path: Path, rows: list[tuple[str, str]], *, extra: list[tuple[str, bytes]] = ()
) -> Path:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w") as archive:
        for directory, text in rows:
            entry = tarfile.TarInfo(directory)
            entry.type = tarfile.DIRTYPE
            entry.mode = 0o755
            archive.addfile(entry)
            data = text.encode()
            entry = tarfile.TarInfo(f"{directory}/desc")
            entry.size = len(data)
            entry.mode = 0o644
            archive.addfile(entry, io.BytesIO(data))
        for member, data in extra:
            entry = tarfile.TarInfo(member)
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))
    path.write_bytes(gzip.compress(buffer.getvalue()))
    return path
