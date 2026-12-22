#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Pins, package lists and parsers the Steam x86-64 image's input tools share.

`sources.json` is the lock: one Arch Linux Archive day (the SHA-256 of its `core`, `extra` and `multilib` lists and
of the keyring package), the Debian snapshot that supplies the four host packages running pacman, and the digest of the
guest graphics source list. `prepare-inputs.py` fetches what the lock names, `resolve-pins.py` proposes a new lock,
and the tests read both through this module.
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

ARCHIVE = "https://archive.archlinux.org/repos"
DEBIAN_SNAPSHOT = "https://snapshot.debian.org/archive/debian"
ARCH_REPOSITORIES = ("core", "extra", "multilib")
ARCH_DAY = re.compile(r"^[0-9]{4}/[0-9]{2}/[0-9]{2}$")
TIMESTAMP = re.compile(r"^[0-9]{8}T[0-9]{6}Z$")
SHA256 = re.compile(r"^[0-9a-f]{64}$")
FINGERPRINT = re.compile(r"^[0-9A-F]{40}$")
# The package lists whose names make the image's root; `builder` adds only the packages the builder root
# needs on top of them, and `first` names what is installed in a transaction before the rest.
IMAGE_LISTS = ("base", "desktop", "fonts", "lib32")
# What pacman does not unpack into the shipped root (prepare-base.sh gives it as NoExtract), and so what the audit
# does not expect of the pinned packages. Headers, manuals and documentation of the libraries are build-time matter:
# the builder root has them. No 32-bit program of the image needs the 32-bit tools beside the 64-bit ones, the
# 32-bit static libraries or the 32-bit gcc runtimes of languages and sanitizers that no compiler in the image
# produces. pacman matches these as fnmatch does without FNM_PATHNAME: `*` crosses `/`.
NOT_UNPACKED = (
    "usr/include/*", "usr/share/man/*", "usr/share/info/*", "usr/share/gtk-doc/*", "usr/bin/*-32", "usr/lib32/*.a",
    "usr/lib32/libgo.so*", "usr/lib32/libgphobos.so*", "usr/lib32/libgdruntime.so*", "usr/lib32/libgfortran.so*",
    "usr/lib32/libquadmath.so*", "usr/lib32/libobjc.so*", "usr/lib32/lib*san.so*",
)
PACKAGE_NAME = re.compile(r"[a-z0-9@_+][a-z0-9@._+-]*")
# The Debian packages that run pacman on the build host. The host has no pacman and nothing is installed
# on it: they are unpacked into the build's own work directory. makepkg only supplies libmakepkg, which
# pacman-key sources.
HOST_PACKAGES = ("pacman-package-manager", "libalpm15", "libgpgme11t64", "makepkg")
KEYRING_PACKAGE = "archlinux-keyring"
GAMESCOPE_SERIES = "3.16."
LOCK_SCHEMA = 7
LOCK_KEYS = (
    "schema", "arch_snapshot", "arch_repositories", "arch_keyring", "debian_snapshot", "host_packages",
    "guest_graphics_sources_sha256",
)
KEYRING_KEYS = ("package", "version", "sha256", "size", "master_keys")
HOST_PACKAGE_KEYS = ("name", "version", "filename", "sha256", "size")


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


def runtime_sections(runtime: dict) -> tuple[tuple[str, str], ...]:
    """The sections of a runtime's record: the i386 one, beside the x86-64 one, builds no Vulkan loader."""
    i386 = runtime.get("architecture", {}).get("debian") == "i386"
    return tuple(row for row in RUNTIME_SECTIONS if not (i386 and row[0] == "vulkan_loader"))


