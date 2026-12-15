#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Deckarium image producer: lock, audit, storage stage, launcher and provenance.

Nothing here builds an image: each case works on a synthetic tree, a synthetic
repository or a recorded command list.
"""

from __future__ import annotations

import re
import select

__import__("sys").dont_write_bytecode = True

import calendar
from concurrent.futures import ThreadPoolExecutor
import contextlib
import ctypes
import errno
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
from threading import Event, local
import time
import types
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[3]
PRODUCER = "tools/rootfs/steam-x86_64"
OVERLAY = ROOT / PRODUCER / "overlay"
SESSION = "usr/local/bin/steam-gaming-session"
LAUNCHER = "usr/local/libexec/kernarium-steam.py"
STORAGE = "usr/local/libexec/kernarium-storage.py"
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / PRODUCER))
sys.path.insert(0, str(OVERLAY / "usr/local/libexec"))
import kernarium_markers  # noqa: E402
import patch_series  # noqa: E402
import steam_inputs as lockfile  # noqa: E402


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
storage = load_tool("steam_x86_storage", f"{PRODUCER}/overlay/{STORAGE}")
session_launcher = load_tool("steam_x86_session_launcher", f"{PRODUCER}/overlay/{LAUNCHER}")
real_big_picture_visible = session_launcher.big_picture_visible
real_popen = subprocess.Popen
installer = load_tool("uml_vulkan_installer", "tools/rootfs/vulkan/install-runtime.py")
AMD64, I386, AARCH64 = 62, 3, 183


def write_elf(path: Path, machine: int) -> None:
    data = bytearray(64)
    data[:6] = b"\x7fELF\x02\x01"
    data[18:20] = machine.to_bytes(2, "little")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def storage_owner(path: Path) -> tuple[int, int]:
    """The owner the stage must carry over to a copy of `path`."""
    info = path.stat()
    return info.st_uid, info.st_gid


NOT_ROOT = unittest.skipIf(os.geteuid() == 0, "root may execute any file that has an execute bit")


def installer_binary(extra: bytes = b"") -> bytes:
    """A stand-in for Valve's native client: a 64-bit x86-64 ELF header and `extra`."""
    data = bytearray(64)
    data[:6] = b"\x7fELF\x02\x01"
    data[18:20] = AMD64.to_bytes(2, "little")
    return bytes(data) + extra


def fake_xlib(pointer: tuple[int, int], size: tuple[int, int] = (1280, 720), display: int = 1):
    """A libX11 stand-in that holds the pointer at `pointer` and records its warps."""
    warps: list[tuple[int, int]] = []

    def query_pointer(_display, _window, *replies):
        replies[2]._obj.value, replies[3]._obj.value = pointer
        return 1

    lib = types.SimpleNamespace(
        XOpenDisplay=lambda name: display,
        XDefaultScreen=lambda _display: 0,
        XDisplayWidth=lambda _display, _screen: size[0],
        XDisplayHeight=lambda _display, _screen: size[1],
        XRootWindow=lambda _display, _screen: 7,
        XQueryPointer=query_pointer,
        XWarpPointer=lambda _display, _source, _window, *rest: warps.append(tuple(rest[-2:])),
        XSync=lambda _display, _discard: 1,
        XCloseDisplay=lambda _display: warps.append(("closed",)),
    )
    for function in vars(lib).values():
        function.restype = function.argtypes = None
    return lib, warps


