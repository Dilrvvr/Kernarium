#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Deckarium image producer: lock, audit, storage stage, launcher and provenance.

Nothing here builds an image: each case works on a synthetic tree, a synthetic
repository or a recorded command list.
"""

from __future__ import annotations

import base64
import calendar
import contextlib
import errno
import fcntl
import hashlib
import importlib.util
import io
import json
import os
import re
import select
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import time
import types
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from threading import Event, local
from unittest import mock
from xml.etree import ElementTree

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
PRODUCER = "tools/rootfs/steam-x86_64"
OVERLAY = ROOT / PRODUCER / "overlay"
SESSION = "usr/local/bin/steam-gaming-session"
SESSION_UNIT = "etc/systemd/system/steam-gaming.service"
LAUNCHER = "usr/local/libexec/kernarium-steam.py"
STORAGE = "usr/local/libexec/kernarium-storage.py"
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / PRODUCER))
sys.path.insert(0, str(OVERLAY / "usr/local/libexec"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.append(str(ROOT / "tests/tooling/kernarium"))
import arch_repo  # noqa: E402
import automation_shards  # noqa: E402
import kernarium_markers  # noqa: E402
import kernarium_system  # noqa: E402
import patch_series  # noqa: E402
import steam_inputs as lockfile  # noqa: E402
from arch_archive_fixture import FakeArchive, sha  # noqa: E402
from arch_list_fixture import desc, write_list  # noqa: E402


def load_tool(name: str, relative: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / relative)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


image = load_tool("steam_x86_image", f"{PRODUCER}/verify-image.py")
inputs = load_tool("steam_x86_inputs_tool", f"{PRODUCER}/prepare-inputs.py")
boot = load_tool("steam_x86_boot", f"{PRODUCER}/boot.py")
record = load_tool("steam_x86_provenance", f"{PRODUCER}/provenance.py")
licences = load_tool("steam_x86_licences", f"{PRODUCER}/licences.py")
omitted = load_tool("steam_x86_omitted", f"{PRODUCER}/omitted.py")
storage = load_tool("steam_x86_storage", f"{PRODUCER}/overlay/{STORAGE}")
session_launcher = load_tool("steam_x86_session_launcher", f"{PRODUCER}/overlay/{LAUNCHER}")
real_big_picture_visible = session_launcher.big_picture_visible
real_popen = subprocess.Popen
installer = load_tool("uml_vulkan_installer", "tools/rootfs/vulkan/install-runtime.py")
AMD64, I386, AARCH64, BPF = 62, 3, 183, 247
# Gamescope's WSI layer as its package names it, and the manifest its package installs.
WSI_LAYER = "VK_LAYER_FROG_gamescope_wsi_x86_64"
WSI_MANIFEST = "usr/share/vulkan/implicit_layer.d/VkLayer_FROG_gamescope_wsi.x86_64.json"


def layer_manifest(name: str) -> str:
    return json.dumps({"file_format_version": "1.0.0", "layer": {"name": name, "type": "GLOBAL"}})


def write_elf(path: Path, machine: int) -> None:
    data = bytearray(64)
    data[:6] = b"\x7fELF\x02\x01"
    data[18:20] = machine.to_bytes(2, "little")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def write_elf32(path: Path, *needed: str, runpath: str | None = None) -> None:
    """An i386 ELF whose dynamic section names `needed` and, if given, `runpath`."""
    strings, offsets = b"\0", []
    for name in (*needed, *((runpath,) if runpath else ())):
        offsets.append(len(strings))
        strings += name.encode() + b"\0"
    entries = [(1, offset) for offset in offsets[: len(needed)]]
    if runpath:
        entries.append((29, offsets[-1]))
    base, program_at = 0x10000, 52
    dynamic_at = program_at + 2 * 32
    dynamic_size = 8 * (len(entries) + 2)
    strtab_at = dynamic_at + dynamic_size
    total = strtab_at + len(strings)
    header = bytearray(52)
    header[:6] = b"\x7fELF\x01\x01"
    header[16:20] = struct.pack("<HH", 3, I386)
    struct.pack_into("<I", header, 28, program_at)
    struct.pack_into("<HH", header, 42, 32, 2)
    load = struct.pack("<8I", 1, 0, base, base, total, total, 5, 0x1000)
    dynamic = struct.pack(
        "<8I", 2, dynamic_at, base + dynamic_at, base + dynamic_at, dynamic_size, dynamic_size, 6, 4
    )
    entries += [(5, base + strtab_at), (0, 0)]
    body = b"".join(struct.pack("<iI", tag, value) for tag, value in entries)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(header) + load + dynamic + body + strings)


def write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


# Flathub's real key is not in this tree, so the fixtures carry a key of their own and the audit is told its digest;
# the real pin is kept for the tests that hold it.
REAL_FLATHUB_KEY_SHA256 = image.FLATHUB_KEY_SHA256
FIXTURE_KEY = bytes(range(256)) * 3
image.FLATHUB_KEY_SHA256 = hashlib.sha256(FIXTURE_KEY).hexdigest()


def flatpakrepo(
    *, url: str = "https://dl.flathub.org/repo/", key: bytes | None = FIXTURE_KEY
) -> str:
    text = f"[Flatpak Repo]\nTitle=Flathub\nUrl={url}\nHomepage=https://flathub.org/\n"
    if key is not None:
        text += f"GPGKey={base64.b64encode(key).decode()}\n"
    return text


def sfnt(
    characters: str,
    *,
    faces: int = 1,
    platform: tuple[int, int] = (3, 1),
    glyph: int = 1,
    form: int | None = None,
) -> bytes:
    """A font file that has only a character map: one glyph for each character, in `faces` faces of a
    collection (a single font when `faces` is 1) that each hold the characters with the index of their face.

    `form` 4 maps the Basic Multilingual Plane, 12 all of it; by default the first the text allows.
    `glyph` 0 maps every character to the missing glyph.
    """
    wide = form == 12 or (form is None and any(ord(c) > 0xFFFF for c in characters))
    chunks = [characters[index::faces] for index in range(faces)] if faces > 1 else [characters]
    header = 12 + 4 * faces if faces > 1 else 0
    blocks = []
    position = 0
    for chunk in chunks:
        codes = sorted({ord(c) for c in chunk})
        if wide:
            groups = b"".join(
                struct.pack(">III", code, code, glyph + number if glyph else 0)
                for number, code in enumerate(codes)
            )
            subtable = struct.pack(">HHIII", 12, 0, 16 + len(groups), 0, len(codes)) + groups
        else:
            segments = [
                (code, code, (glyph + number - code) & 0xFFFF if glyph else (-code) & 0xFFFF)
                for number, code in enumerate(codes)
            ]
            segments.append((0xFFFF, 0xFFFF, 1))
            width = 2 * len(segments)
            body = (
                b"".join(struct.pack(">H", end) for _, end, _ in segments)
                + b"\0\0"
                + b"".join(struct.pack(">H", start) for start, _, _ in segments)
                + b"".join(struct.pack(">H", delta) for _, _, delta in segments)
                + b"\0\0" * len(segments)
            )
            subtable = struct.pack(">HHHHHHH", 4, 14 + len(body), 0, width, 0, 0, 0) + body
        cmap = struct.pack(">HH", 0, 1) + struct.pack(">HHI", *platform, 12) + subtable
        base = header + position
        font = (
            struct.pack(">IHHHH", 0x00010000, 1, 0, 0, 0)
            + b"cmap"
            + struct.pack(">III", 0, base + 28, len(cmap))
            + cmap
        )
        blocks.append((base, font))
        position += len(font)
    if faces > 1:
        offsets = b"".join(struct.pack(">I", base) for base, _ in blocks)
        return (
            b"ttcf"
            + struct.pack(">HHI", 1, 0, faces)
            + offsets
            + b"".join(font for _, font in blocks)
        )
    return blocks[0][1]


def storage_owner(path: Path) -> tuple[int, int]:
    """The owner the stage must carry over to a copy of `path`."""
    info = path.stat()
    return info.st_uid, info.st_gid


# The setuid and setgid files Arch's packages ship (shadow, util-linux, sudo, polkit, krb5, dbus, linux-pam,
# util-linux's wall and write) with their modes: the contract the audit holds an image to.
ARCH_PRIVILEGED = {
    "usr/bin/chage": 0o4755,
    "usr/bin/chfn": 0o4755,
    "usr/bin/chsh": 0o4755,
    "usr/bin/fusermount": 0o4755,
    "usr/bin/fusermount3": 0o4755,
    "usr/bin/gpasswd": 0o4755,
    "usr/bin/ksu": 0o4755,
    "usr/bin/mount": 0o4755,
    "usr/bin/mount.cifs": 0o6755,
    "usr/bin/newgrp": 0o4755,
    "usr/bin/passwd": 0o4755,
    "usr/bin/pkexec": 0o4755,
    "usr/bin/su": 0o4755,
    "usr/bin/sudo": 0o4755,
    "usr/bin/umount": 0o4755,
    "usr/bin/unix_chkpwd": 0o6755,
    "usr/bin/wall": 0o2755,
    "usr/bin/write": 0o2755,
    "usr/lib/dbus-daemon-launch-helper": 0o4110,
    "usr/lib/utempter/utempter": 0o2755,
}
# What Debian's packages made setuid or setgid, which no Arch package does at these places.
DEBIAN_PRIVILEGED = {
    "usr/bin/expiry": 0o2755,
    "usr/sbin/unix_chkpwd": 0o2755,
    "usr/lib/dbus-1.0/dbus-daemon-launch-helper": 0o4754,
    "usr/lib/polkit-1/polkit-agent-helper-1": 0o4755,
}

NOT_ROOT = unittest.skipIf(os.geteuid() == 0, "root may execute any file that has an execute bit")


def installer_binary(extra: bytes = b"") -> bytes:
    """A stand-in for Valve's native client: a 64-bit x86-64 ELF header and `extra`."""
    data = bytearray(64)
    data[:6] = b"\x7fELF\x02\x01"
    data[18:20] = AMD64.to_bytes(2, "little")
    return bytes(data) + extra


def write_package(
    root: Path,
    name: str,
    version: str,
    files: list[str],
    *,
    licences: tuple[str, ...] = (),
    architecture: str = "x86_64",
) -> Path:
    """One entry of the root's pacman database, as pacman writes it: `desc`, and `files` with real paths."""
    directory = root / "var/lib/pacman/local" / f"{name}-{version}"
    text = f"%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%ARCH%\n{architecture}\n"
    if licences:
        text += "\n%LICENSE%\n" + "".join(f"{licence}\n" for licence in licences)
    write(directory / "desc", text)
    listed: list[str] = []
    for relative in files:
        parents = Path(relative.rstrip("/")).parent.parts
        for depth in range(1, len(parents) + 1):
            parent = "/".join(parents[:depth]) + "/"
            if parent not in listed:
                listed.append(parent)
        if relative not in listed:
            listed.append(relative)
    write(directory / "files", "%FILES%\n" + "".join(f"{relative}\n" for relative in listed))
    write(root / "var/lib/pacman/local/ALPM_DB_VERSION", "9\n")
    return directory


def pinned_files(root: Path) -> dict[str, tuple[str, str]]:
    """What the pinned packages of a fixture tree carry: each file and link its package database names, as the
    tree now holds it. A test of the comparison takes this before it changes the tree."""
    try:
        packages = licences.installed_database(root)
    except ValueError:
        return {}  # The audit refuses the database itself.
    files = {}
    resolve = image.resolver(root)
    for package in packages:
        for listed in package.files:
            relative = resolve(listed)
            if relative is None:
                continue
            path = root / relative
            if path.is_symlink():
                files[relative] = ("link", os.readlink(path))
            elif path.is_file():
                files[relative] = ("file", hashlib.sha256(path.read_bytes()).hexdigest())
    return files


def add_listed(root: Path, *relatives: str) -> None:
    """Make the fixture package own more paths (its `files` ends with its %FILES% section)."""
    with (root / "var/lib/pacman/local/fixture-1-1/files").open("a") as listing:
        listing.write("".join(f"{relative}\n" for relative in relatives))


def built_files() -> dict[str, tuple[str, str]]:
    """The files `build.sh` writes with `write_root_file` from a here-document: path to (mode, text)."""
    build = (ROOT / PRODUCER / "build.sh").read_text()
    pattern = r"""write_root_file "\$root/([^"]+)" (\d{4}) <<'?(\w+)'?\n(.*?)\n\3\n"""
    return {path: (mode, body + "\n") for path, mode, _, body in re.findall(pattern, build, re.S)}


def built_links() -> dict[str, str]:
    """The links `build.sh` makes under /etc for the settings the first-start pages change: path to target."""
    build = (ROOT / PRODUCER / "build.sh").read_text()
    return {
        path: target
        for target, path in re.findall(
            r'ln -sfn (\S+) "\$root/(etc/(?:localtime|locale\.conf))"', build
        )
    }


# What the build writes is what the fixture holds, so that the audit is tried on the files it audits.
BUILT = built_files()
WIRED_PROFILE = BUILT["etc/NetworkManager/system-connections/wired.nmconnection"][1]
NETWORK_SETTINGS = BUILT["etc/NetworkManager/conf.d/20-deckarium.conf"][1]
SLEEP_SETTINGS = BUILT["etc/systemd/sleep.conf.d/10-deckarium.conf"][1]
LOGIND_SETTINGS = BUILT["etc/systemd/logind.conf.d/10-deckarium.conf"][1]


def tree_entry(path: Path) -> tuple | None:
    """What a tree holds at `path`: the kind, the permission bits, and the bytes or the link target."""
    if not os.path.lexists(path):
        return None
    status = path.lstat()
    if stat.S_ISLNK(status.st_mode):
        return ("link", os.readlink(path))
    if stat.S_ISDIR(status.st_mode):
        return ("dir", stat.S_IMODE(status.st_mode))
    if stat.S_ISREG(status.st_mode):
        return ("file", stat.S_IMODE(status.st_mode), path.read_bytes())
    return ("other", status.st_mode)


def tree_snapshot(root: Path) -> dict[str, tuple]:
    """Every entry under `root`, by relative path."""

    def refuse(error: OSError) -> None:
        raise error

    return {
        path.relative_to(root).as_posix(): tree_entry(path)
        for directory, names, files in os.walk(root, onerror=refuse)
        for path in (Path(directory, name) for name in (*names, *files))
    }


def restore_tree(root: Path, snapshot: dict[str, tuple]) -> None:
    """Put the tree under `root` back to `snapshot`, entry by entry, and check that it is.

    Whatever a test added, removed, replaced or changed in the tree is undone, and what is still not
    as it was fails the test that ran last, so that no test sees what another left behind.
    """
    current = tree_snapshot(root)
    for relative in sorted(current, key=len, reverse=True):
        if relative in snapshot and snapshot[relative][0] == current[relative][0]:
            continue
        path = root / relative
        if current[relative][0] == "dir":
            path.rmdir()
        else:
            path.unlink()
    for relative in sorted(snapshot, key=len):
        wanted = snapshot[relative]
        path = root / relative
        if tree_entry(path) == wanted:
            continue
        if wanted[0] == "dir":
            path.mkdir(exist_ok=True)
            path.chmod(wanted[1])
        elif wanted[0] == "link":
            if path.is_symlink():
                path.unlink()
            path.symlink_to(wanted[1])
        else:
            path.write_bytes(wanted[2])
            path.chmod(wanted[1])
    after = tree_snapshot(root)
    if after != snapshot:
        differing = sorted(
            relative
            for relative in snapshot.keys() | after.keys()
            if snapshot.get(relative) != after.get(relative)
        )
        raise AssertionError(f"the shared tree was not restored: {differing[:5]}")


def runtime_record(architecture: str) -> dict:
    """The record of a runtime built from the pinned sources, without its files: the i386 one builds no loader."""
    rows = lockfile.graphics_rows()
    record: dict = {"architecture": {"debian": architecture}}
    for section, component in lockfile.runtime_sections(record):
        row = rows[component]
        record[section] = {
            key: row[key]
            for key in ("repository", "release_ref", "release_object", "base_commit", "base_tree")
        }
        record[section]["patched_tree"] = (
            lockfile.series_tree(row["series"]) if row["series"] != "-" else row["base_tree"]
        )
        record[section]["release"] = row["release_ref"]
    for section, *_, identifier in licences.graphics_components(record):
        record[section]["licence"] = licences.notice_record(b"fixture notice", identifier)
    return record


# What the image's own i386 Mesa installs of the names the image must carry below /usr/lib32; the lib32-
# packages bring the rest.
I386_MESA = ("libgallium-26.so", "libGLX_mesa.so.0", "libEGL_mesa.so.0", "libvulkan_virtio.so")


def build_lib32(root: Path) -> None:
    """The 32-bit libraries and their loader: the lib32- packages, and the i386 Mesa with its record."""
    packaged, installed = ["usr/lib/ld-linux.so.2"], []
    for pattern in image.required_lib32():
        name = pattern.replace("*", "26")
        relative = f"usr/lib32/{name}"
        needed = () if name in ("ld-linux.so.2", "libc.so.6") else ("libc.so.6",)
        if name == "libGLX_mesa.so.0":
            needed += ("libgallium-26.so",)
        write_elf32(root / relative, *needed)
        if name in I386_MESA:
            digest = hashlib.sha256((root / relative).read_bytes()).hexdigest()
            installed.append({"path": f"/{relative}", "sha256": digest})
        else:
            packaged.append(relative)
    (root / "usr/lib/ld-linux.so.2").symlink_to("../lib32/ld-linux.so.2")
    write(root / "etc/ld.so.conf.d/lib32-glibc.conf", "/usr/lib32\n")
    packaged.append("etc/ld.so.conf.d/lib32-glibc.conf")
    listed = "".join(f"/usr/lib32/{name}\0" for name in image.required_lib32() if "*" not in name)
    write(root / "etc/ld.so.cache", "glibc-ld.so.cache1.1\0" + listed)
    write_package(root, "lib32-fixture", "1-1", packaged)
    write(
        root / "usr/share/uml-vulkan/guest-runtime-i386.json",
        json.dumps({**runtime_record("i386"), "installed_files": installed, "symlinks": {}}),
    )


def build_image(root: Path) -> None:
    """A system tree that satisfies every check, from the real overlay files."""
    for relative in (*image.REQUIRED_ELF, *image.REQUIRED_LIBRARIES):
        write_elf(root / relative, AMD64)
    for relative in image.REQUIRED_ELF:
        (root / relative).chmod(0o755)
    for relative in image.DESKTOP_REQUIRED:
        write_elf(root / relative, AMD64)
        (root / relative).chmod(0o755)
    for _, relative, text in image.FONTS_REQUIRED:
        (root / relative).parent.mkdir(parents=True, exist_ok=True)
        (root / relative).write_bytes(sfnt(text, faces=2 if relative.endswith(".ttc") else 1))
    write(root / image.FLATHUB_REMOTE, flatpakrepo())
    relay_notice = root / "usr/share/doc/kernarium-gamepad/copyright"
    relay_notice.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / "LICENSES/Apache-2.0.txt", relay_notice)
    image_notice = root / "usr/share/doc/deckarium-image/copyright"
    image_notice.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / "LICENSE", image_notice)
    write(root / "usr/share/vulkan/icd.d/virtio_icd.json", "{}\n")
    write(root / WSI_MANIFEST, layer_manifest(WSI_LAYER))
    for path in OVERLAY.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        destination = root / path.relative_to(OVERLAY)
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(path.read_bytes())
        destination.chmod(0o755 if path.stat().st_mode & 0o111 else 0o644)
    # The packages' own files, as pacman's database lists them: the real paths of the merged /usr.
    packaged = [
        relative
        for relative in (
            *image.REQUIRED_ELF,
            *image.REQUIRED_LIBRARIES,
            *image.DESKTOP_REQUIRED,
            *(font for _, font, _ in image.FONTS_REQUIRED),
            image.FLATHUB_REMOTE,
        )
        if relative not in image.BUILD_OUTPUTS
    ]
    write_package(root, "fixture", "1-1", [*packaged, "usr/bin/pkexec", "usr/bin/sh"])
    write(
        root / "etc/os-release",
        'NAME="Arch Linux"\nPRETTY_NAME="Arch Linux"\nID=arch\nBUILD_ID=rolling\n',
    )
    write(
        root / "etc/group",
        "root:x:0:\ntty:x:5:\nshadow:x:42:\nutmp:x:43:\ndbus:x:81:\ndeck:x:1000:\nuhid:x:996:\n"
        "kernarium-battery:x:994:\n",
    )
    write(
        root / "etc/passwd",
        "kernarium-gamepad:x:995:996::/nonexistent:/usr/bin/nologin\n"
        "kernarium-battery:x:994:994::/nonexistent:/usr/bin/nologin\n"
        f"{image.LOGIN_USER}:x:{image.HOME_UID}:{image.HOME_GID}::/{image.HOME_PATHS[0]}:/bin/bash\n",
    )
    (root / image.HOME_PATHS[0]).mkdir(parents=True)
    # What Arch's filesystem package makes of the merged /usr.
    for link, target in (
        ("bin", "usr/bin"),
        ("sbin", "usr/bin"),
        ("lib", "usr/lib"),
        ("lib64", "usr/lib"),
    ):
        (root / link).symlink_to(target)
    write_elf(root / "usr/bin/sh", AMD64)
    write_elf(root / "usr/bin/pkexec", AMD64)
    for unit in (ROOT / PRODUCER / "enabled-units.txt").read_text().splitlines():
        if unit.endswith(".path"):
            link = root / "etc/systemd/system/paths.target.wants" / unit
            link.parent.mkdir(parents=True, exist_ok=True)
            link.symlink_to(f"/etc/systemd/system/{unit}")
        elif unit.strip() and not unit.startswith("#"):
            unit = unit.strip()
            wants = "sockets.target.wants" if unit.endswith(".socket") else "graphical.target.wants"
            # A unit of the overlay is in /etc; a package's is in /usr/lib: as `systemctl enable` links them.
            where = "etc" if (root / "etc/systemd/system" / unit).is_file() else "usr/lib"
            if where == "usr/lib":
                write(root / "usr/lib/systemd/system" / unit, "[Unit]\n")
            link = root / "etc/systemd/system" / wants / unit
            link.parent.mkdir(parents=True, exist_ok=True)
            link.symlink_to(f"/{where}/systemd/system/{unit}")
    policy = json.loads((ROOT / PRODUCER / "metadata/disk-policy.json").read_text())
    write(root / "usr/share/uml-steam/data-layout", f"{policy['data_layout']}\n")
    for path, target in built_links().items():
        (root / path).symlink_to(target)
    write(
        root / "etc/locale.gen",
        "".join(f"{locale} UTF-8\n" for locale in sorted(kernarium_system.LOCALES)),
    )
    write(root / "etc/NetworkManager/system-connections/wired.nmconnection", WIRED_PROFILE)
    (root / "etc/NetworkManager/system-connections/wired.nmconnection").chmod(0o600)
    write(root / "etc/NetworkManager/conf.d/20-deckarium.conf", NETWORK_SETTINGS)
    write(root / "etc/systemd/sleep.conf.d/10-deckarium.conf", SLEEP_SETTINGS)
    write(root / "etc/systemd/logind.conf.d/10-deckarium.conf", LOGIND_SETTINGS)
    # The compiled locales of the archive glibc keeps, and the zone database of the tzdata package.
    archive = root / "usr/lib/locale/locale-archive"
    archive.parent.mkdir(parents=True, exist_ok=True)
    archive.write_bytes(
        b"\x95\xe0\x04\xde"
        + b"".join(
            locale.replace("UTF-8", "utf8").encode() + b"\0"
            for locale in sorted(kernarium_system.LOCALES)
        )
    )
    zones = ("Europe/Berlin", "America/New_York", "Pacific/Apia", "UTC")
    for zone in zones:
        write(root / "usr/share/zoneinfo" / zone, "TZif2\n")
    write(
        root / "usr/share/zoneinfo/tzdata.zi",
        "# version 2026b\n"
        + "".join(f"Z {zone} 1 - X\nL {zone} Alias/{n}\n" for n, zone in enumerate(zones)),
    )
    for name in image.USER_VAR:
        (root / "var" / name).mkdir(parents=True, exist_ok=True)
    skeleton = root / image.HOME_PATHS[1] / ".steam"
    skeleton.mkdir(parents=True, exist_ok=True)
    (skeleton / "steam").symlink_to("../.local/share/Steam")
    for name in (".bash_logout", ".bash_profile", ".bashrc"):
        write(root / "etc/skel" / name, f"# {name}\n")
        write(root / image.HOME_PATHS[1] / name, f"# {name}\n")
    library = root / "usr/lib/libvulkan.so.1.4.0"
    write_elf(library, AMD64)
    write(
        root / "usr/share/uml-vulkan/guest-runtime.json",
        json.dumps(
            {
                **runtime_record("amd64"),
                "installed_files": [
                    {
                        "path": "/usr/lib/libvulkan.so.1.4.0",
                        "sha256": hashlib.sha256(library.read_bytes()).hexdigest(),
                    }
                ],
                "symlinks": {},
            }
        ),
    )
    build_lib32(root)


def fake_owners(case: unittest.TestCase) -> dict[str, tuple[int, int]]:
    """Every entry of a fixture tree belongs to root, except the ids a test puts in the returned table."""
    table: dict[str, tuple[int, int]] = {}
    case.enterContext(
        mock.patch.object(image, "entry_ids", lambda status, relative: table.get(relative, (0, 0)))
    )
    return table


def fake_modes(case: unittest.TestCase) -> dict[str, int]:
    """Every entry has the mode it has on disk, except the permission bits a test puts in the returned table.

    A test folder may be `nosuid`, or a sandbox may drop the bits: the audit is handed them instead.
    """
    table: dict[str, int] = {}
    case.enterContext(
        mock.patch.object(
            image,
            "entry_mode",
            lambda status, relative: (
                stat.S_IFMT(status.st_mode) | table[relative]
                if relative in table
                else status.st_mode
            ),
        )
    )
    return table


class ImageAudit(unittest.TestCase):
    """The audit of a system tree.

    The tree is built once for the class, and each test gets it back as it was (`restore_tree`):
    making and removing the hundreds of entries of a tree for each of the tests is most of what
    they cost when the shards of this module run side by side.
    """

    @classmethod
    def setUpClass(cls) -> None:
        scratch = tempfile.TemporaryDirectory()
        cls.addClassCleanup(scratch.cleanup)
        cls.shared = Path(scratch.name) / "root"
        build_image(cls.shared)
        cls.snapshot = tree_snapshot(cls.shared)

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.root = self.shared
        self.addCleanup(restore_tree, self.shared, self.snapshot)
        self.owners = fake_owners(self)
        self.modes = fake_modes(self)

    def audit(self, files=None):
        return image.inventory(self.root, pinned_files(self.root) if files is None else files)

    def test_complete_image_is_accepted(self) -> None:
        entries = self.audit()
        self.assertTrue(entries)
        for relative, _, machine in entries:
            self.assertEqual(
                machine, "I386" if relative.startswith("usr/lib32/") else "AMD64", relative
            )
        self.assertIn("I386", [machine for _, _, machine in entries])
        self.assertEqual(image.valve_files(self.root), [])

    def test_the_image_holds_no_file_of_valves(self) -> None:
        for name in sorted(image.VALVE_NAMES):
            with self.subTest(name=name):
                path = self.root / "usr/share/stray" / name
                write_elf(path, AMD64)
                with self.assertRaisesRegex(RuntimeError, "files of Valve's"):
                    self.audit()
                path.unlink()
        self.audit()

    def test_the_former_install_path_is_never_allowed(self) -> None:
        (self.root / image.FORMER_INSTALLER_DIRECTORY).mkdir(parents=True)
        with self.assertRaisesRegex(RuntimeError, "files of Valve's"):
            self.audit()

    def test_the_former_installer_is_refused_under_any_name(self) -> None:
        copy = self.root / "usr/share/stray/client"
        binary = installer_binary(b"client")
        write_elf(copy, AMD64)
        copy.write_bytes(binary)
        with (
            mock.patch.object(image, "FORMER_INSTALLER_SIZE", len(binary)),
            mock.patch.object(image, "FORMER_INSTALLER_SHA256", hashlib.sha256(binary).hexdigest()),
        ):
            with self.assertRaisesRegex(RuntimeError, "former installer is in the image"):
                self.audit()
            copy.write_bytes(binary + b"padding")
            with self.assertRaisesRegex(
                RuntimeError, "no package, overlay file or build output accounts for"
            ):
                self.audit()

    def add_lib32(self, name: str, *needed: str, runpath: str | None = None) -> str:
        """An i386 library of the fixture's lib32- package below /usr/lib32."""
        relative = f"usr/lib32/{name}"
        write_elf32(self.root / relative, *needed, runpath=runpath)
        self.list_lib32(relative)
        return relative

    def list_lib32(self, relative: str) -> None:
        """Make the fixture's lib32- package own one more path."""
        listing = self.root / "var/lib/pacman/local/lib32-fixture-1-1/files"
        listing.write_text(listing.read_text() + relative + "\n")

    def test_a_32_bit_binary_outside_usr_lib32_is_refused(self) -> None:
        for relative in ("usr/lib/libfoo.so.1", "usr/share/stray/libsteam.so", "usr/bin/tool-32"):
            with self.subTest(relative=relative):
                write_elf32(self.root / relative)
                add_listed(self.root, relative)
                with self.assertRaisesRegex(RuntimeError, "a 32-bit ELF outside /usr/lib32"):
                    self.audit()
                (self.root / relative).unlink()

    def test_only_i386_code_is_32_bit_and_only_in_the_32_bit_class(self) -> None:
        for machine, elf_class in ((AMD64, b"\x01"), (I386, b"\x02")):
            with self.subTest(machine=machine, elf_class=elf_class):
                path = self.root / "usr/lib32/libodd.so"
                write_elf(path, machine)
                data = bytearray(path.read_bytes())
                data[4:5] = elf_class
                path.write_bytes(data)
                with self.assertRaisesRegex(RuntimeError, "invalid ELF payload"):
                    self.audit()
                path.unlink()

    def test_a_64_bit_binary_below_usr_lib32_is_refused(self) -> None:
        relative = "usr/lib32/libwide.so.1"
        write_elf(self.root / relative, AMD64)
        add_listed(self.root, relative)
        with self.assertRaisesRegex(RuntimeError, "a 64-bit ELF below /usr/lib32"):
            self.audit()

    def test_a_32_bit_file_that_no_lib32_package_or_record_names_is_refused(self) -> None:
        relative = "usr/lib32/libstray.so.1"
        write_elf32(self.root / relative)
        with self.assertRaisesRegex(RuntimeError, "neither a lib32- package nor"):
            self.audit()
        # A package whose name is not lib32- may not bring 32-bit code either.
        add_listed(self.root, relative)
        with self.assertRaisesRegex(RuntimeError, "neither a lib32- package nor"):
            self.audit()

    def test_a_32_bit_file_needs_every_library_below_usr_lib32(self) -> None:
        relative = self.add_lib32("libneedy.so.1", "libc.so.6", "libmissing.so.1")
        message = f"{relative} needs libmissing.so.1, which /usr/lib32 lacks"
        with self.assertRaisesRegex(RuntimeError, message):
            self.audit()
        # A 64-bit library of that name is none for a 32-bit file, not even on its search path.
        write_elf(self.root / "usr/lib/libmissing.so.1", AMD64)
        add_listed(self.root, "usr/lib/libmissing.so.1")
        write_elf32(self.root / relative, "libmissing.so.1", runpath="/usr/lib")
        with self.assertRaisesRegex(RuntimeError, message):
            self.audit()
        # Nor is a link that leaves /usr/lib32 for it.
        (self.root / "usr/lib32/libmissing.so.1").symlink_to("../lib/libmissing.so.1")
        with self.assertRaisesRegex(RuntimeError, message):
            self.audit()
        (self.root / "usr/lib32/libmissing.so.1").unlink()
        self.add_lib32("libmissing.so.1")
        self.audit()

    def test_a_32_bit_file_finds_its_libraries_through_its_own_search_path(self) -> None:
        self.add_lib32("gconv/libsibling.so")
        module = self.add_lib32("gconv/module.so", "libsibling.so", runpath="$ORIGIN")
        self.audit()
        write_elf32(self.root / module, "libsibling.so", runpath="${ORIGIN}/../gconv:/nowhere")
        self.audit()
        write_elf32(self.root / module, "libsibling.so")
        with self.assertRaisesRegex(RuntimeError, "module.so needs libsibling.so"):
            self.audit()

    def test_every_required_32_bit_library_must_be_there(self) -> None:
        metadata = self.root / licences.RUNTIME_I386
        recorded = json.loads(metadata.read_text())
        for pattern in image.required_lib32():
            with self.subTest(pattern=pattern):
                name = f"/usr/lib32/{pattern.replace('*', '26')}"
                path = self.root / name.lstrip("/")
                original = path.read_bytes()
                path.unlink()
                kept = [entry for entry in recorded["installed_files"] if entry["path"] != name]
                metadata.write_text(json.dumps({**recorded, "installed_files": kept}))
                # Where another file needs it, the audit says so first.
                with self.assertRaisesRegex(
                    RuntimeError,
                    re.escape(f"absent or foreign: /usr/lib32/{pattern}") + "|needs ",
                ):
                    self.audit()
                path.write_bytes(original)
                metadata.write_text(json.dumps(recorded))
        self.audit()

    def test_the_required_32_bit_libraries_are_the_c_library_the_loaders_and_the_images_mesa(
        self,
    ) -> None:
        self.assertLessEqual(
            {
                "ld-linux.so.2",
                "libc.so.6",
                "libstdc++.so.6",
                "libGL.so.1",
                "libEGL.so.1",
                "libvulkan.so.1",
                "libgallium-*.so",
                "libGLX_mesa.so.0",
                "libEGL_mesa.so.0",
                "libvulkan_virtio.so",
            },
            set(image.required_lib32()),
        )

    def test_the_path_a_32_bit_program_names_for_its_loader_leads_below_usr_lib32(self) -> None:
        link = self.root / "usr/lib/ld-linux.so.2"
        for name, target in (
            ("absent", None),
            ("dangling", "../lib32/ld-nowhere.so.2"),
            ("to a 64-bit file", "libc.so.6"),
            ("to another 32-bit library", "../lib32/libc.so.6"),
        ):
            with self.subTest(name):
                link.unlink(missing_ok=True)
                if target:
                    link.symlink_to(target)
                with self.assertRaisesRegex(RuntimeError, "the 32-bit loader /usr/lib32/ld-linux"):
                    self.audit()
        link.unlink()
        link.symlink_to("/usr/lib32/ld-linux.so.2")
        self.audit()

    def packaged_library(self) -> str:
        """A 32-bit library of the fixture's lib32- package that no other file needs."""
        return self.add_lib32("gconv/module.so")

    def test_a_missing_file_of_a_pinned_package_is_refused(self) -> None:
        module = self.packaged_library()
        write(self.root / "usr/share/fixture/data", "data\n")
        add_listed(self.root, "usr/share/fixture/data")
        files = pinned_files(self.root)
        self.audit(files)
        for relative in (module, "usr/share/fixture/data"):
            with self.subTest(relative=relative):
                path = self.root / relative
                content = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(
                    RuntimeError, f"pinned packages is missing: /{relative}"
                ):
                    self.audit(files)
                path.write_bytes(content)
        self.audit(files)

    def test_a_replaced_file_of_a_pinned_package_is_refused(self) -> None:
        self.add_lib32("libother.so.1")
        (self.root / "usr/lib32/libother.so").symlink_to("libother.so.1")
        self.list_lib32("usr/lib32/libother.so")
        files = pinned_files(self.root)
        self.audit(files)
        library = self.root / "usr/lib32/libGL.so.1"
        content = library.read_bytes()
        # Another 32-bit library whose needs the image meets: only its bytes tell it apart.
        library.write_bytes(content + b"other")
        with self.assertRaisesRegex(
            RuntimeError, "differs from its pinned package: /usr/lib32/libGL.so.1"
        ):
            self.audit(files)
        library.write_bytes(content)
        link = self.root / "usr/lib32/libother.so"
        link.unlink()
        link.symlink_to("libGL.so.1")
        with self.assertRaisesRegex(
            RuntimeError, "differs from its pinned package: /usr/lib32/libother.so"
        ):
            self.audit(files)
        link.unlink()
        write_elf32(link)
        with self.assertRaisesRegex(
            RuntimeError, "differs from its pinned package: /usr/lib32/libother.so"
        ):
            self.audit(files)

    def test_a_file_the_pinned_packages_do_not_carry_is_refused_where_a_database_names_it(
        self,
    ) -> None:
        files = pinned_files(self.root)
        for relative in ("usr/lib32/gconv/extra.so", "usr/lib/extra.so", "usr/share/fixture/extra"):
            with self.subTest(relative=relative):
                if relative.startswith("usr/lib32/"):
                    write_elf32(self.root / relative)
                    self.list_lib32(relative)
                else:
                    write(self.root / relative, "extra\n")
                    add_listed(self.root, relative)
                with self.assertRaisesRegex(
                    RuntimeError, "database names files the pinned packages do not carry"
                ):
                    self.audit(files)
                (self.root / relative).unlink()
        self.audit(files)

    def test_usr_lib32_holds_only_the_packages_and_the_runtimes_files_and_what_is_generated(
        self,
    ) -> None:
        files = pinned_files(self.root)
        write(self.root / "usr/lib32/gconv/gconv-modules.cache", "cache\n")
        self.audit(files)
        for relative in ("usr/lib32/unlisted.conf", "usr/lib32/gconv/unlisted"):
            with self.subTest(relative=relative):
                write(self.root / relative, "x\n")
                with self.assertRaisesRegex(
                    RuntimeError, "neither the pinned packages nor the i386 runtime"
                ):
                    self.audit(files)
                (self.root / relative).unlink()
        # A link there is a file of its own too.
        (self.root / "usr/lib32/alias.so").symlink_to("libc.so.6")
        with self.assertRaisesRegex(
            RuntimeError, "neither the pinned packages nor the i386 runtime"
        ):
            self.audit(files)

    def test_what_the_overlay_a_runtime_and_the_installation_put_in_a_packages_place_is_theirs(
        self,
    ) -> None:
        overlay = "etc/xdg/autostart/gmenudbusmenuproxy.desktop"
        record = json.loads((self.root / licences.RUNTIME_I386).read_text())
        runtime = record["installed_files"][0]["path"].lstrip("/")
        files = pinned_files(self.root)
        for relative in (overlay, runtime, "etc/passwd", "etc/group"):
            with self.subTest(relative=relative):
                self.assertTrue((self.root / relative).is_file(), relative)
                self.audit({**files, relative: ("file", "00" * 32)})
        with self.assertRaisesRegex(RuntimeError, "differs from its pinned package"):
            self.audit({**files, "usr/lib32/libc.so.6": ("file", "00" * 32)})

    def test_the_linker_knows_the_32_bit_libraries(self) -> None:
        self.audit()
        configuration = self.root / "etc/ld.so.conf.d/lib32-glibc.conf"
        cache = self.root / "etc/ld.so.cache"
        listed = cache.read_bytes()
        cases = {
            "no entry for the directory": lambda: configuration.unlink(),
            "another directory": lambda: write(configuration, "/usr/lib32/other\n"),
        }
        for name, change in cases.items():
            with self.subTest(name):
                change()
                with self.assertRaisesRegex(RuntimeError, "configuration does not name /usr/lib32"):
                    self.audit()
                write(configuration, "/usr/lib32\n")
        for name, content in (
            ("no cache", None),
            ("a cache without the C library", listed.replace(b"/usr/lib32/libc.so.6\0", b"")),
            ("a cache of the 64-bit ones alone", listed.replace(b"/usr/lib32/", b"/usr/lib/")),
        ):
            with self.subTest(name):
                cache.unlink(missing_ok=True)
                if content is not None:
                    cache.write_bytes(content)
                with self.assertRaisesRegex(
                    RuntimeError, "cache does not list libraries below /usr/lib32"
                ):
                    self.audit()
        cache.write_bytes(listed)
        self.audit()

    def test_the_i386_runtime_is_required_and_is_held_to_its_record(self) -> None:
        metadata = self.root / licences.RUNTIME_I386
        good = json.loads(metadata.read_text())
        cases = {
            "another file": (
                lambda r: r["installed_files"][0].update(sha256="00" * 32),
                "Vulkan runtime differs",
            ),
            "another architecture": (
                lambda r: r["architecture"].update(debian="amd64"),
                "not built from the pinned sources|another architecture",
            ),
            "another Mesa": (
                lambda r: r["mesa"].update(base_commit="0" * 40),
                "not built from the pinned sources",
            ),
            "no protocol": (lambda r: r.pop("protocol"), "not built from the pinned sources"),
            "another notice": (
                lambda r: r["mesa"].update(licence=licences.notice_record(b"other", "MIT")),
                "the i386 runtime's notice differs",
            ),
            "a record that names no file": (
                lambda r: r.update(installed_files=[]),
                "neither a lib32- package nor",
            ),
        }
        for name, (change, message) in cases.items():
            with self.subTest(name):
                recorded = json.loads(json.dumps(good))
                change(recorded)
                metadata.write_text(json.dumps(recorded))
                with self.assertRaisesRegex(RuntimeError, message):
                    self.audit()
        metadata.unlink()
        with self.assertRaisesRegex(
            RuntimeError,
            "graphics runtime is not installed: /usr/share/uml-vulkan/guest-runtime-i386",
        ):
            self.audit()

    def test_foreign_architecture_is_rejected(self) -> None:
        write_elf(self.root / "usr/bin/foreign", AARCH64)
        with self.assertRaisesRegex(RuntimeError, "foreign ELF"):
            self.audit()

    def test_a_bpf_object_is_accepted_only_among_the_infrared_keymaps(self) -> None:
        keymap = self.root / "usr/lib/udev/rc_keymaps/protocols/imon_rsc.o"
        write_elf(keymap, BPF)
        write_package(self.root, "keymaps", "1-1", ["usr/lib/udev/rc_keymaps/protocols/imon_rsc.o"])
        self.audit()
        keymap.unlink()
        write_elf(self.root / "usr/share/stray/program.o", BPF)
        with self.assertRaisesRegex(RuntimeError, "invalid ELF payload"):
            self.audit()

    def test_bundled_compatibility_tool_is_rejected(self) -> None:
        (self.root / "opt/proton").mkdir(parents=True)
        with self.assertRaisesRegex(RuntimeError, "no compatibility tool"):
            self.audit()

    def test_another_desktop_or_a_display_manager_or_a_software_centre_is_rejected(self) -> None:
        for relative in image.DESKTOP_REJECTED:
            with self.subTest(relative=relative):
                write_elf(self.root / relative, AMD64)
                add_listed(self.root, relative)
                with self.assertRaisesRegex(RuntimeError, f"must not carry {relative}"):
                    self.audit()
                (self.root / relative).unlink()
        self.audit()

    def test_the_plasma_desktop_is_required(self) -> None:
        for relative in image.DESKTOP_REQUIRED:
            with self.subTest(relative=relative):
                path = self.root / relative
                original = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(RuntimeError, f"desktop is incomplete: /{relative}"):
                    self.audit()
                path.write_bytes(original)
                path.chmod(0o755)
        self.audit()

    def test_every_script_of_the_languages_needs_its_font(self) -> None:
        for script, relative, _ in image.FONTS_REQUIRED:
            with self.subTest(script=script):
                path = self.root / relative
                original = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(RuntimeError, f"no font for {script}: /{relative}"):
                    self.audit()
                path.write_bytes(b"")
                with self.assertRaisesRegex(RuntimeError, f"no font for {script}: /{relative}"):
                    self.audit()
                path.write_bytes(original)
        self.audit()

    # The cases below name their fonts, programs and characters themselves: they do not read the audit's own
    # lists, so a list that lost an entry or a character does not weaken them.
    def test_a_font_of_the_right_name_that_lacks_the_script_is_refused(self) -> None:
        thai = self.root / "usr/share/fonts/noto/NotoSansThai-Regular.ttf"
        thai.write_bytes(sfnt("AaBb"))
        with self.assertRaisesRegex(
            RuntimeError,
            r"no font for Thai: /usr/share/fonts/noto/NotoSansThai-Regular.ttf has no glyph for U\+0E01",
        ):
            self.audit()
        for other in ("Arabic", "Hebrew", "Devanagari"):
            (self.root / f"usr/share/fonts/noto/NotoSans{other}-Regular.ttf").write_bytes(
                sfnt("AaBb")
            )
        with self.assertRaisesRegex(RuntimeError, "no font for Thai"):
            self.audit()

    def test_a_glyph_that_is_the_missing_glyph_is_no_glyph(self) -> None:
        thai = self.root / "usr/share/fonts/noto/NotoSansThai-Regular.ttf"
        thai.write_bytes(sfnt("\u0e01\u0e2d\u0e59", glyph=0))
        with self.assertRaisesRegex(RuntimeError, r"no font for Thai: .* U\+0E01 U\+0E2D U\+0E59"):
            self.audit()
        thai.write_bytes(sfnt("\u0e01\u0e2d\u0e59"))
        self.audit()

    def test_the_emoji_font_needs_the_characters_beyond_the_basic_plane(self) -> None:
        emoji = self.root / "usr/share/fonts/noto/NotoColorEmoji.ttf"
        emoji.write_bytes(sfnt("\u2764\u263a"))
        with self.assertRaisesRegex(RuntimeError, r"no font for emoji: .* U\+1F600"):
            self.audit()
        emoji.write_bytes(sfnt("\U0001f600\U0001f44d", form=12))
        self.audit()

    def test_a_font_collection_needs_each_character_in_some_face_and_the_whole_script_across_them(
        self,
    ) -> None:
        collection = self.root / "usr/share/fonts/adobe-source-han-sans/SourceHanSans.ttc"
        collection.write_bytes(sfnt("\u4e2d\u65e5\u8a9e\u3042\u30a2\u30ab", faces=2))
        with self.assertRaisesRegex(
            RuntimeError, r"no font for Chinese, Japanese and Korean: .* U\+D55C U\+AC00"
        ):
            self.audit()
        collection.write_bytes(sfnt("\u4e2d\u65e5\u8a9e\u3042\u30a2\u30ab\ud55c\uac00", faces=3))
        self.audit()

    def test_a_file_that_is_not_a_font_or_has_no_unicode_map_is_refused(self) -> None:
        latin = self.root / "usr/share/fonts/noto/NotoSans-Regular.ttf"
        original = latin.read_bytes()
        for label, content in (
            ("text", b"font\n"),
            ("cut short", original[:40]),
            ("only a Macintosh map", sfnt("AaBb", platform=(1, 0))),
        ):
            with self.subTest(label):
                latin.write_bytes(content)
                with self.assertRaisesRegex(
                    RuntimeError,
                    "no font for Latin, Greek, Cyrillic and Vietnamese: .*(not readable|has no glyph)",
                ):
                    self.audit()
        latin.write_bytes(original)
        self.audit()

    def test_a_program_of_the_desktop_must_be_there_and_executable(self) -> None:
        for relative in (
            "usr/bin/ksmserver",
            "usr/bin/kwriteconfig6",
            "usr/bin/loginctl",
            "usr/bin/pgrep",
            "usr/bin/flock",
            "usr/bin/mountpoint",
            "usr/bin/dbus-run-session",
            "usr/bin/kdialog",
            "usr/bin/flatpak",
        ):
            path = self.root / relative
            with self.subTest(relative=relative, case="missing"):
                content = path.read_bytes()
                path.unlink()
                with self.assertRaisesRegex(
                    RuntimeError, f"desktop is incomplete: /{relative} is missing"
                ):
                    self.audit()
                path.write_bytes(content)
            with self.subTest(relative=relative, case="not executable"):
                path.chmod(0o644)
                with self.assertRaisesRegex(
                    RuntimeError, f"desktop is incomplete: /{relative} is not executable"
                ):
                    self.audit()
                path.chmod(0o755)
        self.audit()

    def test_the_flathub_remote_is_flatpaks_own_definition_of_flathub(self) -> None:
        remote = self.root / "usr/share/flatpak/remotes.d/flathub.flatpakrepo"
        original = remote.read_text()
        for label, content, message in (
            (
                "another address",
                flatpakrepo(url="https://example.org/repo/"),
                "does not name https://dl.flathub.org/repo/",
            ),
            ("another key", flatpakrepo(key=FIXTURE_KEY[::-1]), "does not carry the key"),
            ("no key", flatpakrepo(key=None), "does not carry the key"),
            (
                "a key that is not base64",
                original.replace("GPGKey=", "GPGKey=!!"),
                "does not carry the key",
            ),
        ):
            with self.subTest(label):
                remote.write_text(content)
                with self.assertRaisesRegex(RuntimeError, message):
                    self.audit()
        remote.write_text(original)
        self.audit()
        remote.unlink()
        with self.assertRaisesRegex(RuntimeError, "no definition of the Flathub remote"):
            self.audit()
        remote.symlink_to(self.root / "etc/os-release")
        with self.assertRaisesRegex(RuntimeError, "no definition of the Flathub remote"):
            self.audit()

    def test_a_flathub_remote_that_no_package_owns_is_refused(self) -> None:
        listing = self.root / "var/lib/pacman/local/fixture-1-1/files"
        text = listing.read_text()
        listing.write_text(text.replace("usr/share/flatpak/remotes.d/flathub.flatpakrepo\n", ""))
        with self.assertRaisesRegex(RuntimeError, "Flathub remote is not a file of a package"):
            self.audit()

    def test_the_pin_is_flathubs_key(self) -> None:
        self.assertEqual(
            REAL_FLATHUB_KEY_SHA256,
            "8bdc20abc4e19c0796460beb5bfe0e7aa4138716999e19c6f2dbdd78cc41aeaa",
        )
        self.assertEqual(image.FLATHUB_URL, "https://dl.flathub.org/repo/")
        with mock.patch.object(image, "FLATHUB_KEY_SHA256", REAL_FLATHUB_KEY_SHA256):
            with self.assertRaisesRegex(RuntimeError, "does not carry the key"):
                self.audit()

    def test_a_required_library_may_be_a_link_to_its_versioned_file(self) -> None:
        link = self.root / "usr/lib/libfuse.so.2"
        target = self.root / "usr/lib/libfuse.so.2.9.9"
        target.write_bytes(link.read_bytes())
        target.chmod(0o755)
        link.unlink()
        link.symlink_to(target.name)
        write_package(self.root, "fuse2", "1-1", ["usr/lib/libfuse.so.2.9.9"])
        self.audit()
        target.unlink()
        with self.assertRaisesRegex(RuntimeError, "desktop is incomplete: /usr/lib/libfuse.so.2"):
            self.audit()

    def test_no_unit_that_starts_the_desktop_is_enabled(self) -> None:
        for unit in (
            "kernarium-desktop.service",
            "kernarium-session-switch@desktop.service",
            "kernarium-session-recover.service",
            "sddm.service",
            "plasma-kwin_wayland.service",
            "packagekit.service",
        ):
            for directory in ("etc/systemd/system", "usr/lib/systemd/user"):
                with self.subTest(unit=unit, directory=directory):
                    link = self.root / directory / "default.target.wants" / unit
                    link.parent.mkdir(parents=True, exist_ok=True)
                    link.symlink_to("/dev/null")
                    with self.assertRaisesRegex(
                        RuntimeError, "enables a unit that starts the desktop"
                    ):
                        self.audit()
                    link.unlink()
        self.audit()

    def test_the_desktop_defaults_keep_it_quiet(self) -> None:
        # The files are overlay files, so the audit holds an image to these bytes.
        def tracked(relative: str) -> dict[tuple[str, str], str]:
            return image.parse_settings((OVERLAY / relative).read_text())

        self.assertEqual(tracked("etc/xdg/startkderc")[("General", "systemdBoot")], "false")
        locker = tracked("etc/xdg/kscreenlockerrc")
        self.assertEqual(locker[("Daemon", "Autolock")], "false")
        self.assertEqual(locker[("Daemon", "LockOnResume")], "false")
        # No menu offers the lock screen or a second login: the lock screen of an account without a
        # password cannot be left again.
        restrictions = tracked("etc/xdg/kdeglobals")
        self.assertEqual(restrictions[("KDE Action Restrictions", "action/lock_screen")], "false")
        self.assertEqual(
            restrictions[("KDE Action Restrictions", "action/start_new_session")], "false"
        )
        self.assertEqual(tracked("etc/xdg/kwalletrc")[("Wallet", "Enabled")], "false")
        self.assertEqual(
            tracked("etc/xdg/baloofilerc")[("Basic Settings", "Indexing-Enabled")], "false"
        )
        power = tracked("etc/xdg/powerdevilrc")
        for profile in ("AC", "Battery", "LowBattery"):
            self.assertEqual(power[(f"{profile}][SuspendAndShutdown", "AutoSuspendAction")], "0")
            self.assertEqual(
                power[(f"{profile}][SuspendAndShutdown", "AutoSuspendWhenIdle")], "false"
            )
            for key in ("DimDisplayWhenIdle", "TurnOffDisplayWhenIdle", "LockBeforeTurnOff"):
                self.assertEqual(power[(f"{profile}][Display", key)], "false")
        # A low battery is the device's to act on, not the guest's.
        self.assertEqual(power[("BatteryManagement", "BatteryCriticalAction")], "0")
        self.assertEqual(
            power[("LowBattery][Display", "UseProfileSpecificDisplayBrightness")], "false"
        )
        self.assertIn(
            "polkit.Result.YES", (OVERLAY / "etc/polkit-1/rules.d/49-deckarium.rules").read_text()
        )
        for relative in ("etc/xdg/startkderc", "etc/polkit-1/rules.d/49-deckarium.rules"):
            with self.subTest(relative=relative):
                (self.root / relative).write_text("changed\n")
                with self.assertRaisesRegex(RuntimeError, "not the tracked overlay file"):
                    self.audit()
                (self.root / relative).write_bytes((OVERLAY / relative).read_bytes())
        self.audit()

    # ---- the overlay, ELF class, privilege and ownership, and the accounting of programs

    def check_overlay_file(self, relative: str) -> None:
        """One tracked overlay file, changed and removed in every way the audit must notice, then restored.

        `test_every_overlay_file_must_be_in_the_image_unchanged_*` runs it for each file of the overlay, a
        test for each, so that the shards of this module (see `main`) share the audits between them.
        """
        path = OVERLAY / relative
        installed = self.root / relative
        original = installed.read_bytes()
        mode = installed.stat().st_mode & 0o777
        installed.write_bytes(original + b"#")
        with self.assertRaisesRegex(RuntimeError, "not the tracked overlay file"):
            self.audit()
        installed.write_bytes(original[:-1] if original.endswith(b"\n") else original[::-1])
        with self.assertRaisesRegex(RuntimeError, "not the tracked overlay file"):
            self.audit()
        installed.write_bytes(original)
        installed.chmod(mode ^ 0o111)
        with self.assertRaisesRegex(RuntimeError, "overlay's mode and owner"):
            self.audit()
        installed.chmod(mode)
        self.owners[relative] = (1000, 1000)
        with self.assertRaisesRegex(RuntimeError, "overlay's mode and owner"):
            self.audit()
        del self.owners[relative]
        installed.unlink()
        with self.assertRaisesRegex(RuntimeError, "lacks the overlay's regular file"):
            self.audit()
        installed.symlink_to(
            path
        )  # a link to the tracked file reads the same but is not a regular file
        with self.assertRaisesRegex(RuntimeError, "lacks the overlay's regular file"):
            self.audit()
        installed.unlink()
        installed.write_bytes(original)
        installed.chmod(mode)
        self.audit()

    def test_every_overlay_file_has_a_test_of_its_own(self) -> None:
        tracked = sorted(
            path.relative_to(OVERLAY).as_posix() for path in OVERLAY.rglob("*") if not path.is_dir()
        )
        self.assertTrue(tracked)
        self.assertEqual(tracked, sorted(OVERLAY_FILE_TESTS.values()))
        for name in OVERLAY_FILE_TESTS:
            self.assertTrue(callable(getattr(type(self), name)), name)

    def test_the_pointer_rule_must_ignore_the_runtimes_device_not_just_name_it(self) -> None:
        rules = self.root / "etc/udev/rules.d/70-uml-kernarium-pointer.rules"
        rules.write_text(
            rules.read_text().replace('LIBINPUT_IGNORE_DEVICE}="1"', 'LIBINPUT_IGNORE_DEVICE}="0"')
        )
        with self.assertRaisesRegex(RuntimeError, "tracked overlay file"):
            self.audit()

    def test_the_tablet_rule_must_be_the_tracked_regular_file(self) -> None:
        rules = self.root / "etc/udev/rules.d/70-uml-vnc-tablet.rules"
        rules.unlink()
        rules.symlink_to(OVERLAY / "etc/udev/rules.d/70-uml-vnc-tablet.rules")
        with self.assertRaisesRegex(RuntimeError, "lacks the overlay's regular file"):
            self.audit()

    def test_an_x86_64_machine_in_a_32_bit_class_or_a_short_header_is_refused(self) -> None:
        stray = self.root / "usr/share/stray/x32"
        for name, header in (
            ("x32 class", b"\x7fELF\x01\x01" + bytes(12) + (62).to_bytes(2, "little")),
            ("big endian", b"\x7fELF\x02\x02" + bytes(12) + (62).to_bytes(2, "little")),
            ("short", b"\x7fELF\x02\x01"),
            ("magic only", b"\x7fELF"),
        ):
            with self.subTest(name):
                stray.parent.mkdir(parents=True, exist_ok=True)
                stray.write_bytes(header)
                with self.assertRaisesRegex(RuntimeError, "invalid ELF payload"):
                    self.audit()
                stray.unlink()
        self.audit()

    def test_a_setuid_or_setgid_file_must_be_one_of_the_listed_ones_with_its_listed_mode(
        self,
    ) -> None:
        pkexec = "usr/bin/pkexec"
        self.assertEqual(
            stat.S_IMODE((self.root / pkexec).lstat().st_mode) & (stat.S_ISUID | stat.S_ISGID),
            0,
            "the fixture file has no setuid bit of its own: the audit is told it has one",
        )
        self.modes[pkexec] = 0o4755
        self.audit()
        for mode in (0o4777, 0o6755, 0o2755, 0o755 | stat.S_ISUID | 0o002):
            with self.subTest(mode=oct(mode)):
                self.modes[pkexec] = mode
                with self.assertRaisesRegex(RuntimeError, "setuid or setgid|writable beyond"):
                    self.audit()
        del self.modes[pkexec]
        for relative in ("usr/bin/sh", "usr/lib/libX11.so.6"):
            with self.subTest(relative=relative):
                self.modes[relative] = 0o4755
                with self.assertRaisesRegex(RuntimeError, "unexpected setuid or setgid file"):
                    self.audit()
                self.modes[relative] = 0o2755
                with self.assertRaisesRegex(RuntimeError, "unexpected setuid or setgid file"):
                    self.audit()
                del self.modes[relative]
        self.audit()

    def privileged_file_in_place(self, relative: str) -> None:
        write(self.root / relative, "x")
        (self.root / relative).chmod(0o755)
        if relative in ("usr/bin/unix_chkpwd", "usr/lib/dbus-daemon-launch-helper"):
            self.owners[relative] = (0, 5 if "unix" in relative else 81)

    def check_privileged_file(self, relative: str) -> None:
        """A setuid or setgid file of Arch's packages is accepted with its mode and with no other.

        `test_the_setuid_and_setgid_file_..._mode_*` runs it for each file, a test for each.
        """
        mode = ARCH_PRIVILEGED[relative]
        add_listed(self.root, *ARCH_PRIVILEGED)
        for placed in ARCH_PRIVILEGED:
            self.privileged_file_in_place(placed)
        self.modes[relative] = mode
        self.audit()
        for other in sorted(
            {0o4755, 0o2755, 0o6755, 0o4110, 0o4750, 0o1755 | stat.S_ISUID} - {mode}
        ):
            self.modes[relative] = other
            with self.assertRaisesRegex(
                RuntimeError, f"unexpected setuid or setgid file: {relative}"
            ):
                self.audit()

    def test_the_setuid_and_setgid_files_are_the_ones_arch_ships_with_their_modes(self) -> None:
        self.assertEqual(image.PRIVILEGED, ARCH_PRIVILEGED)
        self.assertEqual(sorted(PRIVILEGED_FILE_TESTS.values()), sorted(ARCH_PRIVILEGED))
        for name in PRIVILEGED_FILE_TESTS:
            self.assertTrue(callable(getattr(type(self), name)), name)
        add_listed(self.root, *ARCH_PRIVILEGED)
        for relative in ARCH_PRIVILEGED:
            self.privileged_file_in_place(relative)
        self.audit()

    def test_a_setuid_file_of_debians_packages_is_not_one_of_archs(self) -> None:
        add_listed(self.root, *DEBIAN_PRIVILEGED)
        for relative, mode in DEBIAN_PRIVILEGED.items():
            with self.subTest(relative=relative):
                write(self.root / relative, "x")
                (self.root / relative).chmod(0o755)
                self.modes[relative] = mode
                with self.assertRaisesRegex(
                    RuntimeError, f"unexpected setuid or setgid file: {relative}"
                ):
                    self.audit()
                del self.modes[relative]
                (self.root / relative).unlink()

    def test_a_file_belongs_to_a_group_arch_names_and_not_to_debians_messagebus(self) -> None:
        groups = self.root / "etc/group"
        groups.write_text(groups.read_text() + "messagebus:x:997:\nkvm:x:998:\n")
        data = self.root / "usr/share/stray/data"
        write(data, "x")
        for group, ids, refused in (
            ("tty", (0, 5), False),
            ("shadow", (0, 42), False),
            ("utmp", (0, 43), False),
            ("dbus", (0, 81), False),
            ("messagebus", (0, 997), True),
            ("kvm", (0, 998), True),
        ):
            with self.subTest(group=group):
                self.owners["usr/share/stray/data"] = ids
                if refused:
                    with self.assertRaisesRegex(
                        RuntimeError, "unexpected owner of usr/share/stray/data"
                    ):
                        self.audit()
                else:
                    self.audit()
        # Only the login records' group may write: the terminal group may not.
        data.chmod(0o660)
        self.owners["usr/share/stray/data"] = (0, 5)
        with self.assertRaisesRegex(RuntimeError, "writable beyond its owner"):
            self.audit()

    def test_the_required_programs_and_libraries_are_the_paths_of_the_merged_usr(self) -> None:
        for relative in (*image.REQUIRED_ELF, *image.REQUIRED_LIBRARIES):
            self.assertTrue(
                relative.startswith(("usr/bin/", "usr/lib/", "usr/local/libexec/")), relative
            )
            self.assertNotIn("x86_64-linux-gnu", relative)
        for relative in image.REQUIRED_ELF:
            with self.subTest(relative=relative):
                path = self.root / relative
                path.unlink()
                with self.assertRaisesRegex(
                    RuntimeError, f"executable is absent or foreign: {relative}"
                ):
                    self.audit()
                write_elf(path, AMD64)
                path.chmod(0o755)
        for relative in image.REQUIRED_LIBRARIES:
            with self.subTest(relative=relative):
                path = self.root / relative
                path.unlink()
                with self.assertRaisesRegex(
                    RuntimeError, f"library is absent or foreign: {relative}"
                ):
                    self.audit()
                write_elf(path, AMD64)
        self.audit()

    def test_the_required_programs_and_libraries_are_these(self) -> None:
        self.assertEqual(
            image.REQUIRED_ELF,
            (
                "usr/local/libexec/kernarium-gamepad",
                "usr/local/libexec/kernarium-battery",
                "usr/local/libexec/kernarium-text",
                "usr/bin/blockdev",
                "usr/bin/dumpe2fs",
                "usr/bin/resize2fs",
                "usr/bin/lsof",
                "usr/bin/gamescope",
                "usr/bin/gamescopereaper",
                "usr/bin/NetworkManager",
            ),
        )
        self.assertEqual(
            image.REQUIRED_LIBRARIES,
            (
                "usr/lib/libX11.so.6",
                "usr/lib/libdrm.so.2",
                "usr/lib/libopenal.so.1",
                "usr/lib/libnm.so.0",
                "usr/lib/dri/uml_drv_video.so",
            ),
        )

    def test_a_required_program_must_be_executable_and_a_required_library_need_not_be(self) -> None:
        for relative in image.REQUIRED_ELF:
            with self.subTest(relative=relative):
                path = self.root / relative
                path.chmod(0o644)
                with self.assertRaisesRegex(
                    RuntimeError, f"executable is absent or foreign: {relative}"
                ):
                    self.audit()
                path.chmod(0o755)
        for relative in image.REQUIRED_LIBRARIES:
            with self.subTest(relative=relative):
                path = self.root / relative
                path.chmod(0o644)
                self.audit()
        self.audit()

    def test_a_program_of_debians_places_does_not_stand_in_for_one_of_archs(self) -> None:
        for relative, debian in (
            ("usr/bin/gamescope", "usr/games/gamescope"),
            ("usr/bin/resize2fs", "usr/sbin/resize2fs"),
            ("usr/lib/libX11.so.6", "usr/lib/x86_64-linux-gnu/libX11.so.6"),
        ):
            with self.subTest(relative=relative):
                path = self.root / relative
                path.rename(self.root / "moved")
                write_elf(self.root / debian, AMD64)
                add_listed(self.root, debian)
                with self.assertRaisesRegex(RuntimeError, f"absent or foreign: {relative}"):
                    self.audit()
                (self.root / debian).unlink()
                (self.root / "moved").rename(path)
        self.audit()

    def test_a_required_library_may_be_a_link_inside_the_image_and_not_one_that_leaves_it(
        self,
    ) -> None:
        library = self.root / "usr/lib/libX11.so.6"
        library.rename(self.root / "usr/lib/libX11.so.6.4.0")
        add_listed(self.root, "usr/lib/libX11.so.6.4.0")
        library.symlink_to("libX11.so.6.4.0")
        self.audit()
        library.unlink()
        library.symlink_to("../../outside-libX11")
        write_elf(self.directory / "outside-libX11", AMD64)
        with self.assertRaisesRegex(
            RuntimeError, "library is absent or foreign: usr/lib/libX11.so.6"
        ):
            self.audit()
        library.unlink()
        library.symlink_to(self.directory / "outside-libX11")
        with self.assertRaisesRegex(
            RuntimeError, "library is absent or foreign: usr/lib/libX11.so.6"
        ):
            self.audit()

    def test_a_file_writable_by_group_or_others_is_refused(self) -> None:
        stray = self.root / "usr/share/stray/data"
        write(stray, "x")
        for mode in (0o664, 0o646, 0o666):
            with self.subTest(mode=oct(mode)):
                stray.chmod(mode)
                with self.assertRaisesRegex(RuntimeError, "writable beyond its owner"):
                    self.audit()
        stray.chmod(0o664)
        self.owners["usr/share/stray/data"] = (
            0,
            43,
        )  # the login records are group-writable by utmp
        self.audit()
        stray.chmod(0o666)
        with self.assertRaisesRegex(RuntimeError, "writable beyond its owner"):
            self.audit()
        stray.chmod(0o644)
        self.owners["usr/share/stray/data"] = (0, 0)
        self.audit()

    def test_a_file_is_writable_by_no_group_but_the_login_records(self) -> None:
        shadow = self.root / "etc/shadow"
        write(shadow, "root:*:20000:0:99999:7:::\n")
        for mode, ids, refused in (
            (0o640, (0, 42), False),
            (0o660, (0, 42), True),
            (0o660, (0, 43), False),
            (0o664, (0, 43), False),
            (0o660, (0, 81), True),
            (0o660, (0, 0), True),
            (0o660, (1000, 43), True),
        ):
            with self.subTest(mode=oct(mode), ids=ids):
                shadow.chmod(mode)
                self.owners["etc/shadow"] = ids
                if refused:
                    with self.assertRaisesRegex(
                        RuntimeError, "writable beyond its owner|unexpected owner"
                    ):
                        self.audit()
                else:
                    self.audit()
        shadow.chmod(0o660)
        self.owners["etc/shadow"] = (0, 42)
        with self.assertRaisesRegex(RuntimeError, "writable beyond its owner: etc/shadow"):
            self.audit()

    def test_the_home_is_exempt_from_the_ownership_rule_and_from_nothing_else(self) -> None:
        for home in image.HOME_PATHS:
            with self.subTest(home=home):
                directory = self.root / home
                directory.mkdir(parents=True, exist_ok=True)
                self.owners[home] = (1000, 1000)
                entry = (
                    directory / ".bashrc"
                )  # a name the build accounts for in the skeleton, a program directory
                write(entry, (self.root / "etc/skel/.bashrc").read_text())
                relative = entry.relative_to(self.root).as_posix()
                self.owners[relative] = (1000, 1000)
                (directory / "link").symlink_to(".bashrc")
                self.owners[f"{home}/link"] = (1000, 1000)
                self.audit()  # what the home really holds: its own directories, files and links
                for mode in (0o4755, 0o2755, 0o6755):
                    self.modes[relative] = mode
                    with self.assertRaisesRegex(
                        RuntimeError, f"unexpected setuid or setgid file: {relative}"
                    ):
                        self.audit()
                for mode in (0o666, 0o646, 0o664, 0o620):
                    self.modes[relative] = mode
                    with self.assertRaisesRegex(
                        RuntimeError, f"writable beyond its owner: {relative}"
                    ):
                        self.audit()
                self.modes.pop(relative)
                self.audit()
                fifo = directory / ".fifo"
                os.mkfifo(fifo)
                with self.assertRaisesRegex(
                    RuntimeError,
                    f"special file outside /dev: {fifo.relative_to(self.root).as_posix()}",
                ):
                    self.audit()
                fifo.unlink()
                self.owners[relative] = (1000, 5)
                with self.assertRaisesRegex(RuntimeError, f"unexpected owner of {relative}"):
                    self.audit()
                self.owners.pop(relative)
                self.owners.pop(f"{home}/link")
                entry.unlink()
                (directory / "link").unlink()
                self.owners.pop(home)

    def test_ownership_is_root_a_named_package_group_or_the_login_users_home(self) -> None:
        data = self.root / "usr/share/stray/data"
        write(data, "x")
        for ids in ((1000, 1000), (1000, 0), (0, 1000), (501, 0), (0, 999)):
            with self.subTest(ids=ids):
                self.owners["usr/share/stray/data"] = ids
                with self.assertRaisesRegex(
                    RuntimeError, "unexpected owner of usr/share/stray/data"
                ):
                    self.audit()
        for ids in ((0, 0), (0, 5), (0, 42), (0, 43), (0, 81)):
            with self.subTest(ids=ids):
                self.owners["usr/share/stray/data"] = ids
                self.audit()
        self.owners["usr/share/stray/data"] = (0, 0)
        skeleton = self.root / image.HOME_PATHS[1] / ".bashrc"
        self.owners[skeleton.relative_to(self.root).as_posix()] = (1000, 1000)
        self.audit()
        self.owners[skeleton.relative_to(self.root).as_posix()] = (1000, 5)
        with self.assertRaisesRegex(RuntimeError, "unexpected owner"):
            self.audit()

    def test_directories_belong_to_root_or_a_system_account_and_links_to_root(self) -> None:
        directory = self.root / "var/lib/systemd/network"
        directory.mkdir(parents=True)
        self.owners["var/lib/systemd/network"] = (998, 998)
        self.audit()
        for ids in ((1000, 1000), (0, 1000), (1500, 0)):
            with self.subTest(ids=ids):
                self.owners["var/lib/systemd/network"] = ids
                with self.assertRaisesRegex(RuntimeError, "unexpected owner of directory"):
                    self.audit()
        self.owners["var/lib/systemd/network"] = (0, 0)
        self.owners["bin"] = (998, 998)
        with self.assertRaisesRegex(RuntimeError, "unexpected owner of link bin"):
            self.audit()

    def test_a_special_file_is_allowed_only_below_dev(self) -> None:
        os.mkfifo(self.root / "usr/share/stray-fifo")
        with self.assertRaisesRegex(RuntimeError, "special file outside /dev"):
            self.audit()
        (self.root / "usr/share/stray-fifo").unlink()
        (self.root / "devices").mkdir()
        os.mkfifo(
            self.root / "devices/null"
        )  # only the directory /dev, not a name that starts with it
        with self.assertRaisesRegex(RuntimeError, "special file outside /dev"):
            self.audit()
        (self.root / "devices/null").unlink()
        (self.root / "dev").mkdir()
        os.mkfifo(self.root / "dev/null")
        self.audit()

    def test_a_program_that_nothing_accounts_for_is_refused_under_any_name(self) -> None:
        for name, make in (
            ("an unlisted ELF", lambda path: write_elf(path, AMD64)),
            ("an unlisted script", lambda path: (write(path, "#!/bin/sh\n"), path.chmod(0o755))),
            ("an unlisted data file in a program directory", lambda path: write(path, "data")),
        ):
            for directory in (
                "usr/share/stray",
                "usr/lib",
                "usr/lib/dri",
                "usr/bin",
                "usr/local/lib",
            ):
                if name.startswith("an unlisted data") and directory in (
                    "usr/share/stray",
                    "usr/lib",
                    "usr/lib/dri",
                ):
                    continue
                with self.subTest(name=name, directory=directory):
                    stray = self.root / directory / "stray.bin"
                    make(stray)
                    with self.assertRaisesRegex(RuntimeError, "accounts for"):
                        self.audit()
                    stray.unlink()
        self.audit()

    def test_generated_data_outside_the_program_directories_is_not_accounted_for(self) -> None:
        for relative in (
            "usr/share/mime/mime.cache",
            "usr/lib/python3.14/__pycache__/os.cpython-314.pyc",
            "etc/ld.so.cache",
            "etc/ssl/certs/ca-certificates.crt",
            "var/cache/ldconfig/aux-cache",
            "usr/lib/locale/locale-archive",
            "usr/lib/udev/hwdb.bin",
            "usr/share/glib-2.0/schemas/gschemas.compiled",
            "usr/binaries/data",
            "usr/local-data/data",
            "optical/data",
        ):
            if not (self.root / relative).exists():
                write(self.root / relative, "generated")
        self.audit()

    def test_no_package_script_name_exempts_an_executable_file_anywhere(self) -> None:
        # The dpkg audit let its maintainer scripts through. pacman keeps none in the root: an executable
        # `install` beside a database entry, or a file named like a script, is a program nobody accounts for.
        entry = self.root / "var/lib/pacman/local/fixture-1-1"
        for script in (
            entry / "install",
            entry / "foo.postinst",
            self.root / "usr/share/stray/foo.postinst",
        ):
            with self.subTest(script=script.relative_to(self.root).as_posix()):
                write(script, "#!/bin/sh\n")
                script.chmod(0o644)
                self.audit()
                script.chmod(0o755)
                with self.assertRaisesRegex(RuntimeError, "accounts for"):
                    self.audit()
                script.unlink()
                write_elf(script, AMD64)
                with self.assertRaisesRegex(RuntimeError, "accounts for"):
                    self.audit()
                script.unlink()
        self.audit()

    def test_a_listed_path_is_accounted_for_through_the_images_own_links(self) -> None:
        stray = self.root / "usr/lib/libextra.so.1"
        write_elf(stray, AMD64)
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()
        listing = self.root / "var/lib/pacman/local/fixture-1-1/files"
        original = listing.read_text()
        for listed in (
            "usr/lib/libextra.so.1",
            "lib/libextra.so.1",
            "lib64/libextra.so.1",
            "usr/lib/../lib/libextra.so.1",
            "usr/./lib/libextra.so.1",
            "/usr/lib/libextra.so.1",
        ):
            with self.subTest(listed=listed):
                listing.write_text(original + listed + "\n")
                self.audit()
        listing.write_text(original + "usr/lib/libother.so.1\n")
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()
        # A program in a directory the image links elsewhere is named by where the link leads.
        write_elf(self.root / "usr/bin/tool", AMD64)
        for listed in ("sbin/tool", "bin/tool"):
            with self.subTest(listed=listed):
                listing.write_text(original + f"usr/lib/libextra.so.1\n{listed}\n")
                self.audit()
        listing.write_text(original + "usr/lib/libextra.so.1\n")
        with self.assertRaisesRegex(RuntimeError, "usr/bin/tool"):
            self.audit()

    def test_a_listed_path_through_an_absolute_link_is_named_by_where_the_link_leads(self) -> None:
        stray = self.root / "usr/lib/libextra.so.1"
        write_elf(stray, AMD64)
        (self.root / "usr/shortcut").symlink_to("/usr/lib")
        write_package(self.root, "linked", "1-1", ["usr/shortcut/libextra.so.1"])
        self.audit()

    def test_a_listed_path_is_followed_through_at_most_forty_links(self) -> None:
        write_elf(self.root / "usr/lib/libhops.so", AMD64)
        for count, accounted in ((40, True), (41, False)):
            with self.subTest(count=count):
                for number in range(1, count + 1):
                    link = self.root / f"c{number}"
                    link.symlink_to(f"c{number + 1}" if number < count else "usr/lib")
                write_package(self.root, "chain", "1-1", ["c1/libhops.so"])
                if accounted:
                    self.audit()
                else:
                    with self.assertRaisesRegex(RuntimeError, "accounts for"):
                        self.audit()
                for number in range(1, count + 1):
                    (self.root / f"c{number}").unlink()

    def test_the_login_users_skeleton_files_are_build_outputs_and_no_others_are(self) -> None:
        skeleton = self.root / image.HOME_PATHS[1]
        for name in (".bash_logout", ".bash_profile", ".bashrc"):
            with self.subTest(name=name):
                self.assertEqual(
                    (skeleton / name).read_bytes(), (self.root / "etc/skel" / name).read_bytes()
                )
                self.owners[(skeleton / name).relative_to(self.root).as_posix()] = (1000, 1000)
                self.audit()
        # Debian's profile name is no output of this build.
        write(skeleton / ".profile", "x")
        self.owners[(skeleton / ".profile").relative_to(self.root).as_posix()] = (1000, 1000)
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()

    def test_a_package_that_lists_a_path_through_a_link_loop_names_nothing_and_the_walk_ends(
        self,
    ) -> None:
        (self.root / "a").symlink_to("b")
        (self.root / "b").symlink_to("a")
        write_package(self.root, "loop", "1-1", ["a/file"])
        self.audit()

    def test_a_damaged_package_database_is_refused(self) -> None:
        local = self.root / "var/lib/pacman/local"
        entry = local / "fixture-1-1"
        original = {name: (entry / name).read_text() for name in ("desc", "files")}
        saved = self.directory / "database"
        shutil.copytree(local, saved, symlinks=True)
        cases = {
            "a files list that is a link": (
                lambda: ((entry / "files").unlink(), (entry / "files").symlink_to("desc")),
                "fixture-1-1/files is not a regular file",
            ),
            "a missing desc": (
                lambda: (entry / "desc").unlink(),
                "fixture-1-1/desc is not a regular file",
            ),
            "an entry that is a link": (
                lambda: (local / "other-1-1").symlink_to("fixture-1-1"),
                "unexpected entry in the pacman database: other-1-1",
            ),
            "a stray file": (
                lambda: write(local / "stray", "x"),
                "unexpected entry in the pacman database: stray",
            ),
            "an entry of another name": (
                lambda: write(entry / "desc", original["desc"].replace("fixture", "renamed")),
                "does not match the package renamed 1-1",
            ),
            "a repeated package": (
                lambda: write_package(self.root, "fixture", "2-1", ["usr/bin/sh"]),
                "duplicate installed package",
            ),
            "no version": (
                lambda: write(entry / "desc", original["desc"].replace("%VERSION%\n1-1\n\n", "")),
                "name, version or architecture is missing or repeated",
            ),
            "a repeated section": (
                lambda: write(entry / "files", original["files"] + "\n%FILES%\nusr/bin/x\n"),
                "repeats the section FILES",
            ),
            "text before the first section": (
                lambda: write(entry / "files", "usr/bin/x\n" + original["files"]),
                "text before the first section",
            ),
        }
        for name, (damage, message) in cases.items():
            with self.subTest(name):
                damage()
                with self.assertRaisesRegex(RuntimeError, message):
                    self.audit()
                shutil.rmtree(local)
                shutil.copytree(saved, local, symlinks=True)
        self.audit()

    def test_the_vulkan_runtimes_recorded_files_are_accounted_for_by_that_record(self) -> None:
        library = self.root / "usr/lib/libvulkan.so.1.4.0"
        self.assertTrue(library.is_file())
        metadata = self.root / "usr/share/uml-vulkan/guest-runtime.json"
        recorded = json.loads(metadata.read_text())
        recorded["installed_files"] = []
        metadata.write_text(json.dumps(recorded))
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()

    def test_the_installed_graphics_runtime_must_be_built_from_the_pinned_sources(self) -> None:
        metadata = self.root / "usr/share/uml-vulkan/guest-runtime.json"
        good = json.loads(metadata.read_text())
        cases = {
            "another Mesa commit": lambda r: r["mesa"].update(base_commit="0" * 40),
            "another Mesa tree": lambda r: r["mesa"].update(base_tree="0" * 40),
            "a Mesa that is not its series' tree": lambda r: r["mesa"].update(
                patched_tree="1" * 40
            ),
            "another Mesa tag": lambda r: r["mesa"].update(release_ref="mesa-1.0"),
            "another repository": lambda r: r["mesa"].update(
                repository="https://example.invalid/mesa.git"
            ),
            "another protocol tree": lambda r: r["protocol"].update(patched_tree="2" * 40),
            "another loader": lambda r: r["vulkan_loader"].update(release_object="3" * 40),
            "other headers": lambda r: r["vulkan_headers"].update(base_commit="4" * 40),
            "headers of another tree": lambda r: r["vulkan_headers"].update(base_tree="5" * 40),
            "headers of another tag": lambda r: r["vulkan_headers"].update(release_object="6" * 40),
            "a missing section": lambda r: r.pop("protocol"),
            "missing headers": lambda r: r.pop("vulkan_headers"),
        }
        for name, change in cases.items():
            with self.subTest(name):
                recorded = json.loads(json.dumps(good))
                change(recorded)
                metadata.write_text(json.dumps(recorded))
                with self.assertRaisesRegex(RuntimeError, "not built from the pinned sources"):
                    self.audit()
        metadata.write_text(json.dumps(good))
        self.audit()

    def test_installed_vulkan_runtime_must_match_its_record(self) -> None:
        metadata = self.root / "usr/share/uml-vulkan/guest-runtime.json"
        recorded = json.loads(metadata.read_text())
        recorded["installed_files"][0]["sha256"] = "00" * 32
        metadata.write_text(json.dumps(recorded))
        with self.assertRaisesRegex(RuntimeError, "Vulkan runtime differs"):
            self.audit()

    def test_the_installed_graphics_runtime_is_for_amd64(self) -> None:
        metadata = self.root / licences.RUNTIME
        recorded = json.loads(metadata.read_text())
        recorded["architecture"]["debian"] = "arm64"
        metadata.write_text(json.dumps(recorded))
        with self.assertRaisesRegex(RuntimeError, "another architecture"):
            self.audit()

    def test_installed_graphics_require_licence_records(self) -> None:
        metadata = self.root / licences.RUNTIME
        recorded = json.loads(metadata.read_text())
        del recorded["vulkan_loader"]["licence"]
        metadata.write_text(json.dumps(recorded))
        with self.assertRaisesRegex(RuntimeError, "vulkan-loader: missing or invalid licence"):
            self.audit()

    def test_the_layer_the_loader_settings_turn_off_is_the_one_its_manifest_names(self) -> None:
        manifest = self.root / WSI_MANIFEST
        outside = self.directory / "manifest.json"
        write(outside, layer_manifest(WSI_LAYER))

        def link_out() -> None:
            manifest.unlink()
            manifest.symlink_to(outside)

        for name, change, message in (
            (
                "renamed",
                lambda: manifest.write_text(layer_manifest(WSI_LAYER + "2")),
                "does not name",
            ),
            ("absent", manifest.unlink, "no manifest"),
            ("a link out of the image", link_out, "no manifest"),
            ("not JSON", lambda: manifest.write_text("{"), "not a layer manifest"),
            ("no layer", lambda: manifest.write_text("{}"), "not a layer manifest"),
        ):
            with self.subTest(name):
                change()
                with self.assertRaisesRegex(RuntimeError, message):
                    self.audit()
                manifest.unlink(missing_ok=True)
                write(manifest, layer_manifest(WSI_LAYER))
        # A manifest may also list several layers.
        manifest.write_text(
            json.dumps(
                {
                    "file_format_version": "1.0.0",
                    "layers": [
                        {"name": "VK_LAYER_other", "type": "GLOBAL"},
                        {"name": WSI_LAYER, "type": "INSTANCE", "library_arch": "64"},
                    ],
                }
            )
        )
        self.audit()

    def test_a_layer_manifest_the_loader_passes_over_names_no_layer(self) -> None:
        manifest = self.root / WSI_MANIFEST
        layer = {"name": WSI_LAYER, "type": "GLOBAL"}
        version = {"file_format_version": "1.0.0"}
        for name, content, message in (
            ("no format version", {"layer": layer}, "not a layer manifest"),
            ("an empty list", {**version, "layers": [], "layer": layer}, "does not name"),
            ("a device layer", {**version, "layer": {**layer, "type": "DEVICE"}}, "does not name"),
            ("no type", {**version, "layer": {"name": WSI_LAYER}}, "does not name"),
            ("32-bit", {**version, "layer": {**layer, "library_arch": "32"}}, "does not name"),
            (
                "another width",
                {**version, "layer": {**layer, "library_arch": "arm64"}},
                "does not name",
            ),
            ("a number", {"file_format_version": 1, "layer": layer}, "not a layer manifest"),
            ("empty", {"file_format_version": "", "layer": layer}, "not a layer manifest"),
            ("version 2", {"file_format_version": "2.0.0", "layer": layer}, "not a layer manifest"),
            ("two numbers", {"file_format_version": "1.0", "layer": layer}, "not a layer manifest"),
        ):
            with self.subTest(name):
                manifest.write_text(json.dumps(content))
                with self.assertRaisesRegex(RuntimeError, message):
                    image.check_layer_settings(self.root)

    def test_a_layer_manifest_behind_a_link_is_read_as_the_guest_reads_it(self) -> None:
        manifest = self.root / WSI_MANIFEST
        target = "usr/share/gamescope/layer.json"
        write(self.root / target, layer_manifest(WSI_LAYER))
        manifest.unlink()
        manifest.symlink_to("/" + target)
        image.check_layer_settings(self.root)
        # A folder that is one may be left again.
        manifest.unlink()
        manifest.symlink_to("/usr/share/gamescope/../gamescope/layer.json")
        image.check_layer_settings(self.root)
        for led in (
            manifest.name,
            # The system resolves these to nothing, though the names would reach the file.
            "/no_such_folder/../" + target,
            f"/{target}/../layer.json",
            f"/{target}/",
            f"/{target}/.",
        ):
            with self.subTest(led):
                manifest.unlink()
                manifest.symlink_to(led)
                with self.assertRaisesRegex(RuntimeError, "no manifest"):
                    image.check_layer_settings(self.root)

    def test_loader_settings_give_an_absolute_manifest_path_for_each_layer_turned_off(self) -> None:
        settings = self.root / image.VULKAN_LOADER_SETTINGS
        config = json.loads(settings.read_text())
        # An entry that only sets the logging lists no layer.
        config["settings_array"].append({"app_keys": ["/usr/bin/other"], "stderr_log": ["error"]})
        settings.write_text(json.dumps(config))
        image.check_layer_settings(self.root)
        for path, message in (
            (WSI_MANIFEST, "no absolute manifest path"),
            (None, "no absolute manifest path"),
            (f"/{WSI_MANIFEST}/", "no manifest"),
        ):
            with self.subTest(path=path):
                config["settings_array"][0]["layers"][0]["path"] = path
                settings.write_text(json.dumps(config))
                with self.assertRaisesRegex(RuntimeError, message):
                    image.check_layer_settings(self.root)

    def test_loader_settings_leave_no_layer_on_that_they_turn_off(self) -> None:
        settings = self.root / image.VULKAN_LOADER_SETTINGS
        shipped = json.loads(settings.read_text())
        other = {"name": "VK_LAYER_other", "path": "/usr/share/other.json", "control": "on"}
        config = json.loads(settings.read_text())
        config["settings_array"][0]["layers"].append(other)
        settings.write_text(json.dumps(config))
        image.check_layer_settings(self.root)
        for control in ("on", "auto"):
            layer = {**other, "name": WSI_LAYER, "control": control}
            for place in ("beside it", "in another entry"):
                with self.subTest(control=control, place=place):
                    config = json.loads(json.dumps(shipped))
                    if place == "beside it":
                        config["settings_array"][0]["layers"].insert(0, layer)
                    else:
                        config["settings_array"].append({"layers": [layer]})
                    settings.write_text(json.dumps(config))
                    with self.assertRaisesRegex(RuntimeError, "also leave on a layer"):
                        image.check_layer_settings(self.root)

    def test_loader_settings_that_turn_no_layer_off_are_refused(self) -> None:
        settings = self.root / image.VULKAN_LOADER_SETTINGS
        config = json.loads(settings.read_text())
        config["settings_array"][0]["layers"] = [{"control": "unordered_layer_location"}]
        settings.write_text(json.dumps(config))
        with self.assertRaisesRegex(RuntimeError, "turn no layer off"):
            image.check_layer_settings(self.root)

    def test_the_guest_graphics_runtime_is_required(self) -> None:
        (self.root / "usr/share/uml-vulkan/guest-runtime.json").unlink()
        with self.assertRaisesRegex(RuntimeError, "graphics runtime is not installed"):
            self.audit()


def add_file_tests(prefix: str, relatives: list[str], check: str) -> dict[str, str]:
    """A test of `ImageAudit` for each of `relatives`, named after the file; the table of names to files."""
    tests: dict[str, str] = {}
    for relative in relatives:
        name = f"{prefix}_{re.sub('[^a-z0-9]+', '_', relative.lower()).strip('_')}"
        assert name not in tests and not hasattr(ImageAudit, name), name
        tests[name] = relative

        def test(self, relative: str = relative) -> None:
            getattr(self, check)(relative)

        test.__name__ = test.__qualname__ = name
        setattr(ImageAudit, name, test)
    return tests


OVERLAY_FILE_TESTS = add_file_tests(
    "test_every_overlay_file_must_be_in_the_image_unchanged",
    sorted(
        path.relative_to(OVERLAY).as_posix() for path in OVERLAY.rglob("*") if not path.is_dir()
    ),
    "check_overlay_file",
)
PRIVILEGED_FILE_TESTS = add_file_tests(
    "test_the_setuid_and_setgid_file_is_the_one_arch_ships_with_its_mode",
    sorted(ARCH_PRIVILEGED),
    "check_privileged_file",
)
HEAVY_FILE_TESTS = {**OVERLAY_FILE_TESTS, **PRIVILEGED_FILE_TESTS}


class SharedTree(unittest.TestCase):
    """`restore_tree` gives the tests of `ImageAudit` their tree back whatever the one before did to it."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())) / "root"
        write(self.root / "a", "one\n")
        write(self.root / "b", "#!/bin/sh\n")
        (self.root / "b").chmod(0o755)
        (self.root / "link").symlink_to("a")
        write(self.root / "d/x", "x")
        write(self.root / "d/sub/y", "y")
        (self.root / "empty").mkdir()
        self.snapshot = tree_snapshot(self.root)

    def changes(self) -> dict[str, types.FunctionType]:
        def replace_with_directory(root: Path) -> None:
            (root / "a").unlink()
            write(root / "a/inner", "x")

        def replace_directory_with_file(root: Path) -> None:
            shutil.rmtree(root / "d")
            write(root / "d", "x")

        def retarget(root: Path) -> None:
            (root / "link").unlink()
            (root / "link").symlink_to("b")

        def link_to_file(root: Path) -> None:
            (root / "link").unlink()
            write(root / "link", "x")

        def file_to_link(root: Path) -> None:
            (root / "b").unlink()
            (root / "b").symlink_to("a")

        return {
            "the bytes of a file": lambda root: (root / "a").write_bytes(b"two"),
            "the mode of a file": lambda root: (root / "b").chmod(0o644),
            "a file removed": lambda root: (root / "a").unlink(),
            "a file added": lambda root: write(root / "new", "x"),
            "a file replaced by a directory": replace_with_directory,
            "a directory replaced by a file": replace_directory_with_file,
            "a directory removed": lambda root: shutil.rmtree(root / "d"),
            "an empty directory removed": lambda root: (root / "empty").rmdir(),
            "a directory added with a file": lambda root: write(root / "n/m/o", "x"),
            "the mode of a directory": lambda root: (root / "d").chmod(0o700),
            "a link retargeted": retarget,
            "a link replaced by a file": link_to_file,
            "a file replaced by a link": file_to_link,
            "a file written through a link": lambda root: (root / "link").write_text("through"),
        }

    def test_every_kind_of_change_is_seen_and_undone(self) -> None:
        for name, change in self.changes().items():
            with self.subTest(name):
                change(self.root)
                self.assertNotEqual(tree_snapshot(self.root), self.snapshot, "the change is seen")
                restore_tree(self.root, self.snapshot)
                self.assertEqual(tree_snapshot(self.root), self.snapshot)
                self.assertEqual((self.root / "a").read_text(), "one\n")
                self.assertEqual((self.root / "b").stat().st_mode & 0o777, 0o755)

    def test_the_changes_of_one_test_together_are_undone(self) -> None:
        for name in (
            "the bytes of a file",
            "the mode of a file",
            "a file added",
            "a directory added with a file",
            "the mode of a directory",
            "a link retargeted",
            "an empty directory removed",
        ):
            self.changes()[name](self.root)
        restore_tree(self.root, self.snapshot)
        self.assertEqual(tree_snapshot(self.root), self.snapshot)

    def test_a_tree_that_is_not_as_it_was_after_the_restore_fails(self) -> None:
        with mock.patch.object(Path, "write_bytes", lambda path, data: len(data)):
            (self.root / "a").write_text("changed")
            with self.assertRaisesRegex(AssertionError, "was not restored: .*'a'"):
                restore_tree(self.root, self.snapshot)


class SealedAudit(unittest.TestCase):
    """The receipt of an audit of the sealed image: it names the image the audit read."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.image = self.directory / "system.erofs"
        self.image.write_bytes(b"sealed image")
        self.output = self.directory / "binaries.tsv"
        self.output.write_text("path\tformat\tarchitecture\nusr/bin/x\tELF\tAMD64\n")
        self.digest = hashlib.sha256(b"sealed image").hexdigest()

    def test_the_receipt_names_the_image_the_script_the_lock_and_the_inventory(self) -> None:
        receipt = self.directory / "audit.json"
        components = {
            "relay": {"version": "-", "licences": "Apache-2.0", "notice_sha256": "6" * 64}
        }
        image.write_receipt(
            receipt, self.image, self.digest, self.output, 1, "fsck.erofs 1.8", components
        )
        recorded = json.loads(receipt.read_text())
        self.assertEqual(
            recorded,
            {
                "schema": 2,
                "image": {"sha256": self.digest, "size": 12},
                "audit": {
                    "script_sha256": hashlib.sha256(
                        (ROOT / PRODUCER / "verify-image.py").read_bytes()
                    ).hexdigest(),
                    "lock_sha256": hashlib.sha256(
                        (ROOT / PRODUCER / "sources.json").read_bytes()
                    ).hexdigest(),
                },
                "inventory": {
                    "sha256": hashlib.sha256(self.output.read_bytes()).hexdigest(),
                    "binaries": 1,
                },
                "direct_licences": components,
                "extractor": "fsck.erofs 1.8",
            },
        )

    def test_an_image_that_changed_while_it_was_audited_gets_no_receipt(self) -> None:
        receipt = self.directory / "audit.json"
        self.image.write_bytes(b"sealed image!")
        with self.assertRaisesRegex(RuntimeError, "changed while it was audited"):
            image.write_receipt(
                receipt, self.image, self.digest, self.output, 1, "fsck.erofs 1.8", {}
            )
        self.assertFalse(receipt.exists())

    def test_the_receipt_options_go_together(self) -> None:
        root = self.directory / "root"
        build_image(root)
        for partial in (
            ["--sealed-image", str(self.image)],
            ["--receipt", str(self.directory / "r.json")],
            ["--extractor", "x", "--sealed-image-sha256", self.digest],
        ):
            with (
                self.subTest(partial=partial),
                mock.patch.object(
                    sys,
                    "argv",
                    [
                        "verify-image.py",
                        "--root",
                        str(root),
                        "--inputs",
                        str(self.directory / "inputs"),
                        "--output",
                        str(self.output),
                        *partial,
                    ],
                ),
                mock.patch("sys.stderr", io.StringIO()),
                self.assertRaises(SystemExit),
            ):
                image.main()

    def test_a_complete_audit_writes_the_receipt_beside_the_inventory(self) -> None:
        root = self.directory / "root"
        build_image(root)
        receipt = self.directory / "audit.json"
        output = self.directory / "out.tsv"
        inputs = self.directory / "inputs"
        asked: list[Path] = []
        with (
            mock.patch.object(image, "entry_ids", lambda *_: (0, 0)),
            mock.patch.object(
                image.package_files,
                "expected",
                lambda given, ours=None: (asked.append(given), pinned_files(root))[1],
            ),
            mock.patch.object(
                sys,
                "argv",
                [
                    "verify-image.py",
                    "--root",
                    str(root),
                    "--inputs",
                    str(inputs),
                    "--output",
                    str(output),
                    "--sealed-image",
                    str(self.image),
                    "--sealed-image-sha256",
                    self.digest,
                    "--extractor",
                    "fsck.erofs 1.8",
                    "--receipt",
                    str(receipt),
                ],
            ),
            mock.patch("builtins.print"),
        ):
            image.main()
        self.assertEqual(asked, [inputs])
        recorded = json.loads(receipt.read_text())
        self.assertEqual(
            recorded["inventory"]["sha256"], hashlib.sha256(output.read_bytes()).hexdigest()
        )
        self.assertEqual(recorded["image"]["sha256"], self.digest)
        self.assertEqual(
            recorded["inventory"]["binaries"], len(output.read_text().splitlines()) - 1
        )
        self.assertGreater(recorded["inventory"]["binaries"], 1)


class ImageContract(unittest.TestCase):
    """What init, the session and the shutdown unit rely on."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.root = self.directory / "root"
        build_image(self.root)
        self.owners = fake_owners(self)

    def refused(self, message: str) -> None:
        with self.assertRaisesRegex(RuntimeError, message):
            image.check_contract(self.root)

    def test_the_contract_holds_for_the_real_overlay(self) -> None:
        image.check_contract(self.root)

    def test_only_the_current_login_and_home_are_allowed(self) -> None:
        self.assertEqual((image.LOGIN_USER, image.HOME_PATHS[0]), ("deck", "home/deck"))
        passwd = self.root / "etc/passwd"
        original = passwd.read_text()
        new_home = Path("/") / image.HOME_PATHS[0]
        old_home = new_home.with_name(image.OLD_LOGIN_USER)
        for bad in (
            original.replace(str(new_home), str(old_home)),
            original + "uml:x:1001:1001::/old:/bin/bash\n",
            original.replace(":1000:1000:", ":1000:1001:"),
        ):
            passwd.write_text(bad)
            self.refused("unexpected login user or home")
        passwd.write_text(original)
        previous = self.root / "home/uml"
        previous.symlink_to(image.LOGIN_USER)
        self.refused("unexpected login home")

    def test_the_udev_rules_the_shutdown_unit_and_the_scripts_are_the_tracked_overlay(self) -> None:
        for relative in (
            "etc/udev/rules.d/70-uml-steam-input.rules",
            "etc/udev/rules.d/70-uml-vnc-tablet.rules",
            "etc/udev/rules.d/70-uml-kernarium-pointer.rules",
            "etc/udev/rules.d/70-uml-virtio-video.rules",
            "usr/local/libexec/steam-shutdown",
            "etc/systemd/system/steam-shutdown.service",
            "etc/systemd/system/session-.scope.d/10-steam-shutdown.conf",
            SESSION,
            LAUNCHER,
            "usr/local/bin/steam",
        ):
            with self.subTest(relative=relative):
                installed = self.root / relative
                original = installed.read_bytes()
                installed.write_text("# nothing\n")
                installed.chmod(0o755 if original.startswith(b"#!") else 0o644)
                self.refused("tracked overlay file")
                installed.unlink()
                self.refused("lacks the overlay's regular file")
                installed.write_bytes(original)
                installed.chmod(0o755 if (OVERLAY / relative).stat().st_mode & 0o111 else 0o644)
        image.check_contract(self.root)

    def test_every_listed_unit_must_be_enabled(self) -> None:
        (self.root / "etc/systemd/system/graphical.target.wants/steam-gaming.service").unlink()
        self.refused("does not enable steam-gaming.service")

    def test_progress_watcher_requires_the_paths_target_link_to_its_unit(self) -> None:
        system = self.root / "etc/systemd/system"
        name = "kernarium-steam-progress.path"
        link = system / "paths.target.wants" / name
        rescue = system / "rescue.target.wants" / name
        rescue.parent.mkdir()
        link.rename(rescue)
        self.refused("through paths.target")

        write(link, "")
        self.refused("through paths.target")
        link.unlink()
        link.symlink_to("../steam-gaming.service")
        self.refused("through paths.target")
        link.unlink()
        link.symlink_to(f"../{name}")
        image.check_contract(self.root)

    def test_the_controller_relay_notice_is_required(self) -> None:
        (self.root / "usr/share/doc/kernarium-gamepad/copyright").unlink()
        self.refused("lacks the controller relay's Apache-2.0 notice")

    def test_the_relay_audit_checks_device_activation_and_service_identity(self) -> None:
        link = self.root / "etc/systemd/system/rescue.target.wants/kernarium-gamepad.service"
        write(link, "")
        self.refused("activated by udev")
        link.unlink()
        relay = self.root / "usr/local/libexec/kernarium-gamepad"
        relay.chmod(0o700)
        self.refused("executable by its service user")
        relay.chmod(0o755)
        (self.root / "etc/group").write_text("root:x:0:\n")
        self.refused("needs a dedicated uhid group")

    def test_the_battery_audit_checks_activation_and_service_identity(self) -> None:
        image.check_contract(self.root)
        units = self.root / "etc/systemd/system"
        for directory in ("graphical.target.wants", "rescue.target.requires"):
            with self.subTest(directory=directory):
                link = units / directory / "upower.service"
                write(link, "")
                self.refused("started by its socket or the bus")
                link.unlink()
        early = units / "sockets.target.wants/kernarium-battery.socket"
        late = units / "graphical.target.wants/kernarium-battery.socket"
        early.rename(late)
        self.refused("listening from sockets.target")
        late.rename(early)
        binary = self.root / "usr/local/libexec/kernarium-battery"
        binary.chmod(0o700)
        self.refused("executable by its service user")
        binary.chmod(0o755)
        account = "kernarium-battery:x:994:994::/nonexistent:/usr/bin/nologin\n"
        for relative, old, new in (
            ("etc/group", "kernarium-battery:x:994:\n", ""),
            ("etc/group", "kernarium-battery:x:994:", "kernarium-battery:x:993:"),
            ("etc/passwd", account, ""),
            ("etc/passwd", ":994:994:", ":1001:994:"),
            ("etc/passwd", ":994:994:", ":0:994:"),
            ("etc/passwd", account, account + account.replace("kernarium-battery", "other")),
        ):
            with self.subTest(relative=relative, new=new):
                path = self.root / relative
                original = path.read_text()
                self.assertIn(old, original)
                path.write_text(original.replace(old, new, 1))
                try:
                    self.refused("dedicated unprivileged user and group")
                finally:
                    path.write_text(original)
        image.check_contract(self.root)

    def test_the_text_audit_checks_activation_and_the_desktop_entry(self) -> None:
        image.check_contract(self.root)
        units = self.root / "etc/systemd/system"
        for directory in ("graphical.target.wants", "rescue.target.requires"):
            with self.subTest(directory=directory):
                link = units / directory / "kernarium-text.service"
                write(link, "")
                self.refused("started by its socket")
                link.unlink()
        early = units / "sockets.target.wants/kernarium-text.socket"
        late = units / "graphical.target.wants/kernarium-text.socket"
        early.rename(late)
        self.refused("listening from sockets.target")
        late.rename(early)
        binary = self.root / "usr/local/libexec/kernarium-text"
        binary.chmod(0o700)
        self.refused("executable by its service user")
        binary.chmod(0o755)
        entry = self.root / "usr/share/applications/kernarium-text.desktop"
        original = entry.read_text()
        for bad in (
            original.replace("Exec=/usr/local/libexec/kernarium-text", "Exec=/usr/bin/python3"),
            original.replace("X-KDE-Wayland-Interfaces=org_kde_kwin_fake_input\n", ""),
        ):
            entry.write_text(bad)
            with self.assertRaisesRegex(RuntimeError, "offer its fake input"):
                image.check_text(self.root)
        entry.write_text(original)
        image.check_contract(self.root)

    def test_the_data_layout_is_the_disk_policys_and_the_storage_stages(self) -> None:
        (self.root / "usr/share/uml-steam/data-layout").write_text("1\n")
        self.refused("disk policy")
        (self.root / "usr/share/uml-steam/data-layout").write_text(f"{storage.DATA_LAYOUT}\n")
        # The tracked overlay itself names another layout than the disk policy.
        tracked = self.directory / "overlay"
        shutil.copytree(OVERLAY, tracked)
        text = (
            (tracked / STORAGE)
            .read_text()
            .replace(f"DATA_LAYOUT = {storage.DATA_LAYOUT}\n", "DATA_LAYOUT = 99\n")
        )
        (tracked / STORAGE).write_text(text)
        (self.root / STORAGE).write_text(text)
        with mock.patch.object(image, "OVERLAY", tracked):
            self.refused("does not manage")

    def test_the_image_carries_neither_a_seed_nor_a_home_mode_not_even_as_a_dangling_link(
        self,
    ) -> None:
        for name in ("seed", "home-mode"):
            path = self.root / "usr/share/uml-steam" / name
            for make in (
                lambda link: link.mkdir(),
                lambda link: link.write_text("overlay\n"),
                lambda link: link.symlink_to("/nowhere"),
            ):
                with self.subTest(name=name):
                    make(path)
                    self.refused("seed's mount point or home mode")
                    if path.is_dir() and not path.is_symlink():
                        path.rmdir()
                    else:
                        path.unlink()
        image.check_contract(self.root)

    def test_each_user_var_subtree_has_a_mount_point(self) -> None:
        (self.root / "var/lib/dbus").rmdir()
        self.refused(r"/var/lib/dbus")

    def test_the_package_database_stays_in_the_image(self) -> None:
        database = self.root / "var/lib/pacman"
        moved = self.directory / "pacman"
        database.rename(moved)
        database.symlink_to("/userdata/var/lib/pacman")
        self.refused("package database must stay in the image's own /var")
        database.unlink()
        database.symlink_to(moved)
        self.refused("package database must stay in the image's own /var")
        database.unlink()
        moved.rename(database)
        image.check_contract(self.root)

    def test_the_package_database_is_pacmans_local_directory(self) -> None:
        local = self.root / "var/lib/pacman/local"
        moved = self.directory / "local"
        local.rename(moved)
        self.refused("package database must stay in the image's own /var")
        local.write_text("not a directory")
        self.refused("package database must stay in the image's own /var")
        local.unlink()
        local.symlink_to("../../../../userdata/local")
        self.refused("package database must stay in the image's own /var")
        local.unlink()
        moved.rename(local)
        image.check_contract(self.root)

    def test_an_image_with_a_debian_package_database_is_refused(self) -> None:
        dpkg = self.root / "var/lib/dpkg"
        dpkg.mkdir()
        self.refused("carries a Debian package database")
        dpkg.rmdir()
        dpkg.symlink_to("/userdata/var/lib/dpkg")
        self.refused("carries a Debian package database")
        dpkg.unlink()
        write(dpkg, "status")
        self.refused("carries a Debian package database")
        dpkg.unlink()
        image.check_contract(self.root)

    def test_the_image_is_arch_linux(self) -> None:
        release = self.root / "etc/os-release"
        for content in (
            "ID=debian\nVERSION_ID=13\n",
            "ID_LIKE=arch\n",
            "ID=archlinux\n",
            " ID=arch\n",
            "# ID=arch\n",
            "",
        ):
            with self.subTest(content=content):
                release.write_text(content)
                self.refused("the image is not Arch Linux")
        release.write_text("NAME=Arch\nID=arch\nBUILD_ID=rolling")
        image.check_contract(self.root)

    def test_the_system_settings_the_first_start_pages_choose_are_where_the_system_reads_them(
        self,
    ) -> None:
        for name in ("etc/localtime", "etc/locale.conf"):
            with self.subTest(name=name):
                link = self.root / name
                target = os.readlink(link)
                link.unlink()
                link.symlink_to("/usr/share/zoneinfo/UTC")
                self.refused(f"the image's /{name} must be the link to")
                link.unlink()
                write(link, "plain file")
                self.refused(f"the image's /{name} must be the link to")
                link.unlink()
                link.symlink_to(target)
        image.check_contract(self.root)

    def test_the_image_is_no_factory_image_and_generates_the_locales_of_steams_languages(
        self,
    ) -> None:
        factory = self.root / "etc/steamos-oobe-image"
        write(factory, "")
        self.refused("must not carry /etc/steamos-oobe-image")
        factory.unlink()
        factory.symlink_to("/nowhere")
        self.refused("must not carry /etc/steamos-oobe-image")
        factory.unlink()
        locales = self.root / "etc/locale.gen"
        original = locales.read_text()
        for text in (
            original + "xx_XX.UTF-8 UTF-8\n",
            original.replace("de_DE.UTF-8 UTF-8\n", ""),
            "",
        ):
            with self.subTest(text=text[-30:]):
                locales.write_text(text)
                self.refused("generate exactly the locales")
        locales.write_text(original)
        image.check_contract(self.root)

    def test_the_files_the_build_writes_are_the_ones_the_audit_holds_the_image_to(self) -> None:
        self.assertEqual(
            {path: mode for path, (mode, _) in BUILT.items() if path.startswith("etc/N")},
            {
                "etc/NetworkManager/conf.d/20-deckarium.conf": "0644",
                "etc/NetworkManager/system-connections/wired.nmconnection": "0600",
            },
        )
        self.assertEqual(
            built_links(),
            {
                "etc/localtime": "/run/kernarium/localtime",
                "etc/locale.conf": "/run/kernarium/locale.conf",
            },
        )
        for path in (
            "etc/systemd/sleep.conf.d/10-deckarium.conf",
            "etc/systemd/logind.conf.d/10-deckarium.conf",
            "etc/NetworkManager/conf.d/20-deckarium.conf",
            "etc/NetworkManager/system-connections/wired.nmconnection",
        ):
            write(self.root / path, BUILT[path][1])
        self.assertNotIn("20-wired.network", (ROOT / PRODUCER / "build.sh").read_text())
        image.check_contract(self.root)

    def test_the_network_is_networkmanagers_with_its_wired_profile(self) -> None:
        wants = self.root / "etc/systemd/system/multi-user.target.wants"
        wants.mkdir(parents=True, exist_ok=True)
        (wants / "systemd-networkd.service").symlink_to(
            "/usr/lib/systemd/system/systemd-networkd.service"
        )
        self.refused("must run NetworkManager")
        (wants / "systemd-networkd.service").unlink()
        profile = self.root / "etc/NetworkManager/system-connections/wired.nmconnection"
        profile.chmod(0o644)
        self.refused("wired connection profile")
        profile.chmod(0o600)
        profile.unlink()
        self.refused("wired connection profile")
        for broken, message in (
            ("[connection]\n", "connection id"),
            (WIRED_PROFILE.replace("autoconnect=true", "# autoconnect=true"), "autoconnect"),
            (WIRED_PROFILE.replace("type=ethernet", "type=wifi"), "connection type"),
            (WIRED_PROFILE.replace("method=auto", "method=manual"), "ipv4 method"),
            (WIRED_PROFILE.replace("uuid=63346376-cebb-43c8-8b28-5065e7bae09a\n", ""), "no uuid"),
            ("[ipv4]\nid=Wired\n" + WIRED_PROFILE.split("\n", 1)[1], "connection id"),
        ):
            with self.subTest(broken=message):
                write(profile, broken)
                profile.chmod(0o600)
                self.refused(message)
        write(profile, WIRED_PROFILE)
        profile.chmod(0o600)
        image.check_contract(self.root)

    def test_networkmanagers_effective_settings_hand_the_names_to_resolved(self) -> None:
        conf = self.root / "etc/NetworkManager/conf.d/20-deckarium.conf"
        for broken in (
            None,
            "",
            "[main]\n",
            "[main]\n# dns=systemd-resolved\nno-auto-default=*\n",
            "[main]\ndns=default\nno-auto-default=*\n",
            "[main]\ndns=systemd-resolved\n",
            "dns=systemd-resolved\nno-auto-default=*\n[main]\n",
            NETWORK_SETTINGS + "[main]\ndns=none\n",
        ):
            with self.subTest(broken=broken):
                conf.unlink(missing_ok=True)
                if broken is not None:
                    write(conf, broken)
                self.refused("NetworkManager's effective")
        write(conf, NETWORK_SETTINGS)
        # A drop-in that sorts later overrides, and one of the same name in /etc masks the package's.
        later = self.root / "etc/NetworkManager/conf.d/90-later.conf"
        write(later, "[main]\ndns=default\n")
        self.refused("NetworkManager's effective")
        later.unlink()
        write(self.root / "usr/lib/NetworkManager/conf.d/20-deckarium.conf", "[main]\ndns=none\n")
        image.check_contract(self.root)

    def test_the_system_does_not_suspend_whatever_the_comments_and_later_files_say(self) -> None:
        sleeping = self.root / "etc/systemd/sleep.conf.d/10-deckarium.conf"
        keys = ("AllowSuspend", "AllowHibernation", "AllowSuspendThenHibernate", "AllowHybridSleep")
        for broken in (
            "[Sleep]\nAllowSuspend=yes\n",
            SLEEP_SETTINGS.replace("AllowSuspend=no", "#AllowSuspend=no"),
            SLEEP_SETTINGS.replace("AllowSuspend=no", ";AllowSuspend=no"),
            "AllowSuspend=no\n[Sleep]\n",
            SLEEP_SETTINGS.replace("AllowSuspend=no", "AllowSuspend="),
            *(SLEEP_SETTINGS.replace(f"{key}=no\n", "") for key in keys),
            *(SLEEP_SETTINGS.replace(f"{key}=no", f"{key}=yes") for key in keys),
            "[Sleep]\n",
        ):
            with self.subTest(broken=broken):
                write(sleeping, broken)
                self.refused("must not suspend")
        write(sleeping, SLEEP_SETTINGS)
        image.check_contract(self.root)
        later = self.root / "etc/systemd/sleep.conf.d/90-later.conf"
        write(later, "[Sleep]\nAllowHibernation=yes\n")
        self.refused("must not suspend")
        later.unlink()
        write(self.root / "usr/lib/systemd/sleep.conf", "[Sleep]\nAllowSuspend=yes\n")
        image.check_contract(self.root)
        write(self.root / "etc/systemd/sleep.conf", "[Sleep]\nAllowHybridSleep=yes\n")
        sleeping.unlink()
        self.refused("must not suspend")

    def test_the_keys_and_the_lid_that_would_sleep_do_nothing_and_the_power_key_powers_off(
        self,
    ) -> None:
        conf = self.root / "etc/systemd/logind.conf.d/10-deckarium.conf"
        for broken in (
            None,
            "[Login]\n",
            LOGIND_SETTINGS.replace("HandleLidSwitch=ignore", "#HandleLidSwitch=ignore"),
            LOGIND_SETTINGS.replace("HandleSuspendKey=ignore", "HandleSuspendKey=suspend"),
            LOGIND_SETTINGS.replace("HandleHibernateKey=ignore\n", ""),
        ):
            with self.subTest(broken=broken):
                conf.unlink(missing_ok=True)
                if broken is not None:
                    write(conf, broken)
                self.refused("logind's effective")
        write(conf, LOGIND_SETTINGS + "HandlePowerKey=ignore\n")
        self.refused("power key")
        write(conf, LOGIND_SETTINGS + "HandlePowerKey=poweroff\n")
        image.check_contract(self.root)

    def test_every_locale_of_the_languages_is_compiled_not_only_named(self) -> None:
        archive = self.root / "usr/lib/locale/locale-archive"
        original = archive.read_bytes()
        archive.write_bytes(original.replace(b"de_DE.utf8", b"de_DX.utf8"))
        self.refused("no compiled locale de_DE.UTF-8")
        archive.unlink()
        self.refused("no compiled locale")
        # The directory form of the same locales is as good.
        for locale in kernarium_system.LOCALES:
            folder = self.root / "usr/lib/locale" / locale.replace("UTF-8", "utf8")
            write(folder / "LC_CTYPE", "x")
        image.check_contract(self.root)
        (self.root / "usr/lib/locale/de_DE.utf8/LC_CTYPE").unlink()
        self.refused("no compiled locale de_DE.UTF-8")

    def test_every_zone_of_the_database_index_is_data_the_system_accepts(self) -> None:
        zoneinfo = self.root / "usr/share/zoneinfo"
        (zoneinfo / "Europe/Berlin").write_text("not data\n")
        self.refused("no time zone data for Europe/Berlin")
        (zoneinfo / "Europe/Berlin").unlink()
        self.refused("no time zone data for Europe/Berlin")
        write(zoneinfo / "Europe/Berlin", "TZif2\n")
        (zoneinfo / "UTC").unlink()
        self.refused("no time zone data for UTC")
        write(zoneinfo / "UTC", "TZif2\n")
        (zoneinfo / "tzdata.zi").write_text("# version 2026b\nL Europe/Berlin Alias/1\n")
        self.refused("names no zone")
        (zoneinfo / "tzdata.zi").unlink()
        self.refused("lacks the time zone index")

    def test_an_enabled_unit_is_a_link_to_its_unit_file_in_the_image(self) -> None:
        name = "steam-gaming.service"
        link = self.root / "etc/systemd/system/graphical.target.wants" / name
        original = os.readlink(link)
        link.unlink()
        write(link, "")
        self.refused("is not a link")
        link.unlink()
        link.symlink_to("/usr/lib/systemd/system/missing.service")
        self.refused("does not lead to a unit file")
        link.unlink()
        link.symlink_to(f"/usr/lib/systemd/system/{name}")
        self.refused("leads to no unit file")
        write(self.root / "usr/lib/systemd/system" / name, "[Unit]\n")
        image.check_contract(self.root)
        link.unlink()
        write(self.root / "elsewhere" / name, "[Unit]\n")
        link.symlink_to(f"/elsewhere/{name}")
        self.refused("does not lead to a unit file")
        link.unlink()
        link.symlink_to(f"../../../../../{name}")
        self.refused("leaves the image")
        link.unlink()
        link.symlink_to(original)
        (self.root / "etc/systemd/system" / name).unlink()
        write(self.root / "etc/systemd/system" / name, "")
        (self.root / "etc/systemd/system" / name).chmod(0o644)
        # The unit file itself is the overlay's, which the overlay check holds to its bytes.
        self.refused("overlay")

    def test_the_storage_stage_carries_the_policys_layout_numbers(self) -> None:
        loads = json.loads
        for constant, key in (
            ("SUPPORTED_MIN_LAYOUT", "supported_min_layout"),
            ("CURRENT_BREAKING_LAYOUT", "current_breaking_layout"),
            ("CURRENT_REVISION", "current_revision"),
        ):
            with self.subTest(constant=constant):

                def changed(text, *args, key=key, **options):
                    document = loads(text, *args, **options)
                    if isinstance(document, dict) and key in document:
                        document[key] += 1
                    return document

                with mock.patch.object(image.json, "loads", changed):
                    self.refused(f"{constant} is not the disk policy's")
        image.check_contract(self.root)

    def test_the_os_release_may_be_a_link_inside_the_image(self) -> None:
        release = self.root / "etc/os-release"
        target = self.root / "usr/lib/os-release"
        release.rename(target)
        release.symlink_to("../usr/lib/os-release")
        image.check_contract(self.root)
        target.write_text("ID=debian\n")
        self.refused("the image is not Arch Linux")

    def test_the_home_skeleton_links_steam(self) -> None:
        (self.root / image.HOME_PATHS[1] / ".steam/steam").unlink()
        self.refused("home skeleton")

    def test_the_home_skeleton_is_what_useradd_copies_from_etc_skel(self) -> None:
        # Without /proc in its root, useradd reports EBADF for the skeleton files, copies them
        # empty or not at all, and still exits 0; the audit compares the copy with the original.
        image.check_contract(self.root)
        for name in (".bash_logout", ".bash_profile", ".bashrc"):
            with self.subTest(name=name):
                copy = self.root / image.HOME_PATHS[1] / name
                original = copy.read_bytes()
                copy.write_bytes(b"")
                self.refused(f"home skeleton's {name} is not /etc/skel's")
                copy.unlink()
                self.refused(f"home skeleton's {name} is not /etc/skel's")
                copy.symlink_to("/etc/skel/" + name)
                self.refused(f"home skeleton's {name} is not /etc/skel's")
                copy.unlink()
                copy.write_bytes(original)
        write(self.root / "etc/skel/.config", "a file the package ships and the home lacks")
        self.refused("home skeleton's .config is not /etc/skel's")
        (self.root / "etc/skel/.config").unlink()
        shutil.rmtree(self.root / "etc/skel")
        self.refused("no /etc/skel")


def shutdown_request() -> str:
    user, uid = "deck", 1000
    return (
        f"runuser -u {user} -- env HOME=/home/{user} XDG_RUNTIME_DIR=/run/user/{uid} "
        "/usr/local/bin/steam -shutdown"
    )


def run_steam_shutdown(
    case: unittest.TestCase,
    progress: Path,
    *,
    helper: bool,
    polls: int,
    top_down_status: int = 0,
    compositor_polls: int = 0,
) -> list[str]:
    """Run steam-shutdown against stand-ins for its commands and the given progress directory.

    The stand-in `pgrep` finds the web helper while `helper` is set, then finds the client
    `polls` more times, and finds the compositor `compositor_polls` times. The result is the
    commands the script ran.
    """
    script = (OVERLAY / "usr/local/libexec/steam-shutdown").read_text()
    marker_directory = str(kernarium_markers.STEAM_PROGRESS)
    case.assertIn(f"{marker_directory}/{kernarium_markers.CLIENT_SHOWN}", script)
    directory = Path(case.enterContext(tempfile.TemporaryDirectory())).resolve()
    if helper:
        (directory / "helper").touch()
    (directory / "polls").write_text(f"{polls}\n")
    (directory / "compositor-polls").write_text(f"{compositor_polls}\n")
    stubs = directory / "bin"
    stubs.mkdir()
    bodies = {
        "id": "echo 1000",
        "pgrep": "\n".join(
            [
                f'case "$*" in *steamwebhelper*) [ -e "{directory}/helper" ]; exit;; esac',
                f'counter="{directory}/polls"',
                f'case "$*" in *gamescope-wl*) counter="{directory}/compositor-polls";; esac',
                'n=$(cat "$counter"); [ "$n" -gt 0 ] || exit 1',
                'echo $((n - 1)) > "$counter"',
            ]
        ),
        "pkill": 'echo "pkill $*" >> "$LOG"',
        "timeout": (
            'echo "timeout $*" >> "$LOG"\n'
            'if [ "$1" = "-k" ]; then\n'
            f"    [ {top_down_status} -eq 0 ] || exit {top_down_status}\n"
            "    shift 3\n"
            "else\n"
            "    shift\n"
            "fi\n"
            'exec "$@"'
        ),
        "runuser": 'echo "runuser $*" >> "$LOG"',
        "sleep": 'echo "sleep $*" >> "$LOG"',
    }
    for name, body in bodies.items():
        (stubs / name).write_text(f"#!/bin/sh\n{body}\n")
        (stubs / name).chmod(0o755)
    path = directory / "steam-shutdown"
    path.write_text(script.replace(marker_directory, str(progress)))
    log = directory / "log"
    # A launcher test has replaced Popen by its scripted Steam; this is a real shell.
    with mock.patch.object(subprocess, "Popen", real_popen):
        result = subprocess.run(
            ["sh", str(path)],
            env={"PATH": f"{stubs}:/usr/bin:/bin", "LOG": str(log)},
            capture_output=True,
            text=True,
            timeout=30,
        )
    case.assertEqual((result.returncode, result.stdout, result.stderr), (0, "", ""))
    return log.read_text().splitlines() if log.exists() else []


class Overlay(unittest.TestCase):
    def gaming_unit_settings(self) -> dict[str, dict[str, list[str]]]:
        """The unit's directives by section, with an empty ExecStartPre= resetting the list."""
        sections: dict[str, dict[str, list[str]]] = {}
        directives: dict[str, list[str]] = {}
        for line in (OVERLAY / SESSION_UNIT).read_text().splitlines():
            line = line.strip()
            if not line or line.startswith(("#", ";")):
                continue
            if line.startswith("[") and line.endswith("]"):
                directives = sections.setdefault(line[1:-1], {})
                continue
            key, value = (part.strip() for part in line.split("=", 1))
            assignments = directives.setdefault(key, [])
            if key == "ExecStartPre" and not value:
                assignments.clear()
            else:
                assignments.append(value)
        return sections

    def gaming_pre_steps(self) -> tuple[str, str]:
        """The seat step and the supervisor step among the unit's ExecStartPre lines, found by purpose."""
        pre = self.gaming_unit_settings().get("Service", {}).get("ExecStartPre", [])
        seat = [step for step in pre if "kernarium-session clear-seat" in step]
        supervisor = [step for step in pre if "kernarium-steam.py --stop" in step]
        self.assertEqual((len(seat), len(supervisor)), (1, 1), pre)
        self.assertLess(pre.index(seat[0]), pre.index(supervisor[0]), "the seat is cleared first")
        return seat[0], supervisor[0]

    def test_the_gaming_session_restarts_failures_with_a_start_limit_and_a_free_lock(self) -> None:
        sections = self.gaming_unit_settings()
        for section, key, value in (
            ("Unit", "StartLimitIntervalSec", "300"),
            ("Unit", "StartLimitBurst", "3"),
            ("Service", "Restart", "on-failure"),
            ("Service", "RestartSec", "2"),
            # The directory holding the supervisor's lock outlives a stop: a replacement start must
            # lock the file an old supervisor still holds, not one made in a directory systemd removed.
            ("Service", "RuntimeDirectoryPreserve", "yes"),
        ):
            with self.subTest(section=section, key=key):
                self.assertEqual(sections.get(section, {}).get(key, [])[-1:], [value])
        progress = session_launcher.STEAM_PROGRESS
        self.assertEqual(sections["Service"]["RuntimeDirectory"][-1:], [progress.name])
        _seat, supervisor = self.gaming_pre_steps()
        # A leading '+' runs the step as root; a '-' would forgive its failure, and a start whose
        # lock stays busy has to fail so that Restart= tries again within the start limit.
        prefix = re.match(r"[-+!@:]*", supervisor)[0]
        self.assertIn("+", prefix)
        self.assertNotIn("-", prefix)
        for path in (session_launcher.SUPERVISOR_PID, session_launcher.SUPERVISOR_LOCK):
            self.assertIn(str(progress / path), supervisor)
        # The wait for the lock is a start step. A stop waits for nothing of the supervisor's.
        for key in ("ExecStop", "ExecStopPost", "ExecReload"):
            for command in sections["Service"].get(key, []):
                with self.subTest(key=key, command=command):
                    self.assertNotIn("flock", command)
                    self.assertNotIn(session_launcher.SUPERVISOR_LOCK, command)

    def run_lock_wait(
        self, directory: Path, *, pid: bool, lock: bool, stop_rc: int, flock_rc: int
    ) -> tuple[int, list[str]]:
        """Run the unit's second pre-start step against stand-ins for timeout and flock."""
        progress = session_launcher.STEAM_PROGRESS
        words = shlex.split(self.gaming_pre_steps()[1].lstrip("-+!@:"))
        self.assertEqual(words[:2], ["/bin/sh", "-c"])
        run = directory / "run"
        run.mkdir()
        bin_dir = directory / "bin"
        bin_dir.mkdir()
        log = directory / "calls"
        for name, rc in (("timeout", stop_rc), ("flock", flock_rc)):
            stub = bin_dir / name
            stub.write_text(f'#!/bin/sh\necho "{name} $*" >> {log}\nexit {rc}\n')
            stub.chmod(0o755)
        script = (
            words[2]
            .replace(str(progress), str(run))
            .replace("/usr/bin/flock", str(bin_dir / "flock"))
        )
        if pid:
            (run / "supervisor.pid").touch()
        if lock:
            (run / "supervisor.lock").touch()
        result = subprocess.run(
            ["/bin/sh", "-c", script],
            env={"PATH": f"{bin_dir}:/usr/bin:/bin"},
            capture_output=True,
            text=True,
            timeout=30,
        )
        calls = log.read_text().splitlines() if log.exists() else []
        self.assertEqual(
            sorted(path.name for path in run.iterdir()),
            sorted(
                name
                for name, present in (("supervisor.pid", pid), ("supervisor.lock", lock))
                if present
            ),
            "the step makes no file: a lock made by root would lock the session out",
        )
        return result.returncode, [call.replace(str(run), "<run>") for call in calls]

    def test_the_lock_wait_stops_a_stale_supervisor_then_requires_the_lock(self) -> None:
        cases = (
            # (pid file, lock file, stop rc, flock rc) -> (exit, calls)
            ((False, False, 0, 0), (0, [])),
            ((False, True, 0, 0), (0, ["flock -w 12 -F <run>/supervisor.lock /bin/true"])),
            (
                (True, True, 0, 0),
                (
                    0,
                    [
                        "timeout -k 1 10 python3 -B /usr/local/libexec/kernarium-steam.py --stop",
                        "flock -w 12 -F <run>/supervisor.lock /bin/true",
                    ],
                ),
            ),
            (
                (True, True, 124, 0),
                (
                    0,
                    [
                        "timeout -k 1 10 python3 -B /usr/local/libexec/kernarium-steam.py --stop",
                        "flock -w 12 -F <run>/supervisor.lock /bin/true",
                    ],
                ),
            ),
            (
                (True, True, 0, 1),
                (
                    1,
                    [
                        "timeout -k 1 10 python3 -B /usr/local/libexec/kernarium-steam.py --stop",
                        "flock -w 12 -F <run>/supervisor.lock /bin/true",
                    ],
                ),
            ),
            # A stop that failed or timed out does not excuse a lock that stays busy: the start fails.
            (
                (True, True, 124, 1),
                (
                    1,
                    [
                        "timeout -k 1 10 python3 -B /usr/local/libexec/kernarium-steam.py --stop",
                        "flock -w 12 -F <run>/supervisor.lock /bin/true",
                    ],
                ),
            ),
        )
        for (pid, lock, stop_rc, flock_rc), expected in cases:
            with (
                self.subTest(pid=pid, lock=lock, stop_rc=stop_rc, flock_rc=flock_rc),
                tempfile.TemporaryDirectory() as folder,
            ):
                self.assertEqual(
                    self.run_lock_wait(
                        Path(folder), pid=pid, lock=lock, stop_rc=stop_rc, flock_rc=flock_rc
                    ),
                    expected,
                )

    def test_progress_has_its_own_reporter_and_neither_client_nor_compositor_stdout(self) -> None:
        units = OVERLAY / "etc/systemd/system"
        unit = (units / "steam-gaming.service").read_text()
        self.assertIn("\nStandardOutput=journal\n", unit)
        self.assertIn("\nStandardError=journal\n", unit)
        reporter = (units / "kernarium-steam-progress.service").read_text()
        self.assertIn("\nStandardOutput=file:/dev/console\n", reporter)
        watcher = (units / "kernarium-steam-progress.path").read_text()
        for stage in ("steam-starting", kernarium_markers.STEAM_STATUS, "steam-ready"):
            self.assertIn(f"PathExists={kernarium_markers.STEAM_PROGRESS / stage}", watcher)
        self.assertIn(
            "kernarium-steam-progress.path",
            (ROOT / PRODUCER / "enabled-units.txt").read_text().splitlines(),
        )

    def test_reference_marker_reader_handles_prompt_fragments_and_plain_lookalikes(self) -> None:
        with tempfile.TemporaryFile() as console:
            kernarium_markers.emit("stage steam-starting", console.fileno())
            console.seek(0)
            frame = console.read()
        chunks = (
            b"DECKARIUM stage steam-ready\r\n$ ",
            frame[:8],
            frame[8:17],
            frame[17:] + b"\x1eDECKARIUM invalid\x1f",
        )
        allowed = {
            b"DECKARIUM stage " + stage
            for stage in (b"game-disk-ready", b"steam-starting", b"steam-ready")
        }
        allowed |= {
            b"DECKARIUM disk-growth " + result for result in (b"grown", b"unchanged", b"refused")
        }
        partial = None
        found = []
        for chunk in chunks:
            for byte in chunk:
                if byte == 0x1E:
                    partial = bytearray()
                elif byte == 0x1F:
                    if partial is not None and bytes(partial) in allowed:
                        found.append(bytes(partial))
                    partial = None
                elif partial is not None:
                    partial.append(byte)
                    if len(partial) > max(map(len, allowed)):
                        partial = None
        self.assertEqual(found, [b"DECKARIUM stage steam-starting"])

    def test_a_crash_leaves_no_dump_and_is_not_piped_to_systemd_coredump(self) -> None:
        """The file has the name of the one systemd-coredump ships, so /etc replaces it; the pattern is Debian's."""
        settings = OVERLAY / "etc/sysctl.d/50-coredump.conf"
        lines = [
            line.strip()
            for line in settings.read_text().splitlines()
            if line.strip() and not line.startswith("#")
        ]
        self.assertEqual(lines, ["kernel.core_pattern=core"])

    def test_the_sessions_give_their_programs_no_core_to_write(self) -> None:
        """A core limit above zero in a session leaves a dump behind: the pattern alone does not prevent it."""
        for unit, section, setting in (
            (SESSION_UNIT, "Service", "LimitCORE"),
            ("etc/systemd/system/kernarium-desktop.service", "Service", "LimitCORE"),
            ("etc/systemd/system/steam-shutdown.service", "Service", "LimitCORE"),
            # PipeWire and WirePlumber are services of the user's manager.
            ("etc/systemd/user.conf.d/10-kernarium-no-core.conf", "Manager", "DefaultLimitCORE"),
        ):
            with self.subTest(unit):
                body = (
                    (OVERLAY / unit).read_text().split(f"\n[{section}]\n", 1)[1].split("\n[", 1)[0]
                )
                self.assertEqual(
                    [line for line in body.splitlines() if "LimitCORE" in line.split("#")[0]],
                    [f"{setting}=0"],
                )

    def test_the_input_rules_cover_uinput_and_hidraw_for_the_input_group(self) -> None:
        rules = (OVERLAY / "etc/udev/rules.d/70-uml-steam-input.rules").read_text()
        self.assertIn('KERNEL=="uinput"', rules)
        self.assertIn('SUBSYSTEM=="hidraw"', rules)
        self.assertEqual(rules.count('GROUP="input"'), 2)
        self.assertEqual(rules.count('GROUP="input", MODE="0660"'), 2)

    def test_only_the_relays_group_can_open_uhid_after_udev(self) -> None:
        rules = (OVERLAY / "etc/udev/rules.d/70-uml-steam-input.rules").read_text()
        self.assertIn(
            'KERNEL=="uhid", SUBSYSTEM=="misc", GROUP="uhid", MODE="0660", TAG+="systemd", '
            'ENV{SYSTEMD_WANTS}+="kernarium-gamepad.service"',
            rules,
        )
        unit = (OVERLAY / "etc/systemd/system/kernarium-gamepad.service").read_text()
        for line in (
            "User=kernarium-gamepad",
            "Group=uhid",
            "After=dev-uhid.device",
            "BindsTo=dev-uhid.device",
            "ExecStart=/usr/local/libexec/kernarium-gamepad",
            "CapabilityBoundingSet=",
            "DevicePolicy=closed",
            "DeviceAllow=/dev/uhid rw",
        ):
            self.assertIn(line, unit.splitlines())

    def test_builder_binds_shared_source_read_only_before_chroot(self) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        builder = directory / "builder"
        for name in ("mnt", "dev", "proc"):
            (builder / name).mkdir(parents=True)
        source = directory / "read only sources"
        source.mkdir()
        fake_bin = directory / "bin"
        log = directory / "commands"
        for name, program in {
            "sudo": 'shift; exec "$@"',
            "unshare": 'while [ "$1" != -- ]; do shift; done\nshift\nexec "$@"',
            "mount": 'printf "%s\\n" "$*" >> "$COMMAND_LOG"',
            "chroot": 'printf "chroot %s\\n" "$*" >> "$COMMAND_LOG"',
        }.items():
            path = fake_bin / name
            write(path, f"#!/bin/sh\n{program}\n")
            path.chmod(0o755)
        subprocess.run(
            [
                "bash",
                str(ROOT / PRODUCER / "relay/run-in-builder.sh"),
                str(builder),
                str(source),
                "/usr/bin/build",
            ],
            env={**os.environ, "PATH": f"{fake_bin}:{os.environ['PATH']}", "COMMAND_LOG": str(log)},
            check=True,
            timeout=10,
        )
        self.assertEqual(
            log.read_text().splitlines(),
            [
                f"--bind {source} {builder}/mnt",
                f"-o remount,bind,ro {builder}/mnt",
                f"--rbind /dev {builder}/dev",
                f"--make-rslave {builder}/dev",
                f"chroot {builder} /usr/bin/build",
            ],
        )

    def test_the_shutdown_unit_stops_before_the_session_and_outlasts_the_script(self) -> None:
        unit = (OVERLAY / "etc/systemd/system/steam-shutdown.service").read_text()
        self.assertIn("After=steam-gaming.service", unit)
        self.assertIn("RemainAfterExit=yes", unit)
        self.assertIn("ExecStop=/usr/local/libexec/steam-shutdown", unit)
        script = (OVERLAY / "usr/local/libexec/steam-shutdown").read_text()
        # 25 seconds for the request, up to 15 more (30 polls of half a second) for the process to leave,
        # up to 10 for the supervisor stop and 4 (8 polls) for the compositor to follow.
        self.assertIn("timeout 25", script)
        self.assertIn("-lt 30", script)
        self.assertIn("timeout -k 1 9", script)
        self.assertIn('"$waited" -ge 8', script)
        self.assertTrue(script.rstrip().endswith("exit 0"))
        timeout = int(unit.split("TimeoutStopSec=")[1].split()[0])
        self.assertGreater(timeout, 25 + 30 * 0.5 + 10 + 8 * 0.5)

    def test_the_shutdown_runs_in_order_ask_wait_supervisor_compositor_then_the_scope_signals(
        self,
    ) -> None:
        # Systemd stops in the reverse of its start order: the scope that holds the session is
        # ordered before the shutdown unit, which follows the session unit, so it is stopped last.
        dropin = (
            OVERLAY / "etc/systemd/system/session-.scope.d/10-steam-shutdown.conf"
        ).read_text()
        self.assertIn("\n[Unit]\nBefore=steam-shutdown.service\n", dropin)
        unit = (OVERLAY / "etc/systemd/system/steam-shutdown.service").read_text()
        self.assertIn("\nAfter=steam-gaming.service\n", unit)
        script = (OVERLAY / "usr/local/libexec/steam-shutdown").read_text()
        steps = (
            "/usr/local/bin/steam -shutdown",
            "-lt 30",
            "kernarium-steam.py --stop",
            "-x gamescope-wl",
            "pkill -KILL -u",
        )
        positions = [script.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions), steps)

    @unittest.skipUnless(
        (ROOT / "Deckarium/DeckariumTests/RunSteamSmokeTests.swift").exists(),
        "Deckarium is its own repository, checked out at Deckarium/",
    )
    def test_the_login_scope_that_holds_the_session_stops_after_the_request_and_soon_after(
        self,
    ) -> None:
        # The session's processes run in the login scope, not in steam-gaming.service, so the
        # unit order alone does not put the request before the signals: the scope is ordered too.
        dropin = (
            OVERLAY / "etc/systemd/system/session-.scope.d/10-steam-shutdown.conf"
        ).read_text()
        self.assertIn("\n[Unit]\nBefore=steam-shutdown.service\n", dropin)
        scope = int(dropin.split("[Scope]")[1].split("TimeoutStopSec=")[1].split()[0])
        unit = (OVERLAY / "etc/systemd/system/steam-shutdown.service").read_text()
        request = int(unit.split("TimeoutStopSec=")[1].split()[0])
        smoke = (ROOT / "Deckarium/DeckariumTests/RunSteamSmokeTests.swift").read_text()
        teardown = re.search(
            r"let shutdown = ContinuousClock.Instant.now.advanced\(by: \.seconds\((\d+)\)\)",
            smoke,
        )
        self.assertIsNotNone(teardown)
        self.assertGreaterEqual(int(teardown[1]) - (request + scope), 10)

    def shutdown_script(self, *, shown: bool, helper: bool, polls: int) -> list[str]:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        if shown:
            (directory / kernarium_markers.CLIENT_SHOWN).touch()
        return run_steam_shutdown(self, directory, helper=helper, polls=polls)

    def test_the_shutdown_request_goes_only_to_a_client_that_has_shown_big_picture(self) -> None:
        # Before that the client is fetching, updating or starting, and a request would start a
        # second client; the session's own stop ends it. Once the helper is gone nothing is left to ask.
        for shown, helper in ((False, False), (False, True), (True, False)):
            with self.subTest(shown=shown, helper=helper):
                self.assertEqual(self.shutdown_script(shown=shown, helper=helper, polls=0), [])
        request = shutdown_request()
        self.assertEqual(
            self.shutdown_script(shown=True, helper=True, polls=0),
            [f"timeout 25 {request}", request],
        )

    def test_the_shutdown_script_waits_for_the_client_to_leave_and_gives_up_after_15_seconds(
        self,
    ) -> None:
        for polls, sleeps in ((3, 3), (1000, 30)):
            with self.subTest(polls=polls):
                ran = self.shutdown_script(shown=True, helper=True, polls=polls)
                self.assertEqual(ran.count("sleep 0.5"), sleeps)

    def test_shutdown_stops_the_supervisor_after_any_client_request_and_wait(self) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (directory / "supervisor.pid").touch()
        stop = "runuser -u deck -- /usr/bin/python3 -B /usr/local/libexec/kernarium-steam.py --stop"
        top_down = [f"timeout -k 1 9 {stop}", stop]
        self.assertEqual(run_steam_shutdown(self, directory, helper=False, polls=0), top_down)
        (directory / kernarium_markers.CLIENT_SHOWN).touch()
        request = shutdown_request()
        self.assertEqual(
            run_steam_shutdown(self, directory, helper=True, polls=2),
            [f"timeout 25 {request}", request, "sleep 0.5", "sleep 0.5", *top_down],
        )
        self.assertEqual(run_steam_shutdown(self, directory, helper=False, polls=0), top_down)

    def test_shutdown_gives_the_compositor_four_seconds_after_the_client_and_then_ends_it(
        self,
    ) -> None:
        # The compositor's seat release can wait out a 25 second D-Bus timeout after logind has
        # answered; with the client gone, it is ended 4 seconds after the supervisor stop.
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (directory / "supervisor.pid").touch()
        (directory / kernarium_markers.CLIENT_SHOWN).touch()
        request = shutdown_request()
        stop = "runuser -u deck -- /usr/bin/python3 -B /usr/local/libexec/kernarium-steam.py --stop"
        asked = [f"timeout 25 {request}", request, "sleep 0.5", f"timeout -k 1 9 {stop}", stop]
        kill = "pkill -KILL -u deck -x gamescope-wl"
        for left in (0, 3, 8):
            with self.subTest(compositor_polls=left):
                ran = run_steam_shutdown(
                    self, directory, helper=True, polls=1, compositor_polls=left
                )
                self.assertEqual(ran, [*asked, *["sleep 0.5"] * left])
        ran = run_steam_shutdown(self, directory, helper=True, polls=1, compositor_polls=1000)
        self.assertEqual(ran, [*asked, *["sleep 0.5"] * 8, kill])
        # A client that did not leave keeps its compositor for the scope stop to signal.
        ran = run_steam_shutdown(self, directory, helper=True, polls=1000, compositor_polls=1000)
        self.assertEqual(ran.count("sleep 0.5"), 30)
        self.assertNotIn(kill, ran)
        # With no client to ask the compositor is still waited for, after the supervisor stop.
        (directory / kernarium_markers.CLIENT_SHOWN).unlink()
        ran = run_steam_shutdown(self, directory, helper=False, polls=0, compositor_polls=1000)
        self.assertEqual(ran, [*asked[3:], *["sleep 0.5"] * 8, kill])

    def test_shutdown_returns_success_for_the_scope_stop_when_the_helper_times_out(self) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (directory / "supervisor.pid").touch()
        ran = run_steam_shutdown(self, directory, helper=False, polls=0, top_down_status=124)
        self.assertEqual(len(ran), 1)
        self.assertTrue(ran[0].startswith("timeout -k 1 9 runuser "), ran)

    def test_the_enabled_units_are_the_overlays_or_systemds(self) -> None:
        units = [
            line.strip()
            for line in (ROOT / PRODUCER / "enabled-units.txt").read_text().splitlines()
            if line.strip() and not line.startswith("#")
        ]
        self.assertEqual(len(units), len(set(units)))
        for unit in units:
            if not unit.startswith("systemd-") and unit != "NetworkManager.service":
                self.assertTrue((OVERLAY / "etc/systemd/system" / unit).is_file(), unit)

    def test_the_launcher_asks_for_the_pointer_only_after_big_picture_is_visible(self) -> None:
        source = (OVERLAY / LAUNCHER).read_text()
        loop = source[source.index("if not visible and big_picture_visible():") :]
        self.assertLess(loop.index("visible = True"), loop.index("centre_parked_pointer()"))
        self.assertIn("POINTER_SETTLE_SECONDS", loop)

    def test_the_hosts_tablet_is_classified_as_a_touchscreen(self) -> None:
        rules = (OVERLAY / "etc/udev/rules.d/70-uml-vnc-tablet.rules").read_text()
        for word in (
            'ATTRS{name}=="Darwin UML VNC Tablet"',
            'ENV{ID_INPUT_MOUSE}=""',
            'ENV{ID_INPUT_TOUCHSCREEN}="1"',
        ):
            self.assertIn(word, rules)

    def test_the_runtimes_absolute_pointer_is_kept_from_libinput(self) -> None:
        rules = (OVERLAY / "etc/udev/rules.d/70-uml-kernarium-pointer.rules").read_text()
        self.assertEqual(
            [line for line in rules.splitlines() if not line.startswith("#")],
            [
                'ACTION=="add|change", SUBSYSTEM=="input", ATTRS{name}=="Kernarium Pointer", '
                'ENV{LIBINPUT_IGNORE_DEVICE}="1"'
            ],
        )
        self.assertTrue(rules.startswith("# SPDX-License-Identifier: GPL-2.0-or-later\n"))

    def test_the_battery_service_takes_upowers_place(self) -> None:
        unit = (OVERLAY / "etc/systemd/system/upower.service").read_text().splitlines()
        for line in (
            "Type=dbus",
            "BusName=org.freedesktop.UPower",
            "User=kernarium-battery",
            "After=kernarium-battery.socket",
            "Wants=kernarium-battery.socket",
            "CapabilityBoundingSet=",
            "RestrictAddressFamilies=AF_UNIX AF_VSOCK",
            "ProtectSystem=strict",
            "ExecStart=/usr/local/libexec/kernarium-battery",
        ):
            self.assertIn(line, unit)
        # The bus and the socket start it: nothing enables it by a target.
        self.assertNotIn("[Install]", unit)
        socket = image.parse_settings(
            (OVERLAY / "etc/systemd/system/kernarium-battery.socket").read_text()
        )
        state = (ROOT / PRODUCER / "battery/battery_state.hpp").read_text()
        port = re.search(r"vsockPort = (\d+);", state).group(1)
        self.assertEqual(socket[("Socket", "ListenStream")], f"vsock::{port}")
        self.assertEqual(socket[("Socket", "Service")], "upower.service")
        self.assertEqual(socket[("Install", "WantedBy")], "sockets.target")
        units = (ROOT / PRODUCER / "enabled-units.txt").read_text().splitlines()
        self.assertIn("kernarium-battery.socket", units)
        self.assertNotIn("upower.service", units)
        policy = ElementTree.fromstring(
            (OVERLAY / "etc/dbus-1/system.d/org.freedesktop.UPower.conf").read_text()
        )
        self.assertEqual(
            [
                (entry.get("user"), [(rule.tag, rule.attrib) for rule in entry])
                for entry in policy.findall("policy")
            ],
            [("kernarium-battery", [("allow", {"own": "org.freedesktop.UPower"})])],
        )

    def test_a_release_lists_the_battery_service_among_its_inputs(self) -> None:
        # The application feeds a battery only to an image whose manifest has this entry.
        rows = (ROOT / PRODUCER / "metadata/input-paths.tsv").read_text().splitlines()
        self.assertEqual(
            [row.split("\t")[:2] for row in rows if "\ttools/rootfs/steam-x86_64/battery\t" in row],
            [["input", "tools/rootfs/steam-x86_64/battery"]],
        )

    def test_the_build_compiles_the_battery_service_and_makes_its_account(self) -> None:
        build = (ROOT / PRODUCER / "build.sh").read_text()
        self.assertIn(
            "in_root useradd --system --user-group --no-create-home --home-dir /nonexistent \\\n"
            "\t--shell /usr/bin/nologin kernarium-battery\n",
            build,
        )
        self.assertIn("cmake --preset steam-sdk -B /battery-build", build)
        self.assertIn(
            '"$builder/battery-build/kernarium-battery" "$root/usr/local/libexec/kernarium-battery"',
            build,
        )
        # A library the image lacks stops the build.
        self.assertIn(
            "if grep -q 'not found' \"$work_dir/kernarium-battery.ldd\"; then\n\tfail ", build
        )

    def test_the_text_service_is_the_hosts_alone_and_keeps_nothing(self) -> None:
        unit = (OVERLAY / "etc/systemd/system/kernarium-text.service").read_text().splitlines()
        for line in (
            "User=deck",
            "ExecStart=/usr/local/libexec/kernarium-text",
            "ExecStopPost=/usr/local/libexec/kernarium-text --restore",
            "StandardOutput=null",
            "StandardError=null",
            "LimitCORE=0",
            "NoNewPrivileges=yes",
            "CapabilityBoundingSet=",
            "RestrictAddressFamilies=AF_UNIX AF_VSOCK",
            "ProtectSystem=strict",
        ):
            self.assertIn(line, unit)
        # Its socket starts it: nothing enables it by a target.
        self.assertNotIn("[Install]", unit)
        socket = image.parse_settings(
            (OVERLAY / "etc/systemd/system/kernarium-text.socket").read_text()
        )
        # A stop waits for a slow Xwayland as long as the service itself does.
        typing = (ROOT / PRODUCER / "text/text_typing.hpp").read_text()
        waits = sum(
            int(re.search(rf"{name}\{{(\d+)\}};", typing).group(1))
            for name in ("stepLimit", "backlogLimit")
        )
        service = image.parse_settings(
            (OVERLAY / "etc/systemd/system/kernarium-text.service").read_text()
        )
        self.assertGreater(int(service[("Service", "TimeoutStopSec")]), waits)
        protocol = (ROOT / PRODUCER / "text/text_protocol.hpp").read_text()
        port = re.search(r"vsockPort = (\d+);", protocol).group(1)
        self.assertEqual(socket[("Socket", "ListenStream")], f"vsock::{port}")
        self.assertEqual(socket[("Install", "WantedBy")], "sockets.target")
        units = (ROOT / PRODUCER / "enabled-units.txt").read_text().splitlines()
        self.assertIn("kernarium-text.socket", units)
        self.assertNotIn("kernarium-text.service", units)
        entry = (OVERLAY / "usr/share/applications/kernarium-text.desktop").read_text().splitlines()
        self.assertIn("Exec=/usr/local/libexec/kernarium-text", entry)

    def test_a_release_lists_the_text_service_among_its_inputs(self) -> None:
        # The application asks for a text's field only of an image whose manifest has this entry.
        rows = (ROOT / PRODUCER / "metadata/input-paths.tsv").read_text().splitlines()
        self.assertEqual(
            [row.split("\t")[:2] for row in rows if "\ttools/rootfs/steam-x86_64/text\t" in row],
            [["input", "tools/rootfs/steam-x86_64/text"]],
        )

    def test_the_build_compiles_the_text_service(self) -> None:
        build = (ROOT / PRODUCER / "build.sh").read_text()
        self.assertIn("cmake --preset steam-sdk -B /text-build", build)
        self.assertIn(
            '"$builder/text-build/kernarium-text" "$root/usr/local/libexec/kernarium-text"', build
        )
        # A library the image lacks stops the build.
        self.assertIn(
            "if grep -q 'not found' \"$work_dir/kernarium-text.ldd\"; then\n\tfail ", build
        )

    def test_the_gamepad_relay_does_not_need_target_enablement(self) -> None:
        text = (ROOT / PRODUCER / "enabled-units.txt").read_text()
        self.assertNotIn("kernarium-gamepad.service", text.splitlines())

    def test_the_shared_relay_actually_compiles_with_the_linux_compatibility_headers(self) -> None:
        shared = ROOT / "android/lineage-24/overlay/gamepad"
        compat = ROOT / PRODUCER / "relay/compat"
        command = [
            "c++",
            "-std=c++20",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsyntax-only",
            "-I",
            str(compat),
        ]
        if sys.platform != "linux":
            command += ["-I", str(Path(__file__).with_name("steam_relay_uapi"))]
        subprocess.run(
            [*command, str(shared / "Relay.cpp"), str(shared / "main.cpp")], check=True, timeout=30
        )

    def test_the_build_gives_the_overlay_to_root_not_to_the_checkouts_owner(self) -> None:
        build = (ROOT / PRODUCER / "build.sh").read_text()
        self.assertIn('cp -a --no-preserve=ownership "$here/overlay/." "$root/"', build)

    def test_the_build_runs_the_account_tools_where_proc_is_mounted(self) -> None:
        # In a bare chroot shadow's useradd reports EBADF for /etc/skel's files and exits 0.
        build = (ROOT / PRODUCER / "build.sh").read_text()
        self.assertNotRegex(
            build, r"chroot \"\$root\" (useradd|groupadd|usermod|passwd|locale-gen)"
        )
        for tool in ("useradd -m", "groupadd", "usermod", "passwd -d", "locale-gen"):
            self.assertTrue(re.search(rf"(?m)^\s*in_root {tool}", build), tool)
        self.assertIn('"$here/run-in-root.sh" "$root" "$@"', build)


class SupervisorStop(unittest.TestCase):
    """Publish and consume the handoff with Linux process records and stand-in pidfds."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.progress = self.directory / "progress"
        self.progress.mkdir()
        self.record = self.progress / "supervisor.pid"
        self.enterContext(mock.patch.object(session_launcher, "STEAM_PROGRESS", self.progress))
        read_text = Path.read_text

        def read_proc(path, *args, **kwargs):
            if path.parent.parent == Path("/proc"):
                path = self.directory / path.parent.name
            return read_text(path, *args, **kwargs)

        self.enterContext(mock.patch.object(Path, "read_text", read_proc))
        self.stat(71, "python ) three", 70, 300)
        self.stat(70, "gamescopereaper", 69, 200)

    def stat(self, pid: int, name: str, parent: int, start: int) -> None:
        fields = ["S", str(parent), *(["0"] * 17), str(start), "0"]
        (self.directory / str(pid)).write_text(f"{pid} ({name}) {' '.join(fields)}\n")

    def stop(self, exited: bool):
        calls = mock.Mock()
        calls.open_pidfd.side_effect = [8, 9]
        calls.poll.return_value = [(9, select.POLLIN)] if exited else []
        with (
            mock.patch.object(os, "pidfd_open", calls.open_pidfd, create=True),
            mock.patch.object(os, "close", calls.close),
            mock.patch.object(signal, "pidfd_send_signal", calls.signal, create=True),
            mock.patch.object(select, "poll", return_value=calls),
        ):
            session_launcher.stop_supervisor()
        return calls

    def test_the_supervisor_publishes_both_identities_atomically(self) -> None:
        self.record.write_text("old record\n")
        replace = Path.replace

        def check_replace(staged, destination):
            self.assertEqual(staged.read_text(), "71 300 70 200\n")
            self.assertEqual(self.record.read_text(), "old record\n")
            return replace(staged, destination)

        with (
            mock.patch.object(os, "getpid", return_value=71),
            mock.patch.object(Path, "replace", check_replace),
        ):
            session_launcher.publish_supervisor()
        self.assertEqual(self.record.read_text(), "71 300 70 200\n")
        self.assertEqual(list(self.progress.iterdir()), [self.record])

    def test_a_matching_record_signals_only_the_supervisor_and_waits_for_the_reaper(self) -> None:
        self.record.write_text("71 300 70 200\n")
        for exited in (True, False):
            with self.subTest(exited=exited):
                self.assertEqual(
                    self.stop(exited).mock_calls,
                    [
                        mock.call.open_pidfd(71),
                        mock.call.open_pidfd(70),
                        mock.call.register(9, select.POLLIN),
                        mock.call.signal(8, signal.SIGTERM),
                        mock.call.poll(9_000),
                        mock.call.close(9),
                        mock.call.close(8),
                    ],
                )

    def test_a_stale_identity_or_wrong_parent_never_gets_signalled(self) -> None:
        for record in ("71 299 70 200", "71 300 70 199", "71 300 68 200"):
            with self.subTest(record=record):
                self.record.write_text(record)
                self.stat(68, "gamescopereaper", 69, 200)
                calls = self.stop(exited=False)
                calls.signal.assert_not_called()
                calls.poll.assert_not_called()
                self.assertEqual(calls.close.call_args_list, [mock.call(9), mock.call(8)])

    def test_missing_or_invalid_records_fall_back_without_opening_any_pidfd(self) -> None:
        self.stop(exited=False).open_pidfd.assert_not_called()
        self.record.write_text("71 300\n")
        self.stop(exited=False).open_pidfd.assert_not_called()


REAL_ASK_TO_EXIT = session_launcher.ask_steam_to_exit
REAL_CLIENT_PROCESSES = session_launcher.client_processes
REAL_EXIT_REQUESTABLE = session_launcher.exit_requestable
REAL_SIGNAL_PROCESS = session_launcher.signal_process


class FontRule(unittest.TestCase):
    """The fontconfig rule that keeps Latin, Greek and Cyrillic out of the Japanese, Korean and Chinese font."""

    RULE = OVERLAY / "etc/fonts/conf.d/55-kernarium-noto-sans-first.conf"

    @staticmethod
    def applied(root: ElementTree.Element, families: list[str]) -> list[str]:
        """The family list of a pattern after the rule's matches, read as fontconfig reads them: a test that is
        `all` holds when every family is the string, `any` when one is; `prepend` puts the string first."""
        families = list(families)
        for match in root.findall("match"):
            assert match.get("target") == "pattern"
            holds = True
            for test in match.findall("test"):
                assert test.get("name") == "family" and test.get("compare", "eq") == "eq"
                wanted = test.findtext("string")
                found = [family == wanted for family in families]
                holds = holds and (all(found) if test.get("qual", "any") == "all" else any(found))
            if holds:
                for edit in match.findall("edit"):
                    assert edit.get("name") == "family"
                    text = edit.findtext("string")
                    families = (
                        [text, *families] if edit.get("mode") == "prepend" else [*families, text]
                    )
        return families

    def test_the_rule_ranks_noto_sans_first_for_the_generic_sans_serif_alone(self) -> None:
        root = ElementTree.parse(self.RULE).getroot()
        self.assertEqual(root.tag, "fontconfig")
        self.assertEqual(self.applied(root, ["sans-serif"])[0], "Noto Sans")
        # A request that names a family, or asks for another generic one, is the font of that name.
        for families in (
            ["monospace"],
            ["serif"],
            ["Hack", "sans-serif"],
            ["Source Han Sans", "sans-serif"],
            ["Foo"],
        ):
            with self.subTest(families):
                self.assertEqual(self.applied(root, families), families)

    def test_the_rule_beats_the_font_that_matches_the_language_and_nothing_else_changes(
        self,
    ) -> None:
        root = ElementTree.parse(self.RULE).getroot()
        (match,) = root.findall("match")
        self.assertEqual(match.get("target"), "pattern", "a font rule would not change the order")
        (edit,) = match.findall("edit")
        # Strong: a weak family ranks below the font whose language matches, which is how Source Han Sans
        # came first for Cyrillic under a Japanese locale. The weight and the language are left to the match.
        self.assertEqual(
            (edit.get("name"), edit.get("mode"), edit.get("binding")),
            ("family", "prepend", "strong"),
        )
        self.assertFalse(root.findall(".//*[@name='lang']") + root.findall(".//*[@name='weight']"))
        self.assertFalse(root.findall(".//*[@name='charset']"))

    def test_the_rule_carries_the_mark_by_which_the_launcher_knows_it_for_the_images_own(
        self,
    ) -> None:
        self.assertIn(session_launcher.FONT_RULE_MARK, self.RULE.read_text())
        self.assertEqual(session_launcher.FONT_RULE, Path("/etc/fonts/conf.d") / self.RULE.name)
        self.assertEqual(session_launcher.USER_FONT_RULES, ".config/fontconfig/conf.d")

    def test_the_launcher_copies_the_rule_byte_for_byte(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory)
            self.assertTrue(session_launcher.install_font_rule(home, self.RULE))
            copy = home / session_launcher.USER_FONT_RULES / self.RULE.name
            self.assertEqual(copy.read_bytes(), self.RULE.read_bytes())


class FontCacheRule(unittest.TestCase):
    """The fontconfig rule that keeps the font list of Steam's runtime in the person's home."""

    RULE = OVERLAY / "usr/share/uml-steam/fontconfig/56-kernarium-font-cache.conf"

    def test_the_rule_names_the_persons_cache_and_nothing_else(self) -> None:
        root = ElementTree.parse(self.RULE).getroot()
        self.assertEqual(root.tag, "fontconfig")
        (cachedir,) = root
        self.assertEqual(
            (cachedir.tag, cachedir.get("prefix"), cachedir.text), ("cachedir", "xdg", "fontconfig")
        )

    def test_the_launcher_knows_it_for_the_images_own_and_looks_where_the_image_has_it(
        self,
    ) -> None:
        self.assertIn(session_launcher.FONT_RULE_MARK, self.RULE.read_text())
        self.assertEqual(
            session_launcher.FONT_CACHE_RULE, Path("/") / self.RULE.relative_to(OVERLAY)
        )

    def test_it_is_no_rule_of_the_images_own_configuration(self) -> None:
        # fc-cache of the image would otherwise write the system's list into the home of whoever runs it.
        self.assertFalse(list((OVERLAY / "etc/fonts").rglob(self.RULE.name)))


class SessionLauncher(unittest.TestCase):
    """`main()` of the session launcher against a scripted Steam, a fake clock and a fake log."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.runtime = self.directory / "run"
        self.runtime.mkdir()
        self.progress = self.directory / "markers"
        self.progress.mkdir()
        self.enterContext(mock.patch.object(session_launcher, "STEAM_PROGRESS", self.progress))
        self.log = self.directory / ".local/share/Steam/logs/bootstrap_log.txt"
        self.log.parent.mkdir(parents=True)
        self.log.touch()
        self.crash_marker = self.log.parent.parent / ".crash"
        self.client = self.directory / ".local/share/Steam/steamrt64/steam"
        self.place_client()
        self.signalled: list[tuple[int, int]] = []
        self.clock = 0.0
        self.sleeps: list[tuple[float, str]] = []
        self.started: list[str] = []
        self.environments: list[dict[str, str]] = []
        self.commands: list[list[str]] = []
        self.runs: list[dict] = []
        self.visible_after: int | None = None
        # What the launcher told the app, with the time it was told.
        self.told: list[tuple[float, str]] = []
        send = session_launcher.Reporter.send

        def tell(reporter, line: str) -> None:
            before = reporter.line
            send(reporter, line)
            if reporter.line != before:
                self.told.append((self.clock, line))

        def sleep(seconds: float) -> None:
            self.clock += seconds
            self.sleeps.append((seconds, [line for _, line in self.told]))

        self.enterContext(mock.patch.object(session_launcher.Reporter, "send", tell))

        # The requests that the client exit (`steam -shutdown`), and the processes called `steam`
        # that outlive the client, by the number of looks it takes them to leave.
        self.asked: list[float] = []
        self.remnants = 0
        self.current_run: dict | None = None

        def ask_to_exit() -> None:
            self.asked.append(self.clock)
            leaves = (self.current_run or {}).get("leaves_on_ask", 1 << 30)
            if len(self.asked) >= leaves and self.current is not None:
                self.current.returncode = 0

        # The processes the client leaves in the session, as (pid, start time), and what is done to them.
        self.leftover: list[tuple[int, int]] = []
        self.ended: list[tuple[int, int, int]] = []
        self.requestable = True

        def client_processes() -> list[tuple[int, int]]:
            if self.remnants:
                self.remnants -= 1
                return [(4001, 7)]
            return list(self.leftover)

        def signal_process(pid: int, start_time: int, number: int) -> bool:
            self.ended.append((pid, start_time, number))
            self.launches_at_signal.append(len(self.started))
            if not self.leftover_survives and (
                number == signal.SIGKILL or self.leftover_ends_on_term
            ):
                self.leftover = [one for one in self.leftover if one != (pid, start_time)]
            return True

        self.launches_at_signal: list[int] = []
        self.leftover_ends_on_term = self.leftover_survives = False
        self.enterContext(mock.patch.object(session_launcher, "ask_steam_to_exit", ask_to_exit))
        self.enterContext(mock.patch.object(session_launcher, "client_processes", client_processes))
        self.enterContext(mock.patch.object(session_launcher, "signal_process", signal_process))
        self.enterContext(
            mock.patch.object(session_launcher, "exit_requestable", lambda: self.requestable)
        )

        self.system_state = self.directory / "system"
        self.system_state.mkdir()
        self.enterContext(mock.patch.object(session_launcher, "SYSTEM_STATE", self.system_state))
        # The kernel command line of the guest the test runs in is not this test's: none by default.
        self.cmdline = self.directory / "cmdline"
        self.enterContext(mock.patch.object(session_launcher, "CMDLINE", self.cmdline))
        self.enterContext(mock.patch.dict(os.environ, {"XDG_RUNTIME_DIR": str(self.runtime)}))
        self.enterContext(mock.patch.object(Path, "home", return_value=self.directory))
        self.enterContext(mock.patch.object(session_launcher.subprocess, "Popen", self.popen))
        self.enterContext(mock.patch.object(session_launcher.time, "monotonic", lambda: self.clock))
        self.enterContext(mock.patch.object(session_launcher.time, "sleep", sleep))
        self.enterContext(
            mock.patch.object(session_launcher, "big_picture_visible", self.big_picture_visible)
        )
        self.enterContext(mock.patch.object(session_launcher, "signal_group", self.signal_group))
        self.enterContext(
            mock.patch.object(session_launcher, "centre_parked_pointer", lambda: None)
        )

    def place_client(self) -> None:
        """An already retained installer the user may execute."""
        write(self.client, "installer")
        self.client.chmod(0o755)

    def test_console_markers_follow_client_start_and_visible_big_picture(self) -> None:
        self.runs.extend(
            (
                {"code": 1, "script": {1: ["Fatal Error: Steam needs to be online"]}},
                {"code": 42, "visible_after": 1},
                {"visible_after": 1},
            )
        )
        with mock.patch.object(session_launcher, "mark", wraps=session_launcher.mark) as queued:
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            queued.call_args_list, [mock.call("steam-starting"), mock.call("steam-ready")]
        )
        with mock.patch.object(kernarium_markers, "emit") as emitted:
            kernarium_markers.pending_steam_progress(self.progress)
            kernarium_markers.pending_steam_progress(self.progress)
        self.assertEqual(
            emitted.call_args_list,
            [mock.call("stage steam-starting"), mock.call("stage steam-ready")],
        )
        self.assertEqual(self.started.count("steam"), 3)
        self.assertFalse(
            any(line.startswith("boot-error") for _, line in self.told), "nothing went wrong"
        )

    def test_the_app_is_told_each_phase_of_the_clients_setup_in_order(self) -> None:
        self.runs = [
            {
                "script": {
                    1: ["Checking for available updates", "Verifying installation"],
                    2: ["Downloading update (100 of 4,000 KB)"],
                    3: ["Extracting package", "Installing update", "Cleaning up"],
                    4: ["Update complete, launching Steam"],
                },
                "polls": 5,
                "code": 0,
            },
            {"visible_after": 1, "polls": 3},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            [line for _, line in self.told],
            [
                "steam-progress check",
                "steam-progress download 102400 4096000",
                "steam-progress install",
                "steam-progress launch",
            ],
        )

    def test_counted_progress_is_told_slowly_and_only_forward(self) -> None:
        # Thirty log lines in as many polls: half a second apart on the launcher's clock.
        lines = {poll: [f"Downloading update ({poll * 100} of 3,000 KB)"] for poll in range(1, 31)}
        self.runs = [{"script": lines, "polls": 33, "code": 1}]
        self.assertEqual(session_launcher.main(), 1)
        counted = [
            (when, line) for when, line in self.told if re.search(r"download \d+ \d+$", line)
        ]
        self.assertGreaterEqual(len(counted), 2)
        self.assertLessEqual(len(counted), 9, "a count at most every two seconds, not one per line")
        for (before, _), (after, _) in zip(counted, counted[1:], strict=False):
            self.assertGreaterEqual(after - before, session_launcher.STATUS_INTERVAL)
        done = [int(line.split()[-2]) for _, line in counted]
        self.assertEqual(done, sorted(set(done)), "the count only grows")

    def test_nothing_is_told_once_steam_is_ready(self) -> None:
        events: list[str] = []
        mark = session_launcher.mark
        tell = session_launcher.Reporter.send
        close = session_launcher.Reporter.close

        def marking(stage: str) -> None:
            events.append(f"mark {stage}")
            mark(stage)

        def closing(reporter) -> None:
            events.append("close")
            close(reporter)

        def telling(reporter, line: str) -> None:
            before = reporter.line
            tell(reporter, line)
            if reporter.line != before:
                events.append(f"told {line}")

        self.runs = [
            {
                "visible_after": 1,
                "polls": 8,
                "code": 1,
                "script": {
                    3: ["Downloading update (1 of 2 KB)", "Fatal Error: nothing is wrong now"],
                    5: ["Update complete, launching Steam", self.OFFLINE],
                },
            }
        ]
        with (
            mock.patch.object(session_launcher, "mark", marking),
            mock.patch.object(session_launcher.Reporter, "send", telling),
            mock.patch.object(session_launcher.Reporter, "close", closing),
        ):
            self.assertEqual(session_launcher.main(), 1)
        self.assertIn("mark steam-ready", events)
        self.assertLess(
            events.index("close"), events.index("mark steam-ready"), "closed before ready"
        )
        after = events[events.index("mark steam-ready") + 1 :]
        self.assertEqual(after, [], "no status follows readiness: not a phase, and not an error")

    def test_a_client_that_ends_before_big_picture_is_told_as_failed(self) -> None:
        for name, run in (
            ("a failed exit", {"polls": 1, "code": 1}),
            ("a fatal line", {"log": ["Fatal Error: could not write"], "polls": 1, "code": 1}),
            ("a crash", {"polls": 1, "code": -11}),
            ("a quiet exit", {"polls": 1, "code": 0}),
        ):
            with self.subTest(name):
                self.told.clear()
                (self.progress / "steam-status").unlink(missing_ok=True)
                self.runs = [run]
                session_launcher.main()
                self.assertEqual(self.told[-1][1], "boot-error failed", name)

    def test_an_exited_client_does_not_publish_steam_ready(self) -> None:
        self.runs.append({"code": 1})
        self.assertEqual(session_launcher.main(), 1)
        self.assertEqual(
            sorted(p.name for p in self.progress.iterdir()),
            ["steam-starting", "steam-status", "supervisor.lock"],
        )
        self.assertEqual((self.progress / "steam-status").read_text(), "boot-error failed\n")

    def test_a_stop_after_big_picture_was_reported_still_reaches_the_running_client(self) -> None:
        # The path unit reports steam-ready and removes it while the client keeps running, so
        # the shutdown request cannot depend on that file: the supervisor keeps its own state.
        asked: list[list[str]] = []

        def stop_after_the_report() -> None:
            kernarium_markers.pending_steam_progress(self.progress)
            self.assertEqual(
                sorted(p.name for p in self.progress.iterdir()),
                [kernarium_markers.CLIENT_SHOWN, "supervisor.lock"],
            )
            asked.append(run_steam_shutdown(self, self.progress, helper=True, polls=0))

        self.runs.append({"visible_after": 1, "polls": 6, "on_poll": {4: stop_after_the_report}})
        self.assertEqual(session_launcher.main(), 0)
        request = shutdown_request()
        self.assertEqual(asked, [[f"timeout 25 {request}", request]])

    def test_the_client_state_is_kept_while_a_client_that_shows_big_picture_runs(self) -> None:
        shown = self.progress / kernarium_markers.CLIENT_SHOWN
        seen: list[tuple[str, bool]] = []

        def note(label: str):
            return lambda: seen.append((label, shown.exists()))

        self.runs.extend(
            (
                {
                    "code": 42,
                    "visible_after": 1,
                    "polls": 4,
                    "on_poll": {1: note("first, starting"), 4: note("first, visible")},
                },
                {
                    "visible_after": 3,
                    "polls": 6,
                    "on_poll": {
                        1: note("second, starting"),
                        3: note("second, before"),
                        5: note("second, visible"),
                    },
                },
            )
        )
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            seen,
            [
                ("first, starting", False),
                ("first, visible", True),
                ("second, starting", False),
                ("second, before", False),
                ("second, visible", True),
            ],
        )
        self.assertFalse(shown.exists(), "the session's end removes it")

    def test_a_client_that_exits_before_big_picture_leaves_no_client_state(self) -> None:
        self.runs.append({"code": 1})
        self.assertEqual(session_launcher.main(), 1)
        self.assertFalse((self.progress / kernarium_markers.CLIENT_SHOWN).exists())

    def big_picture_visible(self) -> bool:
        return (
            self.visible_after is not None
            and self.current is not None
            and self.current.polls > self.visible_after
        )

    def signal_group(self, process, number) -> bool:
        """Model a group that goes away in response to TERM."""
        self.signalled.append((process.pid, number))
        if number == signal.SIGTERM:
            if process.returncode is None:
                process.terminate()
            return True
        return False

    def popen(self, argv, **options):
        environment = options.pop("env", None)
        self.assertEqual(options, {"start_new_session": True, "stdout": 2})
        self.assertIsInstance(environment, dict)
        self.environments.append(environment)
        self.commands.append(list(argv))
        self.started.append("steam")
        run = self.runs.pop(0)
        self.current_run = run
        self.visible_after = run.get("visible_after")
        self.current = self.process(run)
        return self.current

    def process(self, run):
        launcher = self

        launcher.pids = getattr(launcher, "pids", 1000) + 1

        class Process:
            returncode = None
            polls = 0
            pid = launcher.pids

            def poll(self):
                if run is None:
                    return self.returncode
                self.polls += 1
                for line in run.get("script", {}).get(self.polls, []):
                    with launcher.log.open("a") as stream:
                        # A one-item tuple is written as it is, without its newline.
                        stream.write(line[0] if isinstance(line, tuple) else line + "\n")
                if self.polls in run.get("on_poll", {}):
                    run["on_poll"][self.polls]()
                if self.returncode is None and self.polls > run.get("polls", 3):
                    self.returncode = run.get("code", 0)
                return self.returncode

            def terminate(self):
                if run is not None and "on_term" in run:
                    run["on_term"]()
                self.returncode = run.get("term_code", -signal.SIGTERM) if run else -signal.SIGTERM

            kill = terminate

            def wait(self, timeout=None):
                return self.returncode

        process = Process()
        if run is not None:
            for line in run.get("log", []):
                with self.log.open("a") as stream:
                    stream.write(line + "\n")
        return process

    current = None
    OFFLINE = (
        "[2026-11-26 15:46:01] Error: Steam needs to be online to update. Check your connection."
    )

    DECK = list(session_launcher.DECK_OPTIONS)

    @property
    def pages_log(self) -> Path:
        return self.log.parent / "webhelper_js.txt"

    @property
    def first_start_record(self) -> Path:
        return self.directory / session_launcher.FIRST_START_RECORD

    def complete_pages(self) -> None:
        with self.pages_log.open("a") as stream:
            stream.write("[2026-12-16 10:00:00] BuildPageMenu\nSetOOBEComplete\n")

    def test_a_first_start_runs_the_deck_interface_with_its_first_start_pages(self) -> None:
        self.assertEqual(self.DECK, ["-steamos3", "-steamdeck", "-gamepadui"])
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.commands, [[session_launcher.STEAM_COMMAND, *self.DECK, "-testoobe"]])
        self.assertFalse(self.first_start_record.exists(), "nothing was completed")

    def started_with(self, *words: str, record: bool) -> list[str]:
        """The options of the one client a start launches, with the kernel command line `words`."""
        if words:
            write(self.cmdline, "quiet root=/dev/ubda " + " ".join(words) + " ro\n")
        if record:
            write(self.first_start_record, "done\n")
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        (command,) = self.commands
        self.assertEqual(command[0], session_launcher.STEAM_COMMAND)
        return command[1:]

    def test_a_kernel_word_starts_the_client_without_the_handhelds_options(self) -> None:
        self.assertEqual(self.started_with("kernarium.deck=0", record=True), ["-gamepadui"])

    def test_the_handhelds_options_stay_for_every_other_kernel_command_line(self) -> None:
        for words in (
            (),
            ("kernarium.deck=1",),
            ("kernarium.deck=off",),
            ("kernarium.deck",),
            ("deck=0",),
        ):
            with self.subTest(words=words):
                self.commands.clear()
                self.assertEqual(self.started_with(*words, record=True), self.DECK)
                self.cmdline.unlink(missing_ok=True)

    def test_kernel_words_force_the_first_start_pages_on_or_off_whatever_the_disk_says(
        self,
    ) -> None:
        self.assertEqual(
            self.started_with("kernarium.oobe=1", record=True), [*self.DECK, "-testoobe"]
        )
        self.commands.clear()
        self.cmdline.unlink()
        self.first_start_record.unlink()
        self.assertEqual(self.started_with("kernarium.oobe=0", record=False), self.DECK)
        self.assertFalse(self.first_start_record.exists(), "a switch writes no record")

    def test_both_kernel_words_work_together_and_the_last_of_one_name_counts(self) -> None:
        self.assertEqual(
            self.started_with(
                "kernarium.deck=1", "kernarium.deck=0", "kernarium.oobe=0", record=False
            ),
            ["-gamepadui"],
        )

    def test_a_kernel_word_with_another_value_is_no_switch(self) -> None:
        words = ("kernarium.deck=0", "kernarium.deck=maybe", "kernarium.oobe=2")
        self.assertEqual(self.started_with(*words, record=True), self.DECK)

    def test_the_kernel_switches_read_the_last_word_and_survive_an_unreadable_command_line(
        self,
    ) -> None:
        name = session_launcher.DECK_SWITCH
        self.assertIsNone(session_launcher.kernel_switch(name), "no command line at all")
        write(self.cmdline, f"{name}=1 x {name}=0\n")
        self.assertIs(session_launcher.kernel_switch(name), False)
        write(self.cmdline, f"{name}=0 {name}=1\n")
        self.assertIs(session_launcher.kernel_switch(name), True)
        self.cmdline.write_bytes(b"\xff\xfe " + name.encode() + b"=0\n")
        self.assertIsNone(session_launcher.kernel_switch(name), "bytes that are no text")

    def test_the_pages_are_remembered_when_the_client_says_they_are_complete_and_not_shown_again(
        self,
    ) -> None:
        self.runs = [
            {"visible_after": 1, "polls": 6, "code": 42, "on_poll": {2: self.complete_pages}},
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            self.commands,
            [
                [session_launcher.STEAM_COMMAND, *self.DECK, "-testoobe"],
                [session_launcher.STEAM_COMMAND, *self.DECK],
            ],
        )
        self.assertEqual(self.first_start_record.read_text(), "done\n")

    def test_a_client_that_restarts_itself_when_the_pages_end_is_asked_to_exit_and_started_without_them(
        self,
    ) -> None:
        # The client restarts inside its launcher with the options it has: it never ends by itself.
        recorded: list[float] = []
        self.runs = [
            {
                "visible_after": 1,
                "polls": 1000,
                "leaves_on_ask": 1,
                "on_poll": {3: self.complete_pages, 4: lambda: recorded.append(self.clock)},
            },
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            self.commands,
            [
                [session_launcher.STEAM_COMMAND, *self.DECK, "-testoobe"],
                [session_launcher.STEAM_COMMAND, *self.DECK],
            ],
        )
        self.assertEqual(self.first_start_record.read_text(), "done\n")
        self.assertEqual(len(self.asked), 1)
        waited = self.asked[0] - recorded[0]
        self.assertGreaterEqual(waited, session_launcher.PAGES_END_SECONDS - 2)
        self.assertLessEqual(waited, session_launcher.PAGES_END_SECONDS + 2)

    def test_the_request_is_made_again_until_the_restarted_client_answers_it(self) -> None:
        self.runs = [
            {
                "visible_after": 1,
                "polls": 1000,
                "leaves_on_ask": 3,
                "on_poll": {3: self.complete_pages},
            },
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(len(self.asked), 3)
        self.assertEqual(
            [
                round(later - earlier)
                for earlier, later in zip(self.asked, self.asked[1:], strict=False)
            ],
            [session_launcher.PAGES_ASK_SECONDS] * 2,
        )
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])

    def test_a_client_that_never_answers_is_stopped_after_the_last_request(self) -> None:
        self.runs = [
            {"visible_after": 1, "polls": 5000, "on_poll": {3: self.complete_pages}},
            {"visible_after": 1},
        ]
        with mock.patch("builtins.print") as printed:
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(len(self.asked), session_launcher.PAGES_ASKS)
        self.assertIn((1001, signal.SIGTERM), self.signalled)
        self.assertTrue(any("did not exit" in str(call.args[0]) for call in printed.call_args_list))
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])

    def test_the_request_to_exit_is_the_clients_own_command_and_is_bounded(self) -> None:
        with mock.patch.object(session_launcher.subprocess, "run") as run:
            REAL_ASK_TO_EXIT()
        run.assert_called_once()
        self.assertEqual(run.call_args.args[0], [session_launcher.STEAM_COMMAND, "-shutdown"])
        self.assertLessEqual(run.call_args.kwargs["timeout"], 25)
        for failure in (
            OSError(2, "gone"),
            session_launcher.subprocess.TimeoutExpired("steam", 25),
        ):
            with mock.patch.object(session_launcher.subprocess, "run", side_effect=failure):
                REAL_ASK_TO_EXIT()

    def fake_proc(self, session: str = "0::/system.slice/steam-gaming.service\n") -> Path:
        proc = self.directory / "proc"
        (proc / "self").mkdir(parents=True)
        (proc / "self/cgroup").write_text(session)
        return proc

    def add_process(
        self, proc: Path, pid: int, name: str, start: int = 5, session: str | None = None
    ) -> None:
        directory = proc / str(pid)
        directory.mkdir()
        (directory / "comm").write_text(name + "\n")
        (directory / "cgroup").write_text(session or (proc / "self/cgroup").read_text())
        zeros = " ".join(["0"] * 17)
        (directory / "stat").write_text(f"{pid} ({name}) S 1 {zeros} {start}\n")

    def test_the_client_is_a_process_of_the_user_and_the_session_called_steam_not_its_web_helper(
        self,
    ) -> None:
        proc = self.fake_proc()
        for pid, name in ((100, "steamwebhelper"), (101, "bash")):
            self.add_process(proc, pid, name)
        (proc / "102").mkdir()
        (proc / "self/comm").write_text("steam\n")
        self.assertEqual(
            REAL_CLIENT_PROCESSES(proc), [], "no such process, and a name that is no process"
        )
        self.add_process(proc, 103, "steam", start=77)
        self.assertEqual(REAL_CLIENT_PROCESSES(proc), [(103, 77)], "with its start time")
        self.add_process(proc, 104, "steam", session="0::/user.slice/other.scope\n")
        self.assertEqual(
            REAL_CLIENT_PROCESSES(proc),
            [(103, 77)],
            "a Steam of another unit is not this session's",
        )
        with mock.patch.object(session_launcher.os, "getuid", return_value=os.getuid() + 1):
            self.assertEqual(REAL_CLIENT_PROCESSES(proc), [], "another user's")

    def test_the_client_may_be_asked_to_exit_only_when_it_has_shown_big_picture_and_has_its_helper(
        self,
    ) -> None:
        proc = self.fake_proc()
        self.assertFalse(REAL_EXIT_REQUESTABLE(proc))
        self.add_process(proc, 100, "steamwebhelper")
        self.assertFalse(
            REAL_EXIT_REQUESTABLE(proc), "its helper alone is not a client that has shown it"
        )
        (self.progress / "client-shown").touch()
        self.assertTrue(REAL_EXIT_REQUESTABLE(proc))
        self.add_process(proc, 101, "steamwebhelper", session="0::/user.slice/other.scope\n")
        (proc / "100/comm").write_text("bash\n")
        self.assertFalse(REAL_EXIT_REQUESTABLE(proc), "a helper of another session does not count")
        (proc / "100/comm").write_text("steamwebhelper\n")
        (self.progress / "client-shown").unlink()
        self.assertFalse(REAL_EXIT_REQUESTABLE(proc), "no client that has shown Big Picture")

    def test_a_process_is_signalled_only_while_it_is_the_one_that_was_seen(self) -> None:
        proc = self.fake_proc()
        self.add_process(proc, 100, "steam", start=77)
        with (
            mock.patch.object(
                session_launcher.os, "pidfd_open", create=True, return_value=900
            ) as opened,
            mock.patch.object(session_launcher.signal, "pidfd_send_signal", create=True) as sent,
            mock.patch.object(session_launcher.os, "close") as closed,
        ):
            self.assertTrue(REAL_SIGNAL_PROCESS(100, 77, signal.SIGTERM, proc))
            opened.assert_called_once_with(100)
            sent.assert_called_once_with(900, signal.SIGTERM)
            closed.assert_called_once_with(900)
            sent.reset_mock()
            self.assertFalse(REAL_SIGNAL_PROCESS(100, 78, signal.SIGKILL, proc), "a later process")
            sent.assert_not_called()
            opened.side_effect = ProcessLookupError()
            self.assertFalse(REAL_SIGNAL_PROCESS(100, 77, signal.SIGKILL, proc), "already gone")

    def test_the_new_client_waits_for_the_old_ones_processes_to_leave(self) -> None:
        self.remnants = 3
        self.runs = [
            {
                "visible_after": 1,
                "polls": 1000,
                "leaves_on_ask": 1,
                "on_poll": {3: self.complete_pages},
            },
            {"visible_after": 1},
        ]
        before = len(self.sleeps)
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.remnants, 0, "looked until none was left")
        waiting = [seconds for seconds, _ in self.sleeps[before:] if seconds == 0.5]
        self.assertGreaterEqual(len(waiting), 3)

    def pages_then_ask(self, **run) -> list[dict]:
        """A first-start client that completes the pages, is asked to exit and leaves; then the plain start."""
        return [
            {
                "visible_after": 1,
                "polls": 1000,
                "leaves_on_ask": 1,
                "on_poll": {3: self.complete_pages},
                **run,
            },
            {"visible_after": 1},
        ]

    def test_a_process_the_client_leaves_is_ended_by_what_it_was_seen_as_before_the_next_start(
        self,
    ) -> None:
        self.leftover = [(4002, 9)]
        self.runs = self.pages_then_ask()
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            self.ended,
            [(4002, 9, signal.SIGTERM), (4002, 9, signal.SIGKILL)],
            "TERM first, then KILL for what stayed",
        )
        self.assertEqual(self.launches_at_signal, [1, 1], "both before the next client")
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])

    def test_a_process_that_leaves_when_asked_is_not_killed(self) -> None:
        self.leftover, self.leftover_ends_on_term = [(4002, 9)], True
        self.runs = self.pages_then_ask()
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.ended, [(4002, 9, signal.SIGTERM)])

    def test_a_client_that_cannot_be_made_to_leave_ends_the_session_as_failed_without_a_second_one(
        self,
    ) -> None:
        self.leftover, self.leftover_survives = [(4002, 9)], True
        self.runs = self.pages_then_ask()
        with mock.patch("builtins.print") as printed:
            self.assertEqual(session_launcher.main(), 1)
        self.assertEqual(len(self.commands), 1, "no second client forwards to the one that stays")
        self.assertTrue(
            any("did not leave" in str(call.args[0]) for call in printed.call_args_list)
        )
        self.assertEqual([number for _, _, number in self.ended], [signal.SIGTERM, signal.SIGKILL])

    def test_taking_the_client_down_after_the_pages_is_not_one_of_the_restarts_it_may_ask_for(
        self,
    ) -> None:
        self.runs = [
            *({"code": 42, "polls": 2} for _ in range(3)),
            {
                "polls": 1000,
                "visible_after": 1,
                "leaves_on_ask": 1,
                "on_poll": {2: self.complete_pages},
            },
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 1, 1, 1, 0])

    def test_the_pages_are_remembered_even_if_the_client_then_ends_without_a_restart(self) -> None:
        self.runs = [
            {"visible_after": 1, "polls": 4, "code": 0, "on_poll": {1: self.complete_pages}},
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.first_start_record.read_text(), "done\n")
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])
        self.assertEqual(self.asked, [], "nothing was asked: it ended by itself")

    def test_a_completion_written_as_the_client_ends_is_not_missed(self) -> None:
        self.runs = [
            {"visible_after": 1, "polls": 3, "code": 0, "on_poll": {4: self.complete_pages}},
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.first_start_record.read_text(), "done\n")
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])

    def test_a_client_that_crashes_before_the_first_request_is_still_started_without_the_pages(
        self,
    ) -> None:
        self.runs = [
            {
                "visible_after": 1,
                "polls": 10,
                "code": -signal.SIGSEGV,
                "on_poll": {2: self.complete_pages},
            },
            {"visible_after": 1},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.asked, [])
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])
        self.assertEqual(self.first_start_record.read_text(), "done\n")

    def test_the_client_is_asked_to_exit_only_when_it_can_be_asked(self) -> None:
        self.requestable = False
        self.runs = self.pages_then_ask()
        with mock.patch("builtins.print") as printed:
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.asked, [], "a request to a client that is not up would start one")
        self.assertIn(
            (1001, signal.SIGTERM), self.signalled, "after the same bounded time it is stopped"
        )
        self.assertTrue(any("did not exit" in str(call.args[0]) for call in printed.call_args_list))
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])

    def test_a_client_that_ended_before_the_pages_were_complete_shows_them_again(self) -> None:
        self.runs = [{"code": 42, "polls": 2}, {"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 1])
        self.assertFalse(self.first_start_record.exists())

    def test_a_completion_of_an_earlier_run_is_not_this_runs(self) -> None:
        self.pages_log.write_text("SetOOBEComplete\n")
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertFalse(
            self.first_start_record.exists(), "a line that was there before the client started"
        )

    def test_a_disk_that_was_signed_in_or_that_recorded_the_pages_never_shows_them(self) -> None:
        for name, make in (
            ("signed in", lambda: self.signed_in()),
            ("recorded", lambda: session_launcher.record_first_start(self.directory)),
        ):
            with self.subTest(name):
                self.commands.clear()
                self.runs = [{"visible_after": 1}]
                make()
                self.assertEqual(session_launcher.main(), 0)
                self.assertEqual(self.commands, [[session_launcher.STEAM_COMMAND, *self.DECK]])
                (self.directory / session_launcher.LOGIN_USERS).unlink(missing_ok=True)
                self.first_start_record.unlink(missing_ok=True)

    def signed_in(self) -> None:
        write(self.directory / session_launcher.LOGIN_USERS, '"users"\n{\n}\n')

    def test_a_record_that_cannot_be_looked_up_counts_as_done(self) -> None:
        with mock.patch.object(
            session_launcher.Path, "lstat", side_effect=PermissionError(13, "denied")
        ):
            self.assertTrue(session_launcher.first_start_done(self.directory))
        self.assertFalse(session_launcher.first_start_done(self.directory))

    def test_a_record_that_cannot_be_written_is_tried_again_and_the_pages_are_not_shown_again(
        self,
    ) -> None:
        self.runs = [
            {"polls": 3, "code": 42, "on_poll": {1: self.complete_pages}},
            {"visible_after": 1, "polls": 24, "code": 0},
        ]
        with (
            mock.patch.object(
                session_launcher, "record_first_start", side_effect=[OSError(28, "no space"), None]
            ) as record,
            mock.patch("builtins.print") as printed,
        ):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(record.call_count, 2, "again after a wait, and not once it is written")
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])
        self.assertTrue(any("not recorded" in str(call.args[0]) for call in printed.call_args_list))

    def test_a_completion_whose_record_cannot_be_written_still_ends_the_pages(self) -> None:
        self.runs = self.pages_then_ask()
        with (
            mock.patch.object(
                session_launcher, "record_first_start", side_effect=OSError(28, "no space")
            ) as record,
            mock.patch("builtins.print"),
        ):
            self.assertEqual(session_launcher.main(), 0)
        self.assertGreaterEqual(record.call_count, 1)
        self.assertEqual(len(self.asked), 1)
        self.assertEqual([command.count("-testoobe") for command in self.commands], [1, 0])

    def test_the_vaapi_option_follows_the_deck_options(self) -> None:
        self.signed_in()
        self.runs = [{"visible_after": 1}]
        with mock.patch.dict(os.environ, {"KERNARIUM_CEF_VAAPI": "1"}):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            self.commands, [[session_launcher.STEAM_COMMAND, *self.DECK, "-cef-enable-vaapi"]]
        )

    FONT_RULE_TEXT = (OVERLAY / "etc/fonts/conf.d/55-kernarium-noto-sans-first.conf").read_text()

    def font_rule(self) -> Path:
        rule = self.directory / "image/55-kernarium-noto-sans-first.conf"
        write(rule, self.FONT_RULE_TEXT)
        self.enterContext(mock.patch.object(session_launcher, "FONT_RULE", rule))
        return self.directory / session_launcher.USER_FONT_RULES / rule.name

    def test_each_start_of_the_client_gives_its_runtime_the_font_rule(self) -> None:
        installed = self.font_rule()
        self.signed_in()
        self.runs = [{"visible_after": 1, "polls": 4, "code": 42}, {"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(len(self.commands), 2)
        self.assertEqual(installed.read_text(), self.FONT_RULE_TEXT)

    def test_each_start_of_the_client_gives_its_runtime_the_font_cache_rule(self) -> None:
        text = FontCacheRule.RULE.read_text()
        rule = self.directory / "image" / FontCacheRule.RULE.name
        write(rule, text)
        self.enterContext(mock.patch.object(session_launcher, "FONT_CACHE_RULE", rule))
        installed = self.directory / session_launcher.USER_FONT_RULES / rule.name
        self.signed_in()
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(installed.read_text(), text)

    def test_each_start_of_the_client_finds_both_font_rules_in_place(self) -> None:
        installed = [self.font_rule()]
        cache = self.directory / "image" / FontCacheRule.RULE.name
        write(cache, FontCacheRule.RULE.read_text())
        self.enterContext(mock.patch.object(session_launcher, "FONT_CACHE_RULE", cache))
        installed.append(self.directory / session_launcher.USER_FONT_RULES / cache.name)
        self.signed_in()
        found: list[list[bool]] = []
        start = session_launcher.start

        def starting(argv, **options):
            found.append([rule.is_file() for rule in installed])
            for rule in installed:
                rule.unlink(missing_ok=True)  # the next start must place it again
            return start(argv, **options)

        self.runs = [{"visible_after": 1, "polls": 4, "code": 42}, {"visible_after": 1}]
        with mock.patch.object(session_launcher, "start", starting):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(found, [[True, True], [True, True]])

    def test_a_font_rule_that_cannot_be_placed_does_not_hold_the_client_back(self) -> None:
        self.font_rule()
        self.signed_in()
        write(self.directory / ".config", "a file where the folder should be")
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(len(self.commands), 1)

    def test_the_font_rule_is_copied_once_and_an_earlier_shipped_copy_is_replaced(self) -> None:
        installed = self.font_rule()
        self.assertTrue(session_launcher.install_font_rule(self.directory))
        self.assertEqual(installed.read_text(), self.FONT_RULE_TEXT)
        self.assertFalse(session_launcher.install_font_rule(self.directory), "already there")
        earlier = self.FONT_RULE_TEXT.replace("Noto Sans", "An Earlier Font")
        installed.write_text(earlier)
        self.assertFalse(
            session_launcher.install_font_rule(self.directory),
            "a text no image shipped is not ours",
        )
        self.assertEqual(installed.read_text(), earlier)
        digest = hashlib.sha256(earlier.encode()).hexdigest()
        with mock.patch.object(session_launcher, "EARLIER_FONT_RULES", frozenset({digest})):
            self.assertTrue(
                session_launcher.install_font_rule(self.directory),
                "a copy an earlier image shipped",
            )
        self.assertEqual(installed.read_text(), self.FONT_RULE_TEXT)

    def test_an_edited_copy_stays_whether_or_not_it_keeps_the_mark(self) -> None:
        installed = self.font_rule()
        self.assertTrue(session_launcher.install_font_rule(self.directory))
        shipped = hashlib.sha256(self.FONT_RULE_TEXT.encode()).hexdigest()
        earlier = self.FONT_RULE_TEXT.replace("Noto Sans", "An Earlier Font")
        earlier_digest = hashlib.sha256(earlier.encode()).hexdigest()
        for name, text in (
            ("a family changed", self.FONT_RULE_TEXT.replace("Noto Sans", "Their Font")),
            ("a line added", self.FONT_RULE_TEXT + "<!-- mine -->\n"),
            (
                "the mark alone",
                f"<fontconfig><!-- {session_launcher.FONT_RULE_MARK} --></fontconfig>\n",
            ),
            ("the shipped text with other line ends", self.FONT_RULE_TEXT.replace("\n", "\r\n")),
            ("an earlier text, edited", earlier + " "),
        ):
            with (
                self.subTest(name),
                mock.patch.object(
                    session_launcher, "EARLIER_FONT_RULES", frozenset({shipped, earlier_digest})
                ),
            ):
                installed.write_bytes(text.encode())
                self.assertFalse(session_launcher.install_font_rule(self.directory))
                self.assertEqual(installed.read_bytes(), text.encode())

    # The SHA-256 of each text a font rule has had, oldest first, by the rule's name. A new text adds a line
    # and keeps the earlier ones, which a person's folder may still hold. A rule that stops shipping keeps
    # its entry.
    FONT_RULE_DIGESTS = {
        "55-kernarium-noto-sans-first.conf": (
            "39042eb849f688c4a76539ff6afaad55cbb8f4acd3ddb9e618ed2d3c8719b9cd",
        ),
        "56-kernarium-font-cache.conf": (
            "03971f08a797792636af991a26031ef2440f5f1fa142deca3b2d9e614be52130",
        ),
    }

    def test_a_changed_or_retired_font_rule_lists_the_texts_it_replaces(self) -> None:
        shipped = {
            rule.name: hashlib.sha256(rule.read_bytes()).hexdigest()
            for rule in (FontRule.RULE, FontCacheRule.RULE)
        }
        for name, digest in shipped.items():
            self.assertEqual(
                self.FONT_RULE_DIGESTS[name][-1],
                digest,
                f"{name} changed: add its digest to FONT_RULE_DIGESTS, keep the earlier ones, and"
                " list the one it replaces in EARLIER_FONT_RULES (kernarium-steam.py)",
            )
        retired = set(self.FONT_RULE_DIGESTS) - set(shipped)
        self.assertEqual(
            sorted(session_launcher.RETIRED_FONT_RULES),
            sorted(retired),
            "a copy of a rule that no longer ships would stay in a person's folder",
        )
        # A text that came back is the current one again, and no earlier one.
        replaced = {
            digest
            for name, digests in self.FONT_RULE_DIGESTS.items()
            for digest in digests
            if digest != shipped.get(name)
        }
        self.assertEqual(session_launcher.EARLIER_FONT_RULES, replaced)
        for digests in self.FONT_RULE_DIGESTS.values():
            for digest in digests:
                self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_a_retired_rule_is_removed_where_its_text_is_one_an_image_shipped(self) -> None:
        directory = self.directory / session_launcher.USER_FONT_RULES
        name = "50-kernarium-retired.conf"
        copy = directory / name
        text = "<fontconfig/>\n"
        self.enterContext(mock.patch.object(session_launcher, "RETIRED_FONT_RULES", (name,)))
        self.enterContext(
            mock.patch.object(
                session_launcher,
                "EARLIER_FONT_RULES",
                frozenset({hashlib.sha256(text.encode()).hexdigest()}),
            )
        )
        session_launcher.remove_retired_font_rules(self.directory)
        self.assertFalse(directory.exists(), "nothing is made for a rule that is not there")
        write(copy, text + "<!-- mine -->\n")
        session_launcher.remove_retired_font_rules(self.directory)
        self.assertTrue(copy.is_file(), "an edited copy is the person's")
        theirs = self.directory / "theirs.conf"
        write(theirs, text)
        copy.unlink()
        copy.symlink_to(theirs)
        session_launcher.remove_retired_font_rules(self.directory)
        self.assertTrue(copy.is_symlink() and theirs.is_file(), "a link is the person's")
        copy.unlink()
        write(copy, text)
        self.signed_in()
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertFalse(copy.exists(), "each start of the client removes it")

    def test_a_rule_of_the_person_under_that_name_is_left_as_it_is(self) -> None:
        installed = self.font_rule()
        installed.parent.mkdir(parents=True)
        for name, make in (
            ("a file of their own", lambda: installed.write_text("<fontconfig/>\n")),
            ("a link", lambda: installed.symlink_to(self.directory / "theirs.conf")),
            ("a folder", lambda: installed.mkdir()),
        ):
            with self.subTest(name):
                installed.unlink(missing_ok=True) if not installed.is_dir() else installed.rmdir()
                make()
                self.assertFalse(session_launcher.install_font_rule(self.directory))
                self.assertTrue(installed.is_symlink() or installed.exists())
                if name == "a file of their own":
                    self.assertEqual(installed.read_text(), "<fontconfig/>\n")
                if name == "a link":
                    self.assertTrue(installed.is_symlink())

    def test_no_rule_or_one_that_is_not_the_images_own_places_nothing(self) -> None:
        installed = self.font_rule()
        session_launcher.FONT_RULE.unlink()
        self.assertFalse(session_launcher.install_font_rule(self.directory))
        write(session_launcher.FONT_RULE, "<fontconfig/>\n")
        self.assertFalse(session_launcher.install_font_rule(self.directory))
        self.assertFalse(installed.parent.exists())

    VULKAN_SETTINGS_FILE = OVERLAY / "etc/vulkan/loader_settings.d/vk_loader_settings.json"
    VULKAN_SETTINGS_TEXT = VULKAN_SETTINGS_FILE.read_text()

    # The SHA-256 of each text the settings file has had, oldest first; the last is the tracked file's.
    # A new text adds a line and keeps the earlier ones, which a person's folder may still hold.
    VULKAN_SETTINGS_DIGESTS = ("f1d1475fd478ebb3fb5e2775f615f153246336eb4cc9f005bd536ce177bf120f",)

    def vulkan_settings(self) -> Path:
        source = self.directory / "image/vk_loader_settings.json"
        write(source, self.VULKAN_SETTINGS_TEXT)
        self.enterContext(mock.patch.object(session_launcher, "VULKAN_LOADER_SETTINGS", source))
        return self.directory / session_launcher.USER_VULKAN_LOADER_SETTINGS / source.name

    def test_vulkan_loader_settings_disable_gamescope_wsi_for_steam_ui_only(self) -> None:
        config = json.loads(self.VULKAN_SETTINGS_TEXT)
        # No global "settings", which every other program would read.
        self.assertEqual(sorted(config), ["file_format_version", "settings_array"])
        # The loader ignores a whole file without the version.
        self.assertEqual(config["file_format_version"], "1.0.1")
        entries = config["settings_array"]
        self.assertEqual(len(entries), 1)
        entry = entries[0]
        self.assertEqual(sorted(entry), ["app_keys", "layers"])
        self.assertEqual(
            entry["app_keys"],
            [
                "/home/deck/.local/share/Steam/steamrt64/steam",
                "/home/deck/.local/share/Steam/steamrt64/steamwebhelper",
                "/home/deck/.local/share/Steam/ubuntu12_64/gldriverquery",
            ],
        )
        self.assertEqual(
            entry["layers"],
            [
                {
                    "name": WSI_LAYER,
                    "path": "/" + WSI_MANIFEST,
                    "treat_as_implicit_manifest": True,
                    "control": "off",
                },
                {"control": "unordered_layer_location"},
            ],
        )
        session = (OVERLAY / "usr/local/bin/steam-gaming-session").read_text()
        self.assertNotIn("DISABLE_GAMESCOPE_WSI", session)
        self.assertEqual(
            session_launcher.VULKAN_LOADER_SETTINGS,
            Path("/etc/vulkan/loader_settings.d/vk_loader_settings.json"),
        )
        self.assertEqual(
            session_launcher.USER_VULKAN_LOADER_SETTINGS,
            ".config/vulkan/loader_settings.d",
        )

    def test_vulkan_loader_settings_copy_replace_and_preserve_user_edits(self) -> None:
        installed = self.vulkan_settings()
        self.assertTrue(session_launcher.install_vulkan_loader_settings(self.directory))
        self.assertEqual(installed.read_text(), self.VULKAN_SETTINGS_TEXT)
        self.assertFalse(
            session_launcher.install_vulkan_loader_settings(self.directory), "already there"
        )
        edited = self.VULKAN_SETTINGS_TEXT + "\n"
        installed.write_text(edited)
        self.assertFalse(session_launcher.install_vulkan_loader_settings(self.directory))
        self.assertEqual(installed.read_text(), edited)
        digest = hashlib.sha256(edited.encode()).hexdigest()
        with mock.patch.object(
            session_launcher, "EARLIER_VULKAN_LOADER_SETTINGS", frozenset({digest})
        ):
            self.assertTrue(session_launcher.install_vulkan_loader_settings(self.directory))
        self.assertEqual(installed.read_text(), self.VULKAN_SETTINGS_TEXT)
        installed.unlink()
        # The link leads to a text that would be replaced if it were followed.
        theirs = self.directory / "theirs.json"
        write(theirs, edited)
        installed.symlink_to(theirs)
        with mock.patch.object(
            session_launcher, "EARLIER_VULKAN_LOADER_SETTINGS", frozenset({digest})
        ):
            self.assertFalse(session_launcher.install_vulkan_loader_settings(self.directory))
        self.assertTrue(installed.is_symlink())

    def test_each_start_of_the_client_finds_the_vulkan_loader_settings_in_place(self) -> None:
        installed = self.vulkan_settings()
        self.signed_in()
        found: list[bool] = []
        start = session_launcher.start

        def starting(argv, **options):
            found.append(installed.is_file() and installed.read_text() == self.VULKAN_SETTINGS_TEXT)
            installed.unlink(missing_ok=True)  # the next start must place it again
            return start(argv, **options)

        self.runs = [{"visible_after": 1, "polls": 4, "code": 42}, {"visible_after": 1}]
        with mock.patch.object(session_launcher, "start", starting):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(found, [True, True])

    @unittest.skipIf(os.geteuid() == 0, "root writes into a folder without write permission")
    def test_a_vulkan_settings_folder_that_cannot_be_written_does_not_hold_the_client_back(
        self,
    ) -> None:
        installed = self.vulkan_settings()
        self.signed_in()
        installed.parent.mkdir(parents=True)
        installed.parent.chmod(0o555)
        self.addCleanup(installed.parent.chmod, 0o755)
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(len(self.commands), 1)
        self.assertFalse(installed.exists())

    def test_a_vulkan_settings_folder_that_cannot_be_made_does_not_hold_the_client_back(
        self,
    ) -> None:
        installed = self.vulkan_settings()
        self.signed_in()
        write(self.directory / ".config", "a file where the folder would be\n")
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(len(self.commands), 1)
        self.assertFalse(installed.exists())

    def test_a_vulkan_settings_file_of_the_person_under_that_name_is_left_as_it_is(self) -> None:
        installed = self.vulkan_settings()
        installed.parent.mkdir(parents=True)
        earlier = self.VULKAN_SETTINGS_TEXT.replace('"1.0.1"', '"1.0.0"')
        digest = hashlib.sha256(earlier.encode()).hexdigest()
        theirs = self.directory / "theirs.json"
        for name, make in (
            ("a file of their own", lambda: installed.write_text("{}\n")),
            (
                "the shipped text, edited",
                lambda: installed.write_text(self.VULKAN_SETTINGS_TEXT.replace("off", "on")),
            ),
            ("an earlier text, edited", lambda: installed.write_text(earlier + " ")),
            # The link leads to an earlier text, which would be replaced if it were followed.
            ("a link", lambda: (write(theirs, earlier), installed.symlink_to(theirs))),
            ("a folder", lambda: installed.mkdir()),
        ):
            with (
                self.subTest(name),
                mock.patch.object(
                    session_launcher, "EARLIER_VULKAN_LOADER_SETTINGS", frozenset({digest})
                ),
            ):
                make()
                before = tree_entry(installed)
                self.assertFalse(session_launcher.install_vulkan_loader_settings(self.directory))
                self.assertEqual(tree_entry(installed), before)
                installed.rmdir() if before[0] == "dir" else installed.unlink()

    def test_no_image_file_places_no_vulkan_settings(self) -> None:
        installed = self.vulkan_settings()
        session_launcher.VULKAN_LOADER_SETTINGS.unlink()
        self.assertFalse(session_launcher.install_vulkan_loader_settings(self.directory))
        self.assertFalse(installed.parent.exists())

    def test_a_changed_vulkan_settings_file_lists_the_texts_it_replaces(self) -> None:
        current = hashlib.sha256(self.VULKAN_SETTINGS_FILE.read_bytes()).hexdigest()
        self.assertEqual(
            self.VULKAN_SETTINGS_DIGESTS[-1],
            current,
            "the settings file changed: add its digest to VULKAN_SETTINGS_DIGESTS, keep the earlier"
            " ones, and list the one it replaces in EARLIER_VULKAN_LOADER_SETTINGS"
            " (kernarium-steam.py)",
        )
        # A text that came back is the current one again, and no earlier one.
        replaced = frozenset(self.VULKAN_SETTINGS_DIGESTS[:-1]) - {current}
        self.assertEqual(
            session_launcher.EARLIER_VULKAN_LOADER_SETTINGS,
            replaced,
            "a copy of an earlier text in a person's folder would shadow the image's file",
        )
        for digest in self.VULKAN_SETTINGS_DIGESTS:
            self.assertRegex(digest, r"^[0-9a-f]{64}$")

    REGISTRY = (
        '"Registry"\n{\n\t"HKCU"\n\t{\n\t\t"Software"\n\t\t{\n\t\t\t"Valve"\n\t\t\t{\n\t\t\t\t"Steam"\n'
        '\t\t\t\t{\n\t\t\t\t\t"language"\t\t"%s"\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n'
    )

    def choose(self, language: str) -> None:
        write(self.directory / session_launcher.CLIENT_REGISTRY, self.REGISTRY % language)

    def test_the_language_a_person_chose_is_the_clients_locale_from_its_next_start_and_is_kept(
        self,
    ) -> None:
        self.signed_in()
        with mock.patch.dict(os.environ, {"LANG": "C"}):
            self.runs = [
                {
                    "visible_after": 1,
                    "code": 42,
                    "polls": 3,
                    "on_poll": {1: lambda: self.choose("german")},
                },
                {"visible_after": 1},
            ]
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            [environment["LANG"] for environment in self.environments], ["C", "de_DE.UTF-8"]
        )
        self.assertEqual((self.system_state / "locale.conf").read_text(), "LANG=de_DE.UTF-8\n")

    def test_a_language_the_system_has_no_locale_for_gets_the_default_locale(self) -> None:
        self.signed_in()
        self.choose("klingon")
        self.runs = [{"visible_after": 1}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.environments[0]["LANG"], kernarium_system.DEFAULT_LOCALE)
        self.assertEqual(
            (self.system_state / "locale.conf").read_text(),
            f"LANG={kernarium_system.DEFAULT_LOCALE}\n",
        )

    def test_without_a_chosen_language_the_environment_is_the_sessions_own(self) -> None:
        self.signed_in()
        self.runs = [{"visible_after": 1}]
        with mock.patch.dict(os.environ, {"LANG": "C", "KERNARIUM_MARK": "x"}):
            self.assertEqual(session_launcher.main(), 0)
            self.assertEqual(self.environments[0], dict(os.environ))
        self.assertEqual(list(self.system_state.iterdir()), [])

    def zone_database(self) -> Path:
        zones = self.directory / "zoneinfo"
        for name in ("Europe/Berlin", "Pacific/Pago_Pago"):
            write(zones / name, "TZif2" + "\0" * 40)
        self.enterContext(mock.patch.object(session_launcher, "ZONEINFO", zones))
        return zones

    def test_the_zone_a_person_chose_is_named_to_the_client_at_every_start(self) -> None:
        zones = self.zone_database()
        self.signed_in()
        kernarium_system.store_zone("Europe/Berlin", self.system_state, zones)
        self.runs = [
            {
                "visible_after": 1,
                "code": 42,
                "polls": 3,
                "on_poll": {
                    1: lambda: kernarium_system.store_zone(
                        "Pacific/Pago_Pago", self.system_state, zones
                    )
                },
            },
            {"visible_after": 1},
        ]
        with mock.patch.dict(os.environ, {"TZ": "Asia/Tokyo"}):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            [environment["TZ"] for environment in self.environments],
            ["Europe/Berlin", "Pacific/Pago_Pago"],
        )

    def test_a_zone_that_is_no_zone_of_the_system_is_not_named_to_the_client(self) -> None:
        self.zone_database()
        self.signed_in()
        write(self.system_state / "timezone", "../../etc/hosts\n")
        self.runs = [{"visible_after": 1}]
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("TZ", None)
            self.assertEqual(session_launcher.main(), 0)
        self.assertNotIn("TZ", self.environments[0])

    def test_a_language_that_cannot_be_kept_does_not_stop_the_client(self) -> None:
        self.signed_in()
        self.choose("french")
        self.runs = [{"visible_after": 1}]
        with (
            mock.patch.object(
                session_launcher.system, "store_locale", side_effect=OSError(28, "no space")
            ),
            mock.patch("builtins.print") as printed,
        ):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.environments[0]["LANG"], "fr_FR.UTF-8")
        self.assertTrue(any("not kept" in str(call.args[0]) for call in printed.call_args_list))

    def test_without_a_network_the_message_stays_up_and_steam_is_asked_again(self) -> None:
        self.runs = [{"log": [self.OFFLINE], "polls": 1, "code": 1}] * 2 + [
            {"visible_after": 1, "polls": 5, "code": 0}
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started, ["steam", "steam", "steam"])
        self.assertEqual(
            {number for _, number in self.signalled if number} - {signal.SIGTERM},
            set(),
            "each client's whole group gets SIGTERM, none a stronger signal",
        )
        retries = [
            told
            for seconds, told in self.sleeps
            if seconds == session_launcher.OFFLINE_RETRY_SECONDS
        ]
        self.assertEqual(len(retries), 2)
        for told in retries:
            self.assertEqual(told[-1], "steam-progress offline")
        self.assertEqual(
            [line for _, line in self.told],
            ["steam-progress check", "steam-progress offline"],
            "each retry looks itself over and fails again; the app is told once, and it is not flashed",
        )

    def test_waiting_for_the_network_is_not_a_restart_request(self) -> None:
        self.runs = [{"log": [self.OFFLINE], "polls": 0, "code": 1} for _ in range(7)] + [
            {"visible_after": 0, "polls": 2, "code": 0}
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started.count("steam"), 8)

    def test_a_client_that_quits_for_another_reason_ends_the_session(self) -> None:
        self.runs = [{"polls": 1, "code": 1}]
        self.assertEqual(session_launcher.main(), 1)
        self.assertEqual(self.started.count("steam"), 1)

    def test_a_completed_update_is_started_again_but_only_four_times(self) -> None:
        self.runs = [{"polls": 1, "code": 42} for _ in range(6)]
        self.assertEqual(session_launcher.main(), 1)
        self.assertEqual(self.started.count("steam"), 4)
        self.assertEqual(
            [line for _, line in self.told],
            ["steam-progress check", "steam-progress launch", "boot-error failed"],
        )

    def test_startup_ends_after_a_stall_and_progress_restarts_the_clock(self) -> None:
        stall = session_launcher.STALL_SECONDS
        self.runs = [{"polls": 10**9}]
        self.assertEqual(session_launcher.main(), 1)
        self.assertGreaterEqual(self.clock, stall)
        self.assertLess(self.clock, stall + 5)
        self.assertEqual(self.told[-1][1], "boot-error timeout")
        # A download line at poll 1000 (about 500 s in) moves the deadline out by a full stall.
        self.clock = 0.0
        self.log.unlink(missing_ok=True)
        self.runs = [{"polls": 10**9, "script": {1000: ["Downloading update (1,024 of 2,048 KB)"]}}]
        self.assertEqual(session_launcher.main(), 1)
        self.assertGreaterEqual(self.clock, 500 + stall)
        self.assertLess(self.clock, 500 + stall + 5)

    # ---- classification, deadline and log reading

    def test_the_offline_refusal_is_offline_even_when_it_reads_fatal(self) -> None:
        line = "[2026-11-26 15:46:01] Fatal Error: Steam needs to be online to update. Please confirm your network connection"
        self.assertEqual(session_launcher.classify(line)[0], "offline")
        startup = session_launcher.Startup(0.0)
        self.assertEqual(startup.note(line, 1.0), ("offline", None, None))
        self.assertEqual(startup.terminal, "offline")
        startup.note("Fatal Error: could not write the update to disk", 2.0)
        self.assertEqual(startup.terminal, "fatal", "the last terminal word decides")
        for line in ("non-fatal warning: retrying", "nonfatal", "Fatalistic"):
            self.assertIsNone(session_launcher.classify(line), line)

    def test_a_malformed_progress_line_cannot_raise(self) -> None:
        for line in (
            "Downloading update (, of , KB)",
            "Downloading update (,1 of 2 KB)",
            "Downloading update (1 of KB)",
            "Downloading update (99999999999999999999999 of 0 KB)",
            "\x00\xff",
            "",
        ):
            with self.subTest(line=line):
                session_launcher.classify(line)
                session_launcher.Startup(0.0).note(line, 1.0)
        self.assertEqual(
            session_launcher.classify("Downloading update (1,024 of 0 KB)"),
            ("download", 1024, 0),
            "no division by zero",
        )

    def test_only_forward_progress_moves_the_deadline(self) -> None:
        stall = session_launcher.STALL_SECONDS
        startup = session_launcher.Startup(0.0)
        startup.note("Downloading update (100 of 900 KB)", 10.0)
        self.assertEqual(startup.deadline, 10.0 + stall)
        for repeat in range(1, 50):
            startup.note("Downloading update (100 of 900 KB)", 10.0 + repeat * 60)
            startup.note("Downloading update (50 of 900 KB)", 10.0 + repeat * 60)
            startup.note("non-fatal noise", 10.0 + repeat * 60)
            startup.note("Downloading update (, of , KB)", 10.0 + repeat * 60)
        self.assertEqual(
            startup.deadline, 10.0 + stall, "a repeated, smaller or empty report is no progress"
        )
        startup.note("Downloading update (101 of 900 KB)", 4000.0)
        self.assertEqual(startup.deadline, 4000.0 + stall)
        startup.note("Extracting package...", 5000.0)
        self.assertEqual(startup.deadline, 5000.0 + stall, "a later phase is progress")
        startup.note("Extracting package...", 5500.0)
        self.assertEqual(startup.deadline, 5000.0 + stall, "the same phase again is not")
        startup.note("Error: Steam needs to be online", 6000.0)
        self.assertEqual(startup.deadline, 5000.0 + stall, "an error is not progress")

    def test_a_later_line_of_progress_clears_an_earlier_offline_word(self) -> None:
        startup = session_launcher.Startup(0.0)
        for later in (
            "Downloading update (1 of 900 KB)",
            "Extracting package...",
            "Update complete, launching Steam",
        ):
            with self.subTest(later):
                startup.note(self.OFFLINE, 1.0)
                self.assertEqual(startup.terminal, "offline")
                startup.note(later, 2.0)
                self.assertIsNone(startup.terminal, "the last word was progress, not a refusal")
        startup.note(self.OFFLINE, 3.0)
        startup.note("non-fatal noise", 4.0)
        self.assertEqual(startup.terminal, "offline", "a line that says nothing does not clear it")

    def test_a_client_that_went_offline_and_then_updated_takes_the_update_restart_not_the_offline_wait(
        self,
    ) -> None:
        self.runs = [
            {
                "log": [
                    self.OFFLINE,
                    "Downloading update (1,024 of 2,048 KB)",
                    "Update complete, launching Steam",
                ],
                "polls": 1,
                "code": 0,
            },
            {"visible_after": 0, "polls": 2, "code": 0},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started.count("steam"), 2)
        self.assertEqual(
            [
                seconds
                for seconds, _ in self.sleeps
                if seconds == session_launcher.OFFLINE_RETRY_SECONDS
            ],
            [],
            "no wait for the network: the update finished",
        )

    def test_phases_that_alternate_without_a_download_cannot_extend_the_deadline_without_bound(
        self,
    ) -> None:
        stall = session_launcher.STALL_SECONDS
        startup = session_launcher.Startup(0.0)
        startup.note("Checking for available updates", 10.0)
        startup.note("Verifying installation", 20.0)
        self.assertEqual(startup.deadline, 20.0 + stall)
        for repeat in range(1, 100):
            startup.note("Checking for available updates", 20.0 + repeat * 30)
            startup.note("Verifying installation", 20.0 + repeat * 30 + 1)
            startup.note("Downloading update (0 of 900 KB)", 20.0 + repeat * 30 + 2)
        self.assertEqual(
            startup.deadline, 20.0 + stall, "a phase seen before in this start is not progress"
        )
        startup.note("Downloading update (1 of 900 KB)", 4000.0)
        self.assertEqual(startup.deadline, 4000.0 + stall, "a growing byte count still is")
        self.runs = [
            {
                "polls": 10**9,
                "script": {
                    poll: [
                        "Checking for available updates" if poll % 2 else "Verifying installation"
                    ]
                    for poll in range(1, 4001)
                },
            }
        ]
        self.assertEqual(session_launcher.main(), 1)
        self.assertLess(
            self.clock,
            stall + 10,
            "startup ended a stall after the last new phase, not after the last line",
        )

    def test_a_number_too_long_to_convert_cannot_raise(self) -> None:
        digits = "9" * 320
        for line in (
            f"Downloading update ({digits} of 1 KB)",
            f"Downloading update (1 of {digits} KB)",
            f"Downloading update ({digits} of {digits} KB)",
            f"Downloading update ({'1,' * 160}1 of 5 KB)",
        ):
            with self.subTest(line=line[:40]):
                self.assertIsNone(session_launcher.classify(line))
                self.assertIsNone(session_launcher.Startup(0.0).note(line, 1.0))
        self.assertEqual(
            session_launcher.classify("Downloading update (999,999,999,999 of 999,999,999,999 KB)")[
                0
            ],
            "download",
        )
        self.assertIsNone(
            session_launcher.classify("Downloading update (9,999,999,999,999 of 5 KB)"),
            "sixteen characters",
        )

    def test_a_log_line_arrives_whole_even_when_it_is_written_in_pieces_and_a_final_partial_line_is_read(
        self,
    ) -> None:
        path = self.directory / "reader.log"
        reader = session_launcher.LogReader(path)
        self.assertEqual(reader.lines(), [])
        with path.open("ab") as stream:
            stream.write(b"Downloading update (1")
        self.assertEqual(reader.lines(), [], "no newline yet")
        with path.open("ab") as stream:
            stream.write(b",024 of 2,048 KB)\r\nsecond\nthird, no newline")
        self.assertEqual(reader.lines(), ["Downloading update (1,024 of 2,048 KB)", "second"])
        self.assertEqual(reader.lines(), [])
        self.assertEqual(reader.lines(final=True), ["third, no newline"])
        path.write_bytes(b"restarted\n")
        self.assertEqual(reader.lines(), ["restarted"], "a log that shrank is read from its start")
        path.write_bytes(b"\xffbad\n")
        self.assertEqual(
            reader.lines(), ["\ufffdbad"], "a byte that is not text is replaced, not raised"
        )

    def test_a_line_written_in_the_last_moment_before_the_exit_is_still_read(self) -> None:
        # The line lands during the poll that reports the exit: only a read after the exit sees it.
        self.runs = [
            {"polls": 1, "script": {2: [self.OFFLINE]}, "code": 1},
            {"visible_after": 0, "polls": 2, "code": 0},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            self.started.count("steam"), 2, "the late offline line made the exit an offline one"
        )

    def test_a_last_line_without_its_newline_is_read_once_the_client_has_exited(self) -> None:
        self.runs = [
            {"polls": 1, "script": {2: [(self.OFFLINE,)]}, "code": 1},
            {"visible_after": 0, "polls": 2, "code": 0},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            self.started.count("steam"), 2, "the unterminated offline line still decided the exit"
        )

    def test_offline_is_retried_only_when_offline_was_the_last_word_and_the_client_exited_normally(
        self,
    ) -> None:
        cases = {
            "a fatal error after the offline line": (
                {"log": [self.OFFLINE, "Fatal Error: no space left"], "polls": 1, "code": 1},
                1,
            ),
            "a crash by signal after the offline line": (
                {"log": [self.OFFLINE], "polls": 1, "code": -11},
                -11,
            ),
            "no offline line at all": ({"polls": 1, "code": 1}, 1),
        }
        for name, (run, expected) in cases.items():
            with self.subTest(name):
                self.started.clear()
                self.runs = [run]
                self.assertEqual(session_launcher.main(), expected)
                self.assertEqual(self.started.count("steam"), 1, name)

    def test_the_offline_message_wins_when_a_fatal_line_comes_first(self) -> None:
        self.runs = [
            {"log": ["Fatal Error: could not write", self.OFFLINE], "polls": 0, "code": 1},
            {"visible_after": 0, "polls": 2, "code": 0},
        ]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started.count("steam"), 2)

    def test_first_start_reports_before_fetch_and_runs_the_client_after_it(self) -> None:
        self.client.unlink()
        self.runs = [{"visible_after": 0, "polls": 2}]
        original = self.popen

        def popen(argv, **options):
            if argv[0] == session_launcher.FETCH_COMMAND:
                self.assertTrue((self.progress / "steam-starting").exists())
                self.assertFalse((self.progress / "steam-ready").exists())
                self.started.append("fetch")
                options["stdout"].write(b"progress 5 10\n")
                options["stdout"].flush()
                self.place_client()
                return self.process({"polls": 1})
            return original(argv, **options)

        with mock.patch.object(session_launcher.subprocess, "Popen", popen):
            self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started, ["fetch", "steam"])
        self.assertEqual(
            [line for _, line in self.told],
            ["steam-progress fetch", "steam-progress check"],
            "a fetch that was quick enough is told without its count",
        )

    def test_fetch_states_keep_steam_from_starting(self) -> None:
        self.client.unlink()
        # What the app is told after the first attempt that ends this way, before the launcher waits.
        expected = {
            session_launcher.FETCH_OFFLINE: ["steam-progress fetch", "steam-progress offline"],
            session_launcher.FETCH_SERVER: ["steam-progress fetch"],
            session_launcher.FETCH_CHECK_FAILED: ["steam-progress fetch"],
            session_launcher.FETCH_TLS: ["steam-progress fetch"],
            session_launcher.FETCH_OFFER_CHANGED: [
                "steam-progress fetch",
                "boot-error update-needed",
            ],
            session_launcher.FETCH_DISK: ["steam-progress fetch", "boot-error disk-full"],
        }
        for code, told in expected.items():
            with self.subTest(code=code):
                self.started.clear()
                self.told.clear()
                self.clock = 0

                def sleep(seconds):
                    self.clock += seconds
                    raise SystemExit

                with (
                    mock.patch.object(
                        session_launcher, "fetch_attempt", return_value=(code, 900, 0)
                    ),
                    mock.patch.object(session_launcher.time, "sleep", sleep),
                    self.assertRaises(SystemExit),
                ):
                    session_launcher.main()
                self.assertEqual(self.started, [])
                self.assertEqual([line for _, line in self.told], told)
                (self.progress / "steam-status").unlink(missing_ok=True)

    def test_a_fetch_tried_again_never_shows_the_count_of_the_try_before(self) -> None:
        self.client.unlink()
        reporter = session_launcher.Reporter(self.progress)
        tries = []

        def attempt(reporter, deadline, high_water):
            tries.append(self.clock)
            self.clock += 5
            if len(tries) == 1:
                reporter.counted("fetch", 900, 1000)
                return session_launcher.FETCH_SERVER, deadline, 900
            reporter.counted("fetch", 100, 1000)
            self.place_client()
            return 0, deadline, high_water

        with mock.patch.object(session_launcher, "fetch_attempt", attempt):
            self.assertEqual(session_launcher.await_client(self.client, reporter), 0)
        self.assertEqual(
            [line for _, line in self.told],
            [
                "steam-progress fetch",
                "steam-progress fetch 900 1000",
                "steam-progress fetch",
                "steam-progress fetch 100 1000",
            ],
            "the second try's 10% is not shown as the first one's 90%",
        )

    def test_a_download_pass_after_another_starts_its_percent_again(self) -> None:
        reporter = session_launcher.Reporter(self.progress)
        for line in ("Downloading update (100 of 100 KB)", "Downloading update (100 of 2000 KB)"):
            self.clock += 5
            session_launcher.tell(reporter, session_launcher.classify(line))
        self.assertEqual(
            [line for _, line in self.told],
            ["steam-progress download 102400 102400", "steam-progress download 102400 2048000"],
        )

    def refusing_markers(self, failures: dict[str, int | None]) -> list[tuple[float, str, bool]]:
        """The filesystem refuses the marker of each stage in `failures`, that many times (None: always).

        Returns the list the attempts are appended to: the time, the stage and whether it failed.
        """
        self.enterContext(contextlib.redirect_stderr(io.StringIO()))
        attempts: list[tuple[float, str, bool]] = []
        touch = Path.touch

        def refusing(path, *arguments, **options):
            stage = path.name
            if path.parent != self.progress or stage not in failures:
                return touch(path, *arguments, **options)
            refused = failures[stage] is None or failures[stage] > 0
            attempts.append((self.clock, stage, refused))
            if not refused:
                return touch(path, *arguments, **options)
            if failures[stage] is not None:
                failures[stage] -= 1
            raise OSError(errno.ENOMEM, "Cannot allocate memory")

        self.enterContext(mock.patch.object(Path, "touch", refusing))
        return attempts

    def test_a_stage_that_could_not_be_queued_is_queued_again_after_a_growing_pause(self) -> None:
        attempts = self.refusing_markers({"steam-ready": 4})
        self.runs = [{"visible_after": 1, "polls": 80, "code": 0}]
        self.assertEqual(session_launcher.main(), 0)
        ready = [when for when, stage, _ in attempts if stage == "steam-ready"]
        self.assertEqual(len(ready), 5, "four failures, then the marker")
        self.assertEqual(
            [round(later - earlier, 1) for earlier, later in zip(ready, ready[1:], strict=False)],
            [1.0, 2.0, 4.0, 8.0],
            "the pause doubles",
        )
        self.assertTrue((self.progress / "steam-ready").exists())

    def test_a_stage_that_never_gets_queued_is_not_asked_in_a_tight_loop(self) -> None:
        attempts = self.refusing_markers({"steam-ready": None})
        # Two hundred polls of half a second: a hundred seconds of a client that stays up.
        self.runs = [{"visible_after": 1, "polls": 200, "code": 0}]
        self.assertEqual(session_launcher.main(), 0, "the session goes on without it")
        times = [when for when, _, _ in attempts]
        gaps = [round(later - earlier, 1) for earlier, later in zip(times, times[1:], strict=False)]
        self.assertGreaterEqual(len(times), 7, "it is asked again")
        self.assertLess(len(times), 10, "but not at every poll")
        self.assertEqual(gaps[:6], [1.0, 2.0, 4.0, 8.0, 16.0, session_launcher.STAGE_RETRY_LONGEST])
        self.assertLessEqual(max(gaps), session_launcher.STAGE_RETRY_LONGEST + 0.5)
        self.assertFalse((self.progress / "steam-ready").exists())

    def test_the_stages_are_never_queued_out_of_order(self) -> None:
        attempts = self.refusing_markers({"steam-starting": 1, "steam-ready": 0})
        self.runs = [{"visible_after": 1, "polls": 8, "code": 0}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            [(stage, refused) for _, stage, refused in attempts],
            [("steam-starting", True), ("steam-starting", False), ("steam-ready", False)],
            "ready is not queued while the start is waiting",
        )

    def test_a_stage_waiting_behind_another_keeps_its_place_and_its_own_first_pause(self) -> None:
        attempts = self.refusing_markers({"steam-starting": 2, "steam-ready": 1})
        self.runs = [{"visible_after": 1, "polls": 40, "code": 0}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(
            [(stage, refused) for _, stage, refused in attempts],
            [
                ("steam-starting", True),
                ("steam-starting", True),
                ("steam-starting", False),
                ("steam-ready", True),
                ("steam-ready", False),
            ],
            "ready is queued after the start although it was waiting while the start failed twice",
        )
        self.assertEqual(
            [when for when, _, _ in attempts],
            [0.0, 1.0, 3.0, 3.0, 4.0],
            "the pause is the first one again once a stage was queued",
        )

    def test_a_client_that_cannot_be_started_is_told_as_failed(self) -> None:
        with (
            mock.patch.object(
                session_launcher, "start", side_effect=OSError(errno.ENOMEM, "no memory")
            ),
            self.assertRaises(OSError),
        ):
            session_launcher.main()
        self.assertEqual(self.told[-1][1], "boot-error failed")

    def test_an_installer_that_cannot_be_started_is_told_as_failed(self) -> None:
        self.client.unlink()
        with (
            mock.patch.object(
                session_launcher, "start", side_effect=OSError(errno.ENOMEM, "no memory")
            ),
            self.assertRaises(OSError),
        ):
            session_launcher.main()
        self.assertEqual(
            [line for _, line in self.told], ["steam-progress fetch", "boot-error failed"]
        )

    def test_an_installer_fetch_that_ends_for_no_known_reason_is_told_as_failed(self) -> None:
        self.client.unlink()
        with mock.patch.object(session_launcher, "fetch_attempt", return_value=(99, 900, 0)):
            self.assertEqual(session_launcher.main(), 99)
        self.assertEqual(self.started, [])
        self.assertEqual(
            [line for _, line in self.told], ["steam-progress fetch", "boot-error failed"]
        )

    def test_fetch_retry_policy(self) -> None:
        self.client.unlink()

        def check_retry(code, retries, reason):
            attempts = terminal_waits = 0
            self.clock = 0
            reporter = session_launcher.Reporter(self.progress)

            def attempt(told, deadline, high_water):
                nonlocal attempts
                attempts += 1
                self.assertLessEqual(attempts, retries, "terminal refusal started another fetch")
                if attempts == retries and code in (
                    session_launcher.FETCH_SERVER,
                    session_launcher.FETCH_TLS,
                ):
                    self.clock = deadline
                return code, deadline, high_water

            def sleep(seconds):
                nonlocal terminal_waits
                self.clock += seconds
                if attempts == retries:
                    self.assertEqual(reporter.line, f"boot-error {reason}")
                    terminal_waits += 1
                    if terminal_waits == 2:
                        raise SystemExit
                else:
                    self.assertEqual(reporter.line, "steam-progress fetch", "a retry is no error")

            with (
                mock.patch.object(session_launcher, "fetch_attempt", attempt),
                mock.patch.object(session_launcher.time, "sleep", sleep),
                self.assertRaises(SystemExit),
            ):
                session_launcher.await_client(self.client, reporter)
            self.assertEqual(attempts, retries)

        for code, retries, reason in (
            (session_launcher.FETCH_SERVER, 2, "server"),
            (session_launcher.FETCH_TLS, 2, "tls"),
            (session_launcher.FETCH_CHECK_FAILED, 3, "damaged"),
            (session_launcher.FETCH_DISK, 1, "disk-full"),
            (session_launcher.FETCH_OFFER_CHANGED, 1, "update-needed"),
        ):
            with self.subTest(code=code):
                check_retry(code, retries, reason)

    def test_manifest_failures_are_told_as_a_bad_response_or_a_changed_offer(self) -> None:
        fetcher = load_tool(
            "steam_caption_fetcher",
            f"{PRODUCER}/overlay/usr/local/libexec/kernarium-steam-fetch.py",
        )
        for body, reason in (
            (b"<html>", "server"),
            (b'"steamrt64" { "version" "1" "other" {} }', "update-needed"),
        ):
            with self.subTest(body=body):
                with self.assertRaises(fetcher.FetchError) as failure:
                    fetcher.parse_manifest(body)
                self.assertEqual(session_launcher.FETCH_REASONS[failure.exception.state], reason)

    def test_offline_stays_told_until_download_progress_resumes(self) -> None:
        self.client.unlink()
        reporter = session_launcher.Reporter(self.progress)

        def offline(told, deadline, high_water):
            return session_launcher.FETCH_OFFLINE, deadline, high_water

        def resume(told, deadline, high_water):
            self.assertEqual(reporter.line, "steam-progress offline")
            told.counted("fetch", 5, 10)
            self.place_client()
            return 0, deadline, high_water

        attempts = iter((offline, offline, resume))
        with mock.patch.object(
            session_launcher, "fetch_attempt", side_effect=lambda *args: next(attempts)(*args)
        ):
            self.assertEqual(session_launcher.await_client(self.client, reporter), 0)
        self.assertEqual(
            [line for _, line in self.told],
            ["steam-progress fetch", "steam-progress offline", "steam-progress fetch"],
            "two failed attempts told offline once, and the first real byte told the fetch",
        )

    def test_a_client_only_its_owner_may_execute_is_started(self) -> None:
        self.client.chmod(0o700)
        self.runs = [{"visible_after": 0, "polls": 2, "code": 0}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started, ["steam"])

    def test_the_client_steam_rewrites_to_0775_is_started_on_the_second_start(self) -> None:
        """Steam replaces its installer with itself and keeps group write access."""
        self.client.chmod(0o775)
        self.runs = [{"visible_after": 0, "polls": 2, "code": 0}]
        self.assertEqual(session_launcher.main(), 0)
        self.assertEqual(self.started, ["steam"])
        self.assertEqual(stat.S_IMODE(self.client.stat().st_mode), 0o775)

    def test_a_stalled_x_server_is_not_the_end_of_the_session(self) -> None:
        for error in (subprocess.TimeoutExpired("xwininfo", 5), FileNotFoundError("xwininfo")):
            with (
                self.subTest(error=type(error).__name__),
                mock.patch.object(session_launcher.subprocess, "run", side_effect=error),
            ):
                self.assertFalse(real_big_picture_visible())

    def x_tree(self, window: str, viewable: bool = True):
        """A fake `xwininfo`: the root's tree holds the web helper's windows and `window`'s line."""
        tree = (
            "xwininfo: Window id: 0x305 (the root window) (has no name)\n"
            "     10 children:\n"
            f"     {window}\n"
            '     0x1200003 "steamwebhelper": ("steamwebhelper" "Steamwebhelper")  200x200+0+0  +0+0\n'
            '     0xc00001 "steam": ("steam" "Steam")  10x10+10+10  +10+10\n'
            '     0x200001 "steamcompmgr": ()  1x1+0+0  +0+0\n'
        )
        state = "  Map State: IsViewable\n" if viewable else "  Map State: IsUnMapped\n"

        def run(command, **_):
            return subprocess.CompletedProcess(
                command, 0, stdout=state if "-id" in command else tree, stderr=""
            )

        return mock.patch.object(session_launcher.subprocess, "run", side_effect=run)

    def test_the_client_window_is_found_in_every_language_of_its_title(self) -> None:
        for window in (
            '0x2200034 "Steam Big Picture Mode": ("steamwebhelper" "steam")  1280x800+0+0  +0+0',
            '0x2200034 "Big-Picture-Modus": ("steamwebhelper" "steam")  1280x800+0+0  +0+0',
            '0x2200034 "Mode Big Picture": ("steamwebhelper" "steam")  1280x800+0+0  +0+0',
            '0x2200034 "Steam Big Picture Mode": ()  1280x800+0+0  +0+0',
        ):
            with self.subTest(window=window), self.x_tree(window):
                self.assertTrue(real_big_picture_visible())

    def test_the_client_window_counts_only_when_it_is_viewable(self) -> None:
        window = '0x2200034 "Big-Picture-Modus": ("steamwebhelper" "steam")  1280x800+0+0  +0+0'
        with self.x_tree(window, viewable=False):
            self.assertFalse(real_big_picture_visible())

    def test_the_windows_of_the_launcher_and_the_web_helper_are_not_the_client_window(self) -> None:
        with self.x_tree('0x2200035 "Steam": ("steam" "Steam")  10x10+0+0  +0+0'):
            self.assertFalse(real_big_picture_visible())

    def test_sigterm_runs_the_cleanup_and_stops_the_clients_whole_group(self) -> None:
        self.runs = [{"polls": 10**9}]
        sleeps = 0

        def sleep(seconds: float) -> None:
            nonlocal sleeps
            sleeps += 1
            if sleeps == 3:
                signal.raise_signal(
                    signal.SIGTERM
                )  # delivered to this process, handled by the launcher

        with (
            mock.patch.object(session_launcher.time, "sleep", sleep),
            self.assertRaises(SystemExit) as stopped,
        ):
            session_launcher.main()
        self.assertEqual(stopped.exception.code, 128 + signal.SIGTERM)
        groups = {pid for pid, number in self.signalled if number == signal.SIGTERM}
        self.assertEqual(len(groups), 1, "the client's group was stopped")
        self.assertEqual(
            signal.getsignal(signal.SIGTERM), signal.SIG_DFL, "the handler is put back"
        )

    def test_clean_early_stop_clears_the_marker_before_restoring_signal_handlers(self) -> None:
        original = signal.signal
        unlink = Path.unlink
        previous = {number: signal.getsignal(number) for number in (signal.SIGTERM, signal.SIGHUP)}
        restored = []

        def observe_restore(number, handler):
            if handler == previous[number]:
                self.assertFalse(self.crash_marker.exists())
                restored.append(number)
            return original(number, handler)

        def second_signal(path, *args, **kwargs):
            if path == self.crash_marker:
                signal.raise_signal(signal.SIGHUP)
            return unlink(path, *args, **kwargs)

        for number, marker_present in ((signal.SIGTERM, True), (signal.SIGHUP, False)):
            with self.subTest(number=number, marker_present=marker_present):

                def on_term(marker_present=marker_present):
                    self.assertEqual(self.crash_marker.exists(), marker_present)
                    signal.raise_signal(signal.SIGHUP)

                self.runs = [
                    {
                        "on_poll": {
                            1: self.crash_marker.touch if marker_present else lambda: None,
                            2: lambda number=number: signal.raise_signal(number),
                        },
                        "on_term": on_term,
                    }
                ]
                restored.clear()
                with (
                    mock.patch.object(signal, "signal", observe_restore),
                    mock.patch.object(Path, "unlink", second_signal),
                    self.assertRaises(SystemExit) as stopped,
                ):
                    session_launcher.main()
                self.assertEqual(stopped.exception.code, 128 + number)
                self.assertEqual(restored, list(previous))
                self.assertFalse(self.crash_marker.exists())

    def test_early_exit_without_the_supervisors_signal_handler_keeps_the_marker(self) -> None:
        for code in (0, -signal.SIGSEGV):
            with self.subTest(code=code):
                self.crash_marker.unlink(missing_ok=True)
                self.runs = [{"code": code, "on_poll": {1: self.crash_marker.touch}}]
                self.assertEqual(
                    session_launcher.main(), code or 1, "never a clean end on a blank screen"
                )
                self.assertTrue(self.crash_marker.exists())

    def test_stop_after_the_client_crashed_preserves_its_marker(self) -> None:
        def crash_and_stop() -> None:
            self.current.returncode = -signal.SIGSEGV
            signal.raise_signal(signal.SIGTERM)

        self.runs = [{"on_poll": {1: self.crash_marker.touch, 2: crash_and_stop}}]
        with self.assertRaises(SystemExit):
            session_launcher.main()
        self.assertTrue(self.crash_marker.exists())

    def test_stop_after_big_picture_keeps_the_marker_even_after_a_client_restart(self) -> None:
        for restart in (False, True):
            with self.subTest(restart=restart):
                self.crash_marker.unlink(missing_ok=True)
                stop = {
                    "polls": 6,
                    "on_poll": {
                        1: self.crash_marker.touch,
                        3: lambda: signal.raise_signal(signal.SIGTERM),
                    },
                }
                if restart:
                    self.runs = [{"visible_after": 0, "code": 42}, stop]
                else:
                    self.runs = [{"visible_after": 0, **stop}]
                with self.assertRaises(SystemExit):
                    session_launcher.main()
                self.assertTrue(self.crash_marker.exists())

    def test_each_update_phase_keeps_the_marker_on_stop(self) -> None:
        for line in (
            "Downloading update (0 of 900 KB)",
            "Extracting package",
            "Installing update",
        ):
            for log_poll in (1, 2):
                with self.subTest(line=line, read_before_stop=log_poll == 1):
                    self.crash_marker.unlink(missing_ok=True)
                    self.runs = [
                        {
                            "script": {log_poll: [line]},
                            "on_poll": {
                                1: self.crash_marker.touch,
                                2: lambda: signal.raise_signal(signal.SIGHUP),
                            },
                        }
                    ]
                    with self.assertRaises(SystemExit):
                        session_launcher.main()
                    self.assertTrue(self.crash_marker.exists())

    def test_an_update_in_a_previous_client_attempt_keeps_the_marker(self) -> None:
        self.runs = [
            {"log": ["Extracting package"], "code": 42},
            {
                "on_poll": {
                    1: self.crash_marker.touch,
                    2: lambda: signal.raise_signal(signal.SIGTERM),
                }
            },
        ]
        with self.assertRaises(SystemExit):
            session_launcher.main()
        self.assertTrue(self.crash_marker.exists())

    def test_a_preexisting_repair_marker_is_preserved_including_after_a_retry(self) -> None:
        for restart in (False, True):
            with self.subTest(restart=restart):
                self.crash_marker.touch()
                stop = {
                    "log": ["Verifying installation"],
                    "on_poll": {
                        1: self.crash_marker.touch,
                        2: lambda: signal.raise_signal(signal.SIGTERM),
                    },
                }
                retry = {"code": 42, "on_poll": {1: self.crash_marker.unlink}}
                self.runs = [retry, stop] if restart else [stop]
                with self.assertRaises(SystemExit):
                    session_launcher.main()
                self.assertTrue(self.crash_marker.exists())

    def stop_with_fresh_marker(self, **options) -> None:
        self.runs = [
            {
                "on_poll": {
                    1: self.crash_marker.touch,
                    2: lambda: signal.raise_signal(signal.SIGTERM),
                },
                **options,
            }
        ]
        with self.assertRaises(SystemExit):
            session_launcher.main()

    def test_a_client_failure_during_stop_preserves_the_marker(self) -> None:
        self.stop_with_fresh_marker(term_code=1)
        self.assertTrue(self.crash_marker.exists())

    def test_uncertain_marker_ownership_keeps_the_marker(self) -> None:
        lstat = Path.lstat

        def inspect(path):
            if path == self.crash_marker:
                raise PermissionError
            return lstat(path)

        with mock.patch.object(Path, "lstat", inspect):
            self.stop_with_fresh_marker()
        self.assertTrue(self.crash_marker.exists())

    def test_a_group_we_cannot_probe_preserves_the_marker(self) -> None:
        def group(process, number):
            if process is self.current and number == 0:
                return None
            return self.signal_group(process, number)

        with mock.patch.object(session_launcher, "signal_group", group):
            self.stop_with_fresh_marker()
        self.assertTrue(self.crash_marker.exists())

    def test_a_group_that_needs_sigkill_preserves_the_marker_even_if_its_leader_exited(
        self,
    ) -> None:
        def group(process, number):
            if process is self.current and number == 0:
                return True
            return self.signal_group(process, number)

        with mock.patch.object(session_launcher, "signal_group", group):
            self.stop_with_fresh_marker(term_code=0)
        self.assertIn((self.current.pid, signal.SIGKILL), self.signalled)
        self.assertTrue(self.crash_marker.exists())

    def test_marker_decision_checks_the_log_written_while_the_client_was_stopping(self) -> None:
        for data in (
            b"Installing update\n",
            b"Last line without a newline",
            b"x" * session_launcher.LOG_READ_BYTES + b"\n",
        ):
            with self.subTest(size=len(data)):
                self.crash_marker.unlink(missing_ok=True)
                self.log.write_bytes(b"")
                self.stop_with_fresh_marker(on_term=lambda data=data: self.log.write_bytes(data))
                self.assertTrue(self.crash_marker.exists())

    def test_an_unreadable_final_log_preserves_the_marker(self) -> None:
        self.stop_with_fresh_marker(on_term=self.log.unlink)
        self.assertTrue(self.crash_marker.exists())

    def test_incomplete_log_from_a_previous_attempt_keeps_the_marker(self) -> None:
        def finish_retry() -> None:
            self.log.write_bytes(b"Unterminated")

        self.runs = [
            {"code": 42, "on_poll": {1: finish_retry}},
            {
                "on_poll": {
                    1: self.crash_marker.touch,
                    2: lambda: signal.raise_signal(signal.SIGTERM),
                }
            },
        ]
        with self.assertRaises(SystemExit):
            session_launcher.main()
        self.assertTrue(self.crash_marker.exists())

    def test_a_second_supervisor_cannot_publish_or_clean_up_the_active_session(self) -> None:
        record = self.progress / "supervisor.pid"
        shown = self.progress / kernarium_markers.CLIENT_SHOWN
        status = self.progress / "steam-status"

        def second_start():
            told, snapshot = list(self.told), status.read_bytes()
            self.assertTrue(shown.exists())
            self.assertEqual(session_launcher.main(), 1)
            self.assertEqual(record.read_text(), "owner\n")
            self.assertTrue(shown.exists())
            self.assertEqual(self.told, told, "the second supervisor told the app nothing")
            self.assertEqual(status.read_bytes(), snapshot)

        self.runs = [{"visible_after": 0, "on_poll": {2: second_start}}, {"polls": 0}]
        with mock.patch.object(
            session_launcher, "publish_supervisor", side_effect=lambda: record.write_text("owner\n")
        ) as publish:
            self.assertEqual(session_launcher.main(), 0)
        publish.assert_called_once()
        self.assertEqual(self.started, ["steam"])
        self.assertFalse(record.exists())
        self.assertFalse(shown.exists())
        self.assertTrue((self.progress / "supervisor.lock").exists())


class SessionLauncherProcesses(unittest.TestCase):
    """The launcher itself, with real processes: its children and everything they start are stopped."""

    DRIVER = (
        "import importlib.util, sys\n"
        "from pathlib import Path\n"
        "sys.path.insert(0, str(Path(sys.argv[1]).parent))\n"
        "spec = importlib.util.spec_from_file_location('launcher', sys.argv[1])\n"
        "launcher = importlib.util.module_from_spec(spec); spec.loader.exec_module(launcher)\n"
        "launcher.STEAM_COMMAND = sys.argv[2]\n"
        "launcher.STEAM_PROGRESS = Path(sys.argv[3])\n"
        "launcher.OFFLINE_RETRY_SECONDS = 1\n"
        "launcher.big_picture_visible = lambda: False\n"
        "raise SystemExit(launcher.main())\n"
    )

    def test_a_group_that_is_gone_or_cannot_be_signalled_ends_the_stop(self) -> None:
        process = types.SimpleNamespace(
            pid=4242, returncode=None, poll=lambda: None, wait=lambda timeout=None: 0
        )
        for error in (ProcessLookupError(), PermissionError()):
            with (
                self.subTest(error=type(error).__name__),
                mock.patch.object(session_launcher.os, "killpg", side_effect=error) as killpg,
            ):
                self.assertFalse(session_launcher.signal_group(process, signal.SIGTERM))
                session_launcher.stop(process)
            self.assertEqual(
                killpg.call_count, 2, "one SIGTERM for each call; a gone group is not polled"
            )

    def alive(self, pid: int) -> bool:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        return True

    def wait_for(self, condition, what: str, seconds: float = 20) -> None:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if condition():
                return
            time.sleep(0.05)
        self.fail(f"timed out waiting for {what}")

    def test_children_and_what_they_started_are_stopped_across_an_offline_retry_and_a_sigterm(
        self,
    ) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        home = directory / "home"
        steam_dir = home / ".local/share/Steam"
        (steam_dir / "logs").mkdir(parents=True)
        (steam_dir / "steamrt64").mkdir()
        (directory / "run").mkdir()
        pids = directory / "pids"
        errors = directory / "driver.err"
        fake_steam = directory / "fake-steam"
        fake_steam.write_text(
            "#!/bin/sh\n"
            f'log="{steam_dir}/logs/bootstrap_log.txt"\n'
            f'attempt=$(wc -l < "{pids}" 2>/dev/null || echo 0)\n'
            "sleep 300 &\n"
            f'echo "steam $$ $!" >> "{pids}"\n'
            f'if [ "$(grep -c "^steam" "{pids}")" -le 1 ]; then\n'
            '  echo "Error: Steam needs to be online to update." >> "$log"\n'
            "  exit 1\n"
            "fi\n"
            "wait\n"
        )
        (steam_dir / "steamrt64/steam").write_text("x")
        for script in (fake_steam, steam_dir / "steamrt64/steam"):
            script.chmod(0o755)
        environment = {
            "PATH": os.environ["PATH"],
            "HOME": str(home),
            "XDG_RUNTIME_DIR": str(directory / "run"),
        }
        diagnostics = self.enterContext(errors.open("wb"))
        driver = subprocess.Popen(
            [
                sys.executable,
                "-I",
                "-B",
                "-c",
                self.DRIVER,
                str(ROOT / PRODUCER / "overlay" / LAUNCHER),
                str(fake_steam),
                str(directory / "run"),
            ],
            env=environment,
            start_new_session=True,
            stdout=subprocess.DEVNULL,
            stderr=diagnostics,
        )
        known: set[int] = {driver.pid}

        def recorded() -> list[tuple[str, int, int]]:
            if not pids.exists():
                return []
            return [
                (role, int(a), int(b))
                for role, a, b in (line.split() for line in pids.read_text().splitlines())
            ]

        try:
            # The first client says it is offline, leaves a child behind and exits; the launcher stops that child and tries again.
            self.wait_for(
                lambda: len([r for r in recorded() if r[0] == "steam"]) >= 2, "the second client"
            )
            first = [r for r in recorded() if r[0] == "steam"][0]
            second = [r for r in recorded() if r[0] == "steam"][1]
            known |= {first[1], first[2], second[1], second[2]}
            self.wait_for(
                lambda: not self.alive(first[2]), "the first client's leftover child to be stopped"
            )
            self.assertTrue(self.alive(second[1]) and self.alive(second[2]))
            self.assertIsNone(driver.poll(), "the launcher keeps running through the retry")
            os.kill(driver.pid, signal.SIGTERM)
            self.assertEqual(driver.wait(timeout=20), 128 + signal.SIGTERM, errors.read_text())
            self.wait_for(
                lambda: not any(self.alive(pid) for pid in known),
                "every process of the tree to be gone",
            )
        finally:
            for pid in sorted(known | {pid for _, a, b in recorded() for pid in (a, b)}):
                with contextlib.suppress(ProcessLookupError, PermissionError):
                    os.kill(pid, signal.SIGKILL)
            if driver.poll() is None:
                driver.kill()
            driver.wait(timeout=10)


class Lock(unittest.TestCase):
    def setUp(self) -> None:
        self.lock = lockfile.read_lock()

    def changed(self, **changes) -> dict:
        return {**json.loads(json.dumps(self.lock)), **changes}

    def refused(self, lock: dict, message: str, error: type = RuntimeError) -> None:
        with self.assertRaisesRegex(error, message):
            inputs.validate_lock(lock)

    def test_the_tracked_lock_is_valid_and_its_policy_digest_is_stable(self) -> None:
        digest = inputs.validate_lock(self.lock)
        self.assertRegex(digest, r"^[0-9a-f]{64}$")
        self.assertEqual(digest, inputs.validate_lock(dict(self.lock)))

    def test_the_lock_validates_from_the_command_line(self) -> None:
        printed = io.StringIO()
        with mock.patch("sys.stdout", printed):
            inputs.main(["--validate-lock-only"])
        self.assertIn("source lock is valid", printed.getvalue())
        with (
            mock.patch.object(lockfile, "read_lock", lambda: self.changed(schema=5)),
            self.assertRaisesRegex(RuntimeError, "another product"),
        ):
            inputs.main(["--validate-lock-only"])

    def test_the_lock_names_the_arch_day_the_keyring_and_the_host_packages(self) -> None:
        self.assertEqual(tuple(self.lock), lockfile.LOCK_KEYS)
        self.assertEqual(self.lock["schema"], lockfile.LOCK_SCHEMA)
        self.assertEqual(lockfile.LOCK_SCHEMA, 7)
        self.assertEqual(list(self.lock["arch_repositories"]), ["core", "extra", "multilib"])
        self.assertEqual(sorted(self.lock["arch_keyring"]), sorted(lockfile.KEYRING_KEYS))
        self.assertEqual(self.lock["arch_keyring"]["package"], "archlinux-keyring")
        self.assertEqual(len(set(self.lock["arch_keyring"]["master_keys"])), 5)
        self.assertEqual(
            [entry["name"] for entry in self.lock["host_packages"]],
            ["pacman-package-manager", "libalpm15", "libgpgme11t64", "makepkg"],
        )
        for entry in self.lock["host_packages"]:
            self.assertEqual(sorted(entry), sorted(lockfile.HOST_PACKAGE_KEYS))

    def test_the_urls_come_from_the_pinned_days(self) -> None:
        lock = {"arch_snapshot": "2026/12/15", "debian_snapshot": "20261203T144808Z"}
        self.assertEqual(
            lockfile.arch_repository_url(lock, "core"),
            "https://archive.archlinux.org/repos/2026/12/15/core/os/x86_64",
        )
        self.assertEqual(
            inputs.arch_url(lock, "extra", "bash-1:5.3-2-x86_64.pkg.tar.zst"),
            "https://archive.archlinux.org/repos/2026/12/15/extra/os/x86_64/bash-1%3A5.3-2-x86_64.pkg.tar.zst",
        )
        entry = {"filename": "pool/main/p/pacman-package-manager/makepkg_7.0.0-1+b1_amd64.deb"}
        self.assertEqual(
            lockfile.host_package_url(lock, entry),
            "https://snapshot.debian.org/archive/debian/20261203T144808Z/"
            "pool/main/p/pacman-package-manager/makepkg_7.0.0-1+b1_amd64.deb",
        )
        with self.assertRaises(ValueError):
            lockfile.host_package_url({"debian_snapshot": "latest"}, entry)
        with self.assertRaises(ValueError):
            lockfile.arch_repository_url(lock, "testing")
        with self.assertRaises(ValueError):
            lockfile.arch_repository_url({"arch_snapshot": "2026-12-15"}, "core")

    def test_signatures_are_judged_at_the_last_second_of_the_pinned_day(self) -> None:
        self.assertEqual(
            lockfile.arch_verify_time({"arch_snapshot": "2026/12/15"}),
            calendar.timegm((2026, 12, 15, 23, 59, 59, 0, 0, 0)),
        )
        self.assertEqual(
            lockfile.arch_verify_time({"arch_snapshot": "2026/12/31"}),
            calendar.timegm((2026, 12, 31, 23, 59, 59, 0, 0, 0)),
        )

    def test_the_lock_pins_no_file_of_valves(self) -> None:
        self.assertFalse([key for key in self.lock if key.startswith("steam_")])
        self.assertFalse((ROOT / PRODUCER / "steam-client.manifest").exists())

    def test_a_lock_with_altered_missing_or_extra_keys_is_refused(self) -> None:
        for key in lockfile.LOCK_KEYS:
            without = dict(self.lock)
            del without[key]
            with self.subTest(missing=key):
                self.refused(without, "keys differ from the lock schema")
            renamed = {
                ("renamed" if name == key else name): value for name, value in self.lock.items()
            }
            with self.subTest(renamed=key):
                self.refused(renamed, "keys differ from the lock schema")
        self.refused({**self.lock, "extra": 1}, "keys differ from the lock schema")
        self.refused({**self.lock, "debian_security_snapshot": "20261203T144808Z"}, "keys differ")
        self.refused({**self.lock, "debian_inrelease_sha256": {}}, "keys differ")

    def test_a_lock_of_another_schema_is_refused(self) -> None:
        for schema in (6, 8, 0, "7", None):
            with self.subTest(schema=schema):
                self.refused(self.changed(schema=schema), "describes another product")

    def test_the_arch_day_must_be_a_calendar_day_of_the_archive(self) -> None:
        for day in ("latest", "2026-12-15", "2026/12/15 ", "2026/12/5", "", "20261215"):
            with self.subTest(day=day):
                self.refused(self.changed(arch_snapshot=day), "Arch Linux Archive day", ValueError)
        with self.assertRaises(ValueError):
            inputs.validate_lock(self.changed(arch_snapshot="2026/13/45"))

    def test_the_lock_names_exactly_the_pinned_lists_with_sha256_digests(self) -> None:
        lists = self.lock["arch_repositories"]

        def without(name: str) -> dict:
            return {key: value for key, value in lists.items() if key != name}

        for name, change in {
            "no extra": without("extra"),
            "no core": without("core"),
            "no multilib": without("multilib"),
            "testing": {**lists, "testing": lists["core"]},
            "another name": {**without("multilib"), "testing": lists["multilib"]},
            "none": {},
        }.items():
            with self.subTest(name):
                self.refused(
                    self.changed(arch_repositories=change),
                    "must name exactly the pinned repositories",
                )
        for name in lockfile.ARCH_REPOSITORIES:
            for bad in ("a" * 63, "A" * 64, "a" * 65, "", None, 5, ["a" * 64]):
                with self.subTest(name=name, bad=bad):
                    self.refused(
                        self.changed(arch_repositories={**lists, name: bad}),
                        f"the {name} list digest is not a SHA-256",
                    )
        for bad in ([], "core", None):
            with self.subTest(bad=bad):
                self.refused(
                    self.changed(arch_repositories=bad), "must name exactly the pinned repositories"
                )

    def test_the_keyring_pin_has_its_own_keys_and_values(self) -> None:
        keyring = self.lock["arch_keyring"]
        for key in lockfile.KEYRING_KEYS:
            with self.subTest(missing=key):
                self.refused(
                    self.changed(
                        arch_keyring={name: value for name, value in keyring.items() if name != key}
                    ),
                    "arch_keyring keys differ",
                )
        self.refused(self.changed(arch_keyring={**keyring, "extra": 1}), "arch_keyring keys differ")
        self.refused(self.changed(arch_keyring="archlinux-keyring"), "arch_keyring keys differ")
        for name, change in {
            "another package": {"package": "archlinux-keyring-git"},
            "a short digest": {"sha256": "a" * 63},
            "an uppercase digest": {"sha256": "A" * 64},
            "no size": {"size": 0},
            "a negative size": {"size": -1},
            "a boolean size": {"size": True},
            "a text size": {"size": "1273506"},
            "no version": {"version": None},
            "a numeric version": {"version": 20261204},
        }.items():
            with self.subTest(name):
                self.refused(
                    self.changed(arch_keyring={**keyring, **change}),
                    "is not a pinned archlinux-keyring package",
                )

    def test_the_keyring_pins_exactly_five_distinct_master_keys(self) -> None:
        masters = self.lock["arch_keyring"]["master_keys"]
        other = f"{0xABCDEF:040X}"
        cases = {
            "four keys": masters[:4],
            "six keys": [*masters, other],
            "none": [],
            "a repeated key": [*masters[:4], masters[0]],
            "a lowercase key": [*masters[:4], masters[4].lower()],
            "a short key": [*masters[:4], masters[4][:39]],
            "a long key": [*masters[:4], masters[4] + "0"],
            "a key that is no hex": [*masters[:4], "G" * 40],
            "a key that is no text": [*masters[:4], 5],
            "a key that is a number of forty digits": [*masters[:4], int("1" * 40)],
            "a repeated key beside five": [*masters, masters[0]],
            "one text": " ".join(masters),
            "no list": None,
        }
        for name, bad in cases.items():
            with self.subTest(name):
                self.refused(
                    self.changed(arch_keyring={**self.lock["arch_keyring"], "master_keys": bad}),
                    "exactly five distinct master key fingerprints",
                )

    def test_the_debian_snapshot_is_a_timestamp(self) -> None:
        for bad in (
            "latest",
            "20261203",
            "2026-12-03T14:48:08Z",
            "20261203T144808",
            "20261203T144808Zx",
            "",
        ):
            with self.subTest(bad=bad):
                self.refused(self.changed(debian_snapshot=bad), "snapshot timestamp", ValueError)

    def test_the_host_packages_are_the_four_that_run_pacman_in_order(self) -> None:
        hosts = self.lock["host_packages"]
        cases = {
            "none": [],
            "a missing package": [*hosts[:3]],
            "a leading missing package": [*hosts[1:]],
            "a reordered pair": [hosts[1], hosts[0], *hosts[2:]],
            "an extra package": [*hosts, {**hosts[0], "name": "extra-package"}],
            "a repeated package": [*hosts, hosts[0]],
            "an unknown package": [{**hosts[0], "name": "pacman"}, *hosts[1:]],
            "no list": "pacman-package-manager",
            "an entry that is no object": [*hosts, "x"],
            "an entry that is no object among them": [hosts[0], 5, *hosts[1:]],
        }
        for name, bad in cases.items():
            with self.subTest(name):
                self.refused(
                    self.changed(host_packages=bad),
                    "host_packages must name exactly the pinned host",
                )

    def test_each_host_package_is_a_pinned_debian_package(self) -> None:
        hosts = self.lock["host_packages"]
        good = hosts[0]["filename"]
        cases = {
            "a key more": {"url": "https://example.invalid/x.deb"},
            "a short digest": {"sha256": "a" * 63},
            "an uppercase digest": {"sha256": "A" * 64},
            "no size": {"size": 0},
            "a boolean size": {"size": True},
            "a text size": {"size": "100"},
            "no version": {"version": None},
            "no file name": {"filename": None},
            "a file name outside the pool": {"filename": "dists/trixie/x.deb"},
            "a file name that is a URL": {"filename": "https://example.invalid/" + good},
            "a file name that is no package": {"filename": good[: -len(".deb")] + ".tar"},
            "an absolute file name": {"filename": "/" + good},
            "an uppercase file name": {"filename": good.replace("pool/main/p", "pool/main/P")},
        }
        for name, change in cases.items():
            with self.subTest(name):
                entries = [{**hosts[0], **change}, *hosts[1:]]
                self.refused(self.changed(host_packages=entries), "is not a pinned Debian package")
        for key in lockfile.HOST_PACKAGE_KEYS[1:]:
            with self.subTest(missing=key):
                entry = {name: value for name, value in hosts[0].items() if name != key}
                self.refused(
                    self.changed(host_packages=[entry, *hosts[1:]]),
                    "is not a pinned Debian package",
                )

    def test_the_graphics_sources_digest_is_the_tracked_lists(self) -> None:
        for bad in ("a" * 63, "A" * 64, None, 5):
            with self.subTest(bad=bad):
                self.refused(
                    self.changed(guest_graphics_sources_sha256=bad),
                    "guest_graphics_sources_sha256 is not a SHA-256",
                )
        self.refused(
            self.changed(guest_graphics_sources_sha256="00" * 32),
            "graphics sources differ from the lock",
        )
        self.assertEqual(
            self.lock["guest_graphics_sources_sha256"],
            lockfile.sha256_file(ROOT / "tools/rootfs/vulkan/sources.tsv"),
        )

    def test_a_lock_written_with_sorted_keys_is_the_same_lock(self) -> None:
        # resolve-pins.py writes its proposed lock with sorted keys.
        sorted_lock = json.loads(json.dumps(self.lock, sort_keys=True))
        self.assertNotEqual(tuple(sorted_lock), lockfile.LOCK_KEYS)
        self.assertEqual(inputs.validate_lock(sorted_lock), inputs.validate_lock(self.lock))

    def test_the_policy_digest_covers_every_file_the_roots_depend_on(self) -> None:
        names = [
            "sources.json",
            "prepare-base.sh",
            "run-in-root.sh",
            "steam_inputs.py",
            "arch_repo.py",
        ]
        names += [f"packages/{path.name}" for path in lockfile.PACKAGES.glob("*.txt")]
        self.assertIn("packages/first.txt", names)
        for name in names:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                kit = Path(directory)
                for source in names:
                    (kit / source).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy(ROOT / PRODUCER / source, kit / source)
                with (
                    mock.patch.object(inputs, "HERE", kit),
                    mock.patch.object(lockfile, "PACKAGES", kit / "packages"),
                ):
                    before = inputs.validate_lock(self.lock)
                    with (kit / name).open("a") as stream:
                        stream.write("\n# changed\n")
                    self.assertNotEqual(inputs.validate_lock(self.lock), before)

    def test_the_policy_digest_covers_a_package_list_added_to_the_directory(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            kit = Path(directory)
            for source in (
                "sources.json",
                "prepare-base.sh",
                "run-in-root.sh",
                "steam_inputs.py",
                "arch_repo.py",
            ):
                shutil.copy(ROOT / PRODUCER / source, kit / source)
            shutil.copytree(ROOT / PRODUCER / "packages", kit / "packages")
            with (
                mock.patch.object(inputs, "HERE", kit),
                mock.patch.object(lockfile, "PACKAGES", kit / "packages"),
            ):
                before = inputs.validate_lock(self.lock)
                (kit / "packages/more.txt").write_text("more\n")
                added = inputs.validate_lock(self.lock)
                self.assertNotEqual(added, before)
                # A list under another name is another list, whatever it holds.
                (kit / "packages/more.txt").rename(kit / "packages/other.txt")
                self.assertNotEqual(inputs.validate_lock(self.lock), added)
                (kit / "packages/other.txt").rename(kit / "packages/more.txt")
                self.assertEqual(inputs.validate_lock(self.lock), added)
                (kit / "packages/more.txt").unlink()
                self.assertEqual(inputs.validate_lock(self.lock), before)

    def test_the_package_lists_are_plain_and_distinct(self) -> None:
        seen: set[str] = set()
        for name in ("base", "desktop", "fonts", "builder"):
            names = lockfile.package_list(name)
            self.assertTrue(names)
            self.assertFalse(seen & set(names), name)
            seen |= set(names)
        self.assertIn("gamescope", lockfile.package_list("base"))
        self.assertIn("systemd", lockfile.package_list("base"))
        # The first transaction's packages are part of the base root, and no list has a backports list.
        self.assertTrue(set(lockfile.package_list("first")) <= set(lockfile.package_list("base")))
        self.assertFalse((lockfile.PACKAGES / "backports.txt").exists())
        with tempfile.TemporaryDirectory() as directory:
            for text in ("not fine\n", "-leading\n", "UPPER\n", "a\na\n"):
                (Path(directory) / "bad.txt").write_text(text)
                with self.subTest(text=text), self.assertRaises(ValueError):
                    lockfile.package_list("bad", Path(directory))

    def test_graphics_components_come_from_the_tracked_source_list(self) -> None:
        rows = inputs.graphics_rows()
        self.assertEqual(
            sorted(row["component"] for row in rows), sorted(inputs.GRAPHICS_COMPONENTS)
        )
        for row in rows:
            self.assertRegex(row["base_commit"], r"^[0-9a-f]{40}$")
            self.assertTrue(row["repository"].startswith("https://"))

    def test_the_graphics_directories_the_build_copies_are_the_verified_ones(self) -> None:
        printed = io.StringIO()
        with (
            mock.patch.object(
                sys,
                "argv",
                ["prepare-inputs.py", "--root", "/inputs", "--list-graphics-directories"],
            ),
            mock.patch("sys.stdout", printed),
        ):
            inputs.main()
        self.assertEqual(
            sorted(printed.getvalue().split()), sorted(inputs.GRAPHICS_DIRECTORIES.values())
        )
        script = (ROOT / PRODUCER / "build-graphics.sh").read_text()
        self.assertIn("--list-graphics-directories", script)
        self.assertNotIn('"$inputs/graphics-sources/."', script)

    def test_obsolete_inputs_are_pruned_without_deleting_other_paths(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            write(root / "steam-packages/a.zip", "a")
            write(root / "steam-packages/b.zip", "b")
            write(root / "steam-runtime.tar.xz", "r")
            write(root / "steam-installer" / "fixture.zip", "i")
            self.assertEqual(
                inputs.prune_superseded(root),
                ["steam-packages/a.zip", "steam-packages/b.zip", "steam-runtime.tar.xz"],
            )
            self.assertEqual([path.name for path in root.iterdir()], ["steam-installer"])
            self.assertEqual(inputs.prune_superseded(root), [])

    def test_pruning_follows_no_link(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            outside = root / "outside"
            write(outside / "keep", "k")
            (root / "inputs").mkdir()
            (root / "inputs/steam-packages").symlink_to(outside)
            (root / "inputs/steam-runtime.tar.xz").symlink_to(outside / "keep")
            self.assertEqual(inputs.prune_superseded(root / "inputs"), [])
            self.assertTrue((outside / "keep").is_file())


class Download(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def test_a_cached_payload_is_checked_and_a_missing_one_is_not_fetched_offline(self) -> None:
        path = self.directory / "payload"
        path.write_bytes(b"abc")
        digest = hashlib.sha256(b"abc").hexdigest()
        self.assertEqual(
            inputs.download("https://example.invalid/x", path, digest, size=3)["sha256"], digest
        )
        with self.assertRaisesRegex(RuntimeError, "checksum differs"):
            inputs.download("https://example.invalid/x", path, "00" * 32)
        with self.assertRaisesRegex(RuntimeError, "size differs"):
            inputs.download("https://example.invalid/x", path, digest, size=4)
        with self.assertRaisesRegex(RuntimeError, "missing"):
            inputs.download(
                "https://example.invalid/x", self.directory / "absent", digest, fetch=False
            )

    def serve(self, payload: bytes):
        class Response(io.BytesIO):
            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

        return mock.patch.object(
            inputs.urllib.request, "urlopen", lambda url, timeout=None: Response(payload)
        )

    def test_a_download_is_checked_before_it_takes_its_name(self) -> None:
        payload = b"payload"
        digest = hashlib.sha256(payload).hexdigest()
        path = self.directory / "cache/payload"
        for name, expected, size, message in (
            ("a bad digest", "00" * 32, len(payload), "downloaded checksum differs"),
            ("a bad size", digest, len(payload) + 1, "size differs from the lock"),
        ):
            with (
                self.subTest(name),
                self.serve(payload),
                self.assertRaisesRegex(RuntimeError, message),
            ):
                inputs.download("https://example.invalid/x", path, expected, size=size)
            self.assertEqual(
                sorted(entry.name for entry in path.parent.iterdir()), [], f"{name} leaves nothing"
            )
        with self.serve(payload):
            found = inputs.download("https://example.invalid/x", path, digest, size=len(payload))
        self.assertEqual((found["sha256"], path.read_bytes()), (digest, payload))
        self.assertEqual(sorted(entry.name for entry in path.parent.iterdir()), ["payload"])

    def test_a_cached_payload_is_not_fetched_again(self) -> None:
        path = self.directory / "payload"
        path.write_bytes(b"abc")
        with mock.patch.object(
            inputs.urllib.request, "urlopen", side_effect=AssertionError("fetched")
        ):
            inputs.download(
                "https://example.invalid/x", path, hashlib.sha256(b"abc").hexdigest(), size=3
            )

    def test_a_symlinked_payload_is_refused(self) -> None:
        target = self.directory / "target"
        target.write_bytes(b"x")
        (self.directory / "link").symlink_to(target)
        with self.assertRaisesRegex(RuntimeError, "symlink"):
            inputs.download("https://example.invalid/x", self.directory / "link", None)


def wayland_archive_fixture(manifest: Path) -> tuple[str, str, str, bytes]:
    name = "wayland-protocols-1.49.tar.xz"
    url = f"https://example.invalid/{name}"
    content = b"Wayland protocols archive fixture"
    digest = hashlib.sha256(content).hexdigest()
    manifest.write_text(f"name\turl\tsha256\n{name}\t{url}\t{digest}\n")
    return f"graphics-archives/{name}", url, digest, content


REAL_LOCK = lockfile.read_lock()
REAL_FETCH_GRAPHICS_SOURCE = inputs.fetch_graphics_source
REAL_PACKAGE_LIST = lockfile.package_list
REAL_SHA256_FILE = lockfile.sha256_file
REAL_SUBPROCESS_RUN = subprocess.run
LIST_COLUMNS = (
    "name version arch repository csize isize sha256 signature_sha256 reason root licences".split()
)


class ArchiveCase(unittest.TestCase):
    """The preparation tool against a synthetic archive: no network, no root builder, no Git.

    The lock is the tracked one with the digests of the synthetic lists, keyring and host packages.
    `prepare_base` stands in for prepare-base.sh and leaves what that script leaves behind.
    """

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.root = self.directory / "inputs"
        self.archives = 0
        self.use_archive()
        self.after_roots = lambda: None
        self.on_request = lambda url: None
        self.record_sums = True
        self.builds: list[dict] = []
        self.graphics: list[tuple[str, bool]] = []
        # Each request and graphics source fetch in order, and whether the package table was written by then.
        self.trace: list[tuple[str, str, bool]] = []
        manifest = self.directory / "archives.tsv"
        self.wayland, self.wayland_url, self.wayland_digest, self.wayland_content = (
            wayland_archive_fixture(manifest)
        )
        self.printed = self.enterContext(mock.patch("builtins.print"))
        for target, name, value in (
            (lockfile, "read_lock", lambda: self.lock),
            (lockfile, "package_list", self.package_list),
            (lockfile, "sha256_file", self.sha256_file),
            (inputs.platform, "system", lambda: "Linux"),
            (inputs.platform, "machine", lambda: "x86_64"),
            (inputs.shutil, "which", lambda name: "/bin/true"),
            (inputs, "fetch_graphics_source", self.fetch_graphics),
            (inputs, "GRAPHICS_ARCHIVES", manifest),
            (inputs.urllib.request, "urlopen", self.serve),
            (inputs.subprocess, "run", self.prepare_base),
        ):
            self.enterContext(mock.patch.object(target, name, value))

    def use_archive(
        self, sizes: dict[str, int] | None = None, installed: dict[str, int] | None = None
    ) -> None:
        """A fresh synthetic day; `sizes` and `installed` override the sizes a list row records."""
        self.archives += 1
        self.archive = FakeArchive(
            self.directory / f"archive-{self.archives}", REAL_LOCK, sizes=sizes, installed=installed
        )
        self.lock = self.archive.lock

    def package_list(self, name: str, directory: Path | None = None) -> list[str]:
        return REAL_PACKAGE_LIST(name, directory or self.archive.package_lists)

    def sha256_file(self, path: Path) -> str:
        if path == inputs.HERE / "sources.json":
            return hashlib.sha256(json.dumps(self.lock).encode()).hexdigest()
        return REAL_SHA256_FILE(path)

    def table_written(self) -> bool:
        return (self.root / "packages.tsv").is_file()

    def fetch_graphics(self, row, destination, *, fetch=True):
        self.graphics.append((row["component"], fetch))
        self.trace.append(("graphics", row["component"], self.table_written()))
        return {"component": row["component"]}

    def serve(self, request, timeout=None):
        url = request.full_url
        self.trace.append(("request", url, self.table_written()))
        self.on_request(url)
        if url == self.wayland_url:
            self.archive.requested.append(url)
            return io.BytesIO(self.wayland_content)
        return self.archive.serve(request, timeout)

    def prepare_base(self, command, check=False, pass_fds=(), env=None):
        """What prepare-base.sh leaves behind: the four files and the digests it recorded for them."""
        self.assertEqual(command[:2], ["bash", str(inputs.HERE / "prepare-base.sh")])
        root, policy = Path(command[2]), command[3]
        lock_file = root / ".prepare.lock"
        self.builds.append(
            {
                "root": root,
                "policy": policy,
                "env": env,
                "pass_fds": pass_fds,
                "host": list(command[4:]),
                "holds_lock": len(pass_fds) == 1
                and os.fstat(pass_fds[0]).st_ino == lock_file.stat().st_ino,
                "lists": {
                    name: (root / f"{name}.pkgs").read_text().splitlines()
                    for name in ("first", "base", "builder")
                },
                "packages_tsv": (root / "packages.tsv").read_text(),
            }
        )
        for name in inputs.ROOT_FILES:
            (root / name).write_text(f"{name} of policy {policy}\n")
        if self.record_sums:
            (root / ".roots-sums").write_text(
                "".join(
                    f"{hashlib.sha256((root / name).read_bytes()).hexdigest()}  {name}\n"
                    for name in inputs.ROOT_FILES
                )
            )
            (root / ".roots-policy").write_text(policy + "\n")
        self.after_roots()

    def prepare(self, *flags: str) -> None:
        inputs.main(["--root", str(self.root), *flags])

    def receipt(self) -> dict:
        return json.loads((self.root / "inputs.json").read_text())

    def requested(self) -> list[str]:
        return self.archive.requested

    def package_requests(self) -> list[str]:
        known = self.archive.package_urls() | self.archive.host_urls()
        return [url for url in self.archive.requested if url in known]

    def file_of(self, name: str, suffix: str = "") -> str:
        """The cache-relative path of a package's file."""
        return f"arch/packages/{self.archive.packages[name].filename}{suffix}"


class VerifyInputs(ArchiveCase):
    """`prepare-inputs.py --verify` and `--no-fetch` read what is there; they never fetch."""

    def setUp(self) -> None:
        super().setUp()
        self.prepare()
        self.pristine = (self.root / "inputs.json").read_text()
        self.requests_at_start = len(self.archive.requested)
        self.enterContext(
            mock.patch.object(
                inputs.urllib.request, "urlopen", side_effect=AssertionError("fetched")
            )
        )
        self.enterContext(
            mock.patch.object(inputs, "run_git", side_effect=AssertionError("git ran"))
        )
        self.enterContext(
            mock.patch.object(inputs.subprocess, "run", side_effect=AssertionError("prepared"))
        )

    def verify(self, flag: str = "--verify", *, real_graphics: bool = False) -> None:
        with contextlib.ExitStack() as stack:
            if real_graphics:
                stack.enter_context(
                    mock.patch.object(inputs, "fetch_graphics_source", REAL_FETCH_GRAPHICS_SOURCE)
                )
            self.prepare(flag)

    def receipt(self) -> dict:
        """The receipt the preparation wrote, whatever a test has written over it since."""
        return json.loads(self.pristine)

    def write_receipt(self, receipt: dict) -> None:
        (self.root / "inputs.json").write_text(json.dumps(receipt))

    def entry(self, receipt: dict, file: str) -> dict:
        (found,) = [entry for entry in receipt["payloads"] if entry["file"] == file]
        return found

    def test_a_complete_cache_verifies_without_a_request(self) -> None:
        for flag in ("--verify", "--no-fetch"):
            with self.subTest(flag=flag):
                self.verify(flag)
        self.assertEqual(len(self.archive.requested), self.requests_at_start)
        self.assertTrue(
            any(
                call.args[0].startswith("Verified Steam x86-64 build inputs")
                for call in self.printed.call_args_list
            )
        )

    def test_a_missing_graphics_source_is_reported_and_never_fetched(self) -> None:
        for flag in ("--verify", "--no-fetch"):
            with (
                self.subTest(flag=flag),
                self.assertRaisesRegex(RuntimeError, "prepared graphics source is missing"),
            ):
                self.verify(flag, real_graphics=True)

    def test_every_graphics_source_is_verified_without_fetching(self) -> None:
        self.graphics.clear()
        self.verify()
        self.assertEqual(
            sorted(component for component, _ in self.graphics), sorted(inputs.GRAPHICS_COMPONENTS)
        )
        self.assertEqual({fetch for _, fetch in self.graphics}, {False})

    def test_verification_of_a_legacy_cache_creates_no_lock_and_refuses_a_new_writer(self) -> None:
        (self.root / ".prepare.lock").unlink()
        self.verify()
        self.assertFalse((self.root / ".prepare.lock").exists())

        def start_writer(row, destination, *, fetch=False):
            (self.root / ".prepare.lock").touch()

        with (
            mock.patch.object(inputs, "fetch_graphics_source", start_writer),
            self.assertRaisesRegex(RuntimeError, "input cache changed during verification"),
        ):
            self.verify()

    def test_wayland_archive_is_required_and_rehashed_offline(self) -> None:
        archive = self.root / self.wayland
        archive.unlink()
        with self.assertRaisesRegex(RuntimeError, "prepared payload is missing"):
            self.verify("--no-fetch")
        archive.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs"):
            self.verify()
        receipt = self.receipt()
        self.entry(receipt, self.wayland)["sha256"] = hashlib.sha256(b"changed").hexdigest()
        self.write_receipt(receipt)
        with self.assertRaisesRegex(RuntimeError, "receipt differs from its pin"):
            self.verify()

    def test_a_prepared_cache_can_be_relocated(self) -> None:
        self.root = self.root.rename(self.directory / "relocated")
        with mock.patch.object(inputs, "fetch_graphics_source") as verify_graphics:
            self.verify()
        self.assertEqual(len(verify_graphics.call_args_list), len(inputs.GRAPHICS_COMPONENTS))
        self.assertTrue(
            all(call.args[1].is_relative_to(self.root) for call in verify_graphics.call_args_list)
        )

    def test_payload_names_are_normalized_relative_paths(self) -> None:
        for file in (
            self.wayland,
            "packages.tsv",
            "arch/core.db",
            self.file_of("bash"),
            self.file_of("bash", ".sig"),
            "host/makepkg_7.0.0-1+b1_amd64.deb",
        ):
            for name in (str(self.root / file), f"../inputs/{file}", f"./{file}", f"{file}/"):
                with (
                    self.subTest(name=name),
                    self.assertRaisesRegex(RuntimeError, "normalized relative path"),
                ):
                    receipt = self.receipt()
                    self.entry(receipt, file)["file"] = name
                    self.write_receipt(receipt)
                    self.verify()

    def test_a_payload_directory_symlink_is_refused(self) -> None:
        for directory in ("graphics-archives", "arch", "arch/packages", "host"):
            with self.subTest(directory=directory):
                parent = self.root / directory
                elsewhere = parent.rename(self.directory / "elsewhere")
                parent.symlink_to(elsewhere, target_is_directory=True)
                with self.assertRaisesRegex(RuntimeError, "payload path follows a symlink"):
                    self.verify()
                parent.unlink()
                elsewhere.rename(parent)
        self.verify()

    def test_a_changed_root_archive_fails_verification(self) -> None:
        for name in inputs.ROOT_FILES:
            with self.subTest(name=name):
                path = self.root / name
                original = path.read_bytes()
                path.write_text("changed")
                with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs"):
                    self.verify()
                path.write_bytes(original)
        self.verify()

    def test_roots_whose_recorded_digests_do_not_match_are_not_receipted(self) -> None:
        sums = self.root / ".roots-sums"
        sums.unlink()
        with self.assertRaisesRegex(RuntimeError, "no recorded digests"):
            inputs.read_root_sums(self.root)
        sums.write_text("".join(f"{'0' * 64}  {name}\n" for name in inputs.ROOT_FILES))
        self.assertEqual(sorted(inputs.read_root_sums(self.root)), sorted(inputs.ROOT_FILES))
        for line in (
            "not a digest  base.tar.zst\n",
            f"{'0' * 64}\n",
            f"{'0' * 64}  \n",
            f"{'A' * 64}  base.tar.zst\n",
        ):
            with self.subTest(line=line):
                sums.write_text(line)
                with self.assertRaisesRegex(RuntimeError, "malformed"):
                    inputs.read_root_sums(self.root)

    def test_roots_sums_that_do_not_list_exactly_the_four_archives_are_refused(self) -> None:
        sums = self.root / ".roots-sums"
        rows = [f"{'0' * 64}  {name}\n" for name in inputs.ROOT_FILES]
        cases = {
            "the package list row alone": (rows[1], "does not list exactly"),
            "no row for the builder": ("".join(rows[:2] + rows[3:]), "does not list exactly"),
            "an extra row": ("".join(rows) + f"{'0' * 64}  other.tsv\n", "does not list exactly"),
            "a repeated row": ("".join(rows) + rows[0], "twice"),
        }
        for name, (text, message) in cases.items():
            with self.subTest(name):
                sums.write_text(text)
                with self.assertRaisesRegex(RuntimeError, message):
                    inputs.read_root_sums(self.root)
        sums.unlink()
        sums.symlink_to(self.directory / "elsewhere")
        (self.directory / "elsewhere").write_text("".join(rows))
        with self.assertRaisesRegex(RuntimeError, "no recorded digests"):
            inputs.read_root_sums(self.root)

    def test_each_input_the_cache_must_hold_is_required(self) -> None:
        required = [
            "arch/core.db",
            "arch/extra.db",
            "arch/multilib.db",
            "packages.tsv",
            self.wayland,
            *inputs.ROOT_FILES,
            *(
                self.file_of(name, suffix)
                for name in ("glibc", "systemd", "bash", "cmake", "archlinux-keyring")
                for suffix in ("", ".sig")
            ),
            *(f"host/{Path(entry['filename']).name}" for entry in self.lock["host_packages"]),
        ]
        for flag in ("--verify", "--no-fetch"):
            for file in required:
                with self.subTest(flag=flag, file=file):
                    path = self.root / file
                    original = path.read_bytes()
                    path.unlink()
                    with self.assertRaisesRegex(
                        RuntimeError, f"prepared payload is missing: .*{re.escape(path.name)}"
                    ):
                        self.verify(flag)
                    path.write_bytes(original)
        self.verify()

    def test_a_cached_list_that_differs_from_the_lock_is_refused_before_it_is_read(self) -> None:
        for repository in lockfile.ARCH_REPOSITORIES:
            with self.subTest(repository=repository):
                path = self.root / f"arch/{repository}.db"
                original = path.read_bytes()
                write_list(path, [desc("other")])
                with self.assertRaisesRegex(
                    RuntimeError, f"cached payload checksum differs: .*{repository}.db"
                ):
                    self.verify()
                path.write_bytes(original)
        self.verify()

    def test_a_cached_package_that_differs_from_its_row_is_refused(self) -> None:
        for name in ("glibc", "bash", "cmake", "archlinux-keyring"):
            with self.subTest(name=name):
                path = self.root / self.file_of(name)
                original = path.read_bytes()
                path.write_bytes(b"another package of the same name")
                with self.assertRaisesRegex(
                    RuntimeError, "cached payload checksum differs: .*" + re.escape(path.name)
                ):
                    self.verify()
                path.write_bytes(original)
        self.verify()

    def test_a_cached_signature_that_differs_from_its_row_is_refused(self) -> None:
        path = self.root / self.file_of("systemd", ".sig")
        original = path.read_bytes()
        path.write_bytes(b"another signature")
        with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs: .*systemd"):
            self.verify()
        # A receipt that agrees with the changed file is no better: the list's row is the pin.
        receipt = self.receipt()
        self.entry(receipt, self.file_of("systemd", ".sig"))["sha256"] = sha(b"another signature")
        self.write_receipt(receipt)
        with self.assertRaisesRegex(RuntimeError, "receipt differs from its pin: .*systemd"):
            self.verify()
        path.write_bytes(original)

    def test_a_signature_file_of_a_listed_package_that_differs_from_its_row_is_refused(
        self,
    ) -> None:
        # `unused` is in the lists and in no closure: its signature file is no payload, and still it is read.
        stray = self.root / self.file_of("unused", ".sig")
        stray.write_bytes(self.archive.packages["unused"].signature)
        self.verify()
        stray.write_bytes(b"another signature")
        with self.assertRaisesRegex(
            RuntimeError, "signature file differs from the list's: unused-1-1"
        ):
            self.verify()

    def test_a_cached_host_package_that_differs_from_the_lock_is_refused(self) -> None:
        path = next((self.root / "host").glob("makepkg_*"))
        path.write_bytes(b"another package")
        with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs: .*makepkg"):
            self.verify()

    def test_a_changed_package_list_is_refused(self) -> None:
        path = self.root / "packages.tsv"
        path.write_text(path.read_text() + "extra\n")
        with self.assertRaisesRegex(
            RuntimeError, "cached payload checksum differs: .*packages.tsv"
        ):
            self.verify()

    def test_a_receipt_that_does_not_name_the_required_files_exactly_once_is_refused(self) -> None:
        stray = {"url": "", "file": self.file_of("unused"), "sha256": "0" * 64}
        for name, change in {
            "a package left out": lambda payloads: [
                entry for entry in payloads if entry["file"] != self.file_of("glibc")
            ],
            "a signature left out": lambda payloads: [
                entry for entry in payloads if entry["file"] != self.file_of("glibc", ".sig")
            ],
            "the list tsv left out": lambda payloads: [
                entry for entry in payloads if entry["file"] != "packages.tsv"
            ],
            "a host package left out": lambda payloads: [
                entry for entry in payloads if not entry["file"].startswith("host/makepkg")
            ],
            "an entry twice": lambda payloads: [*payloads, payloads[0]],
            "an unlisted file": lambda payloads: [*payloads, {**stray, "file": "stray"}],
            "a package of the lists no closure needs": lambda payloads: [*payloads, stray],
            "no payloads": lambda payloads: [],
        }.items():
            with self.subTest(name):
                receipt = self.receipt()
                receipt["payloads"] = change(receipt["payloads"])
                self.write_receipt(receipt)
                with self.assertRaisesRegex(
                    RuntimeError, "does not name the required files exactly once"
                ):
                    self.verify()

    def test_a_receipt_digest_that_differs_from_its_pin_is_refused(self) -> None:
        for file, message in (
            ("arch/core.db", "receipt differs from its pin: .*core.db"),
            ("arch/extra.db", "receipt differs from its pin: .*extra.db"),
            ("arch/multilib.db", "receipt differs from its pin: .*multilib.db"),
            (self.file_of("glibc"), "receipt differs from its pin: .*glibc"),
            (self.file_of("bash", ".sig"), "receipt differs from its pin: .*bash"),
            ("host/libalpm15_15.0.0-1+b1_amd64.deb", "receipt differs from its pin: .*libalpm15"),
            (self.wayland, "receipt differs from its pin: .*wayland"),
        ):
            with self.subTest(file=file):
                receipt = self.receipt()
                self.entry(receipt, file)["sha256"] = "1" * 64
                self.write_receipt(receipt)
                with self.assertRaisesRegex(RuntimeError, message):
                    self.verify()
        for bad in ("1" * 63, "A" * 64, None, 5):
            with self.subTest(bad=bad):
                receipt = self.receipt()
                self.entry(receipt, self.file_of("glibc"))["sha256"] = bad
                self.write_receipt(receipt)
                with self.assertRaisesRegex(RuntimeError, "receipt lacks a SHA-256"):
                    self.verify()

    def test_a_receipt_of_another_lock_or_policy_is_refused(self) -> None:
        for key, value in (
            ("arch_snapshot", "2026/12/14"),
            ("debian_snapshot", "20261126T023159Z"),
            ("arch_repositories", {"core": "1" * 64, "extra": "2" * 64}),
            ("host_packages", []),
        ):
            with self.subTest(key=key):
                receipt = self.receipt()
                receipt[key] = value
                self.write_receipt(receipt)
                with self.assertRaisesRegex(RuntimeError, "prepared input identities differ"):
                    self.verify()
        receipt = self.receipt()
        del receipt["arch_keyring"]
        self.write_receipt(receipt)
        with self.assertRaisesRegex(RuntimeError, "prepared input identities differ"):
            self.verify()
        receipt = self.receipt()
        receipt["policy_sha256"] = "3" * 64
        self.write_receipt(receipt)
        with self.assertRaisesRegex(RuntimeError, "prepared input policy differs"):
            self.verify()

    def test_a_lock_that_differs_from_the_receipt_is_refused(self) -> None:
        self.lock["arch_keyring"]["size"] += 1
        with self.assertRaisesRegex(RuntimeError, "prepared input identities differ"):
            self.verify()


class ListPackages(ArchiveCase):
    """`prepare-inputs.py --list-packages` fetches the pinned lists and nothing else."""

    def setUp(self) -> None:
        super().setUp()
        self.tsv = self.directory / "reports/packages.tsv"
        self.enterContext(
            mock.patch.object(
                inputs.subprocess, "run", side_effect=AssertionError("root builder ran")
            )
        )

    def list_packages(self) -> None:
        self.prepare("--list-packages", str(self.tsv))

    def test_only_the_pinned_lists_are_requested_and_the_package_list_is_written(self) -> None:
        self.list_packages()
        self.assertEqual(self.requested(), self.archive.list_urls())
        self.assertEqual(self.package_requests(), [])
        self.assertFalse((self.root / "arch/packages").exists())
        self.assertEqual(
            sorted(
                path.relative_to(self.root).as_posix()
                for path in self.root.rglob("*")
                if path.is_file()
            ),
            [".prepare.lock", "arch/core.db", "arch/extra.db", "arch/multilib.db"],
        )
        for name in ("inputs.json", "base.pkgs", "builder.pkgs", "first.pkgs", "packages.tsv"):
            self.assertFalse((self.root / name).exists(), name)
        self.assertEqual(self.graphics, [])
        self.assertEqual(self.builds, [])
        summary = [
            call.args[0]
            for call in self.printed.call_args_list
            if call.args[0].startswith("4 packages, ")
        ]
        self.assertEqual(len(summary), 1)
        self.assertTrue(summary[0].endswith(f": {self.tsv}"))

    def test_the_summary_totals_the_download_and_the_installed_size(self) -> None:
        # bash, glibc, systemd and cmake are the four packages; the keyring and the host packages are not counted.
        self.use_archive(
            sizes={"bash": 3 * 2**20 + 2**19, "glibc": 2**20, "unused": 2**30},
            installed={"systemd": 10 * 2**20, "cmake": 2**20, "unused": 2**30},
        )
        self.list_packages()
        summary = [
            call.args[0]
            for call in self.printed.call_args_list
            if call.args[0].startswith("4 packages, ")
        ]
        self.assertEqual(
            summary, [f"4 packages, 4.5 MiB to download, 11.0 MiB installed: {self.tsv}"]
        )

    def test_the_package_list_names_every_package_with_its_pins(self) -> None:
        self.list_packages()
        rows = [line.split("\t") for line in self.tsv.read_text().splitlines()]
        self.assertEqual(rows[0], LIST_COLUMNS)
        found = {row[0]: dict(zip(LIST_COLUMNS, row, strict=True)) for row in rows[1:]}
        self.assertEqual(len(found), len(rows) - 1)
        self.assertEqual(
            {name: row["root"] for name, row in found.items()},
            {
                "bash": "base",
                "glibc": "base",
                "systemd": "base",
                "cmake": "builder",
                "archlinux-keyring": "host",
                **{entry["name"]: "host" for entry in self.lock["host_packages"]},
            },
        )
        self.assertEqual(
            [row[0] for row in rows[-5:]], ["archlinux-keyring", *lockfile.HOST_PACKAGES]
        )
        bash = self.archive.packages["bash"]
        self.assertEqual(
            found["bash"],
            {
                "name": "bash",
                "version": "1:5.3-2",
                "arch": "x86_64",
                "repository": "core",
                "csize": str(len(bash.content)),
                "isize": "3000",
                "sha256": sha(bash.content),
                "signature_sha256": sha(bash.signature),
                "reason": "explicit",
                "root": "base",
                "licences": "MIT",
            },
        )
        self.assertEqual(found["glibc"]["reason"], "dependency")
        self.assertEqual(found["cmake"]["repository"], "extra")
        keyring = self.archive.packages["archlinux-keyring"]
        self.assertEqual(
            found["archlinux-keyring"],
            {
                "name": "archlinux-keyring",
                "version": keyring.version,
                "arch": "x86_64",
                "repository": "core",
                "csize": str(len(keyring.content)),
                "isize": "3000",
                "sha256": sha(keyring.content),
                "signature_sha256": sha(keyring.signature),
                "reason": "keyring",
                "root": "host",
                "licences": "MIT",
            },
        )
        for entry in self.lock["host_packages"]:
            self.assertEqual(
                found[entry["name"]],
                {
                    "name": entry["name"],
                    "version": entry["version"],
                    "arch": "amd64",
                    "repository": f"debian-{self.lock['debian_snapshot']}",
                    "csize": str(entry["size"]),
                    "isize": "-",
                    "sha256": entry["sha256"],
                    "signature_sha256": "-",
                    "reason": "host-tool",
                    "root": "host",
                    "licences": "-",
                },
            )
        self.assertNotIn("unused", found)

    def test_a_second_listing_reads_the_cached_lists_and_requests_nothing(self) -> None:
        self.list_packages()
        first = self.tsv.read_text()
        self.tsv.unlink()
        self.archive.requested.clear()
        with mock.patch.object(
            inputs.urllib.request, "urlopen", side_effect=AssertionError("fetched")
        ):
            self.list_packages()
        self.assertEqual(self.tsv.read_text(), first)

    def test_an_offline_listing_reads_the_cached_lists_and_requests_nothing(self) -> None:
        self.list_packages()
        first = self.tsv.read_text()
        self.tsv.unlink()
        with mock.patch.object(
            inputs.urllib.request, "urlopen", side_effect=AssertionError("requested")
        ):
            self.prepare("--offline", "--list-packages", str(self.tsv))
        self.assertEqual(self.tsv.read_text(), first)
        self.assertEqual(self.graphics, [])

    def test_an_offline_listing_without_the_lists_fails_and_requests_nothing(self) -> None:
        for cached in ((), ("core",), ("extra",)):
            with self.subTest(cached=cached):
                shutil.rmtree(self.root, ignore_errors=True)
                self.root.mkdir()
                (self.root / "arch").mkdir()
                for repository in cached:
                    (self.root / f"arch/{repository}.db").write_bytes(
                        self.archive.lists[repository]
                    )
                with (
                    mock.patch.object(
                        inputs.urllib.request, "urlopen", side_effect=AssertionError("requested")
                    ),
                    self.assertRaisesRegex(RuntimeError, "prepared payload is missing: .*\\.db"),
                ):
                    self.prepare("--offline", "--list-packages", str(self.tsv))
                self.assertFalse(self.tsv.exists())
        self.assertEqual(self.trace, [])

    def test_a_list_that_differs_from_the_lock_is_refused_before_any_package_is_fetched(
        self,
    ) -> None:
        for repository in lockfile.ARCH_REPOSITORIES:
            with self.subTest(repository=repository):
                shutil.rmtree(self.root, ignore_errors=True)
                self.archive.requested.clear()
                self.archive.replace_list(repository, [desc("other")])
                with self.assertRaisesRegex(
                    RuntimeError, f"downloaded checksum differs: {repository}.db"
                ):
                    self.list_packages()
                self.assertEqual(self.package_requests(), [])
                self.assertEqual(
                    self.requested()[-1], self.archive.url(repository, f"{repository}.db")
                )
                self.assertFalse((self.root / f"arch/{repository}.db").exists())
                self.assertFalse(self.tsv.exists())
                self.archive.contents[self.archive.url(repository, f"{repository}.db")] = (
                    self.archive.lists[repository]
                )

    def test_a_package_list_that_the_lists_cannot_satisfy_is_refused_after_the_lists_only(
        self,
    ) -> None:
        (self.archive.package_lists / "base.txt").write_text("bash\nnosuchpackage\n")
        with self.assertRaisesRegex(arch_repo.RepositoryError, "no package nosuchpackage"):
            self.list_packages()
        self.assertEqual(self.requested(), self.archive.list_urls())
        self.assertFalse(self.tsv.exists())

    def test_a_keyring_row_that_the_lock_does_not_pin_is_refused(self) -> None:
        keyring = self.lock["arch_keyring"]
        for key, value in (
            ("version", "20261203-1"),
            ("sha256", "5" * 64),
            ("size", keyring["size"] + 1),
        ):
            with self.subTest(key=key):
                shutil.rmtree(self.root, ignore_errors=True)
                self.lock["arch_keyring"] = {**keyring, key: value}
                with self.assertRaisesRegex(
                    RuntimeError, "keyring package is not the one the lock pins"
                ):
                    self.list_packages()
                self.assertFalse(self.tsv.exists())
        self.assertEqual(self.package_requests(), [])

    def test_the_list_is_refused_for_a_lock_that_is_not_valid(self) -> None:
        self.lock["schema"] = 5
        with self.assertRaisesRegex(RuntimeError, "another product"):
            self.list_packages()
        self.assertEqual(self.requested(), [])
        self.assertFalse(self.root.exists())

    def test_a_busy_cache_is_not_listed(self) -> None:
        self.root.mkdir()
        descriptor = os.open(self.root / ".prepare.lock", os.O_RDWR | os.O_CREAT, 0o644)
        self.addCleanup(os.close, descriptor)
        fcntl.flock(descriptor, fcntl.LOCK_SH)
        with self.assertRaisesRegex(RuntimeError, "input cache is busy"):
            self.list_packages()
        self.assertEqual(self.requested(), [])


class PrepareFlow(ArchiveCase):
    """The preparation run itself, with the network and the root builder replaced."""

    def test_the_receipt_holds_the_digests_the_root_builder_recorded(self) -> None:
        self.prepare()
        receipt = self.receipt()
        recorded = {Path(entry["file"]).name: entry for entry in receipt["payloads"]}
        for name in inputs.ROOT_FILES:
            self.assertEqual(
                recorded[name]["sha256"],
                hashlib.sha256((self.root / name).read_bytes()).hexdigest(),
            )
            self.assertEqual(recorded[name]["url"], f"prepared:arch-{self.lock['arch_snapshot']}")
        self.assertEqual(receipt["policy_sha256"], inputs.validate_lock(self.lock))
        self.assertEqual({key: receipt[key] for key in self.lock}, self.lock)
        self.assertEqual(
            sorted(entry["component"] for entry in receipt["graphics_sources"]),
            sorted(inputs.GRAPHICS_COMPONENTS),
        )

    def test_the_receipt_names_every_file_of_the_build_exactly_once(self) -> None:
        self.prepare()
        payloads = self.receipt()["payloads"]
        names = [entry["file"] for entry in payloads]
        expected = {
            "packages.tsv",
            self.wayland,
            *(f"arch/{name}.db" for name in lockfile.ARCH_REPOSITORIES),
            *inputs.ROOT_FILES,
            *(
                self.file_of(name, suffix)
                for name in ("glibc", "systemd", "bash", "cmake", "archlinux-keyring")
                for suffix in ("", ".sig")
            ),
            *(f"host/{Path(entry['filename']).name}" for entry in self.lock["host_packages"]),
        }
        self.assertEqual(len(names), len(set(names)))
        self.assertEqual(set(names), expected)
        for entry in payloads:
            self.assertEqual(
                entry["sha256"],
                hashlib.sha256((self.root / entry["file"]).read_bytes()).hexdigest(),
                entry["file"],
            )
            self.assertFalse(Path(entry["file"]).is_absolute())

    def test_every_file_is_requested_once_from_the_pinned_day(self) -> None:
        self.prepare()
        day = self.lock["arch_snapshot"]
        repos = f"https://archive.archlinux.org/repos/{day}"
        packages = {
            "glibc": "core",
            "systemd": "core",
            "archlinux-keyring": "core",
            "cmake": "extra",
        }
        expected = {
            self.wayland_url,
            f"{repos}/core/os/x86_64/core.db",
            f"{repos}/extra/os/x86_64/extra.db",
            f"{repos}/multilib/os/x86_64/multilib.db",
            # The epoch of bash's version is the colon of its file name, which the archive's URL spells %3A.
            f"{repos}/core/os/x86_64/bash-1%3A5.3-2-x86_64.pkg.tar.zst",
            f"{repos}/core/os/x86_64/bash-1%3A5.3-2-x86_64.pkg.tar.zst.sig",
        }
        for name, repository in packages.items():
            filename = self.archive.packages[name].filename
            expected |= {
                f"{repos}/{repository}/os/x86_64/{filename}",
                f"{repos}/{repository}/os/x86_64/{filename}.sig",
            }
        for entry in self.lock["host_packages"]:
            expected.add(
                f"https://snapshot.debian.org/archive/debian/{self.lock['debian_snapshot']}/{entry['filename']}"
            )
        self.assertEqual(sorted(self.requested()), sorted(expected))
        self.assertTrue((self.root / "arch/packages/bash-1:5.3-2-x86_64.pkg.tar.zst").is_file())
        urls = {entry["file"]: entry["url"] for entry in self.receipt()["payloads"]}
        self.assertEqual(
            urls["arch/packages/bash-1:5.3-2-x86_64.pkg.tar.zst"],
            f"{repos}/core/os/x86_64/bash-1%3A5.3-2-x86_64.pkg.tar.zst",
        )

    def test_the_lists_come_first_and_the_package_list_is_written_before_any_package(self) -> None:
        seen = []

        def look(url: str) -> None:
            if url in self.archive.package_urls() | self.archive.host_urls():
                tsv = self.root / "packages.tsv"
                seen.append(
                    (tsv.read_text() if tsv.is_file() else None, set(self.archive.requested))
                )

        self.on_request = look
        self.prepare()
        written = (self.root / "packages.tsv").read_text()
        self.assertEqual(
            len(seen), 14
        )  # five packages and their signatures, and the four host packages
        self.assertEqual(len(self.package_requests()), 14)
        for text, before in seen:
            self.assertEqual(text, written)
            self.assertTrue(set(self.archive.list_urls()) <= before)
        self.assertEqual(
            self.requested()[: len(self.archive.list_urls())], self.archive.list_urls()
        )

    def test_nothing_is_requested_or_fetched_before_the_lists_and_the_package_table(self) -> None:
        self.prepare()
        # No filter: every request and every graphics source fetch of the run, in the order they happened.
        before_table = [event for event in self.trace if not event[2]]
        self.assertEqual(
            before_table, [("request", url, False) for url in self.archive.list_urls()]
        )
        self.assertEqual(
            [url for kind, url, _ in self.trace[: len(before_table)] if kind == "request"],
            self.archive.list_urls(),
        )
        after_table = self.trace[len(before_table) :]
        self.assertTrue(all(written for _, _, written in after_table))
        self.assertEqual(
            sorted(name for kind, name, _ in after_table if kind == "graphics"),
            sorted(inputs.GRAPHICS_COMPONENTS),
        )
        requested = [url for kind, url, _ in after_table if kind == "request"]
        self.assertIn(self.wayland_url, requested)
        self.assertEqual(len(requested), 1 + len(self.package_requests()))
        # The lists are the only Arch index that is read, and no index of the Debian archive is.
        self.assertFalse([url for url in self.requested() if "/dists/" in url])

    def test_a_clean_run_whose_lists_do_not_resolve_requests_no_graphics_input(self) -> None:
        def bad_extra_list() -> None:
            self.archive.replace_list("extra", [desc("other")])

        def bad_keyring_row() -> None:
            self.lock["arch_keyring"]["sha256"] = "5" * 64

        def unsatisfiable_list() -> None:
            (self.archive.package_lists / "base.txt").write_text("bash\nnosuchpackage\n")

        cases = {
            "a list that is not the lock's": (bad_extra_list, RuntimeError, "checksum differs"),
            "a keyring the lock does not pin": (bad_keyring_row, RuntimeError, "keyring package"),
            "a package list the lists cannot satisfy": (
                unsatisfiable_list,
                arch_repo.RepositoryError,
                "no package nosuchpackage",
            ),
        }
        for name, (damage, error, message) in cases.items():
            with self.subTest(name):
                shutil.rmtree(self.root, ignore_errors=True)
                self.use_archive()
                self.trace.clear()
                self.graphics.clear()
                damage()
                with self.assertRaisesRegex(error, message):
                    self.prepare()
                self.assertEqual(self.graphics, [])
                self.assertFalse([event for event in self.trace if event[0] == "graphics"])
                self.assertNotIn(self.wayland_url, self.requested())
                self.assertEqual(self.package_requests(), [])
                self.assertFalse((self.root / "graphics-archives").exists())
                self.assertFalse((self.root / "graphics-sources").exists())
                self.assertFalse((self.root / "inputs.json").exists())

    def test_an_offline_run_without_the_lists_reaches_no_graphics_input(self) -> None:
        with (
            mock.patch.object(
                inputs.urllib.request, "urlopen", side_effect=AssertionError("requested")
            ),
            self.assertRaisesRegex(RuntimeError, "prepared payload is missing: .*core.db"),
        ):
            self.prepare("--offline")
        self.assertEqual(self.trace, [])
        self.assertEqual(self.builds, [])

    def test_the_package_list_is_written_before_a_failed_download_too(self) -> None:
        url = self.archive.url("core", self.archive.packages["glibc"].filename)
        self.archive.contents[url] = b"not glibc"
        with self.assertRaisesRegex(RuntimeError, "downloaded checksum differs: glibc"):
            self.prepare()
        self.assertTrue((self.root / "packages.tsv").is_file())
        self.assertFalse((self.root / "inputs.json").exists())

    def test_wayland_protocols_is_fetched_once_and_recorded_from_the_manifest(self) -> None:
        self.prepare()
        requests = list(self.requested())
        self.prepare()
        receipt = self.receipt()
        self.assertEqual(self.requested(), requests)
        self.assertEqual(self.requested().count(self.wayland_url), 1)
        self.assertIn(
            {"url": self.wayland_url, "file": self.wayland, "sha256": self.wayland_digest},
            receipt["payloads"],
        )
        self.assertEqual((self.root / self.wayland).read_bytes(), self.wayland_content)

    def test_wrong_wayland_protocols_bytes_never_take_the_pinned_name(self) -> None:
        self.wayland_content = b"not the pinned archive"
        with self.assertRaisesRegex(RuntimeError, "downloaded checksum differs: wayland-protocols"):
            self.prepare()
        self.assertEqual(list((self.root / self.wayland).parent.iterdir()), [])
        self.assertFalse((self.root / "inputs.json").exists())
        self.assertEqual(self.package_requests(), [])

    def test_a_package_whose_bytes_are_not_its_rows_never_takes_its_name(self) -> None:
        url = self.archive.url("core", self.archive.packages["systemd"].filename)
        self.archive.contents[url] = b"another package"
        with self.assertRaisesRegex(RuntimeError, "downloaded checksum differs: systemd-259-1"):
            self.prepare()
        self.assertEqual(list((self.root / "arch/packages").glob("systemd-*")), [])
        self.assertEqual(list((self.root / "arch/packages").glob(".download-*")), [])
        self.assertFalse((self.root / "inputs.json").exists())
        self.assertEqual(self.builds, [])

    def test_a_package_of_another_size_than_its_row_never_takes_its_name(self) -> None:
        self.use_archive(sizes={"bash": 5})
        with self.assertRaisesRegex(RuntimeError, "size differs from the lock: bash-1:5.3-2"):
            self.prepare()
        self.assertEqual(list((self.root / "arch/packages").glob("bash-*")), [])
        self.assertEqual(self.builds, [])

    def test_a_signature_file_that_is_not_its_rows_never_takes_its_name(self) -> None:
        url = self.archive.url("core", self.archive.packages["glibc"].filename + ".sig")
        self.archive.contents[url] = b"another signature"
        with self.assertRaisesRegex(
            RuntimeError, "downloaded checksum differs: glibc-2.42-1-x86_64.pkg.tar.zst.sig"
        ):
            self.prepare()
        self.assertEqual(list((self.root / "arch/packages").glob("glibc-*.sig")), [])
        self.assertEqual(self.builds, [])

    def test_a_host_package_that_is_not_the_locks_never_takes_its_name(self) -> None:
        entry = self.lock["host_packages"][2]
        self.archive.contents[lockfile.host_package_url(self.lock, entry)] = b"another package"
        with self.assertRaisesRegex(RuntimeError, "downloaded checksum differs: libgpgme11t64"):
            self.prepare()
        self.assertEqual(list((self.root / "host").glob("libgpgme*")), [])
        self.assertEqual(self.builds, [])

    def test_a_host_package_of_another_size_than_the_lock_never_takes_its_name(self) -> None:
        self.lock["host_packages"][1]["size"] += 1
        with self.assertRaisesRegex(RuntimeError, "size differs from the lock: libalpm15"):
            self.prepare()
        self.assertEqual(list((self.root / "host").glob("libalpm*")), [])
        self.assertEqual(self.builds, [])

    def test_a_root_file_the_root_builder_did_not_leave_is_missing_and_never_fetched(self) -> None:
        self.after_roots = lambda: (self.root / "builder.packages.tsv").unlink()
        requests = len(self.requested())
        with self.assertRaisesRegex(
            RuntimeError, "prepared payload is missing: .*builder.packages.tsv"
        ):
            self.prepare()
        self.assertFalse((self.root / "inputs.json").exists())
        self.assertNotIn("prepared:", " ".join(self.requested()[requests:]))

    def test_a_list_that_differs_from_the_lock_is_refused_before_any_package_is_fetched(
        self,
    ) -> None:
        self.archive.replace_list("extra", [desc("cmake", depends=("glibc",))])
        with self.assertRaisesRegex(RuntimeError, "downloaded checksum differs: extra.db"):
            self.prepare()
        self.assertEqual(self.package_requests(), [])
        self.assertFalse((self.root / "packages.tsv").exists())

    def test_a_keyring_row_that_the_lock_does_not_pin_is_refused_before_any_package_is_fetched(
        self,
    ) -> None:
        self.lock["arch_keyring"]["sha256"] = "5" * 64
        with self.assertRaisesRegex(RuntimeError, "keyring package is not the one the lock pins"):
            self.prepare()
        self.assertEqual(self.package_requests(), [])
        self.assertFalse((self.root / "packages.tsv").exists())

    def test_the_root_builder_is_given_what_the_lock_pins(self) -> None:
        self.prepare()
        (build,) = self.builds
        self.assertEqual(build["root"], self.root)
        self.assertEqual(build["policy"], inputs.validate_lock(self.lock))
        year, month, day = map(int, self.lock["arch_snapshot"].split("/"))
        self.assertEqual(
            build["env"]["ARCH_VERIFY_TIME"],
            str(calendar.timegm((year, month, day, 23, 59, 59, 0, 0, 0))),
        )
        self.assertEqual(
            build["env"]["ARCH_VERIFY_TIME"], str(lockfile.arch_verify_time(self.lock))
        )
        self.assertEqual(
            build["env"]["ARCH_MASTER_KEYS"], " ".join(self.lock["arch_keyring"]["master_keys"])
        )
        self.assertEqual(len(build["env"]["ARCH_MASTER_KEYS"].split()), 5)
        self.assertEqual(build["env"]["ARCH_NOT_UNPACKED"], " ".join(lockfile.NOT_UNPACKED))
        self.assertEqual(build["env"]["PATH"], os.environ["PATH"])
        self.assertTrue(build["holds_lock"], "the root builder keeps the cache lock")

    def test_the_root_builder_installs_the_package_files_each_list_names(self) -> None:
        self.prepare()
        (build,) = self.builds
        packages = self.archive.packages
        file = lambda *names: sorted(packages[name].filename for name in names)  # noqa: E731
        # first.txt names systemd; the closure adds glibc, which systemd needs.
        self.assertEqual(sorted(build["lists"]["first"]), file("glibc", "systemd"))
        self.assertEqual(sorted(build["lists"]["base"]), file("bash", "glibc", "systemd"))
        self.assertEqual(
            sorted(build["lists"]["builder"]), file("bash", "glibc", "systemd", "cmake")
        )
        self.assertEqual(build["packages_tsv"], (self.root / "packages.tsv").read_text())
        self.assertNotIn(packages["archlinux-keyring"].filename, build["lists"]["builder"])

    def pinned_host_arguments(self) -> list[str]:
        return [
            f"{entry['sha256']}:{Path(entry['filename']).name}"
            for entry in self.lock["host_packages"]
        ]

    def test_the_root_builder_is_told_exactly_the_host_packages_the_lock_pins(self) -> None:
        self.prepare()
        (build,) = self.builds
        self.assertEqual(build["host"], self.pinned_host_arguments())
        self.assertEqual(len(build["host"]), 4)

    def host_files(self) -> dict[str, bytes]:
        return {path.name: path.read_bytes() for path in (self.root / "host").iterdir()}

    def advance_the_debian_pin(self, content: bytes, *, serve: bool) -> dict:
        """Move only the Debian pin of makepkg (the Arch day and the graphics sources stay); the entry it had."""
        entry = self.lock["host_packages"][3]
        earlier = dict(entry)
        entry.update(
            version="7.0.1-1",
            filename="pool/main/p/pacman-package-manager/makepkg_7.0.1-1_amd64.deb",
            sha256=sha(content),
            size=len(content),
        )
        if serve:
            self.archive.contents[lockfile.host_package_url(self.lock, entry)] = content
        return earlier

    def return_to_the_debian_pin(self, earlier: dict) -> None:
        self.lock["host_packages"][3].clear()
        self.lock["host_packages"][3].update(earlier)

    def test_a_host_file_the_lock_does_not_name_stays_and_never_reaches_the_root_builder(
        self,
    ) -> None:
        self.prepare()
        pinned = self.host_files()
        self.assertEqual(len(pinned), 4)
        host = self.root / "host"
        stale = {
            "pacman-package-manager_9.9.9-1_amd64.deb": b"a later version",
            "zzz_1_amd64.deb": b"a name that sorts last",
            "notes.txt": b"no package",
        }
        for name, content in stale.items():
            (host / name).write_bytes(content)
        (host / "linked.deb").symlink_to(host / next(iter(pinned)))
        (host / ".download-crash").mkdir()
        self.builds.clear()
        self.prepare()
        self.assertEqual(
            sorted(path.name for path in host.iterdir()),
            sorted([*pinned, *stale, "linked.deb", ".download-crash"]),
        )
        (build,) = self.builds
        self.assertEqual(build["host"], self.pinned_host_arguments())

    def test_an_offline_run_for_a_debian_pin_the_cache_lacks_fails_and_deletes_nothing(
        self,
    ) -> None:
        self.prepare()
        cache = self.host_files()
        requests = list(self.requested())
        earlier = self.advance_the_debian_pin(b"a newer makepkg", serve=False)
        self.builds.clear()
        with self.assertRaisesRegex(RuntimeError, "prepared payload is missing: .*makepkg_7.0.1-1"):
            self.prepare("--offline")
        self.assertEqual(self.host_files(), cache)
        self.assertEqual(self.builds, [])
        self.assertEqual(self.requested(), requests)
        # The pin the cache was prepared for still prepares offline, with every file it needs.
        self.return_to_the_debian_pin(earlier)
        self.prepare("--offline")
        (build,) = self.builds
        self.assertEqual(build["host"], self.pinned_host_arguments())
        self.assertEqual(self.host_files(), cache)
        self.assertEqual(self.requested(), requests)

    def test_a_cache_with_two_debian_pins_rebuilds_the_roots_from_the_pin_it_is_asked_for(
        self,
    ) -> None:
        self.prepare()
        earlier = self.advance_the_debian_pin(b"a newer makepkg", serve=True)
        self.prepare()
        (first, second) = self.builds
        self.assertNotEqual(first["host"], second["host"])
        both = self.host_files()
        self.assertEqual(len(both), 5)
        self.return_to_the_debian_pin(earlier)
        self.builds.clear()
        self.prepare("--offline")
        (build,) = self.builds
        self.assertEqual(build["host"], self.pinned_host_arguments())
        self.assertEqual(len(build["host"]), 4)
        self.assertEqual(self.host_files(), both)

    def test_the_first_transaction_must_be_part_of_the_base_root(self) -> None:
        (self.archive.package_lists / "first.txt").write_text("cmake\n")
        with self.assertRaisesRegex(
            RuntimeError, "packages/first.txt needs packages the base root does not hold"
        ):
            self.prepare()
        self.assertEqual(self.builds, [])
        self.assertFalse((self.root / "inputs.json").exists())
        (self.archive.package_lists / "first.txt").write_text("nosuchpackage\n")
        with self.assertRaisesRegex(arch_repo.RepositoryError, "no package nosuchpackage"):
            self.prepare()

    def test_a_package_list_the_lists_cannot_satisfy_fetches_no_package(self) -> None:
        (self.archive.package_lists / "builder.txt").write_text("nosuchpackage\n")
        with self.assertRaisesRegex(arch_repo.RepositoryError, "no package nosuchpackage"):
            self.prepare()
        self.assertEqual(self.package_requests(), [])
        self.assertEqual(self.builds, [])

    def test_an_offline_rebuild_from_a_complete_cache_makes_no_request(self) -> None:
        self.prepare()
        first = self.receipt()
        for name in (
            *inputs.ROOT_FILES,
            "inputs.json",
            ".roots-sums",
            ".roots-policy",
            "base.pkgs",
            "builder.pkgs",
            "first.pkgs",
        ):
            (self.root / name).unlink()
        self.graphics.clear()
        with mock.patch.object(
            inputs.urllib.request, "urlopen", side_effect=AssertionError("requested")
        ):
            self.prepare("--offline")
        self.assertEqual(self.receipt(), first)
        self.assertEqual(len(self.builds), 2)
        self.assertEqual({fetch for _, fetch in self.graphics}, {False})
        self.assertEqual(
            sorted(component for component, _ in self.graphics), sorted(inputs.GRAPHICS_COMPONENTS)
        )
        self.assertEqual(self.builds[1]["lists"], self.builds[0]["lists"])

    def test_an_offline_run_without_an_input_fails_and_requests_nothing(self) -> None:
        self.prepare()
        requests = list(self.requested())
        inputs_needed = [
            self.wayland,
            "arch/core.db",
            "arch/extra.db",
            "arch/multilib.db",
            self.file_of("glibc"),
            self.file_of("systemd", ".sig"),
            self.file_of("archlinux-keyring"),
            self.file_of("cmake"),
            "host/libalpm15_15.0.0-1+b1_amd64.deb",
        ]
        for file in inputs_needed:
            with self.subTest(file=file):
                path = self.root / file
                original = path.read_bytes()
                path.unlink()
                with (
                    mock.patch.object(
                        inputs.urllib.request, "urlopen", side_effect=AssertionError("requested")
                    ),
                    self.assertRaisesRegex(
                        RuntimeError, f"prepared payload is missing: .*{re.escape(path.name)}"
                    ),
                ):
                    self.prepare("--offline")
                path.write_bytes(original)
        self.assertEqual(self.requested(), requests)
        # The same cache is complete again, and the same run goes through.
        self.prepare("--offline")

    def test_an_offline_run_never_creates_a_cache(self) -> None:
        with (
            mock.patch.object(
                inputs.urllib.request, "urlopen", side_effect=AssertionError("requested")
            ),
            self.assertRaisesRegex(RuntimeError, "prepared payload is missing"),
        ):
            self.prepare("--offline")
        self.assertEqual(self.builds, [])
        self.assertFalse((self.root / "inputs.json").exists())

    def test_the_receipt_is_written_only_after_the_roots_are_made(self) -> None:
        def look() -> None:
            self.assertFalse((self.root / "inputs.json").exists())

        self.after_roots = look
        self.prepare()
        self.assertTrue((self.root / "inputs.json").is_file())

    def test_a_lock_that_changes_the_policy_is_rejected_by_the_root_builder_and_the_cache_stays(
        self,
    ) -> None:
        self.prepare()
        kept = {
            name: (self.root / name).read_bytes()
            for name in (*inputs.ROOT_FILES, "inputs.json", ".roots-sums", ".roots-policy")
        }
        policy = inputs.validate_lock(self.lock)
        self.assertEqual((self.root / ".roots-policy").read_text().strip(), policy)
        snapshot = self.lock["debian_snapshot"]
        # Another valid snapshot of the Debian host packages: the lock, and so the policy, differ.
        self.lock["debian_snapshot"] = "20261126T023159Z"

        def real_script(command, check=False, pass_fds=(), env=None):
            return REAL_SUBPROCESS_RUN(
                command,
                check=check,
                capture_output=True,
                pass_fds=pass_fds,
                env=env,
                text=True,
                timeout=30,
            )

        with mock.patch.object(inputs.subprocess, "run", real_script):
            with self.assertRaises(subprocess.CalledProcessError) as rejected:
                self.prepare()
        self.assertIn("the prepared roots belong to another lock", rejected.exception.stderr)
        self.assertNotEqual(inputs.validate_lock(self.lock), policy)
        self.assertEqual({name: (self.root / name).read_bytes() for name in kept}, kept)
        self.assertEqual(list(self.root.glob(".download-*")), [])
        # The lock that made the roots goes through, and the receipt is the one it made.
        self.lock["debian_snapshot"] = snapshot
        self.prepare()
        self.assertEqual(self.receipt()["policy_sha256"], policy)

    def check_concurrent_preparation(self, *, pause: str) -> None:
        self.root.mkdir()
        alias = self.directory / "cache-alias"
        alias.symlink_to(self.root, target_is_directory=True)
        first = self.lock
        second = json.loads(json.dumps(first))
        second["debian_snapshot"] = "20261126T023159Z"
        request = local()
        original_read_sums = inputs.read_root_sums
        original_write_text = Path.write_text
        first_base_ready = Event()
        second_checked_cache = Event()
        first_at_pause = Event()
        finish_first_roots = Event()
        finish_second_roots = Event()
        finish_pause = Event()

        def await_step(event: Event, description: str) -> None:
            self.assertTrue(event.wait(12), description)

        def sha256_file(path):
            if path == inputs.HERE / "sources.json":
                return hashlib.sha256(json.dumps(request.lock).encode()).hexdigest()
            return REAL_SHA256_FILE(path)

        def run(lock, root, *flags):
            request.lock = lock
            try:
                inputs.main(["--root", str(root), *flags])
            except RuntimeError as error:
                return str(error)
            finally:
                if lock is second and not flags:
                    second_checked_cache.set()

        def prepare_roots(command, *, check=False, pass_fds=(), env=None):
            # Model the builder's policy check, which only rejects a different
            # policy once both archives exist. Pause A with only its base present.
            base = self.root / "base.tar.zst"
            builder = self.root / "builder.tar.zst"
            if base.exists() and builder.exists():
                self.assertEqual((self.root / ".roots-policy").read_text().strip(), command[3])
            if request.lock is first:
                base.write_text("first base archive\n")
                first_base_ready.set()
                await_step(finish_first_roots, "waiting to finish first roots")
            else:
                second_checked_cache.set()
                await_step(finish_second_roots, "waiting to finish second roots")
            self.prepare_base(command, check=check, pass_fds=pass_fds, env=env)

        def pause_first() -> None:
            first_at_pause.set()
            await_step(finish_pause, "waiting to publish the first cache")

        def read_sums(root):
            if pause == "sums" and request.lock is first:
                pause_first()
            return original_read_sums(root)

        def write_text(path, *arguments, **keywords):
            if pause == "receipt" and path.name == "inputs.json" and request.lock is first:
                pause_first()
            return original_write_text(path, *arguments, **keywords)

        with (
            mock.patch.object(lockfile, "read_lock", lambda: request.lock),
            mock.patch.object(lockfile, "sha256_file", sha256_file),
            mock.patch.object(inputs.subprocess, "run", prepare_roots),
            mock.patch.object(inputs, "read_root_sums", read_sums),
            mock.patch.object(Path, "write_text", write_text),
            ThreadPoolExecutor(max_workers=2) as pool,
        ):
            try:
                first_result = pool.submit(run, first, self.root)
                await_step(first_base_ready, "waiting for the incomplete first cache")
                second_result = pool.submit(run, second, alias)
                await_step(second_checked_cache, "waiting for the second cache check")
                finish_first_roots.set()
                await_step(first_at_pause, "waiting for the first publication to pause")
                during_publication = run(first, alias, "--verify")
                finish_second_roots.set()
                contender_error = second_result.result(timeout=12)
                finish_pause.set()
                self.assertIsNone(first_result.result(timeout=12))
            finally:
                finish_first_roots.set()
                finish_second_roots.set()
                finish_pause.set()

            request.lock = first
            policy = inputs.validate_lock(first)
            receipt = json.loads((self.root / "inputs.json").read_text())
            self.assertEqual(
                (receipt["policy_sha256"], (self.root / ".roots-policy").read_text().strip()),
                (policy, policy),
                "receipt and roots policy must both belong to the first lock",
            )
            self.assertEqual(
                {key: receipt[key] for key in first}, first, "receipt contains the wrong lock"
            )
            for name in inputs.ROOT_FILES:
                self.assertEqual((self.root / name).read_text(), f"{name} of policy {policy}\n")
            self.assertIsNone(run(first, self.root, "--verify"))
            self.assertIn("prepared input identities differ", run(second, alias, "--verify"))
            self.assertIn("input cache is busy", contender_error or "")
            self.assertIn("input cache is busy", during_publication or "")

    def test_concurrent_preparation_cannot_mix_roots_before_receipting(self) -> None:
        self.check_concurrent_preparation(pause="sums")

    def test_concurrent_preparation_cannot_publish_a_receipt_beside_another_lock(self) -> None:
        self.check_concurrent_preparation(pause="receipt")

    def test_a_root_archive_changed_after_its_digest_was_recorded_is_not_receipted(self) -> None:
        self.after_roots = lambda: (self.root / "base.tar.zst").write_text("replaced")
        with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs"):
            self.prepare()
        self.assertFalse((self.root / "inputs.json").exists())

    def test_roots_without_recorded_digests_are_not_receipted(self) -> None:
        self.record_sums = False
        with self.assertRaisesRegex(RuntimeError, "no recorded digests"):
            self.prepare()
        self.assertFalse((self.root / "inputs.json").exists())

    def test_a_native_x86_64_linux_host_with_its_tools_is_required_to_prepare(self) -> None:
        with mock.patch.object(inputs.platform, "system", lambda: "Darwin"):
            with self.assertRaisesRegex(RuntimeError, "requires native x86-64 Linux"):
                self.prepare()
        with mock.patch.object(inputs.platform, "machine", lambda: "arm64"):
            with self.assertRaisesRegex(RuntimeError, "requires native x86-64 Linux"):
                self.prepare()
        with mock.patch.object(
            inputs.shutil, "which", lambda name: None if name == "dpkg-deb" else "/bin/true"
        ):
            with self.assertRaisesRegex(RuntimeError, "the build host lacks: dpkg-deb"):
                self.prepare()
        self.assertEqual(self.requested(), [])
        # Listing and verifying need none of it.
        with mock.patch.object(inputs.platform, "system", lambda: "Darwin"):
            self.prepare("--list-packages", str(self.directory / "list.tsv"))


class GraphicsSource(unittest.TestCase):
    """The shallow fetch of a pinned release tag, against a local repository."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(mock.patch("builtins.print"))
        self.origin = self.directory / "origin"
        self.origin.mkdir()
        self.git("init", "-q", ".")
        (self.origin / "file").write_text("one\n")
        self.git("add", "file")
        self.git("commit", "-q", "-m", "one")
        self.git("tag", "-a", "v1", "-m", "release")
        self.row = {
            "component": "mesa",
            "repository": f"file://{self.origin}",
            "release_ref": "v1",
            "release_object": self.git("rev-parse", "refs/tags/v1"),
            "base_commit": self.git("rev-parse", "HEAD"),
            "base_tree": self.git("rev-parse", "HEAD^{tree}"),
        }

    def git(self, *arguments: str) -> str:
        # Fixture commits are made as the caller, like the replays under test.
        return subprocess.run(
            ["git", *arguments],
            cwd=self.origin,
            check=True,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            env=patch_series.isolated_environment(),
        ).stdout.strip()

    def test_the_pinned_tag_is_fetched_and_verified(self) -> None:
        found = inputs.fetch_graphics_source(self.row, self.directory / "mesa")
        self.assertEqual(found["commit"], self.row["base_commit"])
        # A second call re-verifies what is there and fetches nothing.
        inputs.fetch_graphics_source(
            {**self.row, "repository": "file:///nonexistent"}, self.directory / "mesa"
        )

    def test_a_tag_that_names_other_objects_is_refused_and_leaves_no_clone(self) -> None:
        for key in ("release_object", "base_commit", "base_tree"):
            destination = self.directory / f"mesa-{key}"
            with (
                self.subTest(key=key),
                self.assertRaisesRegex(RuntimeError, "not the pinned source"),
            ):
                inputs.fetch_graphics_source({**self.row, key: "0" * 40}, destination)
            self.assertEqual(
                sorted(path.name for path in self.directory.glob(f"mesa-{key}*")),
                [],
                "a clone that is not the pinned source never takes its place",
            )

    def test_verification_reads_what_is_there_and_fetches_nothing(self) -> None:
        destination = self.directory / "mesa"
        with (
            mock.patch.object(inputs, "run_git", side_effect=AssertionError("git ran")),
            self.assertRaisesRegex(RuntimeError, "prepared graphics source is missing"),
        ):
            inputs.fetch_graphics_source(self.row, destination, fetch=False)
        self.assertFalse(destination.exists())
        inputs.fetch_graphics_source(self.row, destination)
        self.assertEqual(
            inputs.fetch_graphics_source(
                {**self.row, "repository": "file:///nonexistent"}, destination, fetch=False
            )["commit"],
            self.row["base_commit"],
        )
        with self.assertRaisesRegex(RuntimeError, "not the pinned source"):
            inputs.fetch_graphics_source(
                {**self.row, "base_tree": "0" * 40}, destination, fetch=False
            )


def write_needing(path: Path, *needed: str) -> None:
    """An x86-64 ELF shared object whose dynamic section needs the given sonames, as `readelf -d` shows them."""
    names, offsets = b"\0", []
    for name in needed:
        offsets.append(len(names))
        names += name.encode() + b"\0"
    program, dynamic_size = 64, 16 * (len(needed) + 2)
    dynamic_at, base = program + 2 * 56, 0x400000
    strtab_at = dynamic_at + dynamic_size
    total = strtab_at + len(names)
    header = bytearray(64)
    header[:6] = b"\x7fELF\x02\x01"
    header[16:20] = struct.pack("<HH", 3, AMD64)
    struct.pack_into("<Q", header, 32, program)
    struct.pack_into("<HHH", header, 54, 56, 2, 0)
    load = struct.pack("<IIQQQQQQ", 1, 5, 0, base, base, total, total, 0x1000)
    dyn = struct.pack(
        "<IIQQQQQQ",
        2,
        6,
        dynamic_at,
        base + dynamic_at,
        base + dynamic_at,
        dynamic_size,
        dynamic_size,
        8,
    )
    entries = b"".join(struct.pack("<qQ", 1, offset) for offset in offsets)
    entries += struct.pack("<qQ", 5, base + strtab_at) + struct.pack("<qQ", 0, 0)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(header) + load + dyn + entries + names)


class Omitted(unittest.TestCase):
    """What the image leaves out of its packages: the list, its removal and the audit that nothing is left."""

    HEADER = omitted.HEADER + "\n"

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.root = self.directory / "root"
        self.list = self.directory / "omitted.tsv"
        self.rows = [
            "package\tleaver\tleaver\t2-1\ta reason",
            "file\tusr/lib/stayer/plugin.so\tstayer\t1:3-1\tneeds leaver",
            "library\tlibleave.so.2\tleaver\t2-1\tleft out with its package",
        ]
        write(self.list, "# a comment\n" + self.HEADER + "".join(row + "\n" for row in self.rows))
        write_package(
            self.root,
            "leaver",
            "2-1",
            [
                "usr/lib/libleave.so.2",
                "usr/lib/leave/data",
                "usr/share/shared/leaver.txt",
                "usr/bin/leave-link",
            ],
        )
        write(self.root / "usr/lib/libleave.so.2", "x")
        write(self.root / "usr/lib/leave/data", "x")
        write(self.root / "usr/share/shared/leaver.txt", "x")
        (self.root / "usr/bin").mkdir(parents=True, exist_ok=True)
        (self.root / "usr/bin/leave-link").symlink_to("../lib/libleave.so.2")
        write_package(
            self.root,
            "stayer",
            "1:3-1",
            ["usr/lib/stayer/plugin.so", "usr/share/shared/stayer.txt", "usr/share/stayer.desktop"],
        )
        write_needing(self.root / "usr/lib/stayer/plugin.so", "libleave.so.2", "libc.so.6")
        write(self.root / "usr/share/shared/stayer.txt", "x")
        write(self.root / "usr/share/stayer.desktop", "x")

    def installed(self):
        return licences.installed_database(self.root)

    def read(self, *rows: str, header: str | None = None) -> list:
        write(self.list, (header or self.HEADER) + "".join(row + "\n" for row in rows))
        return omitted.read(self.list)

    def test_the_tracked_list_is_read_and_names_the_packages_left_out_with_their_plug_ins(
        self,
    ) -> None:
        entries = omitted.read()
        names = omitted.package_names(entries)
        self.assertEqual(
            [name for name in names if not name.startswith("lib32-")],
            ["kdsoap-ws-discovery-client", "libfdk-aac", "ripgrep", "ripgrep-all"],
        )
        # What a list names stays: only what a named 32-bit package pulls in and nothing needs leaves.
        self.assertFalse(set(names) & set(lockfile.image_packages()))
        self.assertIn("lib32-mesa", names)
        by_kind = {kind: [e.name for e in entries if e.kind == kind] for kind in omitted.KINDS}
        self.assertIn("usr/lib/qt6/plugins/kf6/kio/smb.so", by_kind["file"])
        self.assertIn("usr/lib/spa-0.2/bluez5/libspa-codec-bluez5-aac.so", by_kind["file"])
        self.assertIn("usr/lib32/libdrm_intel.so.1", by_kind["file"])
        self.assertEqual(by_kind["library"], ["libKDSoapWSDiscoveryClient.so.0", "libfdk-aac.so.2"])
        self.assertTrue(all(entry.reason for entry in entries))

    def test_a_malformed_list_is_refused(self) -> None:
        good = self.rows[0]
        cases = {
            "a wrong header": ([good], "kind\tname\tpackage\tversion\n"),
            "a short row": (["package\tleaver\tleaver\t2-1"], None),
            "an empty reason": (["package\tleaver\tleaver\t2-1\t"], None),
            "an unknown kind": (["unit\tleaver\tleaver\t2-1\tr"], None),
            "a package row naming another package": (["package\tleaver\tother\t2-1\tr"], None),
            "an invalid package name": (["package\tLeaver\tLeaver\t2-1\tr"], None),
            "a version with a space": (["package\tleaver\tleaver\t2 1\tr"], None),
            "an absolute file": (["file\t/usr/lib/x\tstayer\t1-1\tr"], None),
            "a file with a parent step": (["file\tusr/../x\tstayer\t1-1\tr"], None),
            "a file that is a directory": (["file\tusr/lib/\tstayer\t1-1\tr"], None),
            "a library that is a path": (
                ["package\tleaver\tleaver\t2-1\tr", "library\tusr/lib/libx.so.2\tleaver\t2-1\tr"],
                None,
            ),
            "a library that is not a soname": (
                ["package\tleaver\tleaver\t2-1\tr", "library\tlibleave\tleaver\t2-1\tr"],
                None,
            ),
            "a library of a package that stays": (["library\tlibx.so.1\tstayer\t1-1\tr"], None),
            "a library at another version": (
                ["package\tleaver\tleaver\t2-1\tr", "library\tlibx.so.1\tleaver\t3-1\tr"],
                None,
            ),
            "a file of an omitted package": (
                ["package\tleaver\tleaver\t2-1\tr", "file\tusr/lib/x\tleaver\t2-1\tr"],
                None,
            ),
            "rows out of order": (["package\tzed\tzed\t1-1\tr", "package\tabc\tabc\t1-1\tr"], None),
            "a row twice": ([good, good], None),
            "kinds out of order": (
                ["library\tlibx.so.1\tleaver\t2-1\tr", "package\tleaver\tleaver\t2-1\tr"],
                None,
            ),
        }
        self.assertEqual(len(self.read(good)), 1)
        for name, (rows, header) in cases.items():
            with self.subTest(name):
                with self.assertRaises(ValueError):
                    self.read(*rows, header=header)
        write(self.list, "")
        with self.assertRaises(ValueError):
            omitted.read(self.list)

    def test_the_pins_must_hold_for_the_root(self) -> None:
        entries = self.read(*self.rows)
        omitted.check_pins(self.installed(), entries)
        cases = {
            "the package moved past its pin": ("leaver", "leaver-2-1", "2-2", "leaver"),
            "the owner of a file moved": ("stayer", "stayer-1:3-1", "1:4-1", "stayer"),
        }
        for name, (package, directory, version, expect) in cases.items():
            with self.subTest(name):
                root = self.directory / f"moved-{package}"
                shutil.copytree(self.root, root, symlinks=True)
                database = root / "var/lib/pacman/local"
                (database / directory).rename(database / f"{package}-{version}")
                desc = database / f"{package}-{version}/desc"
                desc.write_text(desc.read_text().replace(directory.split("-", 1)[1], version))
                with self.assertRaisesRegex(
                    ValueError, f"{expect} .*{re.escape(directory.split('-', 1)[1])}"
                ):
                    omitted.check_pins(licences.installed_database(root), entries)
        for name, rows, text in (
            (
                "a package that is not installed",
                ["package\tmissing\tmissing\t1-1\tr"],
                "missing 1-1",
            ),
            (
                "a file its owner does not list",
                ["file\tusr/lib/other.so\tstayer\t1:3-1\tr"],
                "not a file of stayer",
            ),
            (
                "a library its package does not provide",
                [self.rows[0], "library\tlibother.so.1\tleaver\t2-1\tr"],
                "not a library of leaver",
            ),
        ):
            with self.subTest(name):
                with self.assertRaisesRegex(ValueError, text):
                    omitted.check_pins(self.installed(), self.read(*rows))

    def test_apply_removes_the_package_its_files_and_the_file_row_and_nothing_else(self) -> None:
        entries = self.read(*self.rows)
        before = {package.name: package for package in self.installed()}
        omitted.apply(self.root, self.installed(), entries)
        root = self.root
        for gone in (
            "usr/lib/libleave.so.2",
            "usr/lib/leave",
            "usr/share/shared/leaver.txt",
            "usr/lib/stayer/plugin.so",
            "var/lib/pacman/local/leaver-2-1",
        ):
            self.assertFalse(os.path.lexists(root / gone), gone)
        self.assertFalse((root / "usr/bin/leave-link").is_symlink())
        # What the other package owns stays, with the directory both listed and its own database entry.
        for kept in (
            "usr/share/shared/stayer.txt",
            "usr/share/stayer.desktop",
            "usr/lib/stayer",
            "usr/share/shared",
        ):
            self.assertTrue(os.path.lexists(root / kept), kept)
        after = {package.name: package for package in self.installed()}
        self.assertEqual(sorted(after), ["stayer"])
        self.assertEqual(after["stayer"], before["stayer"])
        with self.assertRaisesRegex(ValueError, "leaver 2-1: not installed"):
            omitted.apply(self.root, self.installed(), entries)

    def test_apply_keeps_a_directory_that_holds_what_no_listed_file_is_or_that_another_package_lists(
        self,
    ) -> None:
        write(self.root / "usr/lib/leave/unlisted", "x")
        omitted.apply(self.root, self.installed(), self.read(self.rows[0]))
        self.assertFalse((self.root / "usr/lib/leave/data").exists())
        self.assertEqual((self.root / "usr/lib/leave/unlisted").read_text(), "x")
        self.assertTrue((self.root / "usr/share/shared").is_dir())

    def test_apply_keeps_an_empty_directory_another_package_lists_and_removes_one_only_it_lists(
        self,
    ) -> None:
        for package, directory in (
            ("leaver-2-1", "usr/share/common/"),
            ("stayer-1:3-1", "usr/share/common/"),
        ):
            files = self.root / "var/lib/pacman/local" / package / "files"
            files.write_text(files.read_text() + directory + "\n")
        files = self.root / "var/lib/pacman/local/leaver-2-1/files"
        files.write_text(files.read_text() + "usr/share/only-leaver/\n")
        (self.root / "usr/share/common").mkdir()
        (self.root / "usr/share/only-leaver").mkdir()
        omitted.apply(self.root, self.installed(), self.read(self.rows[0]))
        self.assertTrue((self.root / "usr/share/common").is_dir())
        self.assertFalse((self.root / "usr/share/only-leaver").exists())

    def test_apply_does_not_follow_a_listed_path_out_of_the_image(self) -> None:
        outside = self.directory / "outside"
        write(outside / "victim", "keep")
        (self.root / "usr/escape").symlink_to(outside)
        add = self.root / "var/lib/pacman/local/leaver-2-1/files"
        add.write_text(add.read_text() + "usr/escape/victim\n")
        with self.assertRaisesRegex(ValueError, "leaves the image"):
            omitted.apply(self.root, self.installed(), self.read(self.rows[0]))
        self.assertEqual((outside / "victim").read_text(), "keep")

    def test_a_file_row_whose_file_is_absent_is_refused(self) -> None:
        (self.root / "usr/lib/stayer/plugin.so").unlink()
        with self.assertRaisesRegex(ValueError, "the file is not in the root"):
            omitted.apply(self.root, self.installed(), self.read(*self.rows))

    def test_needed_reads_what_readelf_shows(self) -> None:
        path = self.directory / "libx.so"
        write_needing(path, "libfdk-aac.so.2", "libc.so.6", "libm.so.6")
        self.assertEqual(omitted.needed(path), ["libfdk-aac.so.2", "libc.so.6", "libm.so.6"])
        write_needing(path)
        self.assertEqual(omitted.needed(path), [])
        for name, data in (
            (
                "a text file",
                b"not an ELF file at all, and long enough to be read as a header.....................",
            ),
            ("a short file", b"\x7fELF"),
            ("an empty file", b""),
            ("an ELF without program headers", bytes(bytearray(b"\x7fELF\x02\x01") + bytes(58))),
        ):
            with self.subTest(name):
                path.write_bytes(data)
                self.assertEqual(omitted.needed(path), [])
        write_needing(path, "libfdk-aac.so.2")
        path.write_bytes(path.read_bytes()[:-8])
        with self.assertRaisesRegex(ValueError, "unreadable dynamic section"):
            omitted.needed(path)

    def test_the_audit_refuses_what_is_left_of_what_the_image_leaves_out(self) -> None:
        entries = self.read(*self.rows)
        observed = ["usr/lib/stayer/plugin.so"]
        with self.assertRaisesRegex(
            ValueError, "leaver is installed.*plugin.so is in the image.*needs libleave.so.2"
        ):
            omitted.check_tree(self.root, self.installed(), entries, observed)
        omitted.apply(self.root, self.installed(), entries)
        omitted.check_tree(self.root, self.installed(), entries, [])
        write_needing(self.root / "usr/lib/other.so", "libc.so.6", "libleave.so.2")
        with self.assertRaisesRegex(
            ValueError, "usr/lib/other.so needs libleave.so.2, which leaver provided"
        ):
            omitted.check_tree(self.root, self.installed(), entries, ["usr/lib/other.so"])
        write_needing(self.root / "usr/lib/other.so", "libc.so.6")
        omitted.check_tree(self.root, self.installed(), entries, ["usr/lib/other.so"])

    def test_the_image_audit_reads_the_tracked_list(self) -> None:
        self.root = self.directory / "image"
        build_image(self.root)
        fake_owners(self)
        fake_modes(self)
        image.inventory(self.root, pinned_files(self.root))
        write_package(self.root, "stray", "1-1", ["usr/lib/stray.so"])
        write_needing(self.root / "usr/lib/stray.so", "libfdk-aac.so.2")
        with self.assertRaisesRegex(
            RuntimeError, "stray.so needs libfdk-aac.so.2, which libfdk-aac provided"
        ):
            image.inventory(self.root, pinned_files(self.root))
        write_needing(self.root / "usr/lib/stray.so", "libKDSoapWSDiscoveryClient.so.0")
        with self.assertRaisesRegex(RuntimeError, "needs libKDSoapWSDiscoveryClient.so.0"):
            image.inventory(self.root, pinned_files(self.root))
        write_needing(self.root / "usr/lib/stray.so", "libc.so.6")
        image.inventory(self.root, pinned_files(self.root))
        write_package(self.root, "ripgrep-all", "0.10.10-3", ["usr/bin/rga"])
        with self.assertRaisesRegex(RuntimeError, "ripgrep-all is installed"):
            image.inventory(self.root, pinned_files(self.root))

    def test_the_licence_inventory_refuses_a_package_inventory_that_names_an_omitted_package(
        self,
    ) -> None:
        packages, rows = self.directory / "packages.tsv", self.directory / "licences.tsv"
        header = "package\tversion\tarchitecture\n"
        write(rows, "package\tversion\tarchitecture\tlicences\tnotice_sha256\n")
        write(packages, header + "libfdk-aac\t3.0.0-1\tx86_64\n")
        with self.assertRaisesRegex(ValueError, "leaves out: libfdk-aac"):
            licences.verify_inventory(
                packages, rows, self.directory / "none.tar.gz", {}, reviewed={}
            )
        write(packages, header + "ripgrep\t15.2.0-1\tx86_64\nbash\t5-1\tx86_64\n")
        with self.assertRaisesRegex(ValueError, "leaves out: ripgrep"):
            licences.verify_inventory(
                packages, rows, self.directory / "none.tar.gz", {}, reviewed={}
            )

    def test_the_build_removes_what_is_left_out_before_it_reads_the_root(self) -> None:
        build = (ROOT / PRODUCER / "build.sh").read_text()
        applied = build.index('python3 -B "$here/omitted.py" --root "$root" --apply')
        self.assertLess(build.index('-xf "$inputs/base.tar.zst" -C "$root"'), applied)
        self.assertLess(applied, build.index('cp -a --no-preserve=ownership "$here/overlay/."'))
        self.assertLess(applied, build.index("in_root useradd"))
        self.assertLess(applied, build.index('licences.py" --root'))
        self.assertEqual(build.count("omitted.py"), 1)


class Licences(unittest.TestCase):
    DEP5 = "Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/\n"

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.receipt = self.root / licences.RUNTIME
        self.packages = self.root / "packages.tsv"
        self.sources = self.root / "sources"
        self.pins = lockfile.graphics_rows()
        write(
            self.receipt,
            json.dumps(
                {
                    section: {
                        "release": self.pins[pin]["release_ref"],
                        "release_ref": self.pins[pin]["release_ref"],
                    }
                    for section, pin, *_ in licences.GRAPHICS
                }
            ),
        )
        write(self.sources / "mesa/docs/license.rst", "Mesa notice\n")
        write(self.sources / "mesa/licenses/MIT", "MIT text\n")
        write(
            self.sources / "mesa/licenses/exceptions/Linux-Syscall-Note",
            "note without a final newline",
        )
        write(self.sources / "Vulkan-Loader/LICENSE.txt", "Loader notice\n")
        write(self.root / licences.IMAGE_NOTICE, "GNU General Public License\n")
        write(self.root / licences.RELAY_NOTICE, "Apache License\n")
        # bash declares a reviewed identifier, ships a licence file and has its SPDX text from `licenses`;
        # gap declares a licence that no reviewed identifier names and ships its terms in a file of its own.
        write(self.root / "usr/share/licenses/bash/COPYING", "bash licence file\n")
        write(self.root / "usr/share/licenses/spdx/GPL-3.0-or-later.txt", "GPL-3.0 text\n")
        write(self.root / "usr/share/licenses/gap/LICENSE", "gap terms; copy; without\n")
        write_package(
            self.root,
            "bash",
            "5.3-1",
            ["usr/bin/bash", "usr/share/licenses/bash/COPYING"],
            licences=("GPL-3.0-or-later",),
        )
        write_package(
            self.root,
            "gap",
            "2-1",
            ["usr/share/licenses/gap/LICENSE"],
            licences=("custom:Redistribution",),
            architecture="any",
        )
        write_package(
            self.root,
            "licenses",
            "20240101-1",
            ["usr/share/licenses/spdx/GPL-3.0-or-later.txt"],
            licences=("LicenseRef-spdx",),
        )
        licences.write_packages(self.root, self.packages)

    def notice(self, text: str) -> bytes:
        return text.encode()

    HOLDER = (
        "== package file usr/share/licenses/x/COPYING ==\nCopyright (c) 2024 The Holder\nterms\n"
    )
    # A licence file of its own: another text, not the same one under another name.
    OTHER = "== package file usr/share/licenses/x/LICENSE ==\nCopyright (c) 2024 Another Holder\nterms\n"
    UNSIGNED = "== package file usr/share/licenses/x/COPYING ==\nterms; copy; without\n"

    @staticmethod
    def spdx(*names: str) -> str:
        return "".join(f"== SPDX text {name} ==\n{name} text\n" for name in names)

    @staticmethod
    def exceptions(*names: str) -> str:
        return "".join(f"== SPDX exception text {name} ==\n{name} text\n" for name in names)

    def test_the_i386_receipt_has_no_vulkan_loader_and_mesa_alone_to_give_a_notice(self) -> None:
        receipt = self.root / "i386.receipt.json"
        mesa = json.loads(self.receipt.read_text())["mesa"]
        write(receipt, json.dumps({"architecture": {"debian": "i386"}, "mesa": mesa}))
        licences.add_graphics_notices(receipt, self.sources)
        recorded = json.loads(receipt.read_text())
        self.assertNotIn("vulkan_loader", recorded)
        self.assertEqual([row[0] for row in licences.graphics_rows(recorded, self.pins)], ["mesa"])
        # Only an i386 record may be without the loader: any other one still needs its notice and its pin.
        for architecture in ({"debian": "amd64"}, None):
            with self.subTest(architecture=architecture):
                other = {"mesa": recorded["mesa"]}
                if architecture:
                    other["architecture"] = architecture
                with self.assertRaisesRegex(ValueError, "vulkan-loader: version differs"):
                    licences.graphics_rows(other, self.pins)
        self.assertEqual(lockfile.graphics_identity_errors(runtime_record("i386")), [])
        whole = runtime_record("amd64")
        del whole["vulkan_loader"]
        self.assertEqual(
            lockfile.graphics_identity_errors(whole), ["the runtime records no vulkan_loader"]
        )

    def test_licences_come_from_the_declared_terms_of_an_arch_notice(self) -> None:
        holder, spdx, exceptions = self.HOLDER, self.spdx, self.exceptions
        # Every reviewed identifier of the table has its evidence, so a row that fails does so for its terms.
        everything = (
            holder
            + spdx(
                "MIT",
                "ISC",
                "Zlib",
                "Apache-2.0",
                "BSD-3-Clause",
                "GPL-2.0-only",
                "GPL-2.0-or-later",
                "GPL-3.0-only",
                "GPL-3.0-or-later",
                "LGPL-2.0-or-later",
            )
            + exceptions(*(exception for _, exception in sorted(licences.EXCEPTION_PAIRS)))
        )
        # A second file of its own: another text, not the same one under another name.
        other = self.OTHER
        for declared, rest, expected in (
            ("GPL-3.0-or-later", spdx("GPL-3.0-or-later"), "GPL-3.0-or-later"),
            ("GPL-3.0-or-later", self.UNSIGNED + spdx("GPL-3.0-or-later"), "GPL-3.0-or-later"),
            ("MIT", holder, "MIT"),
            ("MIT", holder + spdx("MIT"), "MIT"),
            # Several licences that each name a holder are read by a person, whatever files there are.
            ("MIT; ISC", holder + other, ""),
            ("ISC; ISC; MIT", holder + other, ""),
            ("ISC; ISC; ISC", holder + other, "ISC"),
            ("MIT; ISC", holder + holder, ""),
            (
                "GPL-2.0-or-later or MIT",
                holder + spdx("GPL-2.0-or-later"),
                "GPL-2.0-or-later OR MIT",
            ),
            ("(MIT OR ISC) and Zlib", holder + other, ""),
            ("MIT OR ISC and Zlib", holder + other, "MIT OR ISC AND Zlib"),
            (
                "GPL-3.0-or-later WITH GCC-exception-3.1",
                spdx("GPL-3.0-or-later") + exceptions("GCC-exception-3.1"),
                "GPL-3.0-or-later WITH GCC-exception-3.1",
            ),
            (
                "Apache-2.0 with LLVM-exception",
                spdx("Apache-2.0") + exceptions("LLVM-exception"),
                "Apache-2.0 WITH LLVM-exception",
            ),
            # A licence whose text is a template without a holder needs a package file with a copyright
            # statement; the SPDX text alone and a file without one do not settle it.
            ("MIT", "", ""),
            ("MIT", spdx("MIT"), ""),
            ("MIT", self.UNSIGNED, ""),
            ("MIT", self.UNSIGNED + spdx("MIT"), ""),
            ("MIT", holder.replace("Copyright (c)", "Licence"), ""),
            ("MIT", spdx("ISC"), ""),
            ("MIT; ISC", spdx("MIT", "ISC"), ""),
            # Any other licence stands on its own SPDX text, never on a package file.
            ("GPL-3.0-or-later", holder, ""),
            ("GPL-3.0-or-later", spdx("GPL-2.0-or-later"), ""),
            ("GPL-2.0-or-later AND MIT", holder, ""),
            ("GPL-2.0-or-later AND MIT", spdx("GPL-2.0-or-later"), ""),
            ("GPL-2.0-or-later OR MIT", "", ""),
            ("GPL-2.0-or-later OR MIT", spdx("ISC"), ""),
            # An exception stands on its own SPDX exception text.
            ("GPL-3.0-or-later WITH GCC-exception-3.1", spdx("GPL-3.0-or-later"), ""),
            ("GPL-3.0-or-later WITH GCC-exception-3.1", exceptions("GCC-exception-3.1"), ""),
            ("GPL-3.0-or-later WITH GCC-exception-3.1", holder + spdx("GPL-3.0-or-later"), ""),
            (
                "GPL-3.0-or-later WITH GCC-exception-3.1",
                spdx("GPL-3.0-or-later") + exceptions("LLVM-exception"),
                "",
            ),
            ("GPL-2.0-only WITH Made-Up-exception", everything, ""),
            # An exception stands only with the licences it is the exception of.
            ("GPL-2.0-only WITH GCC-exception-3.1", everything, ""),
            ("GPL-2.0-only WITH LLVM-exception", everything, ""),
            ("GPL-3.0-or-later WITH LLVM-exception", everything, ""),
            ("Apache-2.0 WITH GCC-exception-3.1", everything, ""),
            ("MIT WITH GCC-exception-3.1", everything, ""),
            ("GPL-3.0-only WITH GCC-exception-3.1", everything, ""),
            ("GPL-2.0-only WITH Qt-GPL-exception-1.0", everything, ""),
            ("GPL-2.0-or-later WITH Autoconf-exception-3.0", everything, ""),
            ("GPL3", everything, ""),
            ("GPL", everything, ""),
            ("custom:Redistribution", everything, ""),
            ("custom", everything, ""),
            ("LicenseRef-custom", everything, ""),
            ("unknown", everything, ""),
            ("MIT AND", everything, ""),
            ("MIT OR (ISC", everything, ""),
            ("MIT ISC", everything, ""),
            ("(MIT", everything, ""),
            ("MIT)", everything, ""),
            ("MIT) AND (MIT", everything, ""),
            ("(MIT OR ISC) WITH LLVM-exception", everything, ""),
            ("(Apache-2.0) WITH LLVM-exception", everything, ""),
            ("Apache-2.0 WITH LLVM-exception WITH Linux-syscall-note", everything, ""),
            ("Apache-2.0 WITH (LLVM-exception)", everything, ""),
            ("WITH MIT", everything, ""),
            ("none declared", everything, ""),
            ("", everything, ""),
        ):
            with self.subTest(declared=declared, rest=rest):
                self.assertEqual(
                    licences.licence_names(self.notice(f"Declared licence: {declared}\n{rest}")),
                    expected,
                )
        self.assertEqual(licences.licence_names(b"Declared licence: MIT\n\xff\xfe"), "")
        self.assertEqual(
            licences.licence_names(b"Declared licence: MIT\xff\n== package file x ==\n"), ""
        )

    def test_a_copyright_statement_names_a_holder_by_the_word_a_symbol_or_the_sign(self) -> None:
        for statement in (
            "Copyright 2024 A",
            "Copyright (c) The Holder",
            "Copyright by The Holder",
            "COPYRIGHT 1999-2004 A",
            "(C) 2024 A",
            "\u00a9 2024 A",
            "\u00a9 The Holder",
            "Copyright (c) 2001-2005, 2007 The Holder",
            "Copyright 2001-05 The Holder",
            "Copyright 1999-2001, 03 The Holder",
            "Copyright 2024 by The Holder",
            "Copyright (C) 2024 Joe <joe@example.org>",
            "\u00a9 2024 <joe@example.org>",
            # The holder alone on the next line, as BSD notices set it.
            "Copyright (c) 1992, 1993\n The Regents of the University of California.  All rights reserved.",
            "Copyright 2024\nThe Holder",
        ):
            with self.subTest(statement=statement):
                notice = f"Declared licence: ISC\n\n== package file x/LICENSE ==\n{statement}\n"
                self.assertEqual(licences.licence_names(notice.encode()), "ISC")
        for statement in (
            "The terms follow.",
            "Permission is granted",
            "c) is not a symbol",
            # The wording of a template names no holder.
            "The above copyright notice and this permission notice shall be included",
            "IN NO EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE",
            "Copyright Notice",
            "Copyright [yyyy] [name of copyright owner]",
            "Copyright (c) <year> <owner>",
            "(c) Neither the name of the organisation",
            "(c) A",
            "COPYRIGHT A",
            # A number that is no year names no holder either.
            "Copyright 3001 A",
            "(c) 42 times",
            "(C) 20245",
            # A year alone is no holder, whatever stands around it.
            "Copyright 2024",
            "Copyright (c) 2024",
            "Copyright (c) 2001-2005, 2007",
            "\u00a9 2024.",
            "Copyright 2024 - ",
            "Copyright (c) 2024. All rights reserved.",
            "Copyright 2024 All Rights Reserved",
            "Copyright 2024 Rights reserved",
            "Copyright (c) 2024 <owner>",
            "Copyright (c) 2024 [name of copyright owner]",
            "Copyright (c) 2024 <copyright holders>",
            # A word of a licence template after the years names no holder.
            "Copyright 2024 holders of this file",
            "Copyright (c) 2024 notice of terms",
            "Copyright 2024 licence terms",
            # Nothing on the next line that names a holder: a blank line, licence wording, another notice.
            "Copyright 2024\n\nThe Holder",
            "Copyright 2024\nPermission is hereby granted, free of charge, to any person",
            "Copyright 2024\nThis software is provided as is",
            "Copyright 2024\nAll rights reserved.",
            "Copyright (c) 2024\nTHE SOFTWARE IS PROVIDED AS IS",
        ):
            with self.subTest(statement=statement):
                notice = f"Declared licence: ISC\n\n== package file x/LICENSE ==\n{statement}\n"
                self.assertEqual(licences.licence_names(notice.encode()), "")

    TEMPLATE = (
        "== package file usr/share/licenses/x/LICENSE ==\n"
        "Permission is hereby granted, free of charge, to any person obtaining a copy\n"
        "The above copyright notice and this permission notice shall be included\n"
        "IN NO EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE\n"
    )
    PLACEHOLDER = (
        "== package file usr/share/licenses/x/LICENSE ==\n"
        "Licensed under the Apache License, Version 2.0\n"
        "Copyright [yyyy] [name of copyright owner]\n"
    )

    def test_the_wording_of_a_licence_template_is_no_copyright_statement(self) -> None:
        # The first fault: a template that names no holder counted as one, so a bare MIT file and an
        # Apache notice with its placeholder settled a package (and, once OFL-1.1-no-RFN is reviewed, noto-fonts).
        spdx = self.spdx
        for declared, rest in (
            ("MIT", self.TEMPLATE),
            ("BSD-3-Clause", self.TEMPLATE),
            ("OFL-1.1-no-RFN", self.PLACEHOLDER + spdx("OFL-1.1-no-RFN")),
        ):
            with self.subTest(declared=declared):
                names, missing = licences.declared_evidence(
                    f"Declared licence: {declared}\n{rest}".encode()
                )
                self.assertEqual(names, declared)
                self.assertEqual([m.split(":")[0] for m in missing], [declared])
        self.assertEqual(
            licences.licence_names(f"Declared licence: OFL-1.1-no-RFN\n{self.HOLDER}".encode()),
            "OFL-1.1-no-RFN",
        )
        self.assertEqual(
            licences.licence_names(
                f"Declared licence: MIT\n{self.TEMPLATE}Copyright (c) 2024 The Holder\n".encode()
            ),
            "MIT",
        )

    def test_several_licences_that_each_name_a_holder_are_not_settled_by_counting_files(
        self,
    ) -> None:
        # The second fault: one file with a copyright statement settled every such licence of a package, so
        # libtirpc's SISSL and poppler's MIT stood on a BSD file and the GNU texts. Counting distinct files
        # does not cure it: the same text under two holders is two files, and a file of another text is one
        # too. Which file is which licence is for a person to read.
        holder = self.HOLDER
        copy = holder.replace("usr/share/licenses/x/COPYING", "usr/share/licenses/x/LICENSE.second")
        second = copy.replace("The Holder", "Another Holder")
        respaced = (
            "== package file usr/share/licenses/x/LICENSE.third ==\n"
            "COPYRIGHT  (C) 2024   THE HOLDER\n\nTERMS\n"
        )
        gnu = (
            "== package file usr/share/licenses/x/COPYING3 ==\n"
            "                    GNU GENERAL PUBLIC LICENSE\n"
            "                       Version 3, 29 June 2007\n"
            "Copyright (C) 2007 Free Software Foundation, Inc. <https://fsf.org/>\n"
        )
        for title in (
            "GNU LESSER GENERAL PUBLIC LICENSE",
            "GNU LIBRARY GENERAL PUBLIC LICENSE",
            "GNU AFFERO GENERAL PUBLIC LICENSE",
            "GNU Free Documentation License",
        ):
            with self.subTest(title=title):
                text = gnu.replace("GNU GENERAL PUBLIC LICENSE", title)
                self.assertEqual(
                    licences.licence_names(f"Declared licence: MIT\n{text}".encode()), ""
                )
        for declared, rest, expected in (
            ("BSD-3-Clause; SISSL", holder, ""),
            ("BSD-3-Clause; SISSL", holder + second, ""),
            # The same text under another name, or with other spacing and case, is the one file.
            ("BSD-3-Clause; SISSL", holder + copy, ""),
            ("BSD-3-Clause; SISSL", holder + respaced, ""),
            ("BSD-3-Clause; SISSL", holder + copy + respaced, ""),
            ("MIT; MIT-open-group; X11", holder + second, ""),
            ("MIT AND ISC", holder, ""),
            ("MIT OR ISC", holder, "MIT OR ISC"),
            (
                "MIT; GPL-3.0-or-later",
                holder + self.spdx("GPL-3.0-or-later"),
                "GPL-3.0-or-later; MIT",
            ),
            ("MIT; GPL-3.0-or-later", gnu + self.spdx("GPL-3.0-or-later"), ""),
            ("MIT", gnu, ""),
            ("MIT", gnu + holder, "MIT"),
        ):
            with self.subTest(declared=declared, files=rest.count("== package file")):
                self.assertEqual(
                    licences.licence_names(f"Declared licence: {declared}\n{rest}".encode()),
                    expected,
                )
        names, missing = licences.declared_evidence(
            f"Declared licence: MIT AND ISC\n{holder}".encode()
        )
        self.assertEqual(
            missing,
            [
                "ISC, MIT: 2 licences that each name a holder; counting licence files cannot tell"
                " which is whose, a reading of the notice is needed"
            ],
        )
        # More files do not settle it, and a single template licence still asks only for a file.
        for rest in (holder + self.OTHER, ""):
            self.assertEqual(
                licences.declared_evidence(f"Declared licence: MIT AND ISC\n{rest}".encode())[1],
                [
                    "ISC, MIT: 2 licences that each name a holder; counting licence files cannot"
                    " tell which is whose, a reading of the notice is needed"
                ],
            )

    def test_the_exception_of_a_parenthesised_term_is_read_by_name(self) -> None:
        # The third fault: the closing parenthesis was taken for part of the exception's name, so the
        # exception text was never fetched and the package never settled.
        self.assertEqual(
            licences.exception_names("(GPL-2.0-only WITH GCC-exception-3.1)"), ["GCC-exception-3.1"]
        )
        self.assertEqual(
            licences.exception_names("(A WITH X-1.0) AND (B WITH Y+)) OR C WITH Z"),
            ["X-1.0", "Y+", "Z"],
        )
        self.assertEqual(licences.exception_names("MIT"), [])
        write(self.root / "usr/share/licenses/spdx/GPL-3.0-or-later.txt", "GPL-3.0 text\n")
        write(
            self.root / "usr/share/licenses/spdx/exceptions/GCC-exception-3.1.txt",
            "exception text\n",
        )
        write_package(
            self.root, "wrapped", "1-1", [], licences=("(GPL-3.0-or-later WITH GCC-exception-3.1)",)
        )
        notice = licences.package_notice(self.root, self.package("wrapped"))
        self.assertIn(b"== SPDX exception text GCC-exception-3.1 ==\nexception text\n", notice)
        self.assertEqual(
            licences.licence_names(notice), "(GPL-3.0-or-later WITH GCC-exception-3.1)"
        )

    def test_an_exception_may_be_the_text_of_a_licence_file_of_the_package(self) -> None:
        # The fourth fault, in two parts. The runtime exception of the GCC libraries, the LLVM exceptions, PCRE2's
        # and Qt's travel as licence files of the package and not as SPDX exception texts.
        spdx = self.spdx
        gcc = (
            "== package file usr/share/licenses/libgcc/RUNTIME.LIBRARY.EXCEPTION ==\n"
            "GCC RUNTIME LIBRARY EXCEPTION\n\nVersion 3.1, 31 March 2009\n"
        )
        llvm = (
            "== package file usr/share/licenses/llvm/LICENSE ==\n"
            "---- LLVM Exceptions to the Apache 2.0 License ----\n"
        )
        # The texts are wrapped where the packages wrap them.
        pcre2 = (
            "== package file usr/share/licenses/pcre2/PCRE2-exception.txt ==\n"
            "The second\ncondition in the BSD licence (covering binary\nredistributions) does\n"
            "not apply all the way down a chain of software. If binary package A includes\n"
        )
        # A part of the sentence does not say it.
        pcre2_start = (
            "== package file usr/share/licenses/pcre2/PCRE2-exception.txt ==\n"
            "The second condition in the BSD licence (covering binary redistributions) is met.\n"
        )
        pcre2_end = (
            "== package file usr/share/licenses/pcre2/PCRE2-exception.txt ==\n"
            "This does not apply all the way down a chain of software.\n"
        )
        qt = (
            "== package file usr/share/licenses/qt6-base/Qt-GPL-exception-1.0.txt ==\n"
            "The Qt Company GPL Exception 1.0\n"
        )
        for declared, rest, expected in (
            (
                "GPL-3.0-or-later WITH GCC-exception-3.1",
                gcc + spdx("GPL-3.0-or-later"),
                "GPL-3.0-or-later WITH GCC-exception-3.1",
            ),
            (
                "Apache-2.0 WITH LLVM-exception",
                llvm + spdx("Apache-2.0"),
                "Apache-2.0 WITH LLVM-exception",
            ),
            (
                "BSD-3-Clause WITH PCRE2-exception",
                pcre2 + self.HOLDER,
                "BSD-3-Clause WITH PCRE2-exception",
            ),
            (
                "GPL-3.0-only WITH Qt-GPL-exception-1.0",
                qt + spdx("GPL-3.0-only"),
                "GPL-3.0-only WITH Qt-GPL-exception-1.0",
            ),
            ("BSD-3-Clause WITH PCRE2-exception", self.HOLDER, ""),
            ("BSD-3-Clause WITH PCRE2-exception", pcre2_start + self.HOLDER, ""),
            ("BSD-3-Clause WITH PCRE2-exception", pcre2_end + self.HOLDER, ""),
            ("BSD-3-Clause WITH PCRE2-exception", qt + self.HOLDER, ""),
            ("GPL-3.0-only WITH Qt-GPL-exception-1.0", pcre2 + spdx("GPL-3.0-only"), ""),
            ("GPL-3.0-or-later WITH GCC-exception-3.1", spdx("GPL-3.0-or-later"), ""),
            ("GPL-3.0-or-later WITH GCC-exception-3.1", llvm + spdx("GPL-3.0-or-later"), ""),
            ("Apache-2.0 WITH LLVM-exception", gcc + spdx("Apache-2.0"), ""),
            ("GPL-3.0-or-later WITH GCC-exception-3.1", gcc, ""),
            ("GPL-2.0-only WITH Libtool-exception", spdx("GPL-2.0-only"), ""),
        ):
            with self.subTest(declared=declared, rest=rest[:40]):
                self.assertEqual(
                    licences.licence_names(f"Declared licence: {declared}\n{rest}".encode()),
                    expected,
                )

    def test_one_operand_of_an_or_is_enough_and_every_operand_of_an_and_is_needed(self) -> None:
        # The other part of the fourth fault: the evidence of every operand was wanted under an OR, so a
        # package that offers a licence it carries the text of waited for the text of the other.
        spdx, holder = self.spdx, self.HOLDER
        for declared, rest, expected in (
            (
                "CC-BY-SA-3.0 OR LGPL-3.0-only",
                spdx("LGPL-3.0-only"),
                "CC-BY-SA-3.0 OR LGPL-3.0-only",
            ),
            (
                "CC0-1.0 OR Apache-2.0 OR Apache-2.0 WITH LLVM-exception",
                spdx("CC0-1.0"),
                "CC0-1.0 OR Apache-2.0 OR Apache-2.0 WITH LLVM-exception",
            ),
            ("MIT OR ISC AND Zlib", holder, "MIT OR ISC AND Zlib"),
            ("(MIT OR ISC) AND Zlib", holder, ""),
            ("MIT AND (ISC OR Zlib)", holder + self.OTHER, ""),
            ("MIT AND (ISC OR Zlib)", holder + holder, ""),
            ("CC-BY-SA-3.0 AND LGPL-3.0-only", spdx("LGPL-3.0-only"), ""),
            ("CC-BY-SA-3.0 OR LGPL-3.0-only", "", ""),
            ("LGPL-3.0-only; CC-BY-SA-3.0 OR LGPL-2.1-only", spdx("LGPL-3.0-only"), ""),
        ):
            with self.subTest(declared=declared):
                self.assertEqual(
                    licences.licence_names(f"Declared licence: {declared}\n{rest}".encode()),
                    expected,
                )

    def test_a_package_that_lacks_evidence_says_what_is_missing(self) -> None:
        holder, spdx, exceptions = self.HOLDER, self.spdx, self.exceptions

        def lacks(declared: str, rest: str = "") -> list[str]:
            return licences.declared_evidence(f"Declared licence: {declared}\n{rest}".encode())[1]

        self.assertEqual(lacks("MIT", holder), [])
        self.assertEqual(
            lacks(
                "MIT",
                "The package installs no licence file and the image carries no SPDX text for it.\n",
            ),
            [
                "MIT: no licence file of the package with a copyright statement"
                " (the package installs no licence file)"
            ],
        )
        self.assertEqual(
            lacks("MIT", self.UNSIGNED),
            ["MIT: no licence file of the package with a copyright statement"],
        )
        self.assertEqual(
            lacks("GPL-3.0-or-later WITH GCC-exception-3.1 AND ISC", spdx("ISC")),
            [
                "GPL-3.0-or-later: no SPDX text in the image",
                "ISC: no licence file of the package with a copyright statement"
                " (the package installs no licence file)",
                "exception GCC-exception-3.1: no SPDX exception text in the image",
            ],
        )
        self.assertEqual(
            lacks("GPL3", holder + spdx("GPL3")),
            ["declared term is not a reviewed SPDX expression: GPL3"],
        )
        self.assertEqual(
            lacks(
                "GPL-3.0-or-later WITH GCC-exception-3.1",
                spdx("GPL-3.0-or-later") + exceptions("GCC-exception-3.1"),
            ),
            [],
        )
        self.assertEqual(
            licences.declared_evidence(b"Declared licence: MIT\n\xff")[1],
            ["the notice is not UTF-8 text"],
        )

    def test_a_notice_that_does_not_begin_with_the_declared_licence_is_no_arch_notice(self) -> None:
        self.assertEqual(
            licences.licence_names(b"Original notice\nSPDX-License-Identifier: (MIT OR ISC)\n"), ""
        )
        self.assertEqual(
            licences.licence_names(b"declared licence: MIT\n== package file x ==\n"), ""
        )
        self.assertEqual(
            licences.licence_names(b" Declared licence: MIT\n== package file x ==\n"), ""
        )

    def test_a_debian_copyright_of_an_earlier_release_is_still_read(self) -> None:
        text = (
            self.DEP5
            + "\nFiles: *\nLicense: GPL-2.0-or-later or MIT\n\nLicense: BSD-3-Clause\n Text.\n"
        )
        self.assertEqual(
            licences.licence_names(text.encode()), "BSD-3-Clause; GPL-2.0-or-later OR MIT"
        )
        self.assertEqual(licences.licence_names(b"License: Redistribution; copy; without\n"), "")
        self.assertEqual(
            licences.licence_names(
                (text + "\nFiles: docs/*\nLicense:  \n Original notice\n").encode()
            ),
            "",
        )
        for name in ("GPL-2+", "unknown", "MIT and redistribution", "LicenseRef-custom"):
            self.assertEqual(
                licences.licence_names((self.DEP5 + f"\nLicense: {name}\n").encode()), ""
            )
        # Only the machine-readable format counts, and only as text.
        self.assertEqual(
            licences.licence_names(b"Format: https://example.org/other/1.0/\n\nLicense: MIT\n"), ""
        )
        self.assertEqual(licences.licence_names((self.DEP5 + "\nLicense: MIT\n").encode()), "MIT")
        self.assertEqual(
            licences.licence_names((self.DEP5 + "\nLicense: MIT\n").encode() + b"\xff"), ""
        )

    def test_a_debian_copyright_is_read_with_the_vocabulary_it_was_accepted_with(self) -> None:
        # The earlier releases' rows keep their terms when the Arch vocabulary grows: an identifier the
        # Debian reading never knew stays unreviewed there.
        self.assertLess(licences.DEBIAN_NAMES, licences.CANONICAL_NAMES)
        self.assertLessEqual(licences.DEBIAN_EXCEPTIONS, licences.CANONICAL_EXCEPTIONS)
        for name in sorted(licences.CANONICAL_NAMES - licences.DEBIAN_NAMES):
            with self.subTest(name=name):
                notice = self.DEP5 + f"\nLicense: {name}\n"
                self.assertEqual(licences.licence_names(notice.encode()), "")
        # The Debian pairs are the Arch pairs whose exception that vocabulary knew, and some pairs are not.
        self.assertEqual(
            licences.DEBIAN_EXCEPTION_PAIRS,
            {pair for pair in licences.EXCEPTION_PAIRS if pair[1] in licences.DEBIAN_EXCEPTIONS},
        )
        self.assertIn(("Apache-2.0", "LLVM-exception"), licences.DEBIAN_EXCEPTION_PAIRS)
        self.assertIn(("GPL-3.0-or-later", "GCC-exception-3.1"), licences.EXCEPTION_PAIRS)
        self.assertNotIn(("GPL-3.0-or-later", "GCC-exception-3.1"), licences.DEBIAN_EXCEPTION_PAIRS)
        for name, exception in sorted(licences.EXCEPTION_PAIRS - licences.DEBIAN_EXCEPTION_PAIRS):
            with self.subTest(name=name, exception=exception):
                self.assertNotIn(exception, licences.DEBIAN_EXCEPTIONS)
                notice = self.DEP5 + f"\nLicense: {name} WITH {exception}\n"
                self.assertEqual(licences.licence_names(notice.encode()), "")
        for name in sorted(licences.DEBIAN_NAMES):
            with self.subTest(name=name):
                notice = self.DEP5 + f"\nLicense: {name}\n"
                self.assertEqual(licences.licence_names(notice.encode()), name)
        # A Debian exception stands with the licences it is an exception of, as the Arch reading has it.
        for name, exception in sorted(licences.DEBIAN_EXCEPTION_PAIRS):
            with self.subTest(name=name, exception=exception):
                notice = self.DEP5 + f"\nLicense: {name} WITH {exception}\n"
                self.assertEqual(
                    licences.licence_names(notice.encode()), f"{name} WITH {exception}"
                )
        for name in ("Apache-2.0", "GPL-3.0-or-later"):
            notice = self.DEP5 + f"\nLicense: {name} WITH Classpath-exception-2.0\n"
            self.assertEqual(licences.licence_names(notice.encode()), "")
        self.assertEqual(licences.licence_names((self.DEP5 + "\nLicense: ICU\n").encode()), "")

    def package(self, name: str) -> licences.Installed:
        (found,) = [item for item in licences.installed_database(self.root) if item.name == name]
        return found

    def test_the_installed_packages_are_read_from_the_pacman_database(self) -> None:
        self.assertEqual(
            licences.installed_database(self.root),
            [
                licences.Installed(
                    "bash",
                    "5.3-1",
                    "x86_64",
                    ("GPL-3.0-or-later",),
                    (
                        "usr/",
                        "usr/bin/",
                        "usr/bin/bash",
                        "usr/share/",
                        "usr/share/licenses/",
                        "usr/share/licenses/bash/",
                        "usr/share/licenses/bash/COPYING",
                    ),
                ),
                licences.Installed(
                    "gap",
                    "2-1",
                    "any",
                    ("custom:Redistribution",),
                    (
                        "usr/",
                        "usr/share/",
                        "usr/share/licenses/",
                        "usr/share/licenses/gap/",
                        "usr/share/licenses/gap/LICENSE",
                    ),
                ),
                licences.Installed(
                    "licenses",
                    "20240101-1",
                    "x86_64",
                    ("LicenseRef-spdx",),
                    (
                        "usr/",
                        "usr/share/",
                        "usr/share/licenses/",
                        "usr/share/licenses/spdx/",
                        "usr/share/licenses/spdx/GPL-3.0-or-later.txt",
                    ),
                ),
            ],
        )
        self.assertEqual(
            licences.installed_packages(self.root),
            {
                ("bash", "5.3-1", "x86_64"),
                ("gap", "2-1", "any"),
                ("licenses", "20240101-1", "x86_64"),
            },
        )

    def test_a_package_without_a_declared_licence_reads_none_declared(self) -> None:
        write_package(self.root, "plain", "1-1", [])
        self.assertEqual(self.package("plain").licences, ())
        notice = licences.package_notice(self.root, self.package("plain"))
        self.assertEqual(
            notice,
            b"Declared licence: none declared\n\n"
            b"The package installs no licence file and the image carries no SPDX text for it.\n",
        )
        self.assertEqual(licences.licence_names(notice), "")

    def test_the_notice_of_a_package_is_its_declared_licence_its_files_and_the_spdx_text(
        self,
    ) -> None:
        notice = licences.package_notice(self.root, self.package("bash")).decode()
        self.assertEqual(
            notice,
            "Declared licence: GPL-3.0-or-later\n\n"
            "== package file usr/share/licenses/bash/COPYING ==\nbash licence file\n\n"
            "== SPDX text GPL-3.0-or-later ==\nGPL-3.0 text\n",
        )
        self.assertEqual(licences.licence_names(notice.encode()), "GPL-3.0-or-later")
        gap = licences.package_notice(self.root, self.package("gap")).decode()
        self.assertEqual(
            gap,
            "Declared licence: custom:Redistribution\n\n"
            "== package file usr/share/licenses/gap/LICENSE ==\ngap terms; copy; without\n",
        )
        # The spdx directory is the licences package's own files, not licence files of its declaration.
        spdx = licences.package_notice(self.root, self.package("licenses")).decode()
        self.assertEqual(spdx.count("== package file"), 0)
        self.assertEqual(
            spdx,
            "Declared licence: LicenseRef-spdx\n\n"
            "The package installs no licence file and the image carries no SPDX text for it.\n",
        )

    def test_the_spdx_text_of_an_exception_follows_the_licence_it_belongs_to(self) -> None:
        write(self.root / "usr/share/licenses/spdx/GPL-3.0-or-later.txt", "GPL-3.0 text\n")
        write(
            self.root / "usr/share/licenses/spdx/exceptions/GCC-exception-3.1.txt",
            "exception text\n",
        )
        write_package(
            self.root, "gcc-libs", "15-1", [], licences=("GPL-3.0-or-later WITH GCC-exception-3.1",)
        )
        self.assertEqual(
            licences.package_notice(self.root, self.package("gcc-libs")).decode(),
            "Declared licence: GPL-3.0-or-later WITH GCC-exception-3.1\n\n"
            "== SPDX text GPL-3.0-or-later ==\nGPL-3.0 text\n\n"
            "== SPDX exception text GCC-exception-3.1 ==\nexception text\n",
        )
        notice = licences.package_notice(self.root, self.package("gcc-libs"))
        self.assertEqual(licences.licence_names(notice), "GPL-3.0-or-later WITH GCC-exception-3.1")
        (self.root / "usr/share/licenses/spdx/exceptions/GCC-exception-3.1.txt").unlink()
        # Without the exception's text the terms are not settled: the package is pending.
        notice = licences.package_notice(self.root, self.package("gcc-libs"))
        self.assertNotIn(b"exception text", notice)
        self.assertEqual(licences.licence_names(notice), "")
        self.assertEqual(
            licences.declared_evidence(notice),
            (
                "GPL-3.0-or-later WITH GCC-exception-3.1",
                ["exception GCC-exception-3.1: no SPDX exception text in the image"],
            ),
        )

    def test_a_declared_licence_is_never_read_as_a_path(self) -> None:
        write(self.root / "etc/secret", "not a licence\n")
        for name in ("../../../etc/secret", "a/../../../etc/secret", "/etc/secret", ".hidden"):
            with self.subTest(name=name):
                write_package(self.root, "bad", "1-1", [], licences=(name,))
                notice = licences.package_notice(self.root, self.package("bad"))
                self.assertNotIn(b"not a licence", notice)
                self.assertNotIn(b"== SPDX", notice)
                shutil.rmtree(self.root / "var/lib/pacman/local/bad-1-1")

    def test_a_declared_licence_or_exception_names_no_file_outside_the_spdx_directory(self) -> None:
        # Each probe is a real file that the name, taken as a path, would reach.
        write(self.root / "etc/secret.txt", "not a licence\n")
        write(self.root / "usr/share/licenses/probe.txt", "not an spdx text\n")
        for declared in (
            "../../../../etc/secret",
            "../probe",
            "GPL-2.0-only WITH ../../../../../etc/secret",
            "GPL-2.0-only WITH ../../probe",
        ):
            with self.subTest(declared=declared):
                write_package(self.root, "bad", "1-1", [], licences=(declared,))
                notice = licences.package_notice(self.root, self.package("bad"))
                self.assertNotIn(b"not a licence", notice)
                self.assertNotIn(b"not an spdx text", notice)
                self.assertNotIn(b"== SPDX", notice)
                shutil.rmtree(self.root / "var/lib/pacman/local/bad-1-1")

    def test_a_declared_licence_never_spans_lines(self) -> None:
        package = licences.Installed("odd", "1-1", "x86_64", ("MIT\nISC",), ())
        with self.assertRaisesRegex(ValueError, "odd: the declared licence spans lines"):
            licences.package_notice(self.root, package)

    def test_only_the_licence_files_below_usr_share_licenses_are_the_packages_own(self) -> None:
        write(self.root / "usr/share/licenses/multi/a/COPYING", "a\n")
        write(self.root / "usr/share/licenses/multi/b", "b\n")
        write(self.root / "usr/share/licenses/multi/c/d/NOTICE", "d\n")
        write(self.root / "usr/share/doc/multi/COPYING", "doc\n")
        write(self.root / "usr/share/licenses/other/OTHER", "another package's\n")
        write_package(
            self.root,
            "multi",
            "1-1",
            [
                "usr/share/licenses/multi/",
                "usr/share/doc/multi/COPYING",
                "usr/share/licenses/spdx/MIT.txt",
                "usr/share/licenses/missing/X",
            ],
            licences=("MIT",),
        )
        write(self.root / "usr/share/licenses/spdx/MIT.txt", "MIT text\n")
        self.assertEqual(
            [path for path, _ in licences.package_files(self.root, self.package("multi"))],
            [
                "usr/share/licenses/multi/a/COPYING",
                "usr/share/licenses/multi/b",
                "usr/share/licenses/multi/c/d/NOTICE",
            ],
        )

    def test_a_licence_file_may_be_a_link_inside_the_image_and_never_one_that_leaves_it(
        self,
    ) -> None:
        write(self.root / "usr/share/licenses/common/Artistic", "artistic\n")
        write_package(
            self.root,
            "linked",
            "1-1",
            ["usr/share/licenses/linked/LICENSE"],
            licences=("custom:linked",),
        )
        link = self.root / "usr/share/licenses/linked/LICENSE"
        link.parent.mkdir(parents=True)
        link.symlink_to("../common/Artistic")
        # The piece names the file the link leads to.
        expected = [("usr/share/licenses/common/Artistic", "artistic\n")]
        self.assertEqual(licences.package_files(self.root, self.package("linked")), expected)
        link.unlink()
        link.symlink_to("/usr/share/licenses/common/Artistic")
        self.assertEqual(licences.package_files(self.root, self.package("linked")), expected)
        # Five steps up from the link's directory leave the image; four end at its root.
        write(self.root.parent / "outside-licence", "outside\n")
        self.addCleanup((self.root.parent / "outside-licence").unlink)
        link.unlink()
        link.symlink_to("../../../../outside-licence")
        self.assertEqual(licences.package_files(self.root, self.package("linked")), [])
        for target in ("../../../../../outside-licence", "../../../../../../../../../tmp/x"):
            with self.subTest(target=target):
                link.unlink()
                link.symlink_to(target)
                with self.assertRaisesRegex(ValueError, "linked: link leaves the image"):
                    licences.package_files(self.root, self.package("linked"))
        link.unlink()
        link.symlink_to("LICENSE")
        with self.assertRaisesRegex(ValueError, "linked: link loop"):
            licences.package_files(self.root, self.package("linked"))

    def test_a_licence_link_the_system_resolves_to_nothing_names_no_file(self) -> None:
        write(self.root / "usr/share/licenses/common/Artistic", "artistic\n")
        write_package(
            self.root,
            "linked",
            "1-1",
            ["usr/share/licenses/linked/LICENSE"],
            licences=("custom:linked",),
        )
        link = self.root / "usr/share/licenses/linked/LICENSE"
        link.parent.mkdir(parents=True)
        for target in (
            "/no_such_folder/../usr/share/licenses/common/Artistic",
            "../common/Artistic/",
            "../common/Artistic/../Artistic",
        ):
            with self.subTest(target=target):
                link.unlink(missing_ok=True)
                link.symlink_to(target)
                self.assertEqual(licences.package_files(self.root, self.package("linked")), [])
                self.assertEqual(image.leads_to(self.root, "usr/share/licenses/linked/LICENSE"), "")
        # A search folder of a program may be written with a "/" of its own and need not exist.
        self.assertEqual(image.leads_to(self.root, "/usr/no_such_folder//libx.so"), "")
        self.assertEqual(
            image.leads_to(self.root, "/usr/share//licenses/common/Artistic"),
            "usr/share/licenses/common/Artistic",
        )

    def test_a_licence_file_is_followed_through_at_most_forty_links(self) -> None:
        write(self.root / "usr/share/licenses/common/Artistic", "artistic\n")
        for count, followed in ((40, True), (41, False)):
            with self.subTest(count=count):
                directory = self.root / "usr/share/licenses/chain"
                write_package(
                    self.root,
                    "chain",
                    "1-1",
                    ["usr/share/licenses/chain/L1"],
                    licences=("custom:chain",),
                )
                directory.mkdir(parents=True, exist_ok=True)
                for number in range(1, count + 1):
                    (directory / f"L{number}").symlink_to(
                        f"L{number + 1}" if number < count else "../common/Artistic"
                    )
                if followed:
                    self.assertEqual(
                        licences.package_files(self.root, self.package("chain")),
                        [("usr/share/licenses/common/Artistic", "artistic\n")],
                    )
                else:
                    with self.assertRaisesRegex(ValueError, "chain: link loop"):
                        licences.package_files(self.root, self.package("chain"))
                shutil.rmtree(directory)
                shutil.rmtree(self.root / "var/lib/pacman/local/chain-1-1")

    def test_a_licence_file_is_read_whole_and_never_larger_than_a_mebibyte(self) -> None:
        write_package(
            self.root, "big", "1-1", ["usr/share/licenses/big/LICENSE"], licences=("custom:big",)
        )
        path = self.root / "usr/share/licenses/big/LICENSE"
        path.parent.mkdir(parents=True)
        path.write_bytes(b"x" * licences.MAX_NOTICE_FILE)
        self.assertEqual(
            len(licences.package_files(self.root, self.package("big"))[0][1]),
            licences.MAX_NOTICE_FILE,
        )
        path.write_bytes(b"x" * (licences.MAX_NOTICE_FILE + 1))
        with self.assertRaisesRegex(
            ValueError, "big: usr/share/licenses/big: licence file is larger than 1048576 bytes"
        ):
            licences.package_notice(self.root, self.package("big"))
        path.write_bytes("caf\xe9 terms\n".encode("latin-1"))
        self.assertEqual(
            licences.package_files(self.root, self.package("big"))[0][1], "caf\xe9 terms\n"
        )

    def test_every_package_tuple_has_its_original_notice_and_optional_names(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        rows, notices = licences.inventory(self.root, self.packages)
        bash = licences.package_notice(self.root, self.package("bash"))
        gap = licences.package_notice(self.root, self.package("gap"))
        self.assertEqual(
            rows[0],
            ("bash", "5.3-1", "x86_64", "GPL-3.0-or-later", hashlib.sha256(bash).hexdigest()),
        )
        self.assertEqual(rows[1], ("gap", "2-1", "any", "", hashlib.sha256(gap).hexdigest()))
        self.assertEqual(rows[2][:4], ("licenses", "20240101-1", "x86_64", ""))
        self.assertEqual(notices[rows[1][-1]], gap)
        mesa = json.loads(self.receipt.read_text())["mesa"]["licence"]["text"].encode()
        self.assertIn(
            (
                "mesa",
                self.pins["mesa"]["release_ref"],
                "-",
                "MIT",
                hashlib.sha256(mesa).hexdigest(),
            ),
            rows,
        )
        self.assertIn(
            (
                "kernarium-gamepad",
                "-",
                "-",
                "Apache-2.0",
                hashlib.sha256(b"Apache License\n").hexdigest(),
            ),
            rows,
        )
        self.assertNotIn(licences.INSTALLER_ROW, {row[0] for row in rows})
        self.assertEqual(licences.pending_names(rows), ["gap", "licenses"])
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        components = licences.direct_records(licences.direct_rows(self.root))
        licences.write_inventory(licence_tsv, archive, rows, notices)
        licences.verify_inventory(self.packages, licence_tsv, archive, components)
        for altered in ([rows[0], *rows[2:]], [(*rows[0][:3], "invented", rows[0][-1]), *rows[1:]]):
            licences.write_inventory(licence_tsv, archive, altered, notices)
            with self.assertRaisesRegex(ValueError, "differ"):
                licences.verify_inventory(self.packages, licence_tsv, archive, components)

    def test_the_rows_and_the_archive_of_a_verified_inventory_have_no_repeat_and_no_swapped_notice(
        self,
    ) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        rows, notices = licences.inventory(self.root, self.packages)
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        components = licences.direct_records(licences.direct_rows(self.root))
        # A package listed twice, in both lists alike, is still one package too many.
        repeated = self.root / "repeated.tsv"
        first = next(row for row in rows if row[2] != "-")
        write(repeated, self.packages.read_text() + "\t".join(first[:3]) + "\n")
        licences.write_inventory(licence_tsv, archive, [*rows, first], notices)
        with self.assertRaisesRegex(ValueError, "licence rows differ from the package inventory"):
            licences.verify_inventory(repeated, licence_tsv, archive, components)
        # A notice filed under the digest of another is no notice of that digest.
        direct = [row[-1] for row in rows if row[2] == "-"]
        self.assertGreaterEqual(len(direct), 2)
        swapped = {**notices, direct[0]: notices[direct[1]], direct[1]: notices[direct[0]]}
        licences.write_inventory(licence_tsv, archive, rows, swapped)
        with self.assertRaisesRegex(ValueError, "copyright archive has an invalid notice"):
            licences.verify_inventory(self.packages, licence_tsv, archive, components)
        licences.write_inventory(licence_tsv, archive, rows, notices)
        licences.verify_inventory(self.packages, licence_tsv, archive, components)

    def test_the_inventory_rows_follow_the_package_names_and_not_the_database_directories(
        self,
    ) -> None:
        # "foo+-1-1" sorts before "foo-1-1" in the database's directory order and after it by name.
        write_package(self.root, "foo", "1-1", [])
        write_package(self.root, "foo+", "1-1", [])
        licences.write_packages(self.root, self.packages)
        licences.add_graphics_notices(self.receipt, self.sources)
        rows, _ = licences.inventory(self.root, self.packages)
        self.assertEqual(
            [row[0] for row in rows if row[2] != "-"], ["bash", "foo", "foo+", "gap", "licenses"]
        )

    def test_a_licence_file_without_a_final_newline_ends_its_piece_with_one(self) -> None:
        write(self.root / "usr/share/licenses/bare/LICENSE", "no newline at the end")
        write_package(
            self.root, "bare", "1-1", ["usr/share/licenses/bare/LICENSE"], licences=("custom:bare",)
        )
        self.assertEqual(
            licences.package_notice(self.root, self.package("bare")).decode(),
            "Declared licence: custom:bare\n\n== package file usr/share/licenses/bare/LICENSE ==\n"
            "no newline at the end\n",
        )

    def test_the_names_a_notice_gives_must_be_the_names_the_inventory_records(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        rows, notices = licences.inventory(self.root, self.packages)
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        components = licences.direct_records(licences.direct_rows(self.root))
        invented = [(*rows[0][:3], "MIT", rows[0][-1]), *rows[1:]]
        licences.write_inventory(licence_tsv, archive, invented, notices)
        with self.assertRaisesRegex(ValueError, "package licence terms differ from the notice"):
            licences.verify_inventory(self.packages, licence_tsv, archive, components)

    def test_the_package_inventory_is_the_pacman_database_and_nothing_else(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        header = licences.PACKAGE_HEADER
        rows = ["bash\t5.3-1\tx86_64", "gap\t2-1\tany", "licenses\t20240101-1\tx86_64"]
        cases = {
            "a package left out": rows[:2],
            "a package more": [*rows, "extra\t1-1\tx86_64"],
            "another version": ["bash\t5.3-2\tx86_64", *rows[1:]],
            "another architecture": ["bash\t5.3-1\tany", *rows[1:]],
            "a package twice": [*rows, rows[0]],
            "no rows": [],
        }
        for name, listed in cases.items():
            with self.subTest(name):
                write(self.packages, header + "\n" + "".join(f"{row}\n" for row in listed))
                with self.assertRaisesRegex(
                    ValueError, "package inventory differs from the installed pacman database"
                ):
                    licences.inventory(self.root, self.packages)
        write(self.packages, "\n".join([header, *rows]) + "\n")
        licences.inventory(self.root, self.packages)
        for text, message in (
            ("package\tversion\n" + "\n".join(rows) + "\n", "wrong header"),
            (header + "\nbash\t5.3-1\n", "malformed rows"),
            (header + "\nbash\t\tx86_64\n", "malformed rows"),
            (header + "\nbash\t5.3-1\tx86_64\textra\n", "malformed rows"),
        ):
            with self.subTest(text=text):
                write(self.packages, text)
                with self.assertRaisesRegex(ValueError, message):
                    licences.inventory(self.root, self.packages)

    def test_a_root_without_a_pacman_database_has_no_inventory(self) -> None:
        shutil.rmtree(self.root / "var/lib/pacman")
        with self.assertRaisesRegex(ValueError, "the root has no pacman database"):
            licences.installed_database(self.root)
        write(self.root / "var/lib/dpkg/status", "Package: bash\nStatus: install ok installed\n")
        with self.assertRaisesRegex(ValueError, "the root has no pacman database"):
            licences.installed_database(self.root)

    def test_a_pacman_database_that_is_a_link_is_no_database(self) -> None:
        local = self.root / "var/lib/pacman/local"
        local.rename(self.root / "var/lib/pacman/elsewhere")
        local.symlink_to("elsewhere")
        with self.assertRaisesRegex(ValueError, "the root has no pacman database"):
            licences.installed_database(self.root)

    def test_a_section_name_of_the_database_may_hold_digits(self) -> None:
        # A digit-named section (the checksum of a package) never gives its lines to the section before it.
        entry = self.root / "var/lib/pacman/local/bash-5.3-1"
        write(entry / "desc", (entry / "desc").read_text() + "\n%SHA256SUM%\nabcdef\n")
        (found,) = [item for item in licences.installed_database(self.root) if item.name == "bash"]
        self.assertEqual(found.licences, ("GPL-3.0-or-later",))

    def test_a_damaged_pacman_database_is_refused(self) -> None:
        local = self.root / "var/lib/pacman/local"
        entry = local / "bash-5.3-1"
        original = {name: (entry / name).read_text() for name in ("desc", "files")}
        cases = {
            "a files list that is a link": (
                lambda: ((entry / "files").unlink(), (entry / "files").symlink_to("desc")),
                "bash-5.3-1/files is not a regular file",
            ),
            "a missing desc": (
                lambda: (entry / "desc").unlink(),
                "bash-5.3-1/desc is not a regular file",
            ),
            "an entry that is a link": (
                lambda: (local / "other-1-1").symlink_to("bash-5.3-1"),
                "unexpected entry in the pacman database: other-1-1",
            ),
            "a stray file": (
                lambda: write(local / "stray", "x"),
                "unexpected entry in the pacman database: stray",
            ),
            "an entry of another name": (
                lambda: write(entry / "desc", original["desc"].replace("bash", "renamed")),
                "does not match the package renamed 5.3-1",
            ),
            "an entry of another version": (
                lambda: write(entry / "desc", original["desc"].replace("5.3-1", "5.3-2")),
                "does not match the package bash 5.3-2",
            ),
            "a repeated package": (
                lambda: write_package(self.root, "bash", "5.4-1", []),
                "duplicate installed package",
            ),
            "no architecture": (
                lambda: write(entry / "desc", original["desc"].replace("%ARCH%\nx86_64\n", "")),
                "name, version or architecture is missing or repeated",
            ),
            "two names": (
                lambda: write(
                    entry / "desc", original["desc"].replace("%NAME%\nbash\n", "%NAME%\nbash\nsh\n")
                ),
                "name, version or architecture is missing or repeated",
            ),
            "a repeated section": (
                lambda: write(entry / "files", original["files"] + "\n%FILES%\nusr/bin/x\n"),
                "repeats the section FILES",
            ),
            "text before the first section": (
                lambda: write(entry / "desc", "text\n" + original["desc"]),
                "text before the first section",
            ),
        }
        for name, (damage, message) in cases.items():
            with self.subTest(name):
                damage()
                with self.assertRaisesRegex(ValueError, message):
                    licences.installed_database(self.root)
                shutil.rmtree(local)
                write_package(self.root, "bash", "5.3-1", [])
                write(entry / "desc", original["desc"])
                write(entry / "files", original["files"])
        self.assertEqual(len(licences.installed_database(self.root)), 1)

    def test_a_package_name_must_be_a_plain_name(self) -> None:
        write_package(self.root, "Bad", "1-1", [])
        with self.assertRaisesRegex(ValueError, "invalid package name: 'Bad'"):
            licences.installed_database(self.root)

    def test_pending_names_are_the_installed_packages_without_reviewed_terms(self) -> None:
        rows = [
            ("zlib", "1", "x86_64", "Zlib", "a" * 64),
            ("b", "1", "x86_64", "", "b" * 64),
            ("a", "1", "any", "", "c" * 64),
            ("a", "2", "any", "", "d" * 64),
            ("mesa", "1", "-", "", "e" * 64),
        ]
        self.assertEqual(licences.pending_names(rows), ["a", "b"])
        self.assertEqual(licences.pending_names([]), [])

    def reviewed_file(self, *rows: str, header: str = licences.REVIEWED_HEADER) -> Path:
        path = self.root / "reviewed.tsv"
        write(
            path,
            "# SPDX-License-Identifier: GPL-2.0-or-later\n"
            + header
            + "\n"
            + "".join(f"{r}\n" for r in rows),
        )
        return path

    def test_the_tracked_reviewed_terms_are_well_formed(self) -> None:
        licences.reviewed_licences()

    def test_reviewed_terms_are_sorted_canonical_expressions_by_package_and_digest(self) -> None:
        digest = "ab" * 32
        other = "cd" * 32
        good = self.reviewed_file(
            f"gap\t{digest}\tLicenseRef-libglvnd; MIT OR Zlib",
            f"gap\t{other}\tGPL-3.0-or-later WITH GCC-exception-3.1",
        )
        self.assertEqual(
            licences.reviewed_licences(good),
            {
                ("gap", digest): "LicenseRef-libglvnd; MIT OR Zlib",
                ("gap", other): "GPL-3.0-or-later WITH GCC-exception-3.1",
            },
        )
        for label, rows, header in (
            ("another header", [], "package\tnotice_sha256"),
            ("a short row", [f"gap\t{digest}"], licences.REVIEWED_HEADER),
            ("a long row", [f"gap\t{digest}\tMIT\textra"], licences.REVIEWED_HEADER),
            ("an upper-case digest", [f"gap\t{'AB' * 32}\tMIT"], licences.REVIEWED_HEADER),
            ("a short digest", [f"gap\t{'ab' * 31}\tMIT"], licences.REVIEWED_HEADER),
            ("a bad package name", [f"Gap\t{digest}\tMIT"], licences.REVIEWED_HEADER),
            ("an alias", [f"gap\t{digest}\tGPL3"], licences.REVIEWED_HEADER),
            ("custom", [f"gap\t{digest}\tcustom"], licences.REVIEWED_HEADER),
            ("a bare reference", [f"gap\t{digest}\tLicenseRef-"], licences.REVIEWED_HEADER),
            # A reference stands only if the list of acknowledgements names it.
            ("an unnamed reference", [f"gap\t{digest}\tLicenseRef-gap"], licences.REVIEWED_HEADER),
            (
                "an exception of another licence",
                [f"gap\t{digest}\tGPL-2.0-only WITH GCC-exception-3.1"],
                licences.REVIEWED_HEADER,
            ),
            ("an empty term", [f"gap\t{digest}\t"], licences.REVIEWED_HEADER),
            ("unsorted declarations", [f"gap\t{digest}\tZlib; MIT"], licences.REVIEWED_HEADER),
            ("a repeated declaration", [f"gap\t{digest}\tMIT; MIT"], licences.REVIEWED_HEADER),
            (
                "an unlisted exception",
                [f"gap\t{digest}\tMIT WITH Invented-exception"],
                licences.REVIEWED_HEADER,
            ),
            (
                "one notice twice",
                [f"gap\t{digest}\tMIT", f"gap\t{digest}\tZlib"],
                licences.REVIEWED_HEADER,
            ),
        ):
            with self.subTest(label), self.assertRaises(ValueError):
                licences.reviewed_licences(self.reviewed_file(*rows, header=header))
        empty = self.root / "empty.tsv"
        write(empty, "# only a comment\n")
        with self.assertRaises(ValueError):
            licences.reviewed_licences(empty)

    def test_a_reviewed_package_has_its_terms_and_is_no_longer_pending(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        gap = hashlib.sha256(licences.package_notice(self.root, self.package("gap"))).hexdigest()
        reviewed = {("gap", gap): "LicenseRef-gap-terms"}
        rows, notices = licences.inventory(self.root, self.packages, reviewed)
        self.assertEqual(next(row for row in rows if row[0] == "gap")[3], "LicenseRef-gap-terms")
        self.assertEqual(licences.pending_names(rows), ["licenses"])
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        components = licences.direct_records(licences.direct_rows(self.root))
        licences.write_inventory(licence_tsv, archive, rows, notices)
        licences.verify_inventory(
            self.packages, licence_tsv, archive, components, reviewed=reviewed
        )
        # The same rows are no verified inventory where the review is not recorded, or recorded for another
        # package or another notice, or recorded with other terms.
        for label, other in (
            ("not recorded", {}),
            ("another package", {("licenses", gap): "LicenseRef-gap-terms"}),
            ("another notice", {("gap", "0" * 64): "LicenseRef-gap-terms"}),
            ("other terms", {("gap", gap): "LicenseRef-other"}),
        ):
            with self.subTest(label), self.assertRaisesRegex(ValueError, "differ from the notice"):
                licences.verify_inventory(
                    self.packages, licence_tsv, archive, components, reviewed=other
                )

    def test_a_name_the_declaration_cannot_settle_is_only_a_reviewed_name(self) -> None:
        # WTFPL has its SPDX text and a package that declares it stays pending; a reviewer may name it. The
        # licences that wait for the owner are in no vocabulary.
        notice = b"Declared licence: WTFPL\n\n== SPDX text WTFPL ==\nterms\n"
        self.assertEqual(licences.licence_names(notice), "")
        digest = hashlib.sha256(notice).hexdigest()
        self.assertEqual(
            licences.reviewed_licences(self.reviewed_file(f"zimg\t{digest}\tWTFPL")),
            {("zimg", digest): "WTFPL"},
        )
        for name in ("AGPL-3.0-or-later", "FDK-AAC", "WTFPL-2", "LicenseRef"):
            with self.subTest(name), self.assertRaises(ValueError):
                licences.reviewed_licences(self.reviewed_file(f"zimg\t{digest}\t{name}"))
        self.assertNotIn("WTFPL", licences.CANONICAL_NAMES)
        for name in ("AGPL-3.0-or-later", "FDK-AAC"):
            self.assertNotIn(name, licences.CANONICAL_NAMES | licences.REVIEWED_ONLY_NAMES)
        # The same holds for every name of the set: a declaration that carries it, with the text and a holder,
        # leaves the package pending; a reviewer's row may name it, alone or with a reviewed name.
        self.assertFalse(licences.REVIEWED_ONLY_NAMES & licences.CANONICAL_NAMES)
        for name in sorted(licences.REVIEWED_ONLY_NAMES):
            with self.subTest(reviewed_only=name):
                notice = (
                    f"Declared licence: {name}\n\n{self.HOLDER}\n== SPDX text {name} ==\nterms\n"
                ).encode()
                self.assertEqual(licences.licence_names(notice), "")
                digest = hashlib.sha256(notice).hexdigest()
                for terms in (name, "; ".join(sorted({"MIT", name}))):
                    self.assertEqual(
                        licences.reviewed_licences(self.reviewed_file(f"zimg\t{digest}\t{terms}")),
                        {("zimg", digest): terms},
                    )

    def test_a_review_of_another_package_or_notice_does_not_apply(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        gap = hashlib.sha256(licences.package_notice(self.root, self.package("gap"))).hexdigest()
        for label, reviewed in (
            ("another package", {("licenses", gap): "LicenseRef-x"}),
            ("another notice", {("gap", "0" * 64): "LicenseRef-x"}),
        ):
            with self.subTest(label):
                rows, _ = licences.inventory(self.root, self.packages, reviewed)
                self.assertEqual(licences.pending_names(rows), ["gap", "licenses"])

    def test_a_review_outranks_the_declared_terms_of_the_same_notice(self) -> None:
        # A person who read the notice knows what the declaration omits or states wrongly; the row is bound
        # to the notice that was read.
        licences.add_graphics_notices(self.receipt, self.sources)
        bash = hashlib.sha256(licences.package_notice(self.root, self.package("bash"))).hexdigest()
        rows, _ = licences.inventory(
            self.root, self.packages, {("bash", bash): "GPL-3.0-or-later; MIT"}
        )
        self.assertEqual(next(row for row in rows if row[0] == "bash")[3], "GPL-3.0-or-later; MIT")
        # A row for another notice of the package is no reading of this one, and the declaration does not
        # stand in for it: the notice changed, so a person reads it again.
        rows, _ = licences.inventory(self.root, self.packages, {("bash", "0" * 64): "MIT"})
        self.assertEqual(next(row for row in rows if row[0] == "bash")[3], "")
        # The inventory is verified against the review as well: a row that keeps the weaker declared terms
        # of a reviewed notice, and a row that states terms the review does not, are refused.
        reviewed = {("bash", bash): "GPL-3.0-or-later; MIT"}
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        components = licences.direct_records(licences.direct_rows(self.root))
        rows, notices = licences.inventory(self.root, self.packages, reviewed)
        licences.write_inventory(licence_tsv, archive, rows, notices)
        licences.verify_inventory(
            self.packages, licence_tsv, archive, components, reviewed=reviewed
        )
        with self.assertRaisesRegex(ValueError, "differ from the notice"):
            licences.verify_inventory(self.packages, licence_tsv, archive, components, reviewed={})
        weaker, _ = licences.inventory(self.root, self.packages, {})
        licences.write_inventory(licence_tsv, archive, weaker, notices)
        with self.assertRaisesRegex(ValueError, "differ from the notice"):
            licences.verify_inventory(
                self.packages, licence_tsv, archive, components, reviewed=reviewed
            )
        # The declared terms do not stand in for a notice that only another notice's row reviewed.
        with self.assertRaisesRegex(ValueError, "differ from the notice"):
            licences.verify_inventory(
                self.packages,
                licence_tsv,
                archive,
                components,
                reviewed={("bash", "0" * 64): "MIT"},
            )

    def test_a_held_package_is_settled_by_a_reviewed_row_alone(self) -> None:
        # The owner decides how each of these is offered: whatever the notice declares and however sufficient
        # its evidence, the inventory and its verification share one reading, and only a row of the reviewed
        # table for this very notice settles the package.
        self.assertEqual(
            licences.HELD_PACKAGES,
            {"aom", "libgcrypt", "rav1e", "svt-av1"},
        )
        licences.add_graphics_notices(self.receipt, self.sources)
        components = licences.direct_records(licences.direct_rows(self.root))
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        for held in sorted(licences.HELD_PACKAGES) + ["not-held"]:
            with self.subTest(held=held):
                write(
                    self.root / f"usr/share/licenses/{held}/LICENSE",
                    "Copyright (c) 2024 The Holder\nterms\n",
                )
                write_package(
                    self.root,
                    held,
                    "1-1",
                    [f"usr/share/licenses/{held}/LICENSE"],
                    licences=("MIT",),
                    architecture="any",
                )
                licences.write_packages(self.root, self.packages)
                data = licences.package_notice(self.root, self.package(held))
                self.assertEqual(licences.licence_names(data), "MIT")
                checksum = hashlib.sha256(data).hexdigest()
                reviewed = {(held, checksum): "MIT"}
                rows, _ = licences.inventory(self.root, self.packages, {})
                declared = next(row for row in rows if row[0] == held)[3]
                self.assertEqual(
                    held in licences.pending_names(rows), held in licences.HELD_PACKAGES
                )
                self.assertEqual(declared, "" if held in licences.HELD_PACKAGES else "MIT")
                self.assertEqual(licences.package_terms({}, held, data), declared)
                rows, notices = licences.inventory(self.root, self.packages, reviewed)
                self.assertEqual(next(row for row in rows if row[0] == held)[3], "MIT")
                licences.write_inventory(licence_tsv, archive, rows, notices)
                licences.verify_inventory(
                    self.packages, licence_tsv, archive, components, reviewed=reviewed
                )
                # Without the row, a recorded row that states the declared terms is refused.
                if held in licences.HELD_PACKAGES:
                    for other in ({}, {(held, "0" * 64): "MIT"}):
                        with self.assertRaisesRegex(ValueError, "differ from the notice"):
                            licences.verify_inventory(
                                self.packages, licence_tsv, archive, components, reviewed=other
                            )
                else:
                    licences.verify_inventory(
                        self.packages, licence_tsv, archive, components, reviewed={}
                    )
                shutil.rmtree(self.root / f"var/lib/pacman/local/{held}-1-1")

    def test_the_package_inventory_is_written_sorted_from_the_database(self) -> None:
        output = self.root / "written.tsv"
        licences.write_packages(self.root, output)
        self.assertEqual(
            output.read_text(),
            licences.PACKAGE_HEADER
            + "\nbash\t5.3-1\tx86_64\ngap\t2-1\tany\nlicenses\t20240101-1\tx86_64\n",
        )
        command = [sys.executable, "-B", str(ROOT / PRODUCER / "licences.py")]
        result = subprocess.run(
            [*command, "--root", str(self.root), "--write-packages", str(self.root / "cli.tsv")],
            capture_output=True,
            timeout=15,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.root / "cli.tsv").read_text(), output.read_text())
        result = subprocess.run(
            [*command, "--write-packages", str(self.root / "no-root.tsv")],
            capture_output=True,
            timeout=15,
            text=True,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--write-packages needs --root", result.stderr)
        shutil.rmtree(self.root / "var/lib/pacman")
        result = subprocess.run(
            [*command, "--root", str(self.root), "--write-packages", str(self.root / "none.tsv")],
            capture_output=True,
            timeout=15,
            text=True,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("licences.py: the root has no pacman database", result.stderr)

    def test_a_package_missing_from_the_list_or_missing_its_database_entry_fails(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        write(self.packages, licences.PACKAGE_HEADER + "\nbash\t5.3-1\tx86_64\n")
        with self.assertRaisesRegex(ValueError, "differs from the installed pacman database"):
            licences.inventory(self.root, self.packages)

    def run_inventory(self) -> subprocess.CompletedProcess:
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(ROOT / PRODUCER / "licences.py"),
                "--root",
                str(self.root),
                "--packages",
                str(self.packages),
                "--output",
                str(self.root / "licences.tsv"),
                "--copyrights",
                str(self.root / "copyrights.tar.gz"),
                "--candidate-manifest",
                str(self.root / "candidate-manifest.json"),
            ],
            capture_output=True,
            timeout=15,
            text=True,
        )

    def test_the_inventory_needs_every_option_including_the_candidate_manifest(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(ROOT / PRODUCER / "licences.py"),
                "--root",
                str(self.root),
                "--packages",
                str(self.packages),
                "--output",
                str(self.root / "licences.tsv"),
                "--copyrights",
                str(self.root / "copyrights.tar.gz"),
            ],
            capture_output=True,
            timeout=15,
            text=True,
        )
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("--candidate-manifest are required", result.stderr)
        self.assertFalse((self.root / "licences.tsv").exists())

    def test_the_candidate_manifest_lists_the_packages_whose_licence_is_pending(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        result = self.run_inventory()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            json.loads((self.root / "candidate-manifest.json").read_text()),
            {"pending_licences": ["gap", "licenses"]},
        )
        self.assertIn("1/3 (2 pending: gap, licenses)", result.stdout)
        self.assertNotIn(licences.INSTALLER_ROW, (self.root / "licences.tsv").read_text())

    def test_a_candidate_inventory_with_reviewed_terms_has_nothing_pending(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        write(self.root / "usr/share/licenses/gap/LICENSE", "Copyright (c) Gap\nterms\n")
        write_package(
            self.root,
            "gap",
            "2-1",
            ["usr/share/licenses/gap/LICENSE"],
            licences=("MIT",),
            architecture="any",
        )
        # The licence package of the fixture is a package of the real reviewed table, whose row is for another
        # notice: a package by another name carries the SPDX text here.
        shutil.rmtree(self.root / "var/lib/pacman/local/licenses-20240101-1")
        write_package(self.root, "spdx-fixture", "20240101-1", [], licences=("MPL-2.0",))
        write(self.root / "usr/share/licenses/spdx/MPL-2.0.txt", "MPL text\n")
        licences.write_packages(self.root, self.packages)
        result = self.run_inventory()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            json.loads((self.root / "candidate-manifest.json").read_text()),
            {"pending_licences": []},
        )
        self.assertIn("3/3 (0 pending: none)", result.stdout)
        # The same declared terms, without a holder in the package's licence file, are pending.
        write(self.root / "usr/share/licenses/gap/LICENSE", "terms\n")
        result = self.run_inventory()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            json.loads((self.root / "candidate-manifest.json").read_text()),
            {"pending_licences": ["gap"]},
        )

    def test_a_candidate_inventory_of_another_package_set_fails_with_its_reason(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        write(self.packages, licences.PACKAGE_HEADER + "\nbash\t5.3-1\tx86_64\n")
        result = self.run_inventory()
        self.assertEqual(result.returncode, 1)
        self.assertIn(
            "licences.py: package inventory differs from the installed pacman database",
            result.stderr,
        )
        self.assertFalse((self.root / "candidate-manifest.json").exists())

    def pin_sources(self, *extra: str) -> None:
        """Make each component's notice files, and `extra` paths of Mesa's, the tree its pin names."""
        for _, pin, name, directory, notice, _ in licences.GRAPHICS:
            repository = self.sources / directory
            paths = [
                notice,
                *([licences.LICENCE_TEXTS[name]] if name in licences.LICENCE_TEXTS else []),
                *(extra if name == "mesa" else []),
            ]
            subprocess.run(["git", "init", "-q", str(repository)], check=True, timeout=10)
            subprocess.run(
                ["git", "-C", str(repository), "add", "--", *paths], check=True, timeout=10
            )
            tree = subprocess.check_output(
                ["git", "-C", str(repository), "write-tree"], text=True, timeout=10
            )
            self.pins[pin]["base_commit"] = tree.strip()

    def test_the_mesa_notice_is_its_page_and_every_licence_text_of_its_tree(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        recorded = json.loads(self.receipt.read_text())
        self.assertEqual(
            recorded["mesa"]["licence"]["text"],
            "== source file docs/license.rst ==\nMesa notice\n"
            "== source file licenses/MIT ==\nMIT text\n"
            "== source file licenses/exceptions/Linux-Syscall-Note ==\nnote without a final newline\n",
        )
        self.assertEqual(recorded["vulkan_loader"]["licence"]["text"], "Loader notice\n")

    def test_a_mesa_checkout_without_its_licence_texts_gives_no_notice(self) -> None:
        texts = self.sources / "mesa/licenses"
        for name, change, reason in (
            ("none", lambda: shutil.rmtree(texts), "missing source licence texts"),
            (
                "empty",
                lambda: (shutil.rmtree(texts), texts.mkdir()),
                "missing source licence texts",
            ),
            (
                "a link",
                lambda: (texts / "GPL").symlink_to("MIT"),
                "a licence text is no file: licenses/GPL",
            ),
        ):
            with self.subTest(name):
                change()
                with self.assertRaisesRegex(ValueError, reason):
                    licences.add_graphics_notices(self.receipt, self.sources)
                (texts / "GPL").unlink(missing_ok=True)
                write(texts / "MIT", "MIT text\n")

    def test_the_licence_texts_of_the_notice_are_those_of_the_pinned_tree(self) -> None:
        self.pin_sources()
        with mock.patch.object(licences.steam_inputs, "graphics_rows", return_value=self.pins):
            licences.add_graphics_notices(self.receipt, self.sources)
            # Read from the pinned objects, so that a changed checkout does not matter here.
            write(self.sources / "mesa/licenses/MIT", "changed\n")
            licences.verify_graphics_notices(self.receipt, self.sources)
            # A checkout with another text, or one more, gives a notice that the pinned tree does not.
            for name, path in (("changed", "licenses/MIT"), ("added", "licenses/BSD")):
                with self.subTest(name):
                    write(self.sources / "mesa" / path, "changed\n")
                    licences.add_graphics_notices(self.receipt, self.sources)
                    with self.assertRaisesRegex(
                        ValueError, "notice differs from the pinned source"
                    ):
                        licences.verify_graphics_notices(self.receipt, self.sources)
        (self.sources / "mesa/licenses/BSD").unlink()
        (self.sources / "mesa/licenses/GPL").symlink_to("MIT")
        self.pin_sources()
        (self.sources / "mesa/licenses/GPL").unlink()
        with mock.patch.object(licences.steam_inputs, "graphics_rows", return_value=self.pins):
            licences.add_graphics_notices(self.receipt, self.sources)
            with self.assertRaisesRegex(ValueError, "a licence text is no file: licenses/GPL"):
                licences.verify_graphics_notices(self.receipt, self.sources)

    def test_notice_and_version_cannot_be_forged_in_the_receipt(self) -> None:
        self.pin_sources()
        licences.add_graphics_notices(self.receipt, self.sources)
        with mock.patch.object(licences.steam_inputs, "graphics_rows", return_value=self.pins):
            licences.verify_graphics_notices(self.receipt, self.sources)
            original = json.loads(self.receipt.read_text())
            for changed, reason in (
                ({"release": "unrelated"}, "version differs"),
                ({"licence": licences.notice_record(b"other notice", "MIT")}, "pinned source"),
                ({"licence": {"text": "wrong", "sha256": "0" * 64}}, "invalid licence"),
            ):
                runtime = {**original, "mesa": {**original["mesa"], **changed}}
                self.receipt.chmod(0o644)
                self.receipt.write_text(json.dumps(runtime))
                with self.assertRaisesRegex(ValueError, reason):
                    licences.verify_graphics_notices(self.receipt, self.sources)


class BootCommand(unittest.TestCase):
    def test_command_line_matches_the_appliance_contract(self) -> None:
        argv = boot.command(
            Path("/emulator"),
            Path("/new-root.erofs"),
            Path("/data.img"),
            "8G",
            "graphical.target",
            ["--video"],
        )
        self.assertIn("--execution-engine=gadgets", argv)
        self.assertIn("--audio", argv)
        self.assertIn("ubd0rc=/new-root.erofs", argv)
        self.assertIn("ubd1=/data.img", argv)
        self.assertEqual(
            [argument for argument in argv if argument.startswith("ubd")],
            ["ubd0rc=/new-root.erofs", "ubd1=/data.img"],
            "the image is the only read-only disk",
        )
        self.assertIn("init=/usr/local/libexec/kernarium-init", argv)
        self.assertIn("ro", argv)
        self.assertIn("--video", argv)

    def test_storage_and_engine_arguments_are_refused(self) -> None:
        for argument in (
            "ubd1=/other.img",
            "ubd2rc=/other.erofs",
            "root=/dev/ubda",
            "init=/bin/sh",
            "--execution-engine=jit",
            "mem=1G",
        ):
            with (
                self.subTest(argument=argument),
                self.assertRaisesRegex(ValueError, "launcher controls"),
            ):
                boot.command(
                    Path("/emulator"),
                    Path("/root.erofs"),
                    Path("/data.img"),
                    "8G",
                    "graphical.target",
                    [argument],
                )

    def test_a_disk_path_the_kernel_command_line_would_split_is_refused(self) -> None:
        for name in (
            "/support dir/Application Support/data.img",
            "/tab\tbed/data.img",
            "/line\nbreak/data.img",
            '/quoted"/data.img',
            "/comma,/data.img",
            "/colon:/data.img",
            "/\u00e0/data.img",  # UTF-8 c3 a0: the kernel's whitespace table has byte 0xa0
        ):
            for role, rootfs, userdata in (
                ("user-data disk", Path("/root.erofs"), Path(name)),
                ("root image", Path(name), Path("/data.img")),
            ):
                with (
                    self.subTest(name=name, role=role),
                    self.assertRaisesRegex(
                        ValueError, f"{role} path cannot be named on the kernel"
                    ),
                ):
                    boot.command(Path("/emulator"), rootfs, userdata, "8G", "graphical.target", [])
        self.assertIn(
            "ubd1=/mnt/data-1_a.b/disk.img",
            boot.command(
                Path("/emulator"),
                Path("/root.erofs"),
                Path("/mnt/data-1_a.b/disk.img"),
                "8G",
                "graphical.target",
                [],
            ),
        )

    def test_a_refused_disk_path_makes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            for name in ("emulator", "root.erofs"):
                (base / name).write_text("")
            for extra in ([], ["--dry-run"]):
                args = boot.parser().parse_args(
                    [
                        "--emulator",
                        str(base / "emulator"),
                        "--rootfs",
                        str(base / "root.erofs"),
                        "--userdata",
                        str(base / "with space" / "data.img"),
                        *extra,
                    ]
                )
                with self.assertRaisesRegex(ValueError, "kernel command line"):
                    boot.launch(args)
            self.assertEqual(
                sorted(path.name for path in base.iterdir()), ["emulator", "root.erofs"]
            )

    def test_the_disk_check_accepts_the_partition_name_of_every_layout(self) -> None:
        table = (
            "Number  Start (sector)    End (sector)  Size       Code  Name\n"
            "   1            2048         8388574   4.0 GiB     8300  %s\n"
        )
        for name, accepted in (
            ("kernarium-data", True),
            ("kernarium-data-v3", True),
            ("kernarium-data-v12", True),
            ("kernarium-data-v", False),
            ("kernarium-data-vx", False),
            ("kernarium-data-v3x", False),
            ("kernarium-data2", False),
            ("other-kernarium-data", False),
        ):
            with (
                self.subTest(name=name),
                tempfile.TemporaryDirectory() as directory,
                mock.patch.object(
                    boot,
                    "disk_command",
                    side_effect=lambda *args, name=name: (
                        "No problems found.\n" if args[0] == "--verify" else table % name
                    ),
                ),
            ):
                disk = Path(directory) / "data.img"
                disk.write_bytes(b"")
                if accepted:
                    boot.prepare_disk(disk, 4)
                else:
                    with self.assertRaisesRegex(ValueError, "GPT is invalid"):
                        boot.prepare_disk(disk, 4)
                self.assertEqual(disk.read_bytes(), b"", "an existing disk is never written")

    def test_there_is_no_seed_option(self) -> None:
        options = {option for action in boot.parser()._actions for option in action.option_strings}
        self.assertNotIn("--seed", options)
        self.assertIn("--rootfs", options)


class Provenance(unittest.TestCase):
    def test_the_producer_sources_and_the_graphics_runtime_are_recorded(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            prepared = base / "inputs"
            prepared.mkdir()
            inventories = []
            for name in ("builder.packages.tsv", "base.packages.tsv"):
                (prepared / name).write_text(f"{name}\tbash\t5.3\n")
                inventories.append(
                    {
                        "url": "prepared:arch-2026/12/15",
                        "file": name,
                        "sha256": hashlib.sha256((prepared / name).read_bytes()).hexdigest(),
                    }
                )
            roots = {
                "policy_sha256": "ab" * 32,
                "builder_packages_sha256": inventories[0]["sha256"],
                "base_packages_sha256": inventories[1]["sha256"],
            }
            package = {
                "url": "https://example.invalid/pkg.zip",
                "file": str(prepared / "graphics-archives/pkg.zip"),
                "sha256": "11" * 32,
            }
            (prepared / "inputs.json").write_text(
                json.dumps(
                    {
                        **lockfile.read_lock(),
                        "policy_sha256": roots["policy_sha256"],
                        "payloads": [package, *inventories],
                        "graphics_sources": [
                            {
                                "component": "mesa",
                                "directory": str(prepared / "graphics-sources/mesa"),
                                "commit": "22" * 20,
                            }
                        ],
                    }
                )
            )
            root = base / "root"
            metadata = root / installer.METADATA.lstrip("/")
            metadata.parent.mkdir(parents=True)
            metadata.write_text(json.dumps({"mesa": {"patched_tree": "0" * 40}}))
            receipt = base / "receipt.json"
            receipt.write_text(json.dumps({"prepared_roots": roots}))
            output = base / "provenance.json"
            sample = base / "build-inputs.json"
            with mock.patch.object(sys, "argv", ["provenance.py", "--sample-inputs", str(sample)]):
                record.main()
            with mock.patch.object(
                sys,
                "argv",
                [
                    "provenance.py",
                    "--inputs",
                    str(prepared),
                    "--root",
                    str(root),
                    "--inputs-sample",
                    str(sample),
                    "--graphics-receipt",
                    str(receipt),
                    "--output",
                    str(output),
                ],
            ):
                record.main()
            recorded = json.loads(output.read_text())
            receipt_sha256 = hashlib.sha256(receipt.read_bytes()).hexdigest()
        self.assertEqual(recorded["vulkan_runtime"]["mesa"]["patched_tree"], "0" * 40)
        self.assertEqual(recorded["vulkan_runtime_receipt_sha256"], receipt_sha256)
        self.assertEqual(recorded["vulkan_runtime_prepared_roots"], roots)
        self.assertEqual(
            recorded["payloads"],
            [{**package, "file": "pkg.zip"}, *inventories],
        )
        self.assertEqual(recorded["graphics_sources"], [{"component": "mesa", "commit": "22" * 20}])
        self.assertNotIn("steam_installer", recorded)
        self.assertNotIn("steam_seed", recorded)
        self.assertNotIn("home_mode", recorded)
        self.assertNotIn("producer_sources", recorded)
        consumed = recorded["build_inputs"]
        rows = [
            line.split("\t")
            for line in (ROOT / PRODUCER / "metadata/input-paths.tsv").read_text().splitlines()
            if line and not line.startswith("#")
        ]
        inputs_rows = [row[1] for row in rows if row[0] == "input"]
        listed = subprocess.run(
            [
                "git",
                "-C",
                str(ROOT),
                "ls-files",
                "--cached",
                "--others",
                "--exclude-standard",
                "-z",
            ],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.split("\0")
        expected = sorted(
            path
            for path in listed
            if path
            and (ROOT / path).is_file()
            and any(path == row or path.startswith(row + "/") for row in inputs_rows)
        )
        self.assertEqual(sorted(consumed), expected, "every file below an input row, and no other")
        # Identity is Git's own blob ID and mode, so the publisher compares it with `git ls-tree`.
        blobs = subprocess.run(
            ["git", "-C", str(ROOT), "hash-object", "--stdin-paths"],
            input="\n".join(expected) + "\n",
            check=True,
            capture_output=True,
            text=True,
        ).stdout.split()
        for path, blob in zip(expected, blobs, strict=True):
            mode = "100755" if (ROOT / path).stat().st_mode & 0o111 else "100644"
            self.assertEqual(consumed[path], f"{mode} {blob}", path)
        for relative in (
            "tools/rootfs/producer.sh",
            f"{PRODUCER}/build.sh",
            f"{PRODUCER}/verify-image.py",
            f"{PRODUCER}/overlay/{LAUNCHER}",
            f"{PRODUCER}/overlay/usr/local/libexec/kernarium_markers.py",
            "tools/video/va-v4l2/driver.cpp",
            "scripts/patch_series.py",
            "tools/rootfs/vulkan/patches/mesa/series.tsv",
        ):
            self.assertIn(relative, consumed)
        self.assertNotIn(f"{PRODUCER}/README.md", consumed)
        self.assertNotIn(f"{PRODUCER}/metadata/accepted-release.env", consumed)

    def test_an_input_that_changes_during_the_build_stops_the_record(self) -> None:
        """The video driver is copied into the builder long before the record is written."""
        with tempfile.TemporaryDirectory() as directory:
            repository = Path(directory)
            write(repository / "tools/video/driver.cpp", "the driver the image was compiled from")
            write(repository / "tools/video/keep.cpp", "unchanged")
            listed = repository / "input-paths.tsv"
            listed.write_text("input\ttools/video\twhy\n")
            sampled = record.consumed_inputs(repository, listed)
            self.assertEqual(record.settled_inputs(repository, listed, sampled), sampled)
            changes = {
                "changed": lambda: write(repository / "tools/video/driver.cpp", "a newer driver"),
                "added": lambda: write(repository / "tools/video/extra.cpp", "new"),
                "removed": lambda: (repository / "tools/video/keep.cpp").unlink(),
            }
            for name, change in changes.items():
                with self.subTest(name):
                    change()
                    with self.assertRaisesRegex(
                        SystemExit, "changed while the image was built: tools/video/"
                    ):
                        record.settled_inputs(repository, listed, sampled)
                    (repository / "tools/video/extra.cpp").unlink(missing_ok=True)
                    write(
                        repository / "tools/video/driver.cpp",
                        "the driver the image was compiled from",
                    )
                    write(repository / "tools/video/keep.cpp", "unchanged")
            self.assertEqual(record.settled_inputs(repository, listed, sampled), sampled)

    def test_the_record_names_the_inputs_as_sampled_before_the_build(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            prepared = base / "inputs"
            prepared.mkdir()
            (prepared / "inputs.json").write_text(json.dumps(lockfile.read_lock()))
            root = base / "root"
            sample = base / "build-inputs.json"
            with mock.patch.object(sys, "argv", ["provenance.py", "--sample-inputs", str(sample)]):
                record.main()
            sampled = json.loads(sample.read_text())
            driver = "tools/video/va-v4l2/driver.cpp"
            self.assertIn(driver, sampled)
            sampled[driver] = "100644 " + "0" * 40  # what the checkout held when the build began
            sample.write_text(json.dumps(sampled))
            arguments = [
                "provenance.py",
                "--inputs",
                str(prepared),
                "--root",
                str(root),
                "--inputs-sample",
                str(sample),
                "--output",
                str(base / "provenance.json"),
            ]
            with (
                mock.patch.object(sys, "argv", arguments),
                self.assertRaisesRegex(SystemExit, f"changed while the image was built: {driver}"),
            ):
                record.main()
            self.assertFalse((base / "provenance.json").exists())
            with (
                mock.patch.object(
                    sys,
                    "argv",
                    [
                        argument
                        for argument in arguments
                        if argument not in ("--inputs-sample", str(sample))
                    ],
                ),
                contextlib.redirect_stderr(io.StringIO()),
                self.assertRaises(SystemExit) as refused,
            ):
                record.main()
            self.assertEqual(
                refused.exception.code, 2, "a record cannot be written without the sample"
            )

    def test_the_build_samples_its_inputs_before_it_copies_any(self) -> None:
        build = (ROOT / PRODUCER / "build.sh").read_text()
        sample = build.index('provenance.py" --sample-inputs "$work_dir/build-inputs.json"')
        for copied in (
            'cp -a --no-preserve=ownership "$here/overlay/."',
            'cp -a "$here/relay"',
            'cp -a "$repository/tools/video/va-v4l2"',
        ):
            self.assertLess(sample, build.index(copied), copied)
        self.assertIn('--inputs-sample "$work_dir/build-inputs.json"', build)

    def test_a_missing_input_path_stops_the_build(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            repository = Path(directory)
            listed = repository / "input-paths.tsv"
            listed.write_text("input\ttools/absent\twhy\n")
            with self.assertRaisesRegex(SystemExit, "missing from the build tree"):
                record.consumed_inputs(repository, listed)

    def test_a_link_and_a_cache_directory_are_recorded_as_git_would(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            repository = Path(directory)
            write(repository / "tree/file", "x")
            write(repository / "tree/__pycache__/file.pyc", "cache")
            (repository / "tree/link").symlink_to("file")
            (repository / "tree/directory-link").symlink_to(".")
            (repository / "tree/script").write_text("#!/bin/sh\n")
            (repository / "tree/script").chmod(0o755)
            listed = repository / "input-paths.tsv"
            listed.write_text("input\ttree\twhy\nexcluded\tother\twhy\n")
            found = record.consumed_inputs(repository, listed)
        self.assertEqual(
            sorted(found), ["tree/directory-link", "tree/file", "tree/link", "tree/script"]
        )
        self.assertTrue(found["tree/link"].startswith("120000 "))
        self.assertTrue(found["tree/directory-link"].startswith("120000 "))
        self.assertTrue(found["tree/script"].startswith("100755 "))
        self.assertTrue(found["tree/file"].startswith("100644 "))


class DiskGrowth(unittest.TestCase):
    """Exercise init's ordering and tool decisions without mounting a real disk."""

    def setUp(self) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.device = Path("/dev/ubdb1")
        self.data = directory / "userdata"
        self.data.mkdir()
        self.layout = self.data / storage.LAYOUT_FILE
        self.layout.write_text(f"{storage.LEGACY_LAYOUT}\n")
        self.record = self.data / storage.LAYOUT_RECORD
        self.record.write_text(
            storage.layout_text(storage.CURRENT_BREAKING_LAYOUT, storage.CURRENT_REVISION)
        )
        self.mountinfo = directory / "mountinfo"
        self.mountinfo.touch()
        self.console = self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.commands = []
        self.capacity = 1024 * 4096
        self.count = 1024
        self.block_size = 4096
        self.check_result = 0
        self.device_readonly = False
        self.fail_readonly_mount = False
        self.fail_unmount = False
        self.label = storage.DISK_LABEL
        self.ext4_features = "has_journal extents"
        self.probe_type = "ext4\n"
        self.probe_result = 0
        self.resize_result = 0
        self.bad_header = False
        self.resize_effective = True
        self.frames = self.enterContext(
            mock.patch.object(storage, "emit", side_effect=lambda line: self.order.append(line))
        )
        self.enterContext(mock.patch.object(storage, "MOUNTINFO", self.mountinfo))
        self.enterContext(mock.patch.object(storage, "DATA", self.data))
        self.enterContext(mock.patch.object(storage, "RUNTIME", directory))
        self.bind_var = self.enterContext(
            mock.patch.object(
                storage,
                "bind_user_var",
                side_effect=lambda *a, **k: self.order.append("bind_user_var"),
            )
        )
        self.bind_homes = self.enterContext(
            mock.patch.object(
                storage,
                "bind_persistent",
                side_effect=lambda *a, **k: self.order.append("bind_persistent"),
            )
        )
        self.order: list[str] = []
        self.system = self.enterContext(
            mock.patch.object(
                storage,
                "prepare_system",
                side_effect=lambda *a, **k: self.order.append("prepare_system"),
            )
        )
        self.enterContext(mock.patch.object(storage.subprocess, "run", self.run_tool))
        self.full: set[str] = set()

        original = Path.stat
        original_exists = Path.exists

        def stat_device(path, *args, **kwargs):
            if path == self.device:
                return types.SimpleNamespace(st_mode=stat.S_IFBLK, st_rdev=os.makedev(98, 17))
            return original(path, *args, **kwargs)

        self.enterContext(mock.patch.object(Path, "stat", stat_device))
        self.enterContext(
            mock.patch.object(
                Path, "exists", lambda path: path == self.device or original_exists(path)
            )
        )

    def mounted(self, where: Path, mode: str = "rw", super_mode: str = "rw") -> str:
        # The source is an alias, so source-path matching would miss this mount.
        return f"25 1 98:17 / {where} {mode},noatime - ext4 /dev/by-name/games {super_mode}\n"

    def run_tool(self, args, *, check=False, **kwargs):
        name = args[0]
        self.commands.append(tuple(args))
        answer = ""
        rc = 0
        if name == "blkid":
            self.assertTrue(self.device_readonly)
            if self.probe_result is None:
                raise FileNotFoundError(name)
            rc = self.probe_result
            answer = self.probe_type
        elif name == "e2fsck":
            self.assertFalse(self.device_readonly)
            if self.check_result is None:
                raise subprocess.TimeoutExpired(args, 180)
            rc = self.check_result
        elif name == "mkfs.ext4":
            self.assertFalse(self.device_readonly)
            initial_root = Path(args[args.index("-d") + 1])
            for name in (storage.LAYOUT_FILE, storage.LAYOUT_RECORD):
                (self.data / name).write_bytes((initial_root / name).read_bytes())
        elif name == "mount":
            mode = "ro" if "ro" in args[4].split(",") else "rw"
            if mode == "ro" and self.fail_readonly_mount:
                rc = 32
            else:
                self.assertEqual(self.device_readonly, mode == "ro")
                self.mountinfo.write_text(self.mounted(self.data, mode, mode))
        elif name == "umount":
            self.assertTrue(self.device_readonly)
            if self.fail_unmount:
                rc = 32
            else:
                self.mountinfo.write_text("")
        elif name == "dumpe2fs":
            if not self.bad_header:
                answer = (
                    f"Block count:   {self.count}\nBlock size:   {self.block_size}\n"
                    f"Filesystem features: {self.ext4_features}\nFilesystem state: clean\n"
                    f"Filesystem volume name: {self.label}\n"
                )
        elif name == "blockdev":
            if args[1] == "--setro":
                self.device_readonly = True
            elif args[1] == "--setrw":
                self.assertEqual(self.mountinfo.read_text(), "")
                self.assertTrue(self.device_readonly)
                self.device_readonly = False
            else:
                self.assertEqual(args[1], "--getsize64")
                answer = f"{self.capacity}\n"
        elif name == "resize2fs":
            rc = self.resize_result
            if not rc and self.resize_effective:
                self.count = int(args[-1])
                # A disk that was full has room once the filesystem has grown.
                self.full.clear()
        else:
            self.fail(f"unexpected command {args}")
        result = subprocess.CompletedProcess(args, rc, stdout=answer)
        if check:
            result.check_returncode()
        return result

    def marks(self) -> list[str]:
        return ["DECKARIUM " + call.args[0] for call in self.frames.call_args_list]

    def test_growth_uses_whole_filesystem_blocks_on_the_checked_mount(self) -> None:
        self.capacity = 2048 * self.block_size + 512
        self.check_result = 1
        storage.prepare()
        self.assertEqual(
            self.commands,
            [
                ("blockdev", "--setro", str(self.device)),
                ("blkid", "-p", "-s", "TYPE", "-o", "value", str(self.device)),
                ("dumpe2fs", "-h", str(self.device)),
                ("blockdev", "--getsize64", str(self.device)),
                (
                    "mount",
                    "-t",
                    "ext4",
                    "-o",
                    "ro,noload,noatime,nodev,nosuid,noexec",
                    str(self.device),
                    str(self.data),
                ),
                ("umount", str(self.data)),
                ("blockdev", "--setrw", str(self.device)),
                ("e2fsck", "-p", str(self.device)),
                ("mount", "-t", "ext4", "-o", "noatime", str(self.device), str(self.data)),
                ("dumpe2fs", "-h", str(self.device)),
                ("blockdev", "--getsize64", str(self.device)),
                ("resize2fs", str(self.device), "2048"),
                ("dumpe2fs", "-h", str(self.device)),
            ],
        )
        self.assertEqual(
            self.marks(), ["DECKARIUM disk-growth grown", "DECKARIUM stage game-disk-ready"]
        )

    @contextlib.contextmanager
    def no_room_for(self, *names: str):
        """Creating a staged record fails with ENOSPC until the filesystem grows."""
        self.full.update(names)
        opened = os.open

        def deny(path, flags, *arguments, **options):
            if path in self.full:
                raise OSError(errno.ENOSPC, "No space left on device")
            return opened(path, flags, *arguments, **options)

        with mock.patch.object(storage.os, "open", deny):
            yield

    def bare_disk(self) -> None:
        """A disk of layout 3 that no image of this scheme has opened yet."""
        self.layout.write_text(f"{storage.DATA_LAYOUT}\n")
        self.record.unlink(missing_ok=True)

    def test_a_full_disk_that_a_person_enlarged_grows_before_any_record_is_written(self) -> None:
        for staged in (storage.LAYOUT_RECORD + ".new", storage.LAYOUT_FILE + ".new"):
            with self.subTest(refused=staged):
                self.commands.clear()
                self.frames.reset_mock()
                self.system.reset_mock()
                self.mountinfo.write_text("")
                self.bare_disk()
                self.capacity, self.count = 2048 * self.block_size, 1024
                with self.no_room_for(staged):
                    storage.prepare()
                names = [command[0] for command in self.commands]
                self.assertIn("resize2fs", names)
                self.assertEqual(self.layout.read_text(), f"{storage.LEGACY_LAYOUT}\n")
                self.assertEqual(
                    self.record.read_text(),
                    storage.layout_text(storage.CURRENT_BREAKING_LAYOUT, storage.CURRENT_REVISION),
                )
                self.assertEqual(sorted(p.name for p in self.data.glob("*.new")), [])
                self.assertEqual(
                    self.marks(), ["DECKARIUM disk-growth grown", "DECKARIUM stage game-disk-ready"]
                )
                self.system.assert_called_once()

    def test_a_disk_with_no_room_even_after_growth_is_said_to_be_full_and_nothing_is_erased(
        self,
    ) -> None:
        for staged in (storage.LAYOUT_RECORD + ".new", storage.LAYOUT_FILE + ".new"):
            with self.subTest(refused=staged):
                self.commands.clear()
                self.frames.reset_mock()
                self.system.reset_mock()
                self.bind_homes.reset_mock()
                self.mountinfo.write_text("")
                self.bare_disk()
                self.capacity = self.count * self.block_size
                with self.no_room_for(staged), self.assertRaises(storage.DiskFull) as caught:
                    storage.prepare()
                self.assertEqual(storage.refusal_reason(caught.exception), "disk-full")
                self.assertIn("full", str(caught.exception))
                self.assertNotIn("resize2fs", [command[0] for command in self.commands])
                self.assertEqual(sorted(p.name for p in self.data.glob("*.new")), [])
                self.assertEqual(self.layout.read_text(), f"{storage.DATA_LAYOUT}\n")
                self.assertEqual(self.marks(), ["DECKARIUM disk-growth unchanged"])
                self.system.assert_not_called()
                self.bind_homes.assert_not_called()
                self.bind_var.assert_not_called()

    def test_a_record_left_by_a_full_disk_is_finished_when_there_is_room(self) -> None:
        self.bare_disk()
        with self.no_room_for(storage.LAYOUT_FILE + ".new"), self.assertRaises(storage.DiskFull):
            storage.prepare()
        # The first record is in place, the marker is still the old one.
        self.assertEqual(self.layout.read_text(), f"{storage.DATA_LAYOUT}\n")
        self.assertTrue(self.record.exists())
        self.mountinfo.write_text("")
        self.frames.reset_mock()
        storage.prepare()
        self.assertEqual(self.layout.read_text(), f"{storage.LEGACY_LAYOUT}\n")
        self.assertEqual(
            self.marks(), ["DECKARIUM disk-growth unchanged", "DECKARIUM stage game-disk-ready"]
        )

    def test_a_newer_reader_record_beside_a_bare_3_is_refused_before_anything_is_written(
        self,
    ) -> None:
        self.layout.write_text(f"{storage.DATA_LAYOUT}\n")
        newer = storage.layout_text(storage.CURRENT_BREAKING_LAYOUT + 1, 0)
        self.record.write_text(newer)
        with self.assertRaises(storage.NewerDisk) as caught:
            storage.prepare()
        self.assertEqual(storage.refusal_reason(caught.exception), "newer-disk")
        self.assertEqual(self.record.read_text(), newer)
        self.assertEqual(self.layout.read_text(), f"{storage.DATA_LAYOUT}\n")
        names = [command[0] for command in self.commands]
        self.assertNotIn("resize2fs", names)
        self.assertEqual(self.marks(), ["DECKARIUM disk-growth refused"])
        self.system.assert_not_called()

    def test_an_accepted_boot_prepares_the_system_settings_before_it_binds_and_says_ready(
        self,
    ) -> None:
        storage.prepare()
        self.system.assert_called_once_with(self.data)
        self.assertEqual(
            self.order,
            [
                "disk-growth unchanged",
                "prepare_system",
                "bind_user_var",
                "bind_persistent",
                "stage game-disk-ready",
            ],
        )

    def test_a_refused_boot_prepares_nothing_and_binds_nothing(self) -> None:
        self.layout.write_text(f"{storage.LEGACY_LAYOUT + 1}\n")
        with self.assertRaises(storage.NewerDisk):
            storage.prepare()
        self.layout.write_text("2\n")
        self.mountinfo.write_text("")
        with self.assertRaises(storage.OldDisk):
            storage.prepare()
        self.system.assert_not_called()
        self.bind_var.assert_not_called()
        self.bind_homes.assert_not_called()
        self.assertNotIn("stage game-disk-ready", self.order)

    def test_same_size_does_not_call_resize(self) -> None:
        storage.prepare()
        self.assertNotIn("resize2fs", [command[0] for command in self.commands])
        self.assertEqual(
            self.marks(), ["DECKARIUM disk-growth unchanged", "DECKARIUM stage game-disk-ready"]
        )

    def test_fresh_disk_marker_is_required_to_format_at_prepare(self) -> None:
        self.probe_type = ""
        self.probe_result = 2
        self.layout.unlink()
        self.record.unlink()
        original = Path.open

        def open_device(path, *args, **kwargs):
            if path == self.device:
                return io.BytesIO(bytes(1024) + marker)
            return original(path, *args, **kwargs)

        with mock.patch.object(Path, "open", open_device):
            marker = b"unknown"
            with self.assertRaisesRegex(RuntimeError, "unrecognized"):
                storage.prepare()
            self.assertEqual([command[0] for command in self.commands], ["blockdev", "blkid"])
            marker = storage.NEW_DISK
            self.commands.clear()
            storage.prepare()
        self.assertEqual(
            [command[0] for command in self.commands[:6]],
            ["blockdev", "blkid", "blockdev", "mkfs.ext4", "e2fsck", "mount"],
        )
        self.assertEqual(self.layout.read_text(), f"{storage.LEGACY_LAYOUT}\n")
        self.assertEqual(
            json.loads(self.record.read_text()),
            {
                "min_reader_layout": storage.CURRENT_BREAKING_LAYOUT,
                "schema_revision": storage.CURRENT_REVISION,
            },
        )

    def test_interrupted_format_with_a_clean_empty_filesystem_finishes(self) -> None:
        self.layout.unlink()
        self.record.unlink()
        (self.data / "lost+found").mkdir()
        storage.prepare()
        self.assertEqual(self.layout.read_text(), f"{storage.LEGACY_LAYOUT}\n")
        self.assertTrue(self.record.is_file())
        self.assertNotIn("mkfs.ext4", [command[0] for command in self.commands])
        self.bind_homes.assert_called_once()

    def test_empty_filesystem_without_formatter_evidence_is_refused(self) -> None:
        self.layout.unlink()
        self.record.unlink()
        (self.data / "lost+found").mkdir()
        for label, features in (
            ("other", "has_journal"),
            (storage.DISK_LABEL, "has_journal needs_recovery"),
        ):
            with self.subTest(label=label, features=features):
                self.label, self.ext4_features = label, features
                with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
                    storage.prepare()
                self.assertTrue(self.device_readonly)
                self.assertFalse(self.layout.exists())
                self.assertNotIn("e2fsck", [command[0] for command in self.commands])

    def test_probe_mount_and_unmount_failures_keep_device_readonly_and_show_repair(self) -> None:
        for field, value in (
            ("probe_result", -signal.SIGKILL),
            ("probe_result", None),
            ("probe_result", 4),
            ("probe_result", 8),
            ("fail_readonly_mount", True),
            ("fail_unmount", True),
        ):
            with self.subTest(field=field, value=value):
                self.mountinfo.write_text("")
                self.commands.clear()
                with (
                    mock.patch.object(self, field, value),
                    self.assertRaisesRegex(RuntimeError, "needs filesystem repair"),
                ):
                    storage.prepare()
                self.assertTrue(self.device_readonly)
                self.assertNotIn("e2fsck", [command[0] for command in self.commands])
                self.assertNotIn(("blockdev", "--setrw", str(self.device)), self.commands)

    def test_identified_non_ext4_filesystem_gets_its_own_refusal(self) -> None:
        self.probe_type = "xfs\n"
        with self.assertRaisesRegex(RuntimeError, "partition is not ext4"):
            storage.prepare()
        self.assertTrue(self.device_readonly)
        self.assertEqual([command[0] for command in self.commands], ["blockdev", "blkid"])

    def test_preen_timeout_does_not_mount_the_filesystem_writable(self) -> None:
        self.check_result = None
        with self.assertRaises(subprocess.TimeoutExpired):
            storage.prepare()
        self.assertEqual(
            [command[0] for command in self.commands],
            ["blockdev", "blkid", "dumpe2fs", "blockdev", "mount", "umount", "blockdev", "e2fsck"],
        )
        self.assertEqual(self.marks(), ["DECKARIUM disk-growth refused"])

    def test_earlier_unrecognised_or_newer_layout_never_reaches_a_writable_stage(self) -> None:
        for marker in (None, "1\n", "2\n", f"{storage.LEGACY_LAYOUT + 1}\n"):
            with self.subTest(marker=marker):
                if marker is None:
                    self.layout.unlink()
                else:
                    self.layout.write_text(marker)
                before = self.layout.read_bytes() if self.layout.exists() else None
                self.commands.clear()
                self.frames.reset_mock()
                with self.assertRaisesRegex(
                    RuntimeError,
                    "from an earlier system image|from a newer version|needs filesystem repair",
                ):
                    storage.prepare()
                self.assertEqual(
                    [command[0] for command in self.commands],
                    ["blockdev", "blkid", "dumpe2fs", "blockdev", "mount", "umount"],
                )
                self.assertEqual(self.commands[4][4].split(",")[:2], ["ro", "noload"])
                self.assertEqual(self.mountinfo.read_text(), "")
                self.assertEqual(self.layout.read_bytes() if self.layout.exists() else None, before)
                self.assertEqual(self.marks(), ["DECKARIUM disk-growth refused"])
                self.bind_var.assert_not_called()
                self.bind_homes.assert_not_called()

    def refused_through_main(self) -> list[str]:
        """`main` on this disk: what it told the app. The boot of the refusal target is stubbed."""
        self.frames.reset_mock()
        with (
            mock.patch.object(storage, "boot_refusal") as refused,
            mock.patch.object(storage.time, "sleep"),
        ):
            storage.main()
        refused.assert_called_once_with()
        return self.marks()

    def test_the_reason_the_app_is_told_is_the_one_the_real_probe_found(self) -> None:
        # Through `main` and the real layout checks: an injected exception would skip the probe.
        text_read = Path.read_text
        looked = os.lstat

        def unreadable_text(path, *arguments, **options):
            if path == self.layout:
                raise OSError(errno.EIO, "Input/output error")
            return text_read(path, *arguments, **options)

        def unreadable_lookup(path, *arguments, **options):
            if str(path) == str(self.layout):
                raise OSError(errno.EIO, "Input/output error")
            return looked(path, *arguments, **options)

        for name, layout, reason in (
            ("layout 1", "1\n", "old-disk"),
            ("layout 2", "2\n", "old-disk"),
            ("a newer layout", f"{storage.LEGACY_LAYOUT + 1}\n", "newer-disk"),
            ("another layout", "3x\n", "disk-repair"),
            ("malformed text", "bad\n", "disk-repair"),
            ("an empty record", "", "disk-repair"),
        ):
            with self.subTest(name):
                self.layout.write_text(layout)
                self.mountinfo.write_text("")
                self.assertEqual(
                    self.refused_through_main(),
                    ["DECKARIUM disk-growth refused", f"DECKARIUM boot-error {reason}"],
                )
        for name, patched in (
            ("a read that fails for good", mock.patch.object(Path, "read_text", unreadable_text)),
            (
                "a lookup that fails for good",
                mock.patch.object(storage.os, "lstat", unreadable_lookup),
            ),
        ):
            with self.subTest(name), patched:
                self.layout.write_text(f"{storage.LEGACY_LAYOUT}\n")
                self.mountinfo.write_text("")
                self.assertEqual(
                    self.refused_through_main(),
                    ["DECKARIUM disk-growth refused", "DECKARIUM boot-error disk-unreadable"],
                    "a disk that cannot be read is not one that needs repair",
                )
                self.assertEqual(self.layout.read_bytes(), f"{storage.LEGACY_LAYOUT}\n".encode())

    def test_a_filesystem_the_partition_cannot_hold_still_needs_repair(self) -> None:
        self.capacity -= self.block_size
        self.assertEqual(
            self.refused_through_main(),
            ["DECKARIUM disk-growth refused", "DECKARIUM boot-error disk-repair"],
        )

    def test_a_probe_read_that_stops_is_not_taken_for_a_damaged_filesystem(self) -> None:
        text_read = Path.read_text
        reads = []

        def unreadable_text(path, *arguments, **options):
            if path == self.layout:
                reads.append(1)
                raise OSError(errno.EIO, "Input/output error")
            return text_read(path, *arguments, **options)

        with (
            mock.patch.object(Path, "read_text", unreadable_text),
            mock.patch.object(storage.time, "sleep"),
            self.assertRaises(storage.DiskUnreadable),
        ):
            storage.prepare()
        self.assertEqual(len(reads), storage.LOOKUP_ATTEMPTS, "tried a few times, then stopped")
        self.assertEqual(
            [command[0] for command in self.commands],
            ["blockdev", "blkid", "dumpe2fs", "blockdev", "mount", "umount"],
            "the probe mount was undone; the device was never made writable or checked",
        )
        self.assertTrue(self.device_readonly)

    def test_refusal_preserves_an_existing_client_and_game_tree(self) -> None:
        old = self.data / "home/uml"
        write(old / ".local/share/Steam/steamrt64/steam", "retained executable")
        write(old / ".local/share/Steam/steamapps/common/game/probe", "retained game")
        for marker in (None, "1\n", "2\n", f"{storage.DATA_LAYOUT}\n"):
            with self.subTest(marker=marker):
                if marker is None:
                    self.layout.unlink()
                else:
                    self.layout.write_text(marker)
                before = {
                    path.relative_to(self.data): path.read_bytes()
                    for path in self.data.rglob("*")
                    if path.is_file()
                }
                paths = list(self.data.rglob("*"))
                with self.assertRaisesRegex(
                    RuntimeError,
                    r"^Game disk is from an earlier system image\. Use Erase Game Disk on Home\.$",
                ):
                    storage.prepare()
                self.assertEqual(paths, list(self.data.rglob("*")))
                self.assertEqual(
                    before,
                    {
                        path.relative_to(self.data): path.read_bytes()
                        for path in self.data.rglob("*")
                        if path.is_file()
                    },
                )
                self.bind_var.assert_not_called()
                self.bind_homes.assert_not_called()

    def test_a_smaller_partition_or_unknown_filesystem_size_cannot_trigger_resize(self) -> None:
        self.capacity -= self.block_size
        for self.bad_header in (False, True):
            with self.subTest(bad_header=self.bad_header):
                self.mountinfo.write_text("")
                self.console.truncate(0)
                self.console.seek(0)
                self.frames.reset_mock()
                self.commands.clear()
                with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
                    storage.prepare()
                self.assertTrue(
                    set(command[0] for command in self.commands)
                    <= {"blkid", "dumpe2fs", "blockdev"}
                )
                self.assertEqual(self.marks(), ["DECKARIUM disk-growth refused"])

    def test_foreign_mount_refuses_before_any_device_command(self) -> None:
        self.mountinfo.write_text(self.mounted(Path("/mnt/games")))
        with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
            storage.prepare()
        self.assertEqual(self.commands, [])
        self.assertIn("the data disk is already mounted", self.console.getvalue())
        self.assertEqual(self.marks(), ["DECKARIUM disk-growth refused"])

    def test_online_growth_refuses_a_second_mount_or_read_only_mount(self) -> None:
        for mounts in (
            self.mounted(self.data) + self.mounted(Path("/mnt/games")),
            self.mounted(self.data, "ro"),
            self.mounted(self.data, super_mode="ro"),
        ):
            with self.subTest(mounts=mounts):
                self.mountinfo.write_text(mounts)
                with self.assertRaisesRegex(RuntimeError, "exclusively"):
                    storage.grow_filesystem(self.device)
        self.assertEqual(self.commands, [])

    def test_failed_check_never_mounts_writable_or_resizes(self) -> None:
        for result in (2, 3, 4, 5):
            self.check_result = result
            self.commands.clear()
            self.frames.reset_mock()
            with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
                storage.prepare()
            self.assertEqual(
                [command[0] for command in self.commands],
                [
                    "blockdev",
                    "blkid",
                    "dumpe2fs",
                    "blockdev",
                    "mount",
                    "umount",
                    "blockdev",
                    "e2fsck",
                ],
            )
            self.assertEqual(self.marks(), ["DECKARIUM disk-growth refused"])

    def test_failed_or_ineffective_resize_logs_refusal_and_boot_continues(self) -> None:
        self.capacity *= 2
        self.resize_effective = False
        for self.resize_result in (1, 0):
            with self.subTest(returncode=self.resize_result):
                self.mountinfo.write_text("")
                self.console.truncate(0)
                self.console.seek(0)
                self.frames.reset_mock()
                storage.prepare()
                self.assertIn("Kernarium: data disk growth refused:", self.console.getvalue())
                self.assertEqual(
                    self.marks(),
                    ["DECKARIUM disk-growth refused", "DECKARIUM stage game-disk-ready"],
                )


class RealExt4Geometry(unittest.TestCase):
    @unittest.skipUnless(
        all(shutil.which(tool) for tool in ("mkfs.ext4", "dumpe2fs", "e2fsck")),
        "e2fsprogs tools are unavailable",
    )
    def test_truncated_ext4_is_refused_before_preen_and_unchanged(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            device = Path(directory) / "disk.img"
            with device.open("wb") as stream:
                stream.truncate(64 << 20)
            subprocess.run(["mkfs.ext4", "-Fq", "-b", "4096", str(device)], check=True, timeout=30)
            with device.open("r+b") as stream:
                stream.truncate(63 << 20)
            before = lockfile.sha256_file(device)
            execute = subprocess.run
            commands = []

            def run(args, **kwargs):
                commands.append(args[0])
                if args[0] == "blkid":
                    # Use the Linux guest's recognized-ext4 path even when the
                    # local blkid does not support Linux's -p probing mode.
                    return subprocess.CompletedProcess(args, 0, stdout="ext4\n")
                if args[0] == "blockdev":
                    output = str(device.stat().st_size) if args[1] == "--getsize64" else ""
                    return subprocess.CompletedProcess(args, 0, stdout=output)
                return execute(args, **kwargs)

            with (
                mock.patch.object(storage.subprocess, "run", run),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
                    storage.check_filesystem(device)
            self.assertEqual(commands, ["blockdev", "blkid", "dumpe2fs", "blockdev"])
            after = lockfile.sha256_file(device)
            self.assertEqual(after, before)
            print(f"Truncated ext4 SHA-256 before/after: {before} / {after}")


class StorageStage(unittest.TestCase):
    """The stage that mounts the data disk, with commands recorded."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.data = self.directory / "userdata"
        self.data.mkdir()
        self.commands: list[tuple[str, ...]] = []
        self.unmountable = ""

        def run(*arguments: str, timeout: int = 120) -> None:
            self.commands.append(arguments)
            if self.unmountable and any(self.unmountable in argument for argument in arguments):
                raise subprocess.CalledProcessError(32, arguments)

        self.enterContext(mock.patch.object(storage, "run", run))
        self.enterContext(mock.patch.object(storage.os, "chown", lambda *a, **k: None))
        self.enterContext(mock.patch.object(storage.os, "sync", lambda: None))

    def test_the_layout_is_the_disk_policys(self) -> None:
        policy = json.loads((ROOT / PRODUCER / "metadata/disk-policy.json").read_text())
        self.assertEqual(storage.DATA_LAYOUT, policy["data_layout"])

    def test_a_new_disk_records_the_layout(self) -> None:
        (self.data / "lost+found").mkdir()
        self.assertEqual(
            storage.settle_layout(self.data, unfinished=True).bare, storage.LEGACY_LAYOUT
        )
        self.assertEqual((self.data / ".layout").read_text(), f"{storage.LEGACY_LAYOUT}\n")
        self.assertEqual(
            json.loads((self.data / ".layout.json").read_text()),
            {
                "min_reader_layout": storage.CURRENT_BREAKING_LAYOUT,
                "schema_revision": storage.CURRENT_REVISION,
            },
        )
        self.assertTrue(storage.settle_layout(self.data).complete)

    def test_a_disk_of_a_newer_layout_is_refused_untouched(self) -> None:
        (self.data / ".layout").write_text(f"{storage.LEGACY_LAYOUT + 1}\n")
        with self.assertRaisesRegex(RuntimeError, "newer version"):
            storage.settle_layout(self.data)
        self.assertEqual((self.data / ".layout").read_text(), f"{storage.LEGACY_LAYOUT + 1}\n")

    def test_every_reported_refusal_tells_the_app_and_boots_the_power_key_target(self) -> None:
        dbus_state = self.directory / "volatile-dbus"
        dbus_state.mkdir()
        unit = OVERLAY / "etc/systemd/system" / storage.REFUSAL_TARGET
        self.assertIn("Wants=basic.target systemd-logind.service", unit.read_text())
        self.assertNotIn("graphical.target", unit.read_text())
        refusals = (
            (storage.OldDisk(storage.OLD_DISK_MESSAGE), "old-disk"),
            (storage.NewerDisk("This data disk is from a newer version."), "newer-disk"),
            (storage.Refusal(storage.REPAIR_MESSAGE), "disk-repair"),
            (RuntimeError(storage.REPAIR_MESSAGE), "disk-repair"),
            (storage.DiskUnreadable("The data disk could not be read."), "disk-unreadable"),
            (OSError("the mount failed"), "disk-repair"),
        )
        for error, reason in refusals:
            with (
                self.subTest(error=error),
                mock.patch.object(storage, "RUNTIME", self.directory),
                mock.patch.object(storage, "DBUS_STATE", dbus_state),
                mock.patch.object(storage, "prepare", side_effect=error),
                mock.patch.object(storage, "emit") as told,
                mock.patch("builtins.print") as console,
                mock.patch.object(storage.os, "execv") as execute,
            ):
                self.commands.clear()
                (dbus_state / "machine-id").unlink(missing_ok=True)

                def check_boot(*_, reason=reason):
                    self.assertEqual(
                        told.call_args_list,
                        [mock.call(f"boot-error {reason}")],
                        "the app is told before the power-key target boots",
                    )
                    self.assertEqual(
                        self.commands,
                        [
                            (
                                "mount",
                                "-t",
                                "tmpfs",
                                "-o",
                                "mode=0755,nosuid,nodev,noexec",
                                "tmpfs",
                                str(dbus_state),
                            )
                        ],
                    )
                    self.assertRegex((dbus_state / "machine-id").read_text(), r"^[0-9a-f]{32}\n$")

                execute.side_effect = check_boot
                storage.main()
                execute.assert_called_once_with(
                    storage.SYSTEMD, [storage.SYSTEMD, f"--unit={storage.REFUSAL_TARGET}"]
                )
                console.assert_called_once_with(f"Kernarium boot failed: {error}", flush=True)
                self.assertIn(
                    "StateDirectory=",
                    (
                        self.directory
                        / "systemd/system"
                        / "systemd-logind.service.d/storage-refused.conf"
                    ).read_text(),
                )

    def test_an_unreadable_layout_record_is_refused(self) -> None:
        (self.data / ".layout").write_text("two\n")
        with self.assertRaisesRegex(RuntimeError, "unreadable"):
            storage.settle_layout(self.data)

    def test_only_the_user_subtrees_of_var_are_bound(self) -> None:
        var = self.directory / "var"
        for name in storage.USER_VAR:
            (var / name).mkdir(parents=True)
        (var / "lib/pacman/local").mkdir(parents=True)
        (var / "lib/pacman/local/ALPM_DB_VERSION").write_text("9\n")
        (var / "cache").rmdir()
        (var / "cache").symlink_to(var / "log")
        with mock.patch.object(storage.subprocess, "run") as copy:
            bound = storage.bind_user_var(self.data, var)
        self.assertNotIn("cache", bound, "a link in the image is not bound")
        self.assertEqual(set(bound), set(storage.USER_VAR) - {"cache"})
        self.assertEqual(
            len(copy.call_args_list), len(bound), "each new subtree is seeded from the image"
        )
        self.assertEqual(len(self.commands), len(bound))
        self.assertTrue(all(command[:2] == ("mount", "--bind") for command in self.commands))
        self.assertFalse(any("pacman" in " ".join(command) for command in self.commands))

    def test_a_subtree_already_on_the_disk_is_not_seeded_again(self) -> None:
        var = self.directory / "var"
        (var / "log").mkdir(parents=True)
        (self.data / "var/log").mkdir(parents=True)
        with mock.patch.object(storage.subprocess, "run") as copy:
            self.assertEqual(storage.bind_user_var(self.data, var), ["log"])
        copy.assert_not_called()

    # ---- the user-owned /var subtrees: seeded whole or not from the disk at all

    def var_stage(self) -> None:
        """A stand-in /var of the eight user subtrees, a `cp -a` that really copies, and a scratch for memory."""
        self.stage()
        self.var = self.directory / "var"
        self.scratch = self.directory / "run-var"
        for number, name in enumerate(storage.USER_VAR):
            write(self.var / name / "file", f"image {name}")
            write(self.var / name / "sub/deeper", f"deeper {number}")
        (self.var / "tmp").chmod(0o1777)
        (self.var / "lib/private").chmod(0o700)
        self.unmountable = ""
        self.events: list = []
        self.cp_calls: list[list[str]] = []
        self.cp_fails: set[str] = set()
        self.binds: dict[str, tuple[str, list[str]]] = {}
        self.chowned: list[tuple[str, int, int]] = []

        def cp(arguments, **options):
            self.cp_calls.append(list(arguments))
            source, destination = Path(arguments[2]), Path(arguments[3])
            self.events.append(("cp", destination.name))
            if not str(arguments[2]).endswith("/."):  # one entry, to the absent destination
                final = destination.name.removeprefix(".").removesuffix(".kernarium-seed")
                if destination.name in self.cp_fails or final in self.cp_fails:
                    # Like cp, which makes the destination before it copies: what a failed copy leaves is partial.
                    destination.mkdir() if source.is_dir() and not source.is_symlink() else destination.write_bytes(
                        b""
                    )
                    raise subprocess.CalledProcessError(1, arguments)
                if source.is_dir() and not source.is_symlink():
                    shutil.copytree(source, destination, symlinks=True)
                else:
                    shutil.copy2(source, destination, follow_symlinks=False)
                return
            if destination.name in self.cp_fails:
                shutil.copy2(source / "file", destination / "file")  # half of the tree
                raise subprocess.CalledProcessError(1, arguments)
            # The contents only: the destination directory keeps what was made, so the stage sets its own.
            for child in source.iterdir():
                if child.is_dir() and not child.is_symlink():
                    shutil.copytree(child, destination / child.name, symlinks=True)
                else:
                    shutil.copy2(child, destination / child.name, follow_symlinks=False)

        def run(*arguments: str, timeout: int = 120) -> None:
            self.commands.append(arguments)
            if self.unmountable and any(self.unmountable in argument for argument in arguments):
                raise subprocess.CalledProcessError(32, arguments)
            if arguments[:2] == ("mount", "--bind"):
                self.binds[arguments[3]] = (arguments[2], self.tree(Path(arguments[2])))

        renamed = os.rename

        def rename(source, destination, *arguments, **options):
            self.events.append(("rename", Path(source).name))
            return renamed(source, destination, *arguments, **options)

        self.enterContext(mock.patch.object(storage.os, "sync", lambda: self.events.append("sync")))
        self.enterContext(mock.patch.object(storage.os, "rename", rename))
        self.enterContext(mock.patch.object(storage.subprocess, "run", cp))
        self.enterContext(mock.patch.object(storage, "run", run))
        self.enterContext(
            mock.patch.object(
                storage.os,
                "chown",
                lambda path, uid, gid, **_: self.chowned.append((str(path), uid, gid)),
            )
        )

    @staticmethod
    def tree(path: Path) -> list[str]:
        return sorted(entry.relative_to(path).as_posix() for entry in path.rglob("*"))

    def seed_var(self) -> list[str]:
        return storage.bind_user_var(self.data, self.var, self.scratch)

    @contextlib.contextmanager
    def disk_full(self, step: str, names=storage.USER_VAR):
        """A disk that cannot take the subtrees `names` at `step`: making the staging directory, copying, or the rename."""
        made, renamed = os.mkdir, os.rename
        staged = {
            name: self.data
            / "var"
            / (Path(name).parent / ("." + Path(name).name + ".kernarium-seed"))
            for name in names
        }
        full = OSError(errno.ENOSPC, "No space left on device")

        def mkdir(path, *arguments, **options):
            if step == "mkdir" and Path(path) in staged.values():
                raise full
            return made(path, *arguments, **options)

        def rename(source, destination, *arguments, **options):
            if step == "rename" and Path(source) in staged.values():
                raise full
            return renamed(source, destination, *arguments, **options)

        added = {path.name for path in staged.values()} if step == "cp" else set()
        self.cp_fails |= added
        with (
            mock.patch.object(storage.os, "mkdir", mkdir),
            mock.patch.object(storage.os, "rename", rename),
        ):
            yield
        self.cp_fails -= added

    def test_a_user_subtree_is_seeded_staged_and_renamed_into_place(self) -> None:
        self.var_stage()
        bound = self.seed_var()
        self.assertEqual(bound, list(storage.USER_VAR))
        for name in storage.USER_VAR:
            persistent = self.data / "var" / name
            staged = persistent.with_name("." + persistent.name + ".kernarium-seed")
            self.assertIn(
                ["cp", "-a", f"{self.var / name}/.", str(staged)],
                self.cp_calls,
                "copied beside it, not into it",
            )
            self.assertEqual(
                self.binds[str(self.var / name)],
                (str(persistent), self.tree(self.var / name)),
                "the tree is whole when it is bound",
            )
            self.assertEqual(
                persistent.stat().st_mode & 0o7777, (self.var / name).stat().st_mode & 0o7777, name
            )
            self.assertIn(
                (str(staged), *storage_owner(self.var / name)), self.chowned, "owner kept"
            )
            between = self.events[
                self.events.index(("cp", staged.name)) : self.events.index(("rename", staged.name))
            ]
            self.assertIn(
                "sync", between, "the copy is on the disk before the rename that publishes it"
            )
        for directory in ("var", "var/lib"):
            self.assertEqual(
                [
                    path.name
                    for path in (self.data / directory).iterdir()
                    if path.name.startswith(".") and not path.name.endswith(".kernarium-complete")
                ],
                [],
            )
        for name in storage.USER_VAR:
            record = (self.data / "var" / name).with_name(
                "." + Path(name).name + ".kernarium-complete"
            )
            self.assertTrue(
                record.is_file(),
                f"{name} is recorded whole beside it, where the session never sees it",
            )
            self.assertEqual(
                sorted(path.name for path in (self.data / "var" / name).iterdir()), ["file", "sub"]
            )

    def test_a_subtree_the_disk_cannot_supply_is_memory_and_never_half_bound(self) -> None:
        self.var_stage()
        positions = {"first": 0, "middle": 4, "last": len(storage.USER_VAR) - 1}
        for step in ("mkdir", "cp", "rename"):
            for position, index in positions.items():
                with self.subTest(step=step, position=position):
                    shutil.rmtree(self.data / "var", ignore_errors=True)
                    shutil.rmtree(self.scratch, ignore_errors=True)
                    self.var_stage_reset()
                    failing = storage.USER_VAR[index:]
                    with self.disk_full(step, failing):
                        bound = self.seed_var()  # no exception reaches the recovery shell
                    self.assertEqual(
                        bound,
                        list(storage.USER_VAR[:index]),
                        "the earlier subtrees came from the disk",
                    )
                    for name in storage.USER_VAR:
                        image = str(self.var / name)
                        if name in storage.DISK_ONLY_VAR and name in failing:
                            # The Flatpak store is never memory: it stays the image's read-only copy.
                            self.assertNotIn(image, self.binds, f"{name} is not bound at all")
                            self.assertFalse(os.path.lexists(self.data / "var" / name))
                            self.assertFalse(os.path.lexists(self.scratch / name.replace("/", "-")))
                            self.assertFalse(
                                [
                                    c
                                    for c in self.commands
                                    if c[:2] == ("mount", "-t") and name in " ".join(c)
                                ]
                            )
                            self.assertIn(f"/var/{name} was not seeded", self.logged())
                            continue
                        source, tree = self.binds[image]
                        self.assertEqual(tree, self.tree(self.var / name), f"{name} is bound whole")
                        if name in failing:
                            self.assertEqual(Path(source).parent, self.scratch, f"{name} is memory")
                            self.assertFalse(
                                os.path.lexists(self.data / "var" / name),
                                "nothing half made on the disk",
                            )
                            self.assertIn(
                                ["cp", "-a", f"{self.var / name}/.", source], self.cp_calls
                            )
                            self.assertIn(
                                (
                                    "mount",
                                    "-t",
                                    "tmpfs",
                                    "-o",
                                    f"size={storage.VAR_TMPFS_SIZE}",
                                    "tmpfs",
                                    source,
                                ),
                                self.commands,
                            )
                            self.assertIn(f"/var/{name} was not seeded", self.logged())
                            self.assertEqual(
                                Path(source).stat().st_mode & 0o7777,
                                (self.var / name).stat().st_mode & 0o7777,
                            )
                            self.assertIn(
                                (source, *storage_owner(self.var / name)),
                                self.chowned,
                                "owner and mode kept",
                            )
                        else:
                            self.assertEqual(
                                source, str(self.data / "var" / name), f"{name} is the disk's"
                            )
                    leftovers = [path for path in (self.data / "var").rglob(".*kernarium-seed")]
                    self.assertEqual(leftovers, [], "no staging entry is left behind")

    def test_the_flatpak_store_is_never_given_memory_when_the_disk_has_no_room(self) -> None:
        # An earlier disk of the complete layout that has no store subtree and no room for one: every other
        # subtree is the disk's, and the store stays the image's read-only copy rather than a 32 MiB tmpfs.
        self.var_stage()
        with self.disk_full("mkdir", storage.DISK_ONLY_VAR):
            bound = self.seed_var()
        self.assertEqual(bound, [n for n in storage.USER_VAR if n not in storage.DISK_ONLY_VAR])
        store = str(self.var / "lib/flatpak")
        self.assertNotIn(store, self.binds)
        self.assertEqual(
            [c for c in self.commands if c[:3] == ("mount", "-t", "tmpfs")],
            [],
            "no tmpfs for anything: only the store lacked room",
        )
        self.assertIn("stays the image's read-only copy", self.logged())

    def test_the_store_is_bound_when_the_person_made_room_and_not_before(self) -> None:
        self.var_stage()
        with self.disk_full("mkdir", storage.DISK_ONLY_VAR):
            self.seed_var()
        self.var_stage_reset()
        store = self.var / "lib/flatpak"
        with (
            mock.patch.object(storage.os.path, "ismount", lambda path: False),
            self.disk_full("mkdir", storage.DISK_ONLY_VAR),
        ):
            self.assertEqual(storage.bind_flatpak_store(self.data, self.var), 1)
        self.assertNotIn(str(store), self.binds, "no room: nothing bound, nothing made")
        self.assertFalse(os.path.lexists(self.data / "var/lib/flatpak"))
        self.assertFalse([c for c in self.commands if c[:3] == ("mount", "-t", "tmpfs")])
        self.assertFalse([c for c in self.commands if c[:1] == ("systemctl",)])
        with mock.patch.object(storage.os.path, "ismount", lambda path: False):
            self.assertEqual(storage.bind_flatpak_store(self.data, self.var), 0)
        source, tree = self.binds[str(store)]
        self.assertEqual(source, str(self.data / "var/lib/flatpak"))
        self.assertEqual(tree, self.tree(store), "bound whole")
        self.assertIn(("systemctl", "stop", "flatpak-system-helper.service"), self.commands)

    def test_a_store_that_is_bound_is_left_alone(self) -> None:
        self.var_stage()
        with mock.patch.object(storage.os.path, "ismount", lambda path: True):
            self.assertEqual(storage.bind_flatpak_store(self.data, self.var), 0)
        self.assertEqual(self.commands, [])
        self.assertEqual(self.cp_calls, [])

    def test_the_store_is_not_bound_from_a_disk_that_is_not_ours(self) -> None:
        self.var_stage()
        (self.data / "var").mkdir()
        (self.data / "var/lib").symlink_to(self.directory)
        with mock.patch.object(storage.os.path, "ismount", lambda path: False):
            self.assertEqual(storage.bind_flatpak_store(self.data, self.var), 1)
        self.assertEqual(self.binds, {})
        self.assertIn("was not bound from the data disk", self.logged())

    def test_the_bind_of_the_store_is_the_command_of_the_module(self) -> None:
        text = (ROOT / PRODUCER / "overlay" / STORAGE).read_text()
        self.assertIn("--bind-flatpak", text)
        self.assertEqual(storage.DISK_ONLY_VAR, ("lib/flatpak",))
        self.assertIn(storage.DISK_ONLY_VAR[0], storage.USER_VAR)

    def var_stage_reset(self) -> None:
        self.commands.clear()
        self.cp_calls.clear()
        self.binds.clear()
        self.chowned.clear()
        self.log.reset_mock()

    def test_a_staging_leftover_is_removed_and_a_start_with_room_binds_a_whole_tree(self) -> None:
        self.var_stage()
        # The app was ended while `cp -a` ran: a half copy sits under the staging name.
        leftover = self.data / "var/.log.kernarium-seed"
        write(leftover / "file", "image log")
        write(leftover / "partial", "x" * 10)
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        source, tree = self.binds[str(self.var / "log")]
        self.assertEqual((source, tree), (str(self.data / "var/log"), self.tree(self.var / "log")))
        self.assertFalse(os.path.lexists(leftover))
        self.assertFalse(
            (self.data / "var/log/partial").exists(), "nothing of the half copy is in the tree"
        )

    def test_a_half_copy_of_a_failed_start_is_never_bound_by_the_next(self) -> None:
        self.var_stage()
        with self.disk_full("cp", ("log", "lib/dbus")):
            self.seed_var()
        self.assertFalse((self.data / "var/log").exists())
        self.assertFalse((self.data / "var/lib/dbus").exists())
        self.var_stage_reset()
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        for name in storage.USER_VAR:
            self.assertEqual(
                self.binds[str(self.var / name)],
                (str(self.data / "var" / name), self.tree(self.var / name)),
            )

    def test_a_staging_entry_that_is_not_a_directory_is_a_disk_that_is_not_ours(self) -> None:
        for name, make in {
            "a link": lambda path: path.symlink_to(self.directory / "outside"),
            "a dangling link": lambda path: path.symlink_to(self.directory / "absent"),
            "a file": lambda path: path.write_text("x"),
        }.items():
            with self.subTest(name):
                self.var_stage()
                shutil.rmtree(self.data / "var", ignore_errors=True)
                (self.directory / "outside").mkdir(exist_ok=True)
                write(self.directory / "outside/keep", "k")
                (self.data / "var/lib").mkdir(parents=True)
                make(self.data / "var/lib/.dbus.kernarium-seed")
                with self.assertRaisesRegex(RuntimeError, "not a directory"):
                    self.seed_var()
                self.assertEqual(
                    sorted(path.name for path in (self.directory / "outside").iterdir()), ["keep"]
                )
                self.assertFalse(
                    (self.data / "var/lib/dbus").exists(), "nothing is bound through it"
                )
                self.assertEqual([c for c in self.commands if "dbus" in " ".join(c)], [])

    def test_the_fallbacks_own_failure_goes_on_with_the_images_subtree(self) -> None:
        def memory_bind_fails(*arguments: str, timeout: int = 120) -> None:
            self.commands.append(arguments)
            if arguments[:2] == ("mount", "--bind") and Path(arguments[2]).parent == self.scratch:
                raise subprocess.CalledProcessError(32, arguments)

        for name, prepare in {
            "the tmpfs cannot be mounted": lambda: setattr(self, "unmountable", "tmpfs"),
            "the copy into it fails": lambda: self.cp_fails.update(
                {n.replace("/", "-") for n in storage.USER_VAR}
            ),
            "the bind of it fails": lambda: self.enterContext(
                mock.patch.object(storage, "run", memory_bind_fails)
            ),
        }.items():
            with self.subTest(name):
                self.var_stage()
                prepare()
                with self.disk_full("mkdir"):
                    self.assertEqual(self.seed_var(), [])  # no exception reaches the recovery shell
                self.assertEqual(
                    [
                        c
                        for c in self.commands
                        if c[:2] == ("mount", "--bind") and Path(c[2]).parent == self.data / "var"
                    ],
                    [],
                    "nothing of the disk is bound",
                )
                self.assertEqual(
                    self.logged().count("stays the image's read-only copy"), len(storage.USER_VAR)
                )
                self.assertFalse(os.path.lexists(self.data / "var/log"))
                if name != "the tmpfs cannot be mounted":
                    self.assertIn(
                        ("umount", str(self.scratch / "log")),
                        self.commands,
                        "what was mounted is unmounted",
                    )

    def test_room_first_then_a_full_disk_recopies_nothing_and_binds_what_is_there(self) -> None:
        self.var_stage()
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        copies = len(self.cp_calls)
        self.var_stage_reset()
        made = mock.Mock(side_effect=OSError(errno.ENOSPC, "No space left on device"))
        with (
            mock.patch.object(storage.os, "mkdir", made),
            mock.patch.object(storage.os, "rename", made),
        ):
            self.cp_fails = {path.name for path in (self.data / "var").rglob("*")} | {
                ".log.kernarium-seed"
            }
            self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        made.assert_not_called()
        self.assertEqual(self.cp_calls, [], f"nothing is copied again ({copies} copies before)")
        self.assertEqual(
            {source for source, _ in self.binds.values()},
            {str(self.data / "var" / name) for name in storage.USER_VAR},
        )

    # ---- only "not found" means absent: a lookup that fails is retried, then stops the boot

    @contextlib.contextmanager
    def unreadable(self, *paths: Path, times: int | None = None, after: int = 0):
        """The disk answers EIO to a lookup of each of `paths`: `times` times, or for good, from the lookup after
        the first `after` ones that were answered."""
        looked = os.lstat
        self.looked_up: dict[str, int] = {}
        self.slept: list[float] = []
        denied = {str(path) for path in paths}
        answered: dict[str, int] = {}

        def lstat(path, *arguments, **options):
            key = str(path)
            if key in denied:
                if answered.get(key, 0) < after:
                    answered[key] = answered.get(key, 0) + 1
                elif times is None or self.looked_up.get(key, 0) < times:
                    self.looked_up[key] = self.looked_up.get(key, 0) + 1
                    raise OSError(errno.EIO, "Input/output error")
            return looked(path, *arguments, **options)

        with (
            mock.patch.object(storage.os, "lstat", lstat),
            mock.patch.object(storage.time, "sleep", self.slept.append),
        ):
            yield

    def test_a_lookup_that_fails_is_never_taken_for_a_missing_home(self) -> None:
        # The sequence of the review: a healthy disk with the user's library, then one that answers EIO.
        self.persistent_stage()
        self.bind()
        library = self.data / "home/deck/.local/share/Steam/steamapps/common/game"
        write(library, "a game of the user")
        before = self.tree(self.data)
        for name, path, bound_before in (
            ("the home's parent", self.data / "home", []),
            ("the home", self.data / "home/deck", []),
            ("the root home", self.data / "root", ["home"]),
        ):
            with self.subTest(name), self.unreadable(path):
                self.binds.clear()
                with self.assertRaisesRegex(
                    storage.DiskUnreadable, "could not be read.*Nothing on it was changed"
                ):
                    self.bind()
                self.assertEqual(
                    [bound for bound, _ in self.binds],
                    bound_before,
                    "the image's empty home is never bound over the library",
                )
                self.assertEqual(
                    self.looked_up[str(path)],
                    storage.LOOKUP_ATTEMPTS,
                    "retried a few times, then stopped",
                )
                self.assertEqual(self.slept, [storage.LOOKUP_PAUSE] * (storage.LOOKUP_ATTEMPTS - 1))
                self.assertEqual(self.tree(self.data), before, "the disk was not changed")
                self.assertEqual(library.read_text(), "a game of the user")

    def test_a_lookup_that_fails_after_an_earlier_one_answered_is_no_answer_either(self) -> None:
        # Each decision looks again: the first answer of the home does not carry over to the next.
        self.persistent_stage()
        self.bind()
        before = self.tree(self.data)
        self.binds.clear()
        with (
            self.unreadable(self.data / "home/deck", after=1),
            self.assertRaisesRegex(storage.DiskUnreadable, "could not be read"),
        ):
            self.bind()
        self.assertEqual(self.binds, [], "the image's empty home is not bound over it")
        self.assertEqual(self.tree(self.data), before)

    def test_a_text_read_that_fails_is_retried_and_then_stops_the_boot(self) -> None:
        record = self.directory / "record"
        write(record, "3\n")
        self.slept = []
        reads = []

        def flaky(failures: int):
            def read_text(self_path, *arguments, **options):
                reads.append(1)
                if len(reads) <= failures:
                    raise OSError(errno.EIO, "Input/output error")
                return "3\n"

            return read_text

        with mock.patch.object(storage.time, "sleep", self.slept.append):
            for failures in range(storage.LOOKUP_ATTEMPTS):
                reads.clear()
                self.slept.clear()
                with mock.patch.object(Path, "read_text", flaky(failures)):
                    self.assertEqual(storage.read_record(record), "3\n")
                self.assertEqual(
                    (len(reads), self.slept), (failures + 1, [storage.LOOKUP_PAUSE] * failures)
                )
            reads.clear()
            self.slept.clear()
            with (
                mock.patch.object(Path, "read_text", flaky(storage.LOOKUP_ATTEMPTS)),
                self.assertRaisesRegex(
                    storage.DiskUnreadable, "could not be read.*Nothing on it was changed"
                ),
            ):
                storage.read_record(record)
            self.assertEqual(
                (len(reads), self.slept),
                (storage.LOOKUP_ATTEMPTS, [storage.LOOKUP_PAUSE] * (storage.LOOKUP_ATTEMPTS - 1)),
            )

    def test_a_lookup_that_fails_a_few_times_and_then_answers_is_retried(self) -> None:
        self.persistent_stage()
        self.bind()
        for failures in range(storage.LOOKUP_ATTEMPTS):
            with (
                self.subTest(failures=failures),
                self.unreadable(self.data / "home/deck", self.data / "root", times=failures),
            ):
                self.binds.clear()
                self.bind()
                self.assertEqual([bound for bound, _ in self.binds], ["home", "root"])
                self.assertEqual(len(self.slept), 2 * failures)
        with (
            self.unreadable(self.data / "home/deck", times=storage.LOOKUP_ATTEMPTS),
            self.assertRaises(storage.DiskUnreadable),
        ):
            self.bind()

    def test_an_absent_directory_is_still_made_when_the_lookup_says_not_found(self) -> None:
        self.persistent_stage()
        with self.unreadable():  # nothing is denied: only the sleeps are recorded
            self.bind()
        self.assertTrue((self.data / "home/deck").is_dir() and (self.data / "root").is_dir())
        self.assertEqual([bound for bound, _ in self.binds], ["home", "root"])
        self.assertEqual(self.slept, [], "a not-found answer is final and is not retried")

    def test_the_retry_is_a_few_short_attempts(self) -> None:
        self.assertGreaterEqual(storage.LOOKUP_ATTEMPTS, 2)
        self.assertLessEqual(
            storage.LOOKUP_ATTEMPTS * storage.LOOKUP_PAUSE, 5, "the boot is not held for long"
        )

    def test_a_machine_id_that_cannot_be_looked_up_or_read_is_never_written_over(self) -> None:
        self.persistent_stage()
        write(self.machine_id, "x" * 32 + "\n")
        with (
            self.unreadable(self.machine_id),
            self.assertRaisesRegex(storage.DiskUnreadable, "could not be read"),
        ):
            self.bind()
        self.assertEqual(self.machine_id.read_text(), "x" * 32 + "\n")
        denied = OSError(errno.EIO, "Input/output error")
        with (
            mock.patch.object(Path, "read_text", side_effect=denied),
            self.assertRaises(storage.DiskUnreadable),
        ):
            self.bind()
        self.assertEqual(self.machine_id.read_text(), "x" * 32 + "\n")

    def test_a_layout_record_that_cannot_be_looked_up_or_read_never_becomes_an_older_layout(
        self,
    ) -> None:
        self.stage()
        marker = self.data / ".layout"
        (self.data / ".layout.json").write_text(storage.layout_text(1, 0))
        for text, expected in (
            (f"{storage.LEGACY_LAYOUT + 1}\n", "newer version"),
            (f"{storage.LEGACY_LAYOUT}\n", None),
        ):
            with self.subTest(text=text.strip()):
                marker.write_text(text)
                (self.data / "home").mkdir(
                    exist_ok=True
                )  # what an inferred version 1 would have rested on
                with (
                    self.unreadable(marker),
                    self.assertRaisesRegex(storage.DiskUnreadable, "could not be read"),
                ):
                    storage.settle_layout(self.data)
                self.assertEqual(marker.read_text(), text, "nothing is written after a failed read")
                with self.unreadable(
                    marker, times=1
                ):  # a transient error: the record is then read as it is
                    if expected:
                        with self.assertRaisesRegex(RuntimeError, expected):
                            storage.settle_layout(self.data)
                    else:
                        self.assertTrue(storage.settle_layout(self.data).complete)
                self.assertEqual(marker.read_text(), text)

    def test_a_layout_record_that_cannot_be_read_and_a_home_that_cannot_be_found_stop_the_boot(
        self,
    ) -> None:
        self.stage()
        marker = self.data / ".layout"
        marker.write_text(f"{storage.LEGACY_LAYOUT + 1}\n")
        denied = OSError(errno.EIO, "Input/output error")
        with (
            mock.patch.object(Path, "read_text", side_effect=denied),
            self.assertRaises(storage.DiskUnreadable),
        ):
            storage.settle_layout(self.data)
        self.assertEqual(marker.read_text(), f"{storage.LEGACY_LAYOUT + 1}\n")
        marker.unlink()
        with self.unreadable(self.data / "home"), self.assertRaises(storage.DiskUnreadable):
            storage.settle_layout(self.data)
        self.assertFalse(
            marker.exists(), "no record is written for a layout that was not found out"
        )
        with self.assertRaisesRegex(RuntimeError, "needs filesystem repair"):
            storage.settle_layout(self.data)

    def test_a_var_subtree_a_staging_entry_or_a_record_that_cannot_be_looked_up_stops_the_boot(
        self,
    ) -> None:
        self.var_stage()
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        before = self.tree(self.data)
        for name, path in (
            ("a subtree", self.data / "var/lib/dbus"),
            ("its parent", self.data / "var/lib"),
            ("its completeness record", self.data / "var/lib/.dbus.kernarium-complete"),
        ):
            with self.subTest(name), self.unreadable(path):
                self.binds.clear()
                self.cp_calls.clear()
                with self.assertRaisesRegex(storage.DiskUnreadable, "could not be read"):
                    self.seed_var()
                self.assertEqual(self.cp_calls, [], "nothing is copied over what could not be read")
                self.assertEqual(self.tree(self.data), before)
        for after in (
            1,
            2,
        ):  # the ancestors were read, then the subtree itself fails: it is not "absent, seed it"
            with (
                self.subTest(after=after),
                self.unreadable(self.data / "var/lib/dbus", after=after),
                self.assertRaises(storage.DiskUnreadable),
            ):
                self.seed_var()
            self.assertEqual(self.cp_calls, [])
            self.assertEqual(self.tree(self.data), before)
        shutil.rmtree(self.data / "var/lib/dbus")
        (self.data / "var/lib/.dbus.kernarium-complete").unlink()
        with (
            self.unreadable(self.data / "var/lib/.dbus.kernarium-seed"),
            self.assertRaises(storage.DiskUnreadable),
        ):
            self.seed_var()
        self.assertFalse(
            (self.data / "var/lib/dbus").exists(),
            "an unreadable staging entry is not taken for an absent one",
        )

    # ---- a subtree that is there is made whole, never trusted half

    def recorded_var(self) -> None:
        """A start of this image has seeded every subtree and recorded it whole."""
        self.var_stage()
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.var_stage_reset()

    def test_a_subtree_an_earlier_image_left_half_copied_is_topped_up_without_overwriting_anything(
        self,
    ) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        # What an earlier image's interrupted `cp -a` left, and what the user did to the rest.
        record = self.data / "var/.log.kernarium-complete"
        record.unlink()
        (persistent / "sub/deeper").unlink()
        (persistent / "file").write_text("the user's own log")
        write(persistent / "mine", "the user's file")
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertEqual(
            (persistent / "sub/deeper").read_text(),
            "deeper 0",
            "the missing entry is copied from the image",
        )
        self.assertEqual(
            (persistent / "file").read_text(),
            "the user's own log",
            "nothing that exists is overwritten",
        )
        self.assertEqual((persistent / "mine").read_text(), "the user's file", "nothing is removed")
        self.assertTrue(record.is_file(), "and the subtree is recorded whole")
        self.assertEqual(
            self.binds[str(self.var / "log")],
            (str(persistent), self.tree(persistent)),
            "the bound tree is the topped-up one",
        )
        self.assertEqual(self.tree(persistent), ["file", "mine", "sub", "sub/deeper"])
        self.assertEqual(
            len([c for c in self.cp_calls if "log" in c[3]]),
            1,
            "one entry copied, not the whole tree",
        )

    def test_a_missing_directory_is_copied_whole_and_a_user_entry_of_another_kind_is_left_alone(
        self,
    ) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        (self.data / "var/.log.kernarium-complete").unlink()
        shutil.rmtree(persistent / "sub")
        (persistent / "file").unlink()
        (persistent / "file").mkdir()  # the image has a file here, the user has a directory
        write(persistent / "file/note", "the user's note")
        self.seed_var()
        self.assertEqual((persistent / "sub/deeper").read_text(), "deeper 0")
        self.assertTrue((persistent / "file").is_dir(), "an entry of another kind is the user's")
        self.assertEqual((persistent / "file/note").read_text(), "the user's note")

    def test_a_user_file_or_link_where_the_image_has_a_directory_is_never_entered(self) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        (self.data / "var/.log.kernarium-complete").unlink()
        outside = self.directory / "elsewhere"
        outside.mkdir()
        for kind in ("file", "link"):
            with self.subTest(kind):
                shutil.rmtree(persistent / "sub", ignore_errors=True)
                (persistent / "sub").unlink(missing_ok=True)
                if kind == "file":
                    write(persistent / "sub", "the user's file")
                else:
                    (persistent / "sub").symlink_to(outside)
                self.var_stage_reset()
                self.seed_var()
                self.assertEqual(
                    list(outside.iterdir()), [], "nothing is copied through the user's link"
                )
                self.assertEqual((persistent / "sub").is_symlink(), kind == "link")
                self.assertEqual(
                    self.logged().count("was not completed"), 0, "a kind conflict is no failure"
                )
                self.assertTrue((self.data / "var/.log.kernarium-complete").is_file())
                (self.data / "var/.log.kernarium-complete").unlink()

    def test_a_subtree_that_is_recorded_whole_is_not_topped_up_again(self) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        (persistent / "sub/deeper").unlink()  # what the user or the system removed since
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertFalse(
            (persistent / "sub/deeper").exists(), "what was removed is not brought back"
        )
        self.assertEqual(self.cp_calls, [])

    def test_a_top_up_that_fails_leaves_the_subtree_as_it_is_and_bound(self) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        record = self.data / "var/.log.kernarium-complete"
        record.unlink()
        (persistent / "sub/deeper").unlink()
        write(persistent / "mine", "the user's file")
        self.cp_fails.add("deeper")
        self.assertEqual(
            self.seed_var(), list(storage.USER_VAR)
        )  # no exception reaches the recovery shell
        self.assertEqual(self.binds[str(self.var / "log")][0], str(persistent))
        self.assertFalse(
            record.exists(), "a subtree that was not completed is not recorded as whole"
        )
        self.assertEqual((persistent / "mine").read_text(), "the user's file")
        self.assertEqual(
            self.logged().count("was not completed from the image and is bound as it is"), 1
        )
        self.assertEqual(
            self.tree(persistent),
            ["file", "mine", "sub"],
            "the failed copy left no partial entry, under its own name or its staging name",
        )
        self.cp_fails.clear()
        self.var_stage_reset()
        self.seed_var()
        self.assertEqual(
            (persistent / "sub/deeper").read_text(), "deeper 0", "the next start finishes it"
        )
        self.assertTrue(record.is_file())

    def test_a_top_up_copy_is_staged_synced_and_renamed_and_an_interrupted_one_is_replaced(
        self,
    ) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        (self.data / "var/.log.kernarium-complete").unlink()
        (persistent / "sub/deeper").unlink()
        stale = persistent / "sub/.deeper.kernarium-seed"  # what a copy cut by a power loss left
        write(stale / "junk", "half")
        self.var_stage_reset()
        self.seed_var()
        self.assertEqual((persistent / "sub/deeper").read_text(), "deeper 0")
        self.assertFalse(stale.exists(), "the stage's own staging entry is replaced")
        copied = self.events.index(("cp", ".deeper.kernarium-seed"))
        self.assertEqual(
            self.events[copied : copied + 3],
            [("cp", ".deeper.kernarium-seed"), "sync", ("rename", ".deeper.kernarium-seed")],
            "staged, then synced, then renamed",
        )
        # A staging entry that is a link or a file is removed without being followed.
        (self.data / "var/.log.kernarium-complete").unlink()
        (persistent / "sub/deeper").unlink()
        outside = self.directory / "elsewhere"
        write(outside / "kept", "outside")
        (persistent / "sub/.deeper.kernarium-seed").symlink_to(outside)
        self.var_stage_reset()
        self.seed_var()
        self.assertEqual((persistent / "sub/deeper").read_text(), "deeper 0")
        self.assertEqual(
            (outside / "kept").read_text(), "outside", "the link was removed, not followed"
        )

    def test_a_top_up_whose_rename_fails_leaves_no_staging_entry_and_logs(self) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        (self.data / "var/.log.kernarium-complete").unlink()
        (persistent / "sub/deeper").unlink()
        renamed = storage.os.rename

        def rename(source, destination, *arguments, **options):
            if str(source).endswith(".deeper.kernarium-seed"):
                raise OSError(errno.ENOSPC, "No space left on device")
            return renamed(source, destination, *arguments, **options)

        with mock.patch.object(storage.os, "rename", rename):
            self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertEqual(self.tree(persistent), ["file", "sub"])
        self.assertEqual(
            self.logged().count("was not completed from the image and is bound as it is"), 1
        )

    def test_a_top_up_that_cannot_look_an_entry_up_leaves_the_subtree_as_it_is_and_bound(
        self,
    ) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        record = self.data / "var/.log.kernarium-complete"
        record.unlink()
        (persistent / "sub/deeper").unlink()
        with self.unreadable(persistent / "file"):
            self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertEqual(self.binds[str(self.var / "log")][0], str(persistent))
        self.assertFalse(record.exists())
        self.assertFalse(
            (persistent / "sub/deeper").exists(),
            "nothing is copied past an entry that could not be read",
        )
        self.assertEqual(
            self.logged().count("was not completed from the image and is bound as it is"), 1
        )

    def test_a_top_up_staging_entry_that_cannot_be_looked_up_copies_nothing(self) -> None:
        self.recorded_var()
        persistent = self.data / "var/log"
        (self.data / "var/.log.kernarium-complete").unlink()
        (persistent / "sub/deeper").unlink()
        self.var_stage_reset()
        with self.unreadable(persistent / "sub/.deeper.kernarium-seed"):
            self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertEqual(
            self.cp_calls, [], "an unreadable staging entry is not taken for an absent one"
        )
        self.assertEqual(
            self.logged().count("was not completed from the image and is bound as it is"), 1
        )

    def test_a_record_that_cannot_be_written_is_logged_and_written_at_the_next_start(self) -> None:
        self.recorded_var()
        record = self.data / "var/.cache.kernarium-complete"
        record.unlink()
        opened = os.open
        full = OSError(errno.ENOSPC, "No space left on device")

        def deny(path, flags, *arguments, **options):
            if str(path).endswith(".kernarium-complete.new"):
                raise full
            return opened(path, flags, *arguments, **options)

        with mock.patch.object(storage.os, "open", deny):
            self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertFalse(record.exists())
        self.assertIn("was not completed from the image and is bound as it is", self.logged())
        self.var_stage_reset()
        self.assertEqual(self.seed_var(), list(storage.USER_VAR))
        self.assertTrue(record.is_file())
        self.assertEqual(self.cp_calls, [], "nothing was missing, so nothing is copied")

    def test_a_subtree_seeded_whole_whose_record_cannot_be_written_stays_on_the_disk(self) -> None:
        self.var_stage()
        opened = os.open
        full = OSError(errno.ENOSPC, "No space left on device")

        def deny(path, flags, *arguments, **options):
            if str(path).endswith(".kernarium-complete.new"):
                raise full
            return opened(path, flags, *arguments, **options)

        with mock.patch.object(storage.os, "open", deny):
            self.assertEqual(
                self.seed_var(), list(storage.USER_VAR), "whole on the disk, so bound from the disk"
            )
        self.assertIn("is whole but its completeness record was not written", self.logged())
        self.assertEqual(
            sorted(path.name for path in (self.data / "var").glob(".*kernarium-complete")), []
        )

    def test_a_completeness_record_that_is_not_a_regular_file_is_a_disk_that_is_not_ours(
        self,
    ) -> None:
        self.recorded_var()
        record = self.data / "var/lib/.dbus.kernarium-complete"
        record.unlink()
        record.symlink_to(self.directory)
        with self.assertRaisesRegex(RuntimeError, "not a regular file"):
            self.seed_var()

    @contextlib.contextmanager
    def layout_record_full(self):
        opened = os.open
        full = OSError(errno.ENOSPC, "No space left on device")

        def deny(path, flags, *arguments, **options):
            if path == ".layout.new":
                raise full
            return opened(path, flags, *arguments, **options)

        with mock.patch.object(storage.os, "open", deny):
            yield

    def test_new_home_waits_for_a_layout_record(self) -> None:
        (self.data / "lost+found").mkdir()
        self.stage()
        with self.layout_record_full(), self.assertRaises(storage.DiskFull):
            storage.settle_layout(self.data, unfinished=True)
        self.assertFalse((self.data / ".layout").exists())
        self.assertFalse((self.data / "home").exists())
        self.assertEqual(sorted(p.name for p in self.data.glob(".layout*.new")), [])

    def test_the_layout_refusals_still_stop_the_boot_on_a_full_disk(self) -> None:
        self.stage()
        with self.layout_record_full():
            (self.data / ".layout").write_text(f"{storage.LEGACY_LAYOUT + 1}\n")
            with self.assertRaisesRegex(RuntimeError, "newer version"):
                storage.settle_layout(self.data)
            (self.data / ".layout").write_text("two\n")
            with self.assertRaisesRegex(RuntimeError, "unreadable"):
                storage.settle_layout(self.data)
            (self.data / ".layout").unlink()
            (self.data / ".layout").symlink_to(self.directory / "elsewhere")
            with self.assertRaisesRegex(RuntimeError, "not a regular file"):
                storage.settle_layout(self.data)

    def stage(self) -> Path:
        """Use a stand-in image directory and return the path a client would use."""
        image_directory = self.directory / "image"
        self.enterContext(mock.patch.object(storage, "IMAGE", image_directory))
        self.owned: list[tuple[int, int, int]] = []
        self.enterContext(
            mock.patch.object(
                storage.os, "fchown", lambda fd, uid, gid: self.owned.append((fd, uid, gid))
            )
        )
        self.log = self.enterContext(mock.patch("builtins.print"))
        # No case of this class may block PID 1 in the guest: each one is bounded here.
        signal.setitimer(signal.ITIMER_REAL, 20)
        self.addCleanup(signal.setitimer, signal.ITIMER_REAL, 0)
        self.addCleanup(signal.signal, signal.SIGALRM, signal.signal(signal.SIGALRM, self.too_slow))
        return self.data / "home" / storage.USER_NAME / ".local/share/Steam/steamrt64/steam"

    @staticmethod
    def too_slow(*_) -> None:
        raise AssertionError("the storage stage blocked")

    def logged(self) -> str:
        return " ".join(str(call.args[0]) for call in self.log.call_args_list)

    def test_the_layout_record_is_a_regular_file_and_is_replaced_atomically(self) -> None:
        (self.data / "lost+found").mkdir()
        (self.data / ".layout").symlink_to(self.directory / "elsewhere")
        with self.assertRaisesRegex(RuntimeError, "not a regular file"):
            storage.settle_layout(self.data)
        (self.data / ".layout").unlink()
        staged = self.data / ".layout.new"
        secret = self.directory / "secret"
        secret.write_text("keep")
        staged.symlink_to(secret)
        storage.write_record(self.data, storage.LAYOUT_FILE, f"{storage.DATA_LAYOUT}\n")
        self.assertEqual(
            secret.read_text(), "keep", "a staging link is removed, never written through"
        )
        self.assertEqual((self.data / ".layout").read_text(), f"{storage.DATA_LAYOUT}\n")
        self.assertFalse(os.path.lexists(staged))

    def test_a_persistent_var_path_that_is_a_link_is_refused(self) -> None:
        var = self.directory / "var"
        (var / "log").mkdir(parents=True)
        (self.data / "var").mkdir()
        (self.data / "var/log").symlink_to(self.directory)
        with self.assertRaisesRegex(RuntimeError, "not a directory"):
            storage.bind_user_var(self.data, var)
        (self.data / "var/log").unlink()
        shutil.rmtree(self.data / "var")
        (var / "lib/dbus").mkdir(parents=True)
        (self.data / "var").symlink_to(self.directory)
        with (
            mock.patch.object(storage.subprocess, "run") as copy,
            self.assertRaisesRegex(RuntimeError, "not a directory"),
        ):
            storage.bind_user_var(self.data, var)
        copy.assert_not_called()

    def test_an_ancestor_that_is_a_link_is_refused_even_when_the_subtree_exists(self) -> None:
        # The leaf of each case is a real directory, but the way to it leads through a link.
        elsewhere = self.directory / "elsewhere"
        for relative in ("var/log", "var/lib/systemd"):
            (elsewhere / relative).mkdir(parents=True)
        var = self.directory / "var"
        for name in storage.USER_VAR:
            (var / name).mkdir(parents=True)
        (self.data / "var").symlink_to(elsewhere / "var")
        with (
            mock.patch.object(storage.subprocess, "run") as copy,
            self.assertRaisesRegex(RuntimeError, "not a directory"),
        ):
            storage.bind_user_var(self.data, var)
        copy.assert_not_called()
        self.assertEqual(self.commands, [], "nothing is bound through the link")
        (self.data / "var").unlink()
        (self.data / "var/lib").mkdir(parents=True)
        (self.data / "var/lib/systemd").symlink_to(elsewhere / "var/lib/systemd")
        (self.data / "var/lib/dbus").mkdir()
        with self.assertRaisesRegex(RuntimeError, "not a directory"):
            storage.bind_user_var(self.data, var)

    def home_stage(self) -> Path:
        client = self.stage()
        write(self.directory / "image/home-skel/deck/.profile", "skeleton")
        return client

    def test_the_home_must_be_a_real_directory_before_anything_is_seeded_or_bound(self) -> None:
        client = self.home_stage()
        elsewhere = self.directory / "elsewhere"
        elsewhere.mkdir()
        for name, make in {
            "a link to a directory": lambda: (self.data / "home").symlink_to(elsewhere),
            "a dangling link": lambda: (self.data / "home").symlink_to(self.directory / "absent"),
            "a file": lambda: (self.data / "home").write_text("x"),
        }.items():
            with self.subTest(name):
                make()
                with self.assertRaisesRegex(RuntimeError, "not a directory"):
                    storage.prepare_home(self.data)
                self.assertEqual(
                    list(elsewhere.iterdir()), [], "nothing is written through the link"
                )
                (self.data / "home").unlink()
        storage.prepare_home(self.data)
        self.assertEqual((self.data / "home/deck/.profile").read_text(), "skeleton")
        self.assertFalse(client.exists())

    def test_the_root_home_must_be_a_real_directory_too(self) -> None:
        (self.data / "root").symlink_to(self.directory)
        with self.assertRaisesRegex(RuntimeError, "not a directory"):
            storage.persistent_directory(self.data / "root", 0o700)
        (self.data / "root").unlink()
        storage.persistent_directory(self.data / "root", 0o700)
        self.assertEqual((self.data / "root").stat().st_mode & 0o777, 0o700)

    def test_a_full_disk_while_the_skeleton_is_seeded_is_logged_and_the_boot_goes_on(self) -> None:
        client = self.home_stage()
        full = OSError(errno.ENOSPC, "No space left on device")
        with mock.patch.object(storage.shutil, "copytree", side_effect=full):
            self.assertFalse(
                storage.prepare_home(self.data), "a home that was not seeded is not to be bound"
            )
        self.assertIn("home skeleton was not placed", self.logged())
        self.assertFalse(client.exists())
        self.assertFalse((self.data / "home/deck").exists())
        self.assertTrue(storage.prepare_home(self.data))
        self.assertEqual(
            (self.data / "home/deck/.profile").read_text(), "skeleton", "the next boot finishes it"
        )
        self.assertFalse(client.exists())
        self.assertEqual([path.name for path in (self.data / "home").iterdir()], ["deck"])

    def test_the_stage_prepares_the_home_before_it_is_bound(self) -> None:
        source = (OVERLAY / STORAGE).read_text()
        body = source[source.index("def bind_persistent(") : source.index("def prepare()")]
        self.assertLess(
            body.index("prepare_home(data)"), body.index('"mount", "--bind", str(data / "home")')
        )
        self.assertNotIn(
            ".mkdir(", body[: body.index("try:")], "no persistent path is made by name in the stage"
        )
        stage = source[source.index("def prepare()") : source.index("def main()")]
        self.assertLess(stage.index("bind_user_var(DATA)"), stage.index("bind_persistent(DATA)"))

    def persistent_stage(self) -> Path:
        """The home stage with stand-in mount points, root home and machine id; the binds are recorded."""
        client = self.home_stage()
        self.mounts = {name: self.directory / "mounted" / name for name in ("home", "root")}
        self.machine_id = self.directory / "var/lib/dbus/machine-id"
        self.binds: list[tuple[str, bool]] = []

        def run(*arguments: str, timeout: int = 120) -> None:
            self.commands.append(arguments)
            self.binds.append(
                (
                    Path(arguments[-1]).name,
                    (self.data / "home" / storage.USER_NAME / ".profile").is_file(),
                )
            )

        self.enterContext(mock.patch.object(storage, "run", run))
        return client

    def bind(self) -> None:
        storage.bind_persistent(
            self.data, self.mounts["home"], self.mounts["root"], self.machine_id
        )

    @contextlib.contextmanager
    def full_at(self, *names: str):
        """A full disk: making a directory of the disk, or writing a machine id, fails with ENOSPC."""
        directories = {self.data / name for name in names}
        made = os.mkdir
        wrote = Path.write_text

        def mkdir(path, *arguments, **options):
            if Path(path) in directories:
                raise OSError(errno.ENOSPC, "No space left on device")
            return made(path, *arguments, **options)

        def write_text(path, *arguments, **options):
            if "machine-id" in names and path.name == "machine-id":
                raise OSError(errno.ENOSPC, "No space left on device")
            return wrote(path, *arguments, **options)

        with (
            mock.patch.object(storage.os, "mkdir", mkdir),
            mock.patch.object(Path, "write_text", write_text),
        ):
            yield

    def test_a_full_disk_binds_no_half_made_home_and_never_ends_in_the_recovery_shell(self) -> None:
        # The sequence of the review: the home parent exists, nothing was seeded, and
        # the root home cannot be made. The image's own directories are kept.
        client = self.persistent_stage()
        (self.data / "home").mkdir()
        full = OSError(errno.ENOSPC, "No space left on device")
        with (
            mock.patch.object(storage.shutil, "copytree", side_effect=full),
            self.full_at("root", "machine-id"),
        ):
            self.bind()  # no exception reaches the recovery shell
        self.assertEqual(self.binds, [], "nothing is bound over the image's mount points")
        self.assertFalse((self.data / "home/deck").exists())
        self.assertFalse(client.exists())
        self.assertIn("no home is bound", self.logged())
        self.assertIn("root home was not made", self.logged())
        self.assertIn("machine id was not written", self.logged())

    def test_each_half_of_a_full_disk_is_kept_apart_from_the_other(self) -> None:
        client = self.persistent_stage()
        full = OSError(errno.ENOSPC, "No space left on device")
        # The root home is made and bound although the home was not seeded.
        with mock.patch.object(storage.shutil, "copytree", side_effect=full):
            self.bind()
        self.assertEqual(self.binds, [("root", False)])
        self.assertEqual((self.data / "root").stat().st_mode & 0o777, 0o700)
        # The home is seeded and bound although the root home cannot be made.
        self.binds.clear()
        shutil.rmtree(self.data / "root")
        with self.full_at("root"):
            self.bind()
        self.assertEqual(
            self.binds, [("home", True)], "the skeleton is in place when the home is bound"
        )
        self.assertEqual((self.data / "home/deck/.profile").read_text(), "skeleton")
        self.assertFalse(client.exists())

    def test_the_fallbacks_own_writes_failing_too_still_boots(self) -> None:
        client = self.persistent_stage()
        # Not even the parent of the home can be made, then not the root home either.
        with self.full_at("home", "root", "machine-id"):
            self.bind()
        self.assertEqual(self.binds, [])
        self.assertEqual(sorted(path.name for path in self.data.iterdir()), [])
        self.assertIn("home was not made", self.logged())
        self.assertFalse(client.exists())
        self.assertFalse(self.machine_id.exists())

    def test_the_next_boot_with_room_finishes_what_a_full_disk_left(self) -> None:
        client = self.persistent_stage()
        with self.full_at("home", "root", "machine-id"):
            self.bind()
        self.assertEqual(self.binds, [])
        self.bind()
        self.assertEqual(self.binds, [("home", True), ("root", True)])
        self.assertFalse(client.exists())
        self.assertEqual(len(self.machine_id.read_text().strip()), 32)

    def test_a_home_whose_user_directory_is_not_a_directory_is_not_bound(self) -> None:
        client = self.persistent_stage()
        for name, make in {
            "a file": lambda: (self.data / "home/deck").write_text("x"),
            "a link": lambda: (self.data / "home/deck").symlink_to(self.directory),
            "a dangling link": lambda: (self.data / "home/deck").symlink_to(
                self.directory / "absent"
            ),
        }.items():
            with self.subTest(name):
                shutil.rmtree(self.data / "home", ignore_errors=True)
                (self.data / "home").mkdir()
                make()
                self.binds.clear()
                self.bind()
                self.assertEqual(self.binds, [("root", False)], "only the root home is bound")
                self.assertFalse(client.exists())

    def test_a_disk_that_is_not_ours_still_stops_the_boot(self) -> None:
        self.persistent_stage()
        (self.data / "root").symlink_to(self.directory)
        with self.assertRaisesRegex(RuntimeError, "not a directory"):
            self.bind()
        self.assertEqual(self.binds, [("home", True)], "nothing is bound through the link")

    def test_a_machine_id_that_is_there_is_not_written_again(self) -> None:
        self.persistent_stage()
        write(self.machine_id, "x" * 32 + "\n")
        with self.full_at("machine-id"):
            self.bind()
        self.assertEqual(self.machine_id.read_text(), "x" * 32 + "\n")
        self.assertNotIn("machine id", self.logged())

    def test_an_interrupted_staging_entry_that_is_a_link_is_removed_not_followed(self) -> None:
        source = self.directory / "skel"
        write(source / "file", "x")
        home = self.directory / "home"
        home.mkdir()
        keep = self.directory / "keep"
        write(keep / "precious", "p")
        (home / ".uml.kernarium-seed").symlink_to(keep)
        storage.seed_tree(source, home / "uml")
        self.assertEqual((keep / "precious").read_text(), "p")
        self.assertEqual((home / "uml/file").read_text(), "x")
        (home / "link").symlink_to(keep)
        storage.seed_tree(source, home / "link")
        self.assertEqual(
            sorted(path.name for path in keep.iterdir()),
            ["precious"],
            "a link in the way is not seeded through",
        )
        (home / "dangling").symlink_to(self.directory / "absent")
        storage.seed_tree(source, home / "dangling")
        self.assertEqual(
            os.readlink(home / "dangling"),
            str(self.directory / "absent"),
            "an entry in the way is left as it is",
        )

    def test_a_tree_is_seeded_once_and_keeps_its_modes(self) -> None:
        source = self.directory / "skel"
        (source / "dir").mkdir(parents=True)
        (source / "dir/file").write_text("x")
        (source / "dir/file").chmod(0o750)
        (source / "link").symlink_to("dir/file")
        destination = self.directory / "home"
        storage.seed_tree(source, destination)
        (destination / "dir/file").write_text("changed")
        storage.seed_tree(source, destination)
        self.assertEqual(
            (destination / "dir/file").read_text(),
            "changed",
            "an existing home is never overwritten",
        )
        self.assertEqual(os.readlink(destination / "link"), "dir/file")
        self.assertEqual((destination / "dir/file").stat().st_mode & 0o777, 0o750)
        self.assertEqual(
            [path.name for path in self.directory.iterdir() if path.name.startswith(".")], []
        )


# The audits of the image are many (every file of the overlay and of the privileged table is tried in each way
# the audit must refuse it), so ctest runs the module as SHARDS tests side by side: `--shard INDEX/SHARDS`
# (automation_shards.py) runs every SHARDS-th test of the module sorted by name, and together they run each
# test once. The count is set in ToolingTests.cmake.
SHARDS = 16


class Registration(unittest.TestCase):
    """The module runs whole, and ctest runs it as SHARDS shards of it."""

    def test_ctest_runs_one_shard_for_each_part(self) -> None:
        registry = (Path(__file__).parent / "ToolingTests.cmake").read_text()
        self.assertRegex(registry, rf"set\(UML_IMAGE_AUDIT_SHARDS {SHARDS}\)\n")
        self.assertRegex(
            registry,
            r"NAME rootfs-steam-x86-64-image-audit-shard\$\{_number\}\n"
            r"\s+COMMAND \$\{Python3_EXECUTABLE\} -B\n"
            r"\s+\$\{PROJECT_SOURCE_DIR\}/tests/tooling/rootfs/test_steam_x86_64_image\.py\n"
            r"\s+--shard \$\{_index\}/\$\{UML_IMAGE_AUDIT_SHARDS\}\n",
        )

    def test_no_shard_holds_more_than_twice_its_share_of_the_long_tests(self) -> None:
        loader = unittest.TestLoader()
        names = sorted(
            test.id()
            for test in automation_shards.flatten(loader.loadTestsFromModule(sys.modules[__name__]))
        )
        heavy = {name for name in names if name.rpartition(".")[2] in HEAVY_FILE_TESTS}
        self.assertEqual(len(heavy), len(OVERLAY_FILE_TESTS) + len(PRIVILEGED_FILE_TESTS))
        for index in range(SHARDS):
            shard = [name for place, name in enumerate(names) if place % SHARDS == index]
            self.assertLessEqual(
                len([name for name in shard if name in heavy]),
                2 * len(heavy) // SHARDS,
                f"shard {index} holds more than twice its share of the long tests",
            )


if __name__ == "__main__":
    automation_shards.main()
