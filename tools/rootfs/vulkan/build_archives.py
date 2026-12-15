# SPDX-License-Identifier: GPL-2.0-or-later
"""Read the pinned build-only support archive for the guest Mesa runtime."""

from __future__ import annotations

import csv
from pathlib import Path
import re
from urllib.parse import urlsplit


def wayland_protocols_pin(manifest: Path) -> tuple[str, str, str]:
    """The Wayland protocols release filename, public URL and SHA-256."""
    with manifest.open(encoding="utf-8") as stream:
        rows = csv.DictReader((line for line in stream if not line.startswith("#")), delimiter="\t")
        if rows.fieldnames != ["name", "url", "sha256"]:
            raise RuntimeError(f"unexpected archive manifest header: {manifest.name}")
        pins = [row for row in rows if (row["name"] or "").startswith("wayland-protocols-")]
    if len(pins) != 1 or None in pins[0] or None in pins[0].values():
        raise RuntimeError("the archive manifest must pin exactly one Wayland protocols release")
    name, url, digest = (pins[0][key] for key in ("name", "url", "sha256"))
    parsed = urlsplit(url)
    if (not re.fullmatch(r"wayland-protocols-[0-9]+(?:\.[0-9]+)+\.tar\.xz", name)
            or not re.fullmatch(r"[0-9a-f]{64}", digest)
            or parsed.scheme != "https" or not parsed.hostname
            or parsed.username is not None or parsed.password is not None
            or parsed.query or parsed.fragment or Path(parsed.path).name != name):
        raise RuntimeError("invalid Wayland protocols archive pin")
    return name, url, digest