def graphics_identity_errors(runtime: dict, built: list[dict] | None = None, *,
                             rows: dict[str, dict[str, str]] | None = None, vulkan: Path = VULKAN) -> list[str]:
    """What differs between the installed runtime (and the sources that were built) and the tracked pins.

    `runtime` is one of the image's runtime records; `built` the verified source clones the inputs receipt lists.
    """
    rows = rows if rows is not None else graphics_rows(vulkan / "sources.tsv")
    errors = []
    for section, component in runtime_sections(runtime):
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
            if PACKAGE_NAME.fullmatch(line) is None:
                raise ValueError(f"unsafe package name in {name}.txt: {line!r}")
            names.append(line)
    if len(set(names)) != len(names):
        raise ValueError(f"packages/{name}.txt repeats a package")
    return names


def image_packages(directory: Path | None = None) -> list[str]:
    """The names of the image's root: the lists in `IMAGE_LISTS`, each package in one of them only."""
    names: list[str] = []
    for name in IMAGE_LISTS:
        names += package_list(name) if directory is None else package_list(name, directory)
    if len(set(names)) != len(names):
        raise ValueError(f"a package is in two of the lists {', '.join(IMAGE_LISTS)}")
    return names


def require_gamescope_series(packages) -> None:
    """Refuse a package set whose Gamescope is outside the series the image supports.

    The 3.17 series exports a timeline semaphore as a file descriptor, which the guest Vulkan driver
    (Venus) does not support, and the compositor crashes within a minute of every session.
    """
    for name, version in packages:
        if name == "gamescope" and not version.startswith(GAMESCOPE_SERIES):
            raise ValueError(
                f"gamescope {version} is outside the {GAMESCOPE_SERIES}x series the image supports: "
                "pin an Arch Linux Archive day that carries one"
            )


def timestamp_datetime(value: str) -> datetime.datetime:
    if TIMESTAMP.fullmatch(value) is None:
        raise ValueError(f"not a snapshot timestamp: {value!r}")
    return datetime.datetime.strptime(value, "%Y%m%dT%H%M%SZ").replace(tzinfo=datetime.timezone.utc)


def arch_day(value: str) -> datetime.date:
    """The calendar day of an Arch Linux Archive snapshot (`YYYY/MM/DD`)."""
    if ARCH_DAY.fullmatch(value) is None:
        raise ValueError(f"not an Arch Linux Archive day: {value!r}")
    return datetime.datetime.strptime(value, "%Y/%m/%d").date()


def arch_verify_time(lock: dict) -> int:
    """The epoch second every package signature is judged at: the last second of the pinned day (UTC).

    A key that has expired since the day was pinned still signed what the day held.
    """
    day = arch_day(lock["arch_snapshot"])
    end = datetime.datetime.combine(day + datetime.timedelta(days=1), datetime.time(0), datetime.timezone.utc)
    return int(end.timestamp()) - 1


def arch_repository_url(lock: dict, repository: str) -> str:
    """The directory of one repository of the pinned day."""
    if repository not in ARCH_REPOSITORIES:
        raise ValueError(f"not a pinned repository: {repository!r}")
    arch_day(lock["arch_snapshot"])
    return f"{ARCHIVE}/{lock['arch_snapshot']}/{repository}/os/x86_64"


def host_package_url(lock: dict, entry: dict) -> str:
    timestamp_datetime(lock["debian_snapshot"])
    return f"{DEBIAN_SNAPSHOT}/{lock['debian_snapshot']}/{entry['filename']}"


def parse_snapshot_listing(html: str) -> list[str]:
    """Every snapshot timestamp a snapshot.debian.org month listing links."""
    return sorted(set(re.findall(r'href="(?:[^"]*/)?([0-9]{8}T[0-9]{6}Z)/?"', html)))


def newest_before(timestamps: list[str], now: datetime.datetime, minimum_age: datetime.timedelta) -> str | None:
    """The newest timestamp at least `minimum_age` older than `now`, or None."""
    eligible = [stamp for stamp in timestamps if timestamp_datetime(stamp) <= now - minimum_age]
    return max(eligible) if eligible else None
