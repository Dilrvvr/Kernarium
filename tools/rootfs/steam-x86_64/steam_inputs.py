#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Pins, package lists and parsers the Steam x86-64 image's input tools share.

`sources.json` is the lock: the Debian snapshot and the digest of the guest graphics source list. `prepare-inputs.py` fetches what the lock names, `resolve-pins.py`
proposes a new lock, and the tests read both through this module.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import datetime
import hashlib
import json
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2] if len(HERE.parents) > 2 else HERE
LOCK = HERE / "sources.json"
PACKAGES = HERE / "packages"
VULKAN = REPOSITORY / "tools/rootfs/vulkan"
GRAPHICS_SOURCES = VULKAN / "sources.tsv"
# The sections of the installed runtime's record (guest-runtime.json), which is the receipt the build supplied,
# and the source row each one is built from: all four components the runtime is built from.
RUNTIME_SECTIONS = (("mesa", "mesa"), ("protocol", "venus-protocol"), ("vulkan_headers", "vulkan-headers"),
                    ("vulkan_loader", "vulkan-loader"))
GRAPHICS_COMPONENTS = ("venus-protocol", "mesa", "vulkan-headers", "vulkan-loader")

SNAPSHOT = "https://snapshot.debian.org/archive"
DEBIAN_SUITES = ("trixie", "trixie-updates", "trixie-backports")
SECURITY_SUITES = ("trixie-security",)
COMPONENTS = "main contrib non-free non-free-firmware"
TIMESTAMP = re.compile(r"^[0-9]{8}T[0-9]{6}Z$")
SHA256 = re.compile(r"^[0-9a-f]{64}$")
LOCK_SCHEMA = 5
LOCK_KEYS = (
    "schema", "debian_suite", "debian_architecture", "debian_snapshot",
    "debian_security_snapshot", "debian_inrelease_sha256", "guest_graphics_sources_sha256",

)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def graphics_rows(path: Path = GRAPHICS_SOURCES) -> dict[str, dict[str, str]]:
    """The rows of the graphics source list, by component."""
    header, *rows = [line.split("\t") for line in path.read_text(encoding="utf-8").splitlines()
                     if line and not line.startswith("#")]
    return {row[0]: dict(zip(header, row, strict=True)) for row in rows}


def series_tree(series: str, vulkan: Path = VULKAN) -> str:
    """The tree a component's patch series records for its source once replayed."""
    for line in (vulkan / series).read_text(encoding="utf-8").splitlines():
        if line.startswith("tree\t"):
            return line.split("\t", 1)[1]
    raise RuntimeError(f"the series {series} records no tree")


def graphics_identity_errors(runtime: dict, built: list[dict] | None = None, *,
                             rows: dict[str, dict[str, str]] | None = None, vulkan: Path = VULKAN) -> list[str]:
    """What differs between the installed runtime (and the sources that were built) and the tracked pins.

    `runtime` is the image's guest-runtime.json; `built` the verified source clones the inputs receipt lists.
    """
    rows = rows if rows is not None else graphics_rows(vulkan / "sources.tsv")
    errors = []
    for section, component in RUNTIME_SECTIONS:
        row, record = rows[component], runtime.get(section)
        if not isinstance(record, dict):
            errors.append(f"the runtime records no {section}")
            continue
        for key in ("repository", "release_ref", "release_object", "base_commit", "base_tree"):
            if record.get(key) != row[key]:
                errors.append(f"{section} {key} is not the tracked pin")
        expected = series_tree(row["series"], vulkan) if row["series"] != "-" else row["base_tree"]
        if record.get("patched_tree", record.get("base_tree")) != expected:
            errors.append(f"{section} is not the tree its series records")
    if built is not None:
        found = {entry.get("component"): entry for entry in built}
        for component in GRAPHICS_COMPONENTS:
            entry, row = found.get(component), rows[component]
            if entry is None or (entry.get("release_object"), entry.get("commit"), entry.get("tree")) != (
                    row["release_object"], row["base_commit"], row["base_tree"]):
                errors.append(f"the built {component} source is not the tracked pin")
    return errors


def read_lock(path: Path = LOCK) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def package_list(name: str, directory: Path = PACKAGES) -> list[str]:
    """The names in packages/NAME.txt, one per line, comments and blanks dropped."""
    names = []
    for line in (directory / f"{name}.txt").read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            if not re.fullmatch(r"[a-z0-9][a-z0-9+.-]*", line):
                raise ValueError(f"unsafe package name in {name}.txt: {line!r}")
            names.append(line)
    if len(set(names)) != len(names):
        raise ValueError(f"packages/{name}.txt repeats a package")
    return names


def timestamp_datetime(value: str) -> datetime.datetime:
    if TIMESTAMP.fullmatch(value) is None:
        raise ValueError(f"not a snapshot timestamp: {value!r}")
    return datetime.datetime.strptime(value, "%Y%m%dT%H%M%SZ").replace(tzinfo=datetime.timezone.utc)


def snapshot_suites(lock: dict) -> list[tuple[str, str]]:
    return [
        (f"{SNAPSHOT}/{archive}/{lock[timestamp]}", suite)
        for archive, timestamp, suites in (
            ("debian", "debian_snapshot", DEBIAN_SUITES),
            ("debian-security", "debian_security_snapshot", SECURITY_SUITES),
        )
        for suite in suites
    ]


def snapshot_source_lines(lock: dict, *, signed_by: str | None = None) -> list[str]:
    """The apt source lines of the lock's snapshot, one per suite.

    A snapshot's Release files expire, so each line opts out of the validity
    check; the archive key still signs them.
    """
    options = ["check-valid-until=no"]
    if signed_by:
        options.append(f"signed-by={signed_by}")
    prefix = f"deb [{' '.join(options)}]"
    return [f"{prefix} {uri}/ {suite} {COMPONENTS}" for uri, suite in snapshot_suites(lock)]


def parse_snapshot_listing(html: str) -> list[str]:
    """Every snapshot timestamp a snapshot.debian.org month listing links."""
    return sorted(set(re.findall(r'href="(?:[^"]*/)?([0-9]{8}T[0-9]{6}Z)/?"', html)))


def newest_before(timestamps: list[str], now: datetime.datetime, minimum_age: datetime.timedelta) -> str | None:
    """The newest timestamp at least `minimum_age` older than `now`, or None."""
    eligible = [stamp for stamp in timestamps if timestamp_datetime(stamp) <= now - minimum_age]
    return max(eligible) if eligible else None