def build_image(root: Path) -> None:
    """A system tree that satisfies every check, from the real overlay files."""
    for relative in (*image.REQUIRED_ELF, *image.REQUIRED_LIBRARIES):
        write_elf(root / relative, AMD64)
    for relative in image.REQUIRED_ELF:
        (root / relative).chmod(0o755)
    relay_notice = root / "usr/share/doc/kernarium-gamepad/copyright"
    relay_notice.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / "LICENSES/Apache-2.0.txt", relay_notice)
    image_notice = root / "usr/share/doc/deckarium-image/copyright"
    image_notice.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / "LICENSE", image_notice)
    write(root / "usr/share/vulkan/icd.d/virtio_icd.json", "{}\n")
    for path in OVERLAY.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        destination = root / path.relative_to(OVERLAY)
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(path.read_bytes())
        destination.chmod(0o755 if path.stat().st_mode & 0o111 else 0o644)
    # The packages' own files, as dpkg lists them (through the merged-/usr link of /lib).
    packaged = [
        relative
        for relative in (*image.REQUIRED_ELF, *image.REQUIRED_LIBRARIES)
        if relative not in image.BUILD_OUTPUTS
    ]
    write(
        root / "var/lib/dpkg/info/fixture.list",
        "/.\n" + "".join(f"/{relative}\n" for relative in packaged) + "/usr/bin/pkexec\n/bin/sh\n",
    )
    write(
        root / "etc/group",
        "root:x:0:\nshadow:x:42:\nutmp:x:43:\nmessagebus:x:997:\numl:x:1000:\nuhid:x:996:\n",
    )
    write(
        root / "etc/passwd",
        "kernarium-gamepad:x:995:996::/nonexistent:/usr/sbin/nologin\n"
        f"{image.LOGIN_USER}:x:{image.HOME_UID}:{image.HOME_GID}::/{image.HOME_PATHS[0]}:/bin/bash\n",
    )
    (root / image.HOME_PATHS[0]).mkdir(parents=True)
    (root / "bin").symlink_to("usr/bin")
    write_elf(root / "usr/bin/sh", AMD64)
    write_elf(root / "usr/bin/pkexec", AMD64)
    for unit in (ROOT / PRODUCER / "enabled-units.txt").read_text().splitlines():
        if unit == "kernarium-steam-progress.path":
            link = root / "etc/systemd/system/paths.target.wants" / unit
            link.parent.mkdir(parents=True, exist_ok=True)
            link.symlink_to(f"/etc/systemd/system/{unit}")
        elif unit.strip() and not unit.startswith("#"):
            write(root / "etc/systemd/system/graphical.target.wants" / unit.strip(), "")
    policy = json.loads((ROOT / PRODUCER / "metadata/disk-policy.json").read_text())
    write(root / "usr/share/uml-steam/data-layout", f"{policy['data_layout']}\n")
    for name in image.USER_VAR:
        (root / "var" / name).mkdir(parents=True, exist_ok=True)
    skeleton = root / image.HOME_PATHS[1] / ".steam"
    skeleton.mkdir(parents=True, exist_ok=True)
    (skeleton / "steam").symlink_to("../.local/share/Steam")
    library = root / "usr/lib/x86_64-linux-gnu/libvulkan.so.1.4.0"
    write_elf(library, AMD64)
    rows = lockfile.graphics_rows()
    sections = {}
    for section, component in lockfile.RUNTIME_SECTIONS:
        row = rows[component]
        sections[section] = {
            key: row[key]
            for key in ("repository", "release_ref", "release_object", "base_commit", "base_tree")
        }
        sections[section]["patched_tree"] = (
            lockfile.series_tree(row["series"]) if row["series"] != "-" else row["base_tree"]
        )
        sections[section]["release"] = row["release_ref"]
    for section, _, _, _, _, identifier in licences.GRAPHICS:
        sections[section]["licence"] = licences.notice_record(b"fixture notice", identifier)
    write(
        root / "usr/share/uml-vulkan/guest-runtime.json",
        json.dumps(
            {
                **sections,
                "architecture": {"debian": "amd64"},
                "installed_files": [
                    {
                        "path": "/usr/lib/x86_64-linux-gnu/libvulkan.so.1.4.0",
                        "sha256": hashlib.sha256(library.read_bytes()).hexdigest(),
                    }
                ],
                "symlinks": {},
            }
        ),
    )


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
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.root = self.directory / "root"
        build_image(self.root)
        self.owners = fake_owners(self)
        self.modes = fake_modes(self)

    def audit(self):
        return image.inventory(self.root)

    def test_complete_image_is_accepted(self) -> None:
        entries = self.audit()
        self.assertTrue(entries)
        self.assertTrue(all(row[2] == "AMD64" for row in entries))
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

    def test_a_32_bit_binary_is_refused_anywhere(self) -> None:
        for relative in ("usr/lib/i386-linux-gnu/libc.so.6", "usr/share/stray/libsteam.so"):
            with self.subTest(relative=relative):
                write_elf(self.root / relative, I386)
                with self.assertRaisesRegex(RuntimeError, "i386 ELF payload"):
                    self.audit()
                (self.root / relative).unlink()

    def test_foreign_architecture_is_rejected(self) -> None:
        write_elf(self.root / "usr/bin/foreign", AARCH64)
        with self.assertRaisesRegex(RuntimeError, "foreign ELF"):
            self.audit()

    def test_bundled_compatibility_tool_is_rejected(self) -> None:
        (self.root / "opt/proton").mkdir(parents=True)
        with self.assertRaisesRegex(RuntimeError, "no compatibility tool"):
            self.audit()

    def test_desktop_environment_is_rejected(self) -> None:
        write_elf(self.root / "usr/bin/startplasma-wayland", AMD64)
        with self.assertRaisesRegex(RuntimeError, "desktop environment"):
            self.audit()

    # ---- the overlay, ELF class, privilege and ownership, and the accounting of programs

    def test_every_overlay_file_must_be_in_the_image_unchanged(self) -> None:
        for path in sorted(OVERLAY.rglob("*")):
            if path.is_dir():
                continue
            relative = path.relative_to(OVERLAY).as_posix()
            installed = self.root / relative
            original = installed.read_bytes()
            mode = installed.stat().st_mode & 0o777
            with self.subTest(relative=relative):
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
        for relative in ("usr/bin/sh", "usr/lib/x86_64-linux-gnu/libX11.so.6"):
            with self.subTest(relative=relative):
                self.modes[relative] = 0o4755
                with self.assertRaisesRegex(RuntimeError, "unexpected setuid or setgid file"):
                    self.audit()
                self.modes[relative] = 0o2755
                with self.assertRaisesRegex(RuntimeError, "unexpected setuid or setgid file"):
                    self.audit()
                del self.modes[relative]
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
            (0o660, (0, 997), True),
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
                write(entry, "x")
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
                entry.unlink()
                os.mkfifo(entry)
                with self.assertRaisesRegex(RuntimeError, f"special file outside /dev: {relative}"):
                    self.audit()
                entry.unlink()
                self.owners[relative] = (1000, 5)
                write(entry, "x")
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
        for ids in ((1000, 1000), (1000, 0), (0, 1000), (501, 0), (0, 5)):
            with self.subTest(ids=ids):
                self.owners["usr/share/stray/data"] = ids
                with self.assertRaisesRegex(
                    RuntimeError, "unexpected owner of usr/share/stray/data"
                ):
                    self.audit()
        for ids in ((0, 0), (0, 42), (0, 43), (0, 997)):
            with self.subTest(ids=ids):
                self.owners["usr/share/stray/data"] = ids
                self.audit()
        self.owners["usr/share/stray/data"] = (0, 0)
        skeleton = self.root / image.HOME_PATHS[1] / ".bashrc"
        write(skeleton, "x")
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
                "usr/lib/x86_64-linux-gnu",
                "usr/bin",
                "usr/local/lib",
            ):
                if name.startswith("an unlisted data") and directory in (
                    "usr/share/stray",
                    "usr/lib/x86_64-linux-gnu",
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
            "usr/lib/python3.13/__pycache__/os.cpython-313.pyc",
            "etc/ld.so.cache",
            "var/cache/ldconfig/aux-cache",
            "usr/lib/locale/locale-archive",
            "usr/binaries/data",
            "usr/local-data/data",
            "optical/data",
        ):
            write(self.root / relative, "generated")
        self.audit()

    def test_a_package_scripts_name_does_not_exempt_an_elf_or_another_directory(self) -> None:
        script = self.root / "var/lib/dpkg/info/foo.postinst"
        write(script, "#!/bin/sh\n")
        script.chmod(0o755)
        self.audit()
        write_elf(script, AMD64)
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()
        script.unlink()
        elsewhere = self.root / "usr/share/stray/foo.postinst"
        write(elsewhere, "#!/bin/sh\n")
        elsewhere.chmod(0o755)
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()

    def test_a_listed_path_is_accounted_for_through_the_images_own_links(self) -> None:
        listing = self.root / "var/lib/dpkg/info/fixture.list"
        stray = self.root / "usr/lib/x86_64-linux-gnu/libextra.so.1"
        write_elf(stray, AMD64)
        with self.assertRaisesRegex(RuntimeError, "accounts for"):
            self.audit()
        (self.root / "lib").symlink_to("usr/lib")
        for listed in (
            "/lib/x86_64-linux-gnu/libextra.so.1",
            "/usr/lib/x86_64-linux-gnu/../x86_64-linux-gnu/libextra.so.1",
            "/usr/./lib/x86_64-linux-gnu/libextra.so.1",
        ):
            with self.subTest(listed=listed):
                listing.write_text(
                    listing.read_text().split("/usr/bin/pkexec")[0]
                    + "/usr/bin/pkexec\n/bin/sh\n"
                    + listed
                    + "\n"
                )
                self.audit()

    def test_package_file_lists_must_be_regular_files_and_a_link_loop_ends(self) -> None:
        listing = self.root / "var/lib/dpkg/info/loop.list"
        (self.root / "a").symlink_to("b")
        (self.root / "b").symlink_to("a")
        write(listing, "/a/file\n")
        self.audit()  # a path through a loop names nothing, and the walk ends
        listing.unlink()
        listing.symlink_to("fixture.list")
        with self.assertRaisesRegex(RuntimeError, "package file list is a link"):
            self.audit()

    def test_the_vulkan_runtimes_recorded_files_are_accounted_for_by_that_record(self) -> None:
        library = self.root / "usr/lib/x86_64-linux-gnu/libvulkan.so.1.4.0"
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

    def test_installed_graphics_require_licence_records(self) -> None:
        metadata = self.root / licences.RUNTIME
        recorded = json.loads(metadata.read_text())
        del recorded["vulkan_loader"]["licence"]
        metadata.write_text(json.dumps(recorded))
        with self.assertRaisesRegex(RuntimeError, "vulkan-loader: missing or invalid licence"):
            self.audit()

    def test_the_guest_graphics_runtime_is_required(self) -> None:
        (self.root / "usr/share/uml-vulkan/guest-runtime.json").unlink()
        with self.assertRaisesRegex(RuntimeError, "graphics runtime is not installed"):
            self.audit()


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
        with (
            mock.patch.object(image, "entry_ids", lambda *_: (0, 0)),
            mock.patch.object(
                sys,
                "argv",
                [
                    "verify-image.py",
                    "--root",
                    str(root),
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
        shutil.rmtree(self.root / "var/lib/dpkg")
        (self.root / "var/lib/dpkg").symlink_to("/userdata/var/lib/dpkg")
        self.refused("package database")

    def test_the_home_skeleton_links_steam(self) -> None:
        (self.root / image.HOME_PATHS[1] / ".steam/steam").unlink()
        self.refused("home skeleton")


def shutdown_request() -> str:
    user, uid = "deck", 1000
    return (
        f"runuser -u {user} -- env HOME=/home/{user} XDG_RUNTIME_DIR=/run/user/{uid} "
        "/usr/local/bin/steam -shutdown"
    )


def run_steam_shutdown(
    case: unittest.TestCase, progress: Path, *, helper: bool, polls: int, top_down_status: int = 0
) -> list[str]:
    """Run steam-shutdown against stand-ins for its commands and the given progress directory.

    The stand-in `pgrep` finds the web helper while `helper` is set, then finds the client
    `polls` more times. The result is the commands the script ran.
    """
    script = (OVERLAY / "usr/local/libexec/steam-shutdown").read_text()
    marker_directory = str(kernarium_markers.STEAM_PROGRESS)
    case.assertIn(f"{marker_directory}/{kernarium_markers.CLIENT_SHOWN}", script)
    directory = Path(case.enterContext(tempfile.TemporaryDirectory())).resolve()
    if helper:
        (directory / "helper").touch()
    (directory / "polls").write_text(f"{polls}\n")
    stubs = directory / "bin"
    stubs.mkdir()
    bodies = {
        "id": "echo 1000",
        "pgrep": "\n".join(
            [
                f'case "$*" in *steamwebhelper*) [ -e "{directory}/helper" ]; exit;; esac',
                f'n=$(cat "{directory}/polls"); [ "$n" -gt 0 ] || exit 1',
                f'echo $((n - 1)) > "{directory}/polls"',
            ]
        ),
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
        # 25 seconds for the request, up to 15 more (30 polls of half a second) for the process to leave.
        self.assertIn("timeout 25", script)
        self.assertIn("-lt 30", script)
        self.assertIn("timeout -k 1 9", script)
        self.assertTrue(script.rstrip().endswith("exit 0"))
        timeout = int(unit.split("TimeoutStopSec=")[1].split()[0])
        self.assertGreater(timeout, 25 + 30 * 0.5 + 10)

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
            if not unit.startswith("systemd-"):
                self.assertTrue((OVERLAY / "etc/systemd/system" / unit).is_file(), unit)

    def test_a_parked_pointer_is_moved_to_the_middle_and_another_is_left_alone(self) -> None:
        for pointer, expected in (
            ((1279, 719), [(640, 360), ("closed",)]),
            ((300, 200), [("closed",)]),
        ):
            library, warps = fake_xlib(pointer)
            with (
                self.subTest(pointer=pointer),
                mock.patch.object(ctypes, "CDLL", return_value=library),
            ):
                session_launcher.centre_parked_pointer()
            self.assertEqual(warps, expected)

    def test_a_missing_display_is_not_an_error(self) -> None:
        library, warps = fake_xlib((1279, 719), display=0)
        with mock.patch.object(ctypes, "CDLL", return_value=library):
            session_launcher.centre_parked_pointer()
        self.assertEqual(warps, [])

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
        self.assertEqual(options, {"start_new_session": True, "stdout": 2})
        self.started.append("steam")
        run = self.runs.pop(0)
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
                self.assertEqual(session_launcher.main(), code)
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

    def test_the_tracked_lock_is_valid_and_its_policy_digest_is_stable(self) -> None:
        digest = inputs.validate_lock(self.lock)
        self.assertRegex(digest, r"^[0-9a-f]{64}$")
        self.assertEqual(digest, inputs.validate_lock(dict(self.lock)))

    def test_the_lock_names_the_snapshot(self) -> None:
        self.assertEqual(tuple(self.lock), lockfile.LOCK_KEYS)
        self.assertEqual(self.lock["schema"], lockfile.LOCK_SCHEMA)
        lines = lockfile.snapshot_source_lines(self.lock)
        self.assertTrue(all("check-valid-until=no" in line for line in lines))
        self.assertTrue(any(self.lock["debian_security_snapshot"] in line for line in lines))

    def test_the_lock_pins_no_file_of_valves(self) -> None:
        self.assertFalse([key for key in self.lock if key.startswith("steam_")])
        self.assertFalse((ROOT / PRODUCER / "steam-client.manifest").exists())

    def test_a_lock_that_does_not_describe_its_pins_is_refused(self) -> None:
        cases = {
            "another schema": {"schema": 3},
            "another product": {"debian_architecture": "arm64"},
            "a malformed snapshot": {"debian_snapshot": "latest"},
            "a missing suite": {"debian_inrelease_sha256": {"trixie": "a" * 64}},
            "an extra suite": {
                "debian_inrelease_sha256": {
                    **self.lock["debian_inrelease_sha256"],
                    "unstable": "a" * 64,
                }
            },
            "a malformed suite digest": {
                "debian_inrelease_sha256": {
                    **self.lock["debian_inrelease_sha256"],
                    "trixie-security": "a" * 63,
                }
            },
            "a non-string suite digest": {
                "debian_inrelease_sha256": {
                    **self.lock["debian_inrelease_sha256"],
                    "trixie-backports": None,
                }
            },
            "an old installer key": {"steam_installer_member": "steamrt64/steam"},
            "other graphics sources": {"guest_graphics_sources_sha256": "00" * 32},
        }
        for name, change in cases.items():
            with self.subTest(name), self.assertRaises((RuntimeError, ValueError)):
                inputs.validate_lock({**self.lock, **change})

    def test_a_lock_written_with_sorted_keys_is_the_same_lock(self) -> None:
        # resolve-pins.py writes its proposed lock with sorted keys.
        sorted_lock = json.loads(json.dumps(self.lock, sort_keys=True))
        self.assertNotEqual(tuple(sorted_lock), lockfile.LOCK_KEYS)
        self.assertEqual(inputs.validate_lock(sorted_lock), inputs.validate_lock(self.lock))

    def test_the_policy_digest_covers_every_file_the_roots_depend_on(self) -> None:
        names = ["sources.json", "prepare-base.sh", "run-in-root.sh", "steam_inputs.py"]
        names += [f"packages/{path.name}" for path in lockfile.PACKAGES.glob("*.txt")]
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

    def test_a_lock_with_other_keys_is_refused(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "keys differ"):
            inputs.validate_lock({**self.lock, "extra": 1})
        without = dict(self.lock)
        del without["guest_graphics_sources_sha256"]
        with self.assertRaisesRegex(RuntimeError, "keys differ"):
            inputs.validate_lock(without)

    def test_the_package_lists_are_plain_and_distinct(self) -> None:
        seen: set[str] = set()
        for name in ("base", "builder", "backports"):
            names = lockfile.package_list(name)
            self.assertTrue(names)
            self.assertFalse(seen & set(names), name)
            seen |= set(names)
        self.assertIn("gamescope", lockfile.package_list("backports"))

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


class VerifyInputs(unittest.TestCase):
    """`prepare-inputs.py --verify` and `--no-fetch` read what is there; they never fetch."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.lock = lockfile.read_lock()
        self.root = self.directory / "inputs"
        self.root.mkdir()
        manifest = self.directory / "archives.tsv"
        self.archive, url, digest, content = wayland_archive_fixture(manifest)
        (self.root / self.archive).parent.mkdir(parents=True)
        (self.root / self.archive).write_bytes(content)
        self.enterContext(mock.patch.object(inputs, "GRAPHICS_ARCHIVES", manifest))
        payloads = [
            {"url": url, "file": self.archive, "sha256": digest},
        ]
        for name in inputs.ROOT_FILES:
            (self.root / name).write_text(name)
            payloads.append(
                {
                    "url": "prepared:debian-trixie-amd64",
                    "file": name,
                    "sha256": hashlib.sha256(name.encode()).hexdigest(),
                }
            )
        self.receipt = {
            **self.lock,
            "policy_sha256": inputs.validate_lock(self.lock),
            "payloads": payloads,
        }
        (self.root / "inputs.json").write_text(json.dumps(self.receipt))
        self.enterContext(mock.patch.object(lockfile, "read_lock", lambda: self.lock))
        self.enterContext(mock.patch("builtins.print"))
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

    def verify(self, flag: str = "--verify") -> None:
        with mock.patch.object(sys, "argv", ["prepare-inputs.py", "--root", str(self.root), flag]):
            inputs.main()

    def test_a_missing_graphics_source_is_reported_and_never_fetched(self) -> None:
        for flag in ("--verify", "--no-fetch"):
            with (
                self.subTest(flag=flag),
                self.assertRaisesRegex(RuntimeError, "prepared graphics source is missing"),
            ):
                self.verify(flag)

    def test_every_graphics_source_is_verified_without_fetching(self) -> None:
        calls = []
        with mock.patch.object(
            inputs,
            "fetch_graphics_source",
            lambda row, destination, *, fetch=True: calls.append((row["component"], fetch)),
        ):
            self.verify()
        self.assertEqual(
            sorted(component for component, _ in calls), sorted(inputs.GRAPHICS_COMPONENTS)
        )
        self.assertEqual({fetch for _, fetch in calls}, {False})
        self.assertFalse((self.root / ".prepare.lock").exists())

    def test_verification_of_a_legacy_cache_refuses_a_new_writer_lock(self) -> None:
        def start_writer(row, destination, *, fetch=False):
            (self.root / ".prepare.lock").touch()

        with (
            mock.patch.object(inputs, "fetch_graphics_source", start_writer),
            self.assertRaisesRegex(RuntimeError, "input cache changed during verification"),
        ):
            self.verify()

    def test_wayland_archive_is_required_and_rehashed_offline(self) -> None:
        archive = self.root / self.archive
        archive.unlink()
        with self.assertRaisesRegex(RuntimeError, "prepared payload is missing"):
            self.verify("--no-fetch")
        archive.write_bytes(b"changed")
        with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs"):
            self.verify()
        self.receipt["payloads"][0]["sha256"] = hashlib.sha256(b"changed").hexdigest()
        (self.root / "inputs.json").write_text(json.dumps(self.receipt))
        with self.assertRaisesRegex(RuntimeError, "receipt differs from its pin"):
            self.verify()

    def test_a_prepared_cache_can_be_relocated(self) -> None:
        self.root = self.root.rename(self.directory / "relocated")
        with mock.patch.object(inputs, "fetch_graphics_source") as verify_graphics:
            self.verify()
        self.assertTrue(
            all(call.args[1].is_relative_to(self.root) for call in verify_graphics.call_args_list)
        )

    def test_payload_names_are_normalized_relative_paths(self) -> None:
        for name in (
            str(self.root / self.archive),
            f"../inputs/{self.archive}",
            f"./{self.archive}",
        ):
            with (
                self.subTest(name=name),
                self.assertRaisesRegex(RuntimeError, "normalized relative path"),
            ):
                self.receipt["payloads"][0]["file"] = name
                (self.root / "inputs.json").write_text(json.dumps(self.receipt))
                self.verify()

    def test_a_payload_directory_symlink_is_refused(self) -> None:
        parent = (self.root / self.archive).parent
        elsewhere = parent.rename(self.directory / "elsewhere")
        parent.symlink_to(elsewhere, target_is_directory=True)
        with self.assertRaisesRegex(RuntimeError, "payload path follows a symlink"):
            self.verify()

    def test_a_changed_root_archive_fails_verification(self) -> None:
        (self.root / "base.tar.zst").write_text("changed")
        with self.assertRaisesRegex(RuntimeError, "cached payload checksum differs"):
            self.verify()

    def test_roots_whose_recorded_digests_do_not_match_are_not_receipted(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "no recorded digests"):
            inputs.read_root_sums(self.root)
        sums = self.root / ".roots-sums"
        sums.write_text("".join(f"{'0' * 64}  {name}\n" for name in inputs.ROOT_FILES))
        self.assertEqual(sorted(inputs.read_root_sums(self.root)), sorted(inputs.ROOT_FILES))
        sums.write_text("not a digest  base.tar.zst\n")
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


class PrepareFlow(unittest.TestCase):
    """The preparation run itself, with the network and the root builder replaced."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.lock = lockfile.read_lock()
        self.root = self.directory / "inputs"
        self.after_roots = lambda: None
        self.record_sums = True
        self.run_subprocess = subprocess.run
        self.enterContext(mock.patch.object(lockfile, "read_lock", lambda: self.lock))
        self.enterContext(mock.patch("builtins.print"))
        self.enterContext(mock.patch.object(inputs.platform, "system", return_value="Linux"))
        self.enterContext(mock.patch.object(inputs.platform, "machine", return_value="x86_64"))
        self.enterContext(mock.patch.object(inputs.shutil, "which", return_value="/bin/true"))
        self.enterContext(
            mock.patch.object(
                inputs,
                "fetch_graphics_source",
                lambda row, destination, *, fetch=True: {"component": row["component"]},
            )
        )
        manifest = self.directory / "archives.tsv"
        self.archive, self.archive_url, self.archive_digest, self.archive_content = (
            wayland_archive_fixture(manifest)
        )
        self.downloads: list[str] = []
        self.enterContext(mock.patch.object(inputs, "GRAPHICS_ARCHIVES", manifest))
        self.enterContext(mock.patch.object(inputs.urllib.request, "urlopen", self.serve))
        self.enterContext(mock.patch.object(inputs.subprocess, "run", self.prepare_base))

    def serve(self, url, *, timeout):
        self.downloads.append(url)
        self.assertEqual(url, self.archive_url)
        return io.BytesIO(self.archive_content)

    def prepare_base(self, command, check=False, pass_fds=()):
        """What prepare-base.sh leaves behind: the four files and the digests it recorded for them."""
        self.builder_index_sums = (self.root / command[4] / "debian-inrelease.sha256").read_text()
        for name in inputs.ROOT_FILES:
            (self.root / name).write_text(f"{name} of policy {command[3]}\n")
        if self.record_sums:
            (self.root / ".roots-sums").write_text(
                "".join(
                    f"{hashlib.sha256((self.root / name).read_bytes()).hexdigest()}  {name}\n"
                    for name in inputs.ROOT_FILES
                )
            )
            (self.root / ".roots-policy").write_text(command[3] + "\n")
        self.after_roots()

    def prepare(self) -> None:
        with mock.patch.object(sys, "argv", ["prepare-inputs.py", "--root", str(self.root)]):
            inputs.main()

    def test_the_receipt_holds_the_digests_the_root_builder_recorded(self) -> None:
        self.prepare()
        receipt = json.loads((self.root / "inputs.json").read_text())
        recorded = {Path(entry["file"]).name: entry["sha256"] for entry in receipt["payloads"]}
        for name in inputs.ROOT_FILES:
            self.assertEqual(
                recorded[name], hashlib.sha256((self.root / name).read_bytes()).hexdigest()
            )
        self.assertEqual(receipt["policy_sha256"], inputs.validate_lock(self.lock))

    def test_wayland_protocols_is_fetched_once_and_recorded_from_the_manifest(self) -> None:
        self.prepare()
        self.prepare()
        receipt = json.loads((self.root / "inputs.json").read_text())
        self.assertEqual(self.downloads, [self.archive_url])
        self.assertIn(
            {"url": self.archive_url, "file": self.archive, "sha256": self.archive_digest},
            receipt["payloads"],
        )
        self.assertEqual((self.root / self.archive).read_bytes(), self.archive_content)

    def test_wrong_wayland_protocols_bytes_never_take_the_pinned_name(self) -> None:
        self.archive_content = b"not the pinned archive"
        with self.assertRaisesRegex(RuntimeError, "downloaded checksum differs: wayland-protocols"):
            self.prepare()
        self.assertEqual(list((self.root / self.archive).parent.iterdir()), [])
        self.assertFalse((self.root / "inputs.json").exists())

    def test_the_builder_receives_the_pin_for_each_apt_index(self) -> None:
        self.prepare()
        rows = dict(line.split("  ")[::-1] for line in self.builder_index_sums.splitlines())
        self.assertEqual(
            rows,
            {
                f"snapshot.debian.org_archive_debian_{self.lock['debian_snapshot']}_dists_trixie_InRelease": self.lock[
                    "debian_inrelease_sha256"
                ]["trixie"],
                f"snapshot.debian.org_archive_debian_{self.lock['debian_snapshot']}_dists_trixie-updates_InRelease": self.lock[
                    "debian_inrelease_sha256"
                ]["trixie-updates"],
                f"snapshot.debian.org_archive_debian_{self.lock['debian_snapshot']}_dists_trixie-backports_InRelease": self.lock[
                    "debian_inrelease_sha256"
                ]["trixie-backports"],
                f"snapshot.debian.org_archive_debian-security_{self.lock['debian_security_snapshot']}_dists_trixie-security_InRelease": self.lock[
                    "debian_inrelease_sha256"
                ]["trixie-security"],
            },
        )

    def test_a_rejected_lock_leaves_the_cached_checksums_and_links_intact(self) -> None:
        cache = self.root / "debian-inrelease.sha256"
        receipt = self.root / "inputs.json"
        original_sha256 = lockfile.sha256_file

        def fixture_sha256(path):
            if path == inputs.HERE / "sources.json":
                return hashlib.sha256(json.dumps(self.lock).encode()).hexdigest()
            return original_sha256(path)

        resolver = self.directory / "no-nameserver"
        resolver.touch()

        def check_real_policy(command, *, check, pass_fds):
            # A missing nameserver prevents any sudo call if the policy is accepted.
            return self.run_subprocess(
                [*command, str(resolver)],
                check=check,
                capture_output=True,
                pass_fds=pass_fds,
                text=True,
                timeout=10,
            )

        with mock.patch.object(lockfile, "sha256_file", fixture_sha256):
            self.prepare()
            old_sums = cache.read_bytes()
            old_receipt = receipt.read_bytes()
            hard_link = self.directory / "retained-hard-link"
            hard_link.hardlink_to(cache)
            symlink_target = self.directory / "retained-symlink-target"
            symlink_target.write_bytes(old_sums)
            self.lock["debian_inrelease_sha256"]["trixie-updates"] = "4" * 64

            with mock.patch.object(inputs.subprocess, "run", check_real_policy):
                for linked in (False, True):
                    with self.subTest(cache_is_symlink=linked):
                        if linked:
                            cache.unlink()
                            cache.symlink_to(symlink_target)
                        with self.assertRaises(subprocess.CalledProcessError) as rejected:
                            self.prepare()
                        self.assertIn(
                            "the prepared roots belong to another lock", rejected.exception.stderr
                        )
                        self.assertEqual(receipt.read_bytes(), old_receipt)
                        for path in (cache, hard_link, symlink_target):
                            self.assertEqual(path.read_bytes(), old_sums)
                        self.assertEqual(cache.is_symlink(), linked)
                        self.assertEqual(list(self.root.glob(".inrelease-*")), [])

            for name in inputs.ROOT_FILES:
                (self.root / name).unlink()

            def check_before_publish():
                self.assertTrue(cache.is_symlink())
                self.assertEqual(cache.read_bytes(), old_sums)

            self.after_roots = check_before_publish
            self.prepare()
        self.assertFalse(cache.is_symlink())
        self.assertEqual(cache.read_text(), self.builder_index_sums)
        self.assertNotEqual(cache.read_bytes(), old_sums)
        self.assertEqual(hard_link.read_bytes(), old_sums)
        self.assertEqual(symlink_target.read_bytes(), old_sums)
        self.assertEqual(list(self.root.glob(".inrelease-*")), [])

    def check_concurrent_preparation(self, *, before_checksum_rename: bool) -> None:
        self.root.mkdir()
        alias = self.directory / "cache-alias"
        alias.symlink_to(self.root, target_is_directory=True)
        first = self.lock
        second = json.loads(json.dumps(first))
        second["debian_snapshot"] = "20261126T023159Z"
        second["debian_inrelease_sha256"]["trixie-updates"] = "4" * 64
        request = local()
        original_sha = lockfile.sha256_file
        original_read_sums = inputs.read_root_sums
        original_replace = Path.replace
        first_base_ready = Event()
        second_checked_cache = Event()
        first_at_publication = Event()
        finish_first_roots = Event()
        finish_second_roots = Event()
        finish_publication = Event()

        def await_step(event: Event, description: str) -> None:
            self.assertTrue(event.wait(12), description)

        def fixture_sha(path):
            if path == inputs.HERE / "sources.json":
                return hashlib.sha256(json.dumps(request.lock).encode()).hexdigest()
            return original_sha(path)

        def run(lock, root, *flags):
            request.lock = lock
            try:
                inputs.main(["--root", str(root), *flags])
            except RuntimeError as error:
                return str(error)
            finally:
                if lock is second and not flags:
                    second_checked_cache.set()

        def prepare_roots(command, *, check, pass_fds):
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
            self.prepare_base(command, check=check, pass_fds=pass_fds)

        def pause_first_publication() -> None:
            first_at_publication.set()
            await_step(finish_publication, "waiting to publish the first cache")

        def read_sums(root):
            if not before_checksum_rename and request.lock is first:
                pause_first_publication()
            return original_read_sums(root)

        def replace(path, target):
            if (
                before_checksum_rename
                and path.name == "debian-inrelease.sha256"
                and request.lock is first
            ):
                pause_first_publication()
            return original_replace(path, target)

        with (
            mock.patch.object(lockfile, "read_lock", lambda: request.lock),
            mock.patch.object(lockfile, "sha256_file", fixture_sha),
            mock.patch.object(inputs.subprocess, "run", prepare_roots),
            mock.patch.object(inputs, "read_root_sums", read_sums),
            mock.patch.object(Path, "replace", replace),
            ThreadPoolExecutor(max_workers=2) as pool,
        ):
            try:
                first_result = pool.submit(run, first, self.root)
                await_step(first_base_ready, "waiting for the incomplete first cache")
                second_result = pool.submit(run, second, alias)
                await_step(second_checked_cache, "waiting for the second cache check")
                finish_first_roots.set()
                await_step(first_at_publication, "waiting for the first publication to pause")
                if before_checksum_rename:
                    during_publication = run(first, alias, "--verify")
                finish_second_roots.set()
                contender_error = second_result.result(timeout=12)
                finish_publication.set()
                self.assertIsNone(first_result.result(timeout=12))
            finally:
                finish_first_roots.set()
                finish_second_roots.set()
                finish_publication.set()

            request.lock = first
            policy = inputs.validate_lock(first)
            receipt = json.loads((self.root / "inputs.json").read_text())
            sums = self.root / "debian-inrelease.sha256"
            self.assertEqual(
                (
                    receipt["policy_sha256"],
                    (self.root / ".roots-policy").read_text().strip(),
                    original_sha(sums),
                ),
                (policy, policy, hashlib.sha256(inputs.inrelease_sums(first).encode()).hexdigest()),
                "receipt, roots policy and checksum record must all belong to the first lock",
            )
            self.assertEqual(
                {key: receipt[key] for key in first}, first, "receipt contains the wrong lock"
            )
            for name in inputs.ROOT_FILES:
                self.assertEqual((self.root / name).read_text(), f"{name} of policy {policy}\n")
            self.assertIsNone(run(first, self.root, "--verify"))
            self.assertIn("prepared input identities differ", run(second, alias, "--verify"))
            self.assertIn("input cache is busy", contender_error or "")
            if before_checksum_rename:
                self.assertIn("input cache is busy", during_publication or "")

    def test_concurrent_preparation_cannot_mix_roots_before_receipting(self) -> None:
        self.check_concurrent_preparation(before_checksum_rename=False)

    def test_concurrent_preparation_cannot_mix_checksums_before_rename(self) -> None:
        self.check_concurrent_preparation(before_checksum_rename=True)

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
        write(self.sources / "Vulkan-Loader/LICENSE.txt", "Loader notice\n")
        write(self.root / licences.IMAGE_NOTICE, "GNU General Public License\n")
        write(self.root / licences.RELAY_NOTICE, "Apache License\n")
        write(
            self.root / "var/lib/dpkg/status",
            "Package: bash\nStatus: install ok installed\nVersion: 5.2\nArchitecture: amd64\n\n"
            "Package: gap\nStatus: hold ok installed\nVersion: 2\nArchitecture: all\n\n"
            "Package: gone\nStatus: deinstall ok config-files\nVersion: 1\nArchitecture: amd64\n",
        )
        write(self.packages, licences.PACKAGE_HEADER + "\nbash\t5.2\tamd64\ngap\t2\tall\n")
        write(
            self.root / "usr/share/doc/bash/copyright",
            self.DEP5 + "\nFiles: *\nLicense: GPL-2.0-or-later or MIT\n",
        )
        # The prose looks named to the old regex and still ships verbatim.
        write(self.root / "usr/share/doc/gap/copyright", "License: Redistribution; copy; without\n")

    def test_licences_come_only_from_authoritative_short_fields(self) -> None:
        text = (
            self.DEP5
            + "\nFiles: *\nLicense: GPL-2.0-or-later or MIT\n\nLicense: BSD-3-Clause\n Text.\n"
        )
        self.assertEqual(
            licences.licence_names(text.encode()), "BSD-3-Clause; GPL-2.0-or-later OR MIT"
        )
        self.assertEqual(licences.licence_names(b"License: Redistribution; copy; without\n"), "")
        self.assertEqual(
            licences.licence_names(b"Original notice\nSPDX-License-Identifier: (MIT OR ISC)\n"), ""
        )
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

    def test_every_package_tuple_has_its_original_notice_and_optional_names(self) -> None:
        path = self.root / "usr/share/doc/gap/copyright"
        original = path.read_bytes()
        path.unlink()
        write(self.root / "usr/share/doc/shared/copyright", original.decode())
        path.symlink_to("/usr/share/doc/shared/copyright")
        licences.add_graphics_notices(self.receipt, self.sources)
        rows, notices = licences.inventory(self.root, self.packages)
        self.assertEqual(rows[0][:4], ("bash", "5.2", "amd64", "GPL-2.0-or-later OR MIT"))
        self.assertEqual(rows[1], ("gap", "2", "all", "", hashlib.sha256(original).hexdigest()))
        self.assertEqual(notices[rows[1][-1]], original)
        self.assertIn(
            (
                "mesa",
                self.pins["mesa"]["release_ref"],
                "-",
                "MIT",
                hashlib.sha256(b"Mesa notice\n").hexdigest(),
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
        licence_tsv, archive = self.root / "licences.tsv", self.root / "copyrights.tar.gz"
        components = licences.direct_records(licences.direct_rows(self.root))
        licences.write_inventory(licence_tsv, archive, rows, notices)
        licences.verify_inventory(self.packages, licence_tsv, archive, components)
        print(f"Fixture copyright archive: {archive.stat().st_size} bytes")
        for altered in ([rows[0], *rows[2:]], [(*rows[0][:3], "invented", rows[0][-1]), *rows[1:]]):
            licences.write_inventory(licence_tsv, archive, altered, notices)
            with self.assertRaisesRegex(ValueError, "differ"):
                licences.verify_inventory(self.packages, licence_tsv, archive, components)

    def test_a_package_missing_from_the_list_or_missing_its_notice_fails(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        path = self.root / "usr/share/doc/gap/copyright"
        path.unlink()
        with self.assertRaisesRegex(ValueError, "gap: no copyright file"):
            licences.inventory(self.root, self.packages)
        write(self.packages, licences.PACKAGE_HEADER + "\nbash\t5.2\tamd64\n")
        with self.assertRaisesRegex(ValueError, "differs from the installed dpkg status"):
            licences.inventory(self.root, self.packages)

    def test_candidate_inventory_has_no_installer_or_pending_licence(self) -> None:
        licences.add_graphics_notices(self.receipt, self.sources)
        output = self.root / "licences.tsv"
        archive = self.root / "copyrights.tar.gz"
        manifest = self.root / "candidate-manifest.json"
        subprocess.run(
            [
                sys.executable,
                "-B",
                str(ROOT / PRODUCER / "licences.py"),
                "--root",
                str(self.root),
                "--packages",
                str(self.packages),
                "--output",
                str(output),
                "--copyrights",
                str(archive),
                "--candidate-manifest",
                str(manifest),
            ],
            check=True,
            capture_output=True,
            timeout=15,
        )
        self.assertEqual(json.loads(manifest.read_text()), {"pending_licences": []})
        self.assertNotIn(licences.INSTALLER_ROW, output.read_text())

    def test_notice_and_version_cannot_be_forged_in_the_receipt(self) -> None:
        for _, pin, _, directory, notice, _ in licences.GRAPHICS:
            repository = self.sources / directory
            subprocess.run(["git", "init", "-q", str(repository)], check=True, timeout=10)
            subprocess.run(
                ["git", "-C", str(repository), "add", "--", notice], check=True, timeout=10
            )
            tree = subprocess.check_output(
                ["git", "-C", str(repository), "write-tree"], text=True, timeout=10
            )
            self.pins[pin]["base_commit"] = tree.strip()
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
            (prepared / "inputs.json").write_text(
                json.dumps(
                    {
                        **lockfile.read_lock(),
                        "payloads": [
                            {
                                "url": "https://example.invalid/pkg.zip",
                                "file": str(prepared / "graphics-archives/pkg.zip"),
                                "sha256": "11" * 32,
                            }
                        ],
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
            receipt.write_text("{}")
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
        self.assertEqual(recorded["vulkan_runtime"]["mesa"]["patched_tree"], "0" * 40)
        self.assertEqual(
            recorded["vulkan_runtime_receipt_sha256"], hashlib.sha256(b"{}").hexdigest()
        )
        self.assertEqual(
            recorded["payloads"],
            [{"url": "https://example.invalid/pkg.zip", "file": "pkg.zip", "sha256": "11" * 32}],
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
        self.layout.write_text(f"{storage.DATA_LAYOUT}\n")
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
        self.frames = self.enterContext(mock.patch.object(storage, "emit"))
        self.enterContext(mock.patch.object(storage, "MOUNTINFO", self.mountinfo))
        self.enterContext(mock.patch.object(storage, "DATA", self.data))
        self.enterContext(mock.patch.object(storage, "RUNTIME", directory))
        self.bind_var = self.enterContext(mock.patch.object(storage, "bind_user_var"))
        self.bind_homes = self.enterContext(mock.patch.object(storage, "bind_persistent"))
        self.enterContext(mock.patch.object(storage.subprocess, "run", self.run_tool))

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
            self.layout.write_bytes((initial_root / storage.LAYOUT_FILE).read_bytes())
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
        self.assertEqual(self.layout.read_text(), f"{storage.DATA_LAYOUT}\n")

    def test_interrupted_format_with_a_clean_empty_filesystem_finishes(self) -> None:
        self.layout.unlink()
        (self.data / "lost+found").mkdir()
        storage.prepare()
        self.assertEqual(self.layout.read_text(), f"{storage.DATA_LAYOUT}\n")
        self.assertNotIn("mkfs.ext4", [command[0] for command in self.commands])
        self.bind_homes.assert_called_once()

    def test_empty_filesystem_without_formatter_evidence_is_refused(self) -> None:
        self.layout.unlink()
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
        for marker in (None, "1\n", "2\n", "4\n"):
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
            ("a newer layout", f"{storage.DATA_LAYOUT + 1}\n", "newer-disk"),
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
                self.layout.write_text(f"{storage.DATA_LAYOUT}\n")
                self.mountinfo.write_text("")
                self.assertEqual(
                    self.refused_through_main(),
                    ["DECKARIUM disk-growth refused", "DECKARIUM boot-error disk-unreadable"],
                    "a disk that cannot be read is not one that needs repair",
                )
                self.assertEqual(self.layout.read_bytes(), f"{storage.DATA_LAYOUT}\n".encode())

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
        self.assertEqual(storage.settle_layout(self.data, unfinished=True), 0)
        self.assertEqual((self.data / ".layout").read_text(), f"{storage.DATA_LAYOUT}\n")
        self.assertEqual(storage.settle_layout(self.data), storage.DATA_LAYOUT)

    def test_a_disk_of_a_newer_layout_is_refused_untouched(self) -> None:
        (self.data / ".layout").write_text(f"{storage.DATA_LAYOUT + 1}\n")
        with self.assertRaisesRegex(RuntimeError, "newer version"):
            storage.settle_layout(self.data)
        self.assertEqual((self.data / ".layout").read_text(), f"{storage.DATA_LAYOUT + 1}\n")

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
        (var / "lib/dpkg").mkdir(parents=True)
        (var / "lib/dpkg/status").write_text("x")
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
        self.assertFalse(any("dpkg" in " ".join(command) for command in self.commands))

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
        for text, expected in (
            (f"{storage.DATA_LAYOUT + 1}\n", "newer version"),
            (f"{storage.DATA_LAYOUT}\n", None),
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
                        self.assertEqual(storage.settle_layout(self.data), storage.DATA_LAYOUT)
                self.assertEqual(marker.read_text(), text)

    def test_a_layout_record_that_cannot_be_read_and_a_home_that_cannot_be_found_stop_the_boot(
        self,
    ) -> None:
        self.stage()
        marker = self.data / ".layout"
        marker.write_text(f"{storage.DATA_LAYOUT + 1}\n")
        denied = OSError(errno.EIO, "Input/output error")
        with (
            mock.patch.object(Path, "read_text", side_effect=denied),
            self.assertRaises(storage.DiskUnreadable),
        ):
            storage.settle_layout(self.data)
        self.assertEqual(marker.read_text(), f"{storage.DATA_LAYOUT + 1}\n")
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
        with self.layout_record_full(), self.assertRaises(OSError):
            storage.settle_layout(self.data, unfinished=True)
        self.assertFalse((self.data / ".layout").exists())
        self.assertFalse((self.data / "home").exists())

    def test_the_layout_refusals_still_stop_the_boot_on_a_full_disk(self) -> None:
        self.stage()
        with self.layout_record_full():
            (self.data / ".layout").write_text(f"{storage.DATA_LAYOUT + 1}\n")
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


if __name__ == "__main__":
    unittest.main()
