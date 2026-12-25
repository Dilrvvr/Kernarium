#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The guest Vulkan runtime tools handle an Arch root beside the Debian one.

The `arch` layout keeps the libraries in usr/lib and reads pacman's database
where the `debian` layout uses usr/lib/<triplet> and dpkg's. The tools run on
synthetic roots with recorded commands; the Debian layout's profile and receipt
shape are checked unchanged.
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
VULKAN = ROOT / "tools/rootfs/vulkan"
TRIPLET = "x86_64-linux-gnu"
I386_TRIPLET = "i386-linux-gnu"


def load_tool(name: str, relative: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / relative)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


stage_runtime = load_tool("uml_vulkan_arch_stage_runtime", "tools/rootfs/vulkan/stage-runtime.py")
importer = load_tool("uml_vulkan_arch_install_runtime", "tools/rootfs/vulkan/install-runtime.py")
runtime_build = load_tool("uml_vulkan_arch_build_runtime", "tools/rootfs/vulkan/build-runtime.py")
sealer = stage_runtime.sealer


def write(path: Path, content: bytes | str = b"x") -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content.encode() if isinstance(content, str) else content)
    return path


def add_package(
    root: Path,
    name: str,
    version: str,
    files: list[str],
    *,
    backup: tuple[str, ...] = (),
    directory: str | None = None,
    desc: str | None = None,
) -> Path:
    """One entry of an Arch root's pacman database, as pacman lays it out."""
    local = root / "var/lib/pacman/local"
    write(local / "ALPM_DB_VERSION", "9\n")
    entry = local / (directory or f"{name}-{version}")
    entry.mkdir(parents=True)
    write(
        entry / "desc",
        desc
        if desc is not None
        else f"%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%ARCH%\nx86_64\n\n",
    )
    listing = "%FILES%\n" + "".join(f"{path}\n" for path in files) + "\n"
    if backup:
        listing += "%BACKUP%\n" + "".join(f"{path}\t{'0' * 32}\n" for path in backup) + "\n"
    write(entry / "files", listing)
    return entry


def merged_usr_links(root: Path) -> None:
    """The links an Arch root has: /lib, /lib64, /bin and /sbin into usr."""
    for link, target in (
        ("lib", "usr/lib"),
        ("lib64", "usr/lib"),
        ("bin", "usr/bin"),
        ("sbin", "usr/bin"),
        ("usr/lib64", "lib"),
        ("usr/sbin", "bin"),
    ):
        (root / link).parent.mkdir(parents=True, exist_ok=True)
        (root / link).symlink_to(target)


def arch_root(root: Path) -> Path:
    """An Arch base root: glibc and zstd installed, plus a library nothing owns."""
    root.mkdir(parents=True, exist_ok=True)
    (root / "usr/lib").mkdir(parents=True)
    (root / "usr/bin").mkdir(parents=True)
    merged_usr_links(root)
    for name in ("libc.so.6", "libm.so.6", "ld-linux-x86-64.so.2"):
        write(root / "usr/lib" / name, f"glibc {name}")
    write(root / "usr/lib/libzstd.so.1", "zstd")
    write(root / "usr/lib/libmystery.so.1", "no package owns this")
    write(root / "etc/os-release", 'NAME="Arch Linux"\nPRETTY_NAME="Arch Linux"\nID=arch\n')
    add_package(
        root,
        "glibc",
        "2.42-1",
        [
            "usr/",
            "usr/lib/",
            "usr/lib/ld-linux-x86-64.so.2",
            "usr/lib/libc.so.6",
            "usr/lib/libm.so.6",
            "usr/lib64",
            "etc/",
            "etc/ld.so.conf",
        ],
        backup=("etc/ld.so.conf",),
    )
    add_package(root, "zstd", "1.5.7-3", ["usr/", "usr/lib/", "usr/lib/libzstd.so.1"])
    add_package(root, "filesystem", "2025.05.03-1", ["usr/", "usr/lib/", "usr/bin/"])
    return root


def add_lib32(root: Path) -> Path:
    """lib32-glibc beside the Arch root's own: usr/lib32, and the loader's name in usr/lib."""
    for name in ("libc.so.6", "ld-linux.so.2"):
        write(root / "usr/lib32" / name, f"lib32-glibc {name}")
    (root / "usr/lib/ld-linux.so.2").symlink_to("../lib32/ld-linux.so.2")
    add_package(
        root,
        "lib32-glibc",
        "2.42-1",
        [
            "usr/",
            "usr/lib/",
            "usr/lib/ld-linux.so.2",
            "usr/lib32/",
            "usr/lib32/ld-linux.so.2",
            "usr/lib32/libc.so.6",
        ],
    )
    return root


def debian_root(root: Path) -> Path:
    """A Debian base root with libc6 and an ld.so reached through /lib64."""
    root.mkdir(parents=True, exist_ok=True)
    (root / f"usr/lib/{TRIPLET}").mkdir(parents=True)
    (root / "usr/bin").mkdir(parents=True)
    for link, target in (
        ("lib", "usr/lib"),
        ("lib64", "usr/lib64"),
        ("bin", "usr/bin"),
        ("sbin", "usr/bin"),
    ):
        (root / link).symlink_to(target)
    for name in ("libc.so.6", "ld-linux-x86-64.so.2"):
        write(root / f"usr/lib/{TRIPLET}" / name, f"libc6 {name}")
    (root / "usr/lib64").mkdir()
    (root / "usr/lib64/ld-linux-x86-64.so.2").symlink_to(f"../lib/{TRIPLET}/ld-linux-x86-64.so.2")
    write(root / "etc/os-release", 'PRETTY_NAME="Debian GNU/Linux 13 (trixie)"\n')
    write(
        root / "var/lib/dpkg/status",
        "Package: libc6\nStatus: install ok installed\nArchitecture: amd64\n"
        "Version: 2.41-12\n\nPackage: other\nStatus: install ok installed\n"
        "Architecture: amd64\nVersion: 1\n",
    )
    write(
        root / "var/lib/dpkg/info/libc6:amd64.list",
        f"/.\n/usr/lib/{TRIPLET}/libc.so.6\n/usr/lib/{TRIPLET}/ld-linux-x86-64.so.2\n",
    )
    return root


def readlink_f(root: Path, path: str) -> str:
    """What `chroot ROOT readlink -f PATH` prints."""
    pending = [part for part in path.split("/") if part]
    resolved: list[str] = []
    hops = 0
    while pending:
        part = pending.pop(0)
        if part == ".":
            continue
        if part == "..":
            if resolved:
                resolved.pop()
            continue
        if root.joinpath(*resolved, part).is_symlink():
            hops += 1
            assert hops < 40, path
            target = os.readlink(root.joinpath(*resolved, part))
            if target.startswith("/"):
                resolved = []
            pending = [piece for piece in target.split("/") if piece] + pending
        else:
            resolved.append(part)
    return "/" + "/".join(resolved)


class GuestCommands:
    """Stand-ins for `sealer.run` and `sealer.output` that answer for a synthetic guest."""

    def __init__(self, ldd_text) -> None:
        self.ldd_text = ldd_text
        self.commands: list[list[str]] = []

    def run(self, arguments, *, check=True, capture=True, input_bytes=None, env=None):
        command = [str(argument) for argument in arguments]
        self.commands.append(command)
        stdout = b""
        if command[0] == "systemd-detect-virt":
            stdout = b"none\n"
        elif command[0] == "chroot" and command[2:3] == ["/usr/bin/ldd"]:
            stdout = self.ldd_text(command[3]).encode()
        return subprocess.CompletedProcess(command, 0, stdout, b"")

    def output(self, arguments, *, env=None) -> str:
        command = [str(argument) for argument in arguments]
        self.commands.append(command)
        if command[0] == "chroot" and command[2:4] == ["/usr/bin/readlink", "-f"]:
            return readlink_f(Path(command[1]), command[4])
        return "tool 1.0\nsecond line"


class ArchProfile(unittest.TestCase):
    def test_every_path_is_under_usr_lib_with_no_triplet_directory(self) -> None:
        profile = sealer.architecture_profile("amd64", "arch")
        self.assertEqual(profile["layout"], "arch")
        self.assertEqual(profile["triplet"], TRIPLET)
        self.assertEqual(profile["libdir"], "lib")
        self.assertEqual(profile["guest_libraries"], "/usr/lib")
        text = json.dumps(
            {key: value for key, value in profile.items() if key != "triplet"}, default=sorted
        )
        self.assertNotIn(TRIPLET, text)
        for name in ("mesa_elf_stage_files", "loader_stage"):
            self.assertTrue(profile[name], name)
            self.assertTrue(all(path.startswith("usr/lib/") for path in profile[name]), name)
        self.assertTrue(
            all(path.startswith(("usr/lib/", "usr/share/")) for path in profile["mesa_stage_files"])
        )
        self.assertTrue(all(path.startswith("usr/lib/") for path in profile["mesa_stage_symlinks"]))
        self.assertTrue(all(path.startswith("usr/lib/") for path in profile["mesa_guest_symlinks"]))
        self.assertTrue(all(path.startswith("/usr/lib/") for path in profile["loader_symlinks"]))
        self.assertTrue(profile["loader_runtime"].startswith("/usr/lib/"))
        self.assertTrue(all(path.startswith("/usr/lib/") for path in profile["closure_consumers"]))

    def test_the_build_options_install_into_lib(self) -> None:
        profile = sealer.architecture_profile("amd64", "arch")
        self.assertIn("--libdir=lib", profile["mesa_options"])
        self.assertEqual(
            [option for option in profile["mesa_options"] if option.startswith("--libdir")],
            ["--libdir=lib"],
        )
        self.assertEqual(profile["mesa_build_options"]["libdir"], "lib")
        self.assertIn("-DCMAKE_INSTALL_LIBDIR=lib", profile["loader_options"])

    def test_it_differs_from_debian_only_in_the_library_directory(self) -> None:
        debian = sealer.architecture_profile("amd64", "debian")
        arch = sealer.architecture_profile("amd64", "arch")

        def renamed(value):
            if isinstance(value, str):
                return value.replace(f"lib/{TRIPLET}", "lib")
            if isinstance(value, dict):
                return {renamed(key): renamed(item) for key, item in value.items()}
            if isinstance(value, (list, tuple, set, frozenset)):
                return type(value)(renamed(item) for item in value)
            return value

        self.assertEqual(debian.keys(), arch.keys())
        for name in debian:
            if name != "layout":
                self.assertEqual(renamed(debian[name]), arch[name], name)

    def test_the_second_architecture_has_a_layout_too(self) -> None:
        profile = sealer.architecture_profile("arm64", "arch")
        self.assertEqual(profile["triplet"], "aarch64-linux-gnu")
        self.assertEqual(profile["guest_libraries"], "/usr/lib")
        self.assertEqual(profile["elf_machine"], "AArch64")

    def test_i386_beside_amd64_keeps_its_libraries_in_lib32(self) -> None:
        profile = sealer.architecture_profile("i386", "arch")
        amd64 = sealer.architecture_profile("amd64", "arch")
        self.assertEqual(profile["libdir"], "lib32")
        self.assertEqual(profile["guest_libraries"], "/usr/lib32")
        self.assertEqual(profile["elf_machine"], "Intel 80386")
        self.assertIn("--libdir=lib32", profile["mesa_options"])
        self.assertEqual(profile["mesa_build_options"]["libdir"], "lib32")
        self.assertEqual(profile["mesa_runtime_files"], profile["mesa_elf_stage_files"])
        self.assertTrue(
            all(path.startswith("usr/lib32/") for path in profile["mesa_runtime_files"])
        )
        self.assertEqual(
            {Path(path).name for path in profile["mesa_runtime_files"]},
            {Path(path).name for path in amd64["mesa_elf_stage_files"]},
        )
        # Meson installs the same data files for i386; the amd64 runtime brings them.
        self.assertEqual(
            profile["mesa_shared_files"],
            {path for path in amd64["mesa_stage_files"] if path.startswith("usr/share/")},
        )
        self.assertIn("usr/share/vulkan/icd.d/virtio_icd.json", profile["mesa_shared_files"])
        self.assertTrue(
            all(path.startswith("usr/lib32/") for path in profile["mesa_guest_symlinks"])
        )
        self.assertFalse(profile["builds_loader"])
        self.assertEqual(
            [
                profile["loader_stage"],
                profile["loader_runtime"],
                profile["loader_symlinks"],
                profile["loader_options"],
            ],
            [set(), None, {}, ()],
        )
        self.assertTrue(
            all(path.startswith("/usr/lib32/") for path in profile["closure_consumers"])
        )
        self.assertFalse([path for path in profile["closure_consumers"] if "/libvulkan.so" in path])
        self.assertEqual(len(profile["closure_consumers"]), len(amd64["closure_consumers"]) - 1)

    def test_i386_is_built_as_amd64_is_but_for_the_cross_compiler_and_spirv_tools(self) -> None:
        profile = sealer.architecture_profile("i386", "arch")
        amd64 = sealer.architecture_profile("amd64", "arch")
        self.assertEqual(
            list(profile["mesa_options"]),
            [option.replace("--libdir=lib", "--libdir=lib32") for option in amd64["mesa_options"]]
            + ["-Dspirv-tools=disabled"],
        )
        self.assertEqual(
            profile["mesa_build_options"],
            {**amd64["mesa_build_options"], "libdir": "lib32", "spirv-tools": "disabled"},
        )
        self.assertIsNone(amd64["cross_file"])
        self.assertTrue(amd64["builds_loader"])
        self.assertEqual(amd64["mesa_runtime_files"], amd64["mesa_stage_files"])
        self.assertEqual(amd64["mesa_shared_files"], set())
        for line in (
            "c = ['gcc', '-m32']",
            "cpp = ['g++', '-m32']",
            "cpu_family = 'x86'",
            "pkg_config_libdir = ['/usr/lib32/pkgconfig', '/usr/share/pkgconfig']",
        ):
            self.assertIn(line, profile["cross_file"].splitlines())

    def test_a_debian_i386_root_still_builds_natively_with_its_loader(self) -> None:
        profile = sealer.architecture_profile("i386")
        self.assertEqual(profile["libdir"], f"lib/{I386_TRIPLET}")
        self.assertIsNone(profile["cross_file"])
        self.assertTrue(profile["builds_loader"])
        self.assertEqual(profile["mesa_runtime_files"], profile["mesa_stage_files"])
        self.assertNotIn("spirv-tools", profile["mesa_build_options"])
        self.assertEqual(profile["loader_runtime"], f"/usr/lib/{I386_TRIPLET}/libvulkan.so.1.4.363")

    def test_any_other_layout_fails(self) -> None:
        for layout in ("ubuntu", "", "Arch", None):
            with (
                self.subTest(layout=layout),
                self.assertRaisesRegex(sealer.SealError, "unknown guest library layout"),
            ):
                sealer.architecture_profile("amd64", layout)

    def test_the_debian_profile_is_the_multiarch_one(self) -> None:
        profile = sealer.architecture_profile("amd64")
        self.assertEqual(profile, sealer.architecture_profile("amd64", "debian"))
        self.assertEqual(profile["layout"], "debian")
        self.assertEqual(profile["libdir"], f"lib/{TRIPLET}")
        self.assertEqual(profile["guest_libraries"], f"/usr/lib/{TRIPLET}")
        self.assertIn(f"--libdir=lib/{TRIPLET}", profile["mesa_options"])
        self.assertIn(f"-DCMAKE_INSTALL_LIBDIR=lib/{TRIPLET}", profile["loader_options"])
        self.assertIn(f"usr/lib/{TRIPLET}/libvulkan_virtio.so", profile["mesa_stage_files"])
        self.assertEqual(profile["loader_runtime"], f"/usr/lib/{TRIPLET}/libvulkan.so.1.4.363")
        self.assertEqual(sealer.DEFAULT_LAYOUT, "debian")
        self.assertEqual(sealer.LAYOUTS, ("debian", "arch"))
        self.assertEqual(sealer.ARCHITECTURE, sealer.architecture_profile("arm64", "debian"))

    def test_the_importer_and_builder_know_the_same_layouts(self) -> None:
        self.assertEqual(importer.LAYOUTS, sealer.LAYOUTS)
        self.assertEqual(importer.DEFAULT_LAYOUT, sealer.DEFAULT_LAYOUT)
        parsed = stage_runtime.parse_arguments(self.arguments("--layout", "arch"))
        self.assertEqual(parsed.layout, "arch")
        self.assertEqual(stage_runtime.parse_arguments(self.arguments()).layout, "debian")
        parsed = runtime_build.parse_arguments(
            [
                "--sources",
                "s",
                "--work-root",
                "w",
                "--runtime-root",
                "r",
                "--receipt",
                "c",
                "--closure-root",
                "z",
                "--layout",
                "arch",
            ]
        )
        self.assertEqual(parsed.layout, "arch")

    @staticmethod
    def arguments(*extra: str) -> list[str]:
        return [
            "--work-root",
            "w",
            "--runtime-root",
            "r",
            "--receipt",
            "c",
            "--closure-root",
            "z",
            *extra,
        ]

    def test_the_command_lines_refuse_another_layout(self) -> None:
        for parse in (
            lambda: stage_runtime.parse_arguments(self.arguments("--layout", "ubuntu")),
            lambda: runtime_build.parse_arguments(
                [
                    "--sources",
                    "s",
                    "--work-root",
                    "w",
                    "--runtime-root",
                    "r",
                    "--receipt",
                    "c",
                    "--closure-root",
                    "z",
                    "--layout",
                    "ubuntu",
                ]
            ),
            lambda: importer.parse_arguments(
                ["--source", "s", "--receipt", "r", "--root", "t", "--layout", "ubuntu"]
            ),
        ):
            with contextlib.redirect_stderr(io.StringIO()) as stderr, self.assertRaises(SystemExit):
                parse()
            self.assertIn("invalid choice: 'ubuntu'", stderr.getvalue())
        for layout in sealer.LAYOUTS:
            parsed = importer.parse_arguments(
                ["--source", "s", "--receipt", "r", "--root", "t", "--layout", layout]
            )
            self.assertEqual(parsed.layout, layout)
        self.assertIsNone(
            importer.parse_arguments(["--source", "s", "--receipt", "r", "--root", "t"]).layout
        )


class LoaderCache(unittest.TestCase):
    """The Vulkan-Loader configure cache that the stage check reads."""

    HEADERS = Path("/graphics/work/stage/vulkan-headers")

    def cache(self, libdir_entry: str) -> str:
        return (
            "\n".join(
                (
                    "BUILD_TESTS:BOOL=OFF",
                    "CMAKE_BUILD_TYPE:STRING=Release",
                    libdir_entry,
                    "CMAKE_INSTALL_PREFIX:PATH=/usr",
                    "UPDATE_DEPS:BOOL=OFF",
                    f"VULKAN_HEADERS_INSTALL_DIR:UNINITIALIZED={self.HEADERS}",
                )
            )
            + "\n"
        )

    def missing(self, layout: str, libdir_entry: str) -> str | None:
        profile = sealer.architecture_profile("amd64", layout)
        return sealer.loader_cache_missing(self.cache(libdir_entry), profile, self.HEADERS)

    def test_a_typed_or_an_untyped_command_line_value_is_recorded(self) -> None:
        for layout, libdir in (("arch", "lib"), ("debian", f"lib/{TRIPLET}")):
            for kind in ("PATH", "UNINITIALIZED"):
                with self.subTest(layout=layout, kind=kind):
                    self.assertIsNone(self.missing(layout, f"CMAKE_INSTALL_LIBDIR:{kind}={libdir}"))

    def test_another_library_directory_is_refused(self) -> None:
        self.assertEqual(
            self.missing("arch", f"CMAKE_INSTALL_LIBDIR:PATH=lib/{TRIPLET}"),
            "CMAKE_INSTALL_LIBDIR:PATH=lib",
        )
        self.assertEqual(
            self.missing("arch", "CMAKE_INSTALL_LIBDIR:PATH=lib64"), "CMAKE_INSTALL_LIBDIR:PATH=lib"
        )
        self.assertEqual(
            self.missing("debian", "CMAKE_INSTALL_LIBDIR:PATH=lib"),
            f"CMAKE_INSTALL_LIBDIR:PATH=lib/{TRIPLET}",
        )

    def test_a_missing_option_is_named(self) -> None:
        profile = sealer.architecture_profile("amd64", "arch")
        cache = self.cache("CMAKE_INSTALL_LIBDIR:UNINITIALIZED=lib").replace(
            "UPDATE_DEPS:BOOL=OFF\n", ""
        )
        self.assertEqual(
            sealer.loader_cache_missing(cache, profile, self.HEADERS), "UPDATE_DEPS:BOOL=OFF"
        )


class ToolchainRecord(unittest.TestCase):
    def record(self, layout: str | None, os_release: str) -> dict[str, str]:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        guest = GuestCommands(lambda consumer: "")
        with (
            mock.patch.object(sealer, "OS_RELEASE", write(directory / "os-release", os_release)),
            mock.patch.object(sealer, "run", guest.run),
            mock.patch.object(sealer, "output", guest.output),
        ):
            if layout is None:
                return sealer.toolchain_record("amd64")
            return sealer.toolchain_record("amd64", layout)

    def test_an_arch_record_never_says_debian(self) -> None:
        for os_release in ('PRETTY_NAME="Arch Linux"\n', "ID=arch\n"):
            with self.subTest(os_release=os_release):
                record = self.record("arch", os_release)
                self.assertEqual(record["container_or_vm"], "native-amd64-arch-none")
                self.assertNotIn("debian", json.dumps(record).lower())
        self.assertEqual(self.record("arch", "ID=arch\n")["os"], "Arch amd64")

    def test_a_debian_record_is_what_it_was(self) -> None:
        for layout in (None, "debian"):
            with self.subTest(layout=layout):
                record = self.record(layout, 'PRETTY_NAME="Debian GNU/Linux 13 (trixie)"\n')
                self.assertEqual(record["container_or_vm"], "native-amd64-debian-none")
                self.assertEqual(record["os"], "Debian GNU/Linux 13 (trixie)")
        self.assertEqual(self.record(None, "ID=debian\n")["os"], "Debian amd64")


class PacmanDatabase(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()

    def test_a_version_is_read_for_each_name_asked_for(self) -> None:
        add_package(self.root, "glibc", "2.42+r17+gdf6fbcc7-1", ["usr/lib/libc.so.6"])
        add_package(self.root, "python-setuptools", "1:80.9.0-2", ["usr/"])
        add_package(self.root, "zstd", "1.5.7-3", ["usr/lib/libzstd.so.1"])
        self.assertEqual(
            sealer.parse_pacman_local(self.root, {"glibc", "python-setuptools"}),
            {"glibc": "2.42+r17+gdf6fbcc7-1", "python-setuptools": "1:80.9.0-2"},
        )
        self.assertEqual(sealer.parse_pacman_local(self.root, set()), {})

    def test_a_package_that_is_not_installed_is_an_incomplete_inventory(self) -> None:
        add_package(self.root, "glibc", "2.42-1", [])
        with self.assertRaisesRegex(sealer.SealError, "base package inventory is incomplete"):
            sealer.parse_pacman_local(self.root, {"glibc", "zstd"})

    def test_a_root_without_a_database_has_none_to_read(self) -> None:
        for read in (
            lambda: sealer.parse_pacman_local(self.root, set()),
            lambda: stage_runtime.pacman_owners(self.root),
        ):
            with self.assertRaisesRegex(sealer.SealError, "no pacman database"):
                read()

    def test_each_file_is_owned_at_its_absolute_path(self) -> None:
        add_package(
            self.root,
            "glibc",
            "2.42-1",
            [
                "etc/",
                "etc/ld.so.conf",
                "usr/",
                "usr/lib/",
                "usr/lib/libc.so.6",
                "usr/lib/libm.so.6",
            ],
            backup=("etc/ld.so.conf",),
        )
        add_package(self.root, "zstd", "1.5.7-3", ["usr/", "usr/lib/", "usr/lib/libzstd.so.1"])
        add_package(self.root, "base", "3-3", [])
        self.assertEqual(
            stage_runtime.pacman_owners(self.root),
            {
                "/etc/ld.so.conf": "glibc",
                "/usr/lib/libc.so.6": "glibc",
                "/usr/lib/libm.so.6": "glibc",
                "/usr/lib/libzstd.so.1": "zstd",
            },
        )

    def test_a_file_two_packages_claim_is_a_corrupt_database(self) -> None:
        add_package(self.root, "one", "1-1", ["usr/lib/libshared.so"])
        add_package(self.root, "two", "1-1", ["usr/lib/libshared.so"])
        with self.assertRaisesRegex(sealer.SealError, "claimed by both one and two"):
            stage_runtime.pacman_owners(self.root)

    def test_a_package_installed_twice_is_a_corrupt_database(self) -> None:
        add_package(self.root, "glibc", "2.42-1", [])
        add_package(self.root, "glibc", "2.41-3", [])
        with self.assertRaisesRegex(sealer.SealError, "installs glibc twice"):
            sealer.parse_pacman_local(self.root, {"glibc"})

    def test_a_listed_path_must_be_relative_and_normalized(self) -> None:
        for path in (
            "/usr/lib/libc.so.6",
            "usr/../etc/shadow",
            "usr//lib/libc.so.6",
            "./usr/lib/libc.so.6",
        ):
            with self.subTest(path=path):
                root = self.root / str(abs(hash(path)))
                add_package(root, "glibc", "2.42-1", [path])
                with self.assertRaisesRegex(sealer.SealError, "unnormalized path"):
                    stage_runtime.pacman_owners(root)

    def test_a_malformed_entry_is_refused(self) -> None:
        cases = {
            "a name that differs from its directory": dict(
                directory="glibc-2.41-1", desc="%NAME%\nglibc\n\n%VERSION%\n2.42-1\n\n"
            ),
            "a name that is not a package name": dict(
                directory="-x-1-1", desc="%NAME%\n-x\n\n%VERSION%\n1-1\n\n"
            ),
            "a name with a path in it": dict(
                directory="a-1-1", desc="%NAME%\n../a\n\n%VERSION%\n1-1\n\n"
            ),
            "a version without a release": dict(
                directory="glibc-2.42", desc="%NAME%\nglibc\n\n%VERSION%\n2.42\n\n"
            ),
            "no version": dict(directory="glibc-2.42-1", desc="%NAME%\nglibc\n\n"),
            "two names": dict(
                directory="glibc-2.42-1", desc="%NAME%\nglibc\nother\n\n%VERSION%\n2.42-1\n\n"
            ),
            "a repeated section": dict(
                directory="glibc-2.42-1",
                desc="%NAME%\nglibc\n\n%VERSION%\n2.42-1\n\n%NAME%\nglibc\n\n",
            ),
            "a line outside a section": dict(
                directory="glibc-2.42-1", desc="stray\n%NAME%\nglibc\n\n%VERSION%\n2.42-1\n\n"
            ),
        }
        for label, entry in cases.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                add_package(root, "glibc", "2.42-1", [], **entry)
                with self.assertRaises(sealer.SealError):
                    sealer.parse_pacman_local(root, {"glibc"})

    def test_a_database_file_must_be_a_regular_file(self) -> None:
        entry = add_package(self.root, "glibc", "2.42-1", ["usr/lib/libc.so.6"])
        elsewhere = write(self.root / "elsewhere", "%FILES%\nusr/lib/libc.so.6\n\n")
        (entry / "files").unlink()
        (entry / "files").symlink_to(elsewhere)
        with self.assertRaisesRegex(sealer.SealError, "not a regular file"):
            stage_runtime.pacman_owners(self.root)
        (entry / "files").unlink()
        (entry / "files").mkdir()
        with self.assertRaisesRegex(sealer.SealError, "not a regular file"):
            stage_runtime.pacman_owners(self.root)
        (entry / "files").rmdir()
        with self.assertRaisesRegex(sealer.SealError, "not a regular file"):
            stage_runtime.pacman_owners(self.root)
        write(entry / "files", "%FILES%\nusr/lib/libc.so.6\n\n")
        (entry / "desc").unlink()
        (entry / "desc").symlink_to(elsewhere)
        with self.assertRaisesRegex(sealer.SealError, "not a regular file"):
            sealer.parse_pacman_local(self.root, {"glibc"})

    def test_a_database_entry_must_be_a_directory(self) -> None:
        add_package(self.root, "glibc", "2.42-1", [])
        write(self.root / "var/lib/pacman/local/stray", "x")
        with self.assertRaisesRegex(sealer.SealError, "entry is not a directory"):
            sealer.parse_pacman_local(self.root, {"glibc"})

    def test_a_symlinked_database_is_refused(self) -> None:
        elsewhere = self.root / "elsewhere"
        add_package(elsewhere, "glibc", "2.42-1", ["usr/lib/libc.so.6"])
        for relative in ("var/lib/pacman/local", "var/lib/pacman", "var"):
            with self.subTest(relative=relative), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary).resolve()
                (root / relative).parent.mkdir(parents=True, exist_ok=True)
                (root / relative).symlink_to(elsewhere / relative)
                for read in (
                    lambda root=root: sealer.parse_pacman_local(root, {"glibc"}),
                    lambda root=root: stage_runtime.pacman_owners(root),
                ):
                    with self.assertRaisesRegex(sealer.SealError, "no pacman database"):
                        read()


class ArchClosure(unittest.TestCase):
    """The closure of an Arch root is resolved through its /lib64 and /usr/lib64 links."""

    LDD = (
        "\tlinux-vdso.so.1 (0x00007ffc1d5f0000)\n"
        "\tlibzstd.so.1 => /usr/lib/libzstd.so.1 (0x00007f0000300000)\n"
        "\tlibc.so.6 => /usr/lib/libc.so.6 (0x00007f0000100000)\n"
        "\t/lib64/ld-linux-x86-64.so.2 => /usr/lib64/ld-linux-x86-64.so.2 (0x00007f0000500000)\n"
    )

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.root = arch_root(self.directory / "root")

    def closure(self, ldd: str) -> list[dict]:
        guest = GuestCommands(lambda consumer: ldd)
        with (
            mock.patch.object(sealer, "run", guest.run),
            mock.patch.object(sealer, "output", guest.output),
        ):
            return sealer.dynamic_closure(self.root, ["/usr/lib/libvulkan_virtio.so"])

    def test_a_loader_reached_through_lib64_is_found_at_its_usr_lib_path(self) -> None:
        write(self.root / "usr/lib/libvulkan_virtio.so", "driver")
        for ldd in (
            self.LDD,
            self.LDD.replace(
                "/lib64/ld-linux-x86-64.so.2 => /usr/lib64/ld-linux-x86-64.so.2",
                "/lib64/ld-linux-x86-64.so.2",
            ),
        ):
            with self.subTest(ldd=ldd.splitlines()[-1]):
                closure = self.closure(ldd)
                resolved = {record["resolved_path"] for record in closure}
                self.assertEqual(
                    resolved,
                    {
                        "/usr/lib/libzstd.so.1",
                        "/usr/lib/libc.so.6",
                        "/usr/lib/ld-linux-x86-64.so.2",
                    },
                )
                external, packages = stage_runtime.closure_base(self.root, "arch", closure, set())
                self.assertEqual(external, sorted(resolved))
                self.assertEqual(packages, {"glibc": "2.42-1", "zstd": "1.5.7-3"})

    def test_a_runtime_library_is_no_base_requirement(self) -> None:
        closure = self.closure(self.LDD)
        external, packages = stage_runtime.closure_base(
            self.root, "arch", closure, {"/usr/lib/libzstd.so.1"}
        )
        self.assertNotIn("/usr/lib/libzstd.so.1", external)
        self.assertEqual(packages, {"glibc": "2.42-1"})

    def test_a_library_no_package_owns_fails_the_closure(self) -> None:
        closure = self.closure(self.LDD + "\tlibmystery.so.1 => /usr/lib/libmystery.so.1 (0x1)\n")
        with self.assertRaisesRegex(
            sealer.SealError, r"unpackaged base libraries: \['/usr/lib/libmystery.so.1'\]"
        ):
            stage_runtime.closure_base(self.root, "arch", closure, set())

    def test_the_debian_closure_still_reads_dpkg(self) -> None:
        root = debian_root(self.directory / "debian")
        ldd = (
            f"\tlibc.so.6 => /lib/{TRIPLET}/libc.so.6 (0x1)\n\t/lib64/ld-linux-x86-64.so.2 (0x2)\n"
        )
        guest = GuestCommands(lambda consumer: ldd)
        with (
            mock.patch.object(sealer, "run", guest.run),
            mock.patch.object(sealer, "output", guest.output),
        ):
            closure = sealer.dynamic_closure(root, [f"/usr/lib/{TRIPLET}/libvulkan_virtio.so"])
        external, packages = stage_runtime.closure_base(root, "debian", closure, set())
        self.assertEqual(
            external, [f"/usr/lib/{TRIPLET}/ld-linux-x86-64.so.2", f"/usr/lib/{TRIPLET}/libc.so.6"]
        )
        self.assertEqual(packages, {"libc6:amd64": "2.41-12"})


class Staging:
    """stage-runtime.py over a synthetic root, with the verified builds replaced."""

    def __init__(self, directory: Path, architecture: str = "amd64") -> None:
        self.directory = directory
        self.architecture = architecture
        self.work = directory / "work"
        self.work.mkdir(parents=True)

    def options(self, closure: Path, layout: str | None) -> argparse.Namespace:
        options = argparse.Namespace(
            architecture=self.architecture,
            work_root=self.work,
            metadata_root=VULKAN,
            outer_root=ROOT,
            mesa_build_root=None,
            mesa_stage_root=None,
            runtime_root=self.directory / "runtime",
            receipt=self.directory / "receipt.json",
            closure_root=closure,
        )
        if layout is not None:
            options.layout = layout
        return options

    def stage(self, layout: str | None, root: Path) -> tuple[dict, dict, GuestCommands]:
        """Run stage(); return its summary, the receipt it wrote and the guest commands."""
        profile = sealer.architecture_profile(self.architecture, layout or "debian")
        mesa_stage = self.work / "stage/mesa"
        for relative in profile["mesa_stage_files"]:
            write(mesa_stage / relative, f"mesa {relative}")
        headers = (self.work / "build/Vulkan-Headers", self.work / "stage/vulkan-headers")
        if profile["builds_loader"]:
            loader_stage = self.work / "stage/vulkan-loader"
            loader_library = write(loader_stage / profile["loader_runtime"].lstrip("/"), "loader")
            stages = sealer.RuntimeStages(
                *headers, self.work / "build/Vulkan-Loader", loader_stage, loader_library, "b" * 40
            )
        else:
            stages = sealer.RuntimeStages(*headers, None, None, None, None)
        if self.architecture == "i386":
            ldd = (
                "\tlinux-gate.so.1 (0xf7f00000)\n"
                "\tlibc.so.6 => /usr/lib32/libc.so.6 (0x2)\n"
                "\tlibgallium-26.3.1.so => /usr/lib32/libgallium-26.3.1.so (0x3)\n"
                "\t/lib/ld-linux.so.2 => /usr/lib/ld-linux.so.2 (0x4)\n"
            )
        elif layout == "arch":
            ldd = (
                "\tlinux-vdso.so.1 (0x1)\n"
                "\tlibc.so.6 => /usr/lib/libc.so.6 (0x2)\n"
                "\tlibgallium-26.3.1.so => /usr/lib/libgallium-26.3.1.so (0x3)\n"
                "\t/lib64/ld-linux-x86-64.so.2 => /usr/lib64/ld-linux-x86-64.so.2 (0x4)\n"
            )
        else:
            ldd = (
                f"\tlibc.so.6 => /lib/{TRIPLET}/libc.so.6 (0x2)\n"
                f"\tlibgallium-26.3.1.so => /usr/lib/{TRIPLET}/libgallium-26.3.1.so (0x3)\n"
                "\t/lib64/ld-linux-x86-64.so.2 (0x4)\n"
            )
        guest = GuestCommands(lambda consumer: ldd)
        source = (
            {
                "repository": "https://example.invalid/r",
                "base_commit": "c" * 40,
                "base_tree": "d" * 40,
            },
            self.work / "sources/tree",
        )
        os_release = write(self.directory / "host-os-release", 'PRETTY_NAME="The Builder"\n')
        with contextlib.ExitStack() as stack:
            self.verifier = stack.enter_context(
                mock.patch.object(
                    sealer, "verify_mesa_build_stage", return_value=["meson", "setup"]
                )
            )
            for replacement in (
                mock.patch.object(stage_runtime.os, "geteuid", return_value=0),
                mock.patch.object(sealer, "run", guest.run),
                mock.patch.object(sealer, "output", guest.output),
                mock.patch.object(sealer, "OS_RELEASE", os_release),
                mock.patch.object(sealer, "verify_source", return_value=source),
                mock.patch.object(sealer, "verify_bundled_vulkan"),
                mock.patch.object(sealer, "verify_protocol_build", return_value={"generator": "g"}),
                mock.patch.object(sealer, "verify_runtime_stages", return_value=stages),
            ):
                stack.enter_context(replacement)
            summary = stage_runtime.stage(self.options(root, layout))
        receipt = json.loads((self.directory / "receipt.json").read_text(encoding="utf-8"))
        return summary, receipt, guest


class StageRuntime(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.staging = Staging(self.directory / "staging")

    def test_an_arch_stage_needs_the_pacman_database(self) -> None:
        root = debian_root(self.directory / "root")
        with mock.patch.object(stage_runtime.os, "geteuid", return_value=0):
            with self.assertRaisesRegex(sealer.SealError, "closure root is not an Arch root"):
                stage_runtime.stage(self.staging.options(root, "arch"))
        self.assertFalse((self.staging.directory / "runtime").exists())

    def test_a_debian_stage_needs_the_dpkg_database(self) -> None:
        root = arch_root(self.directory / "root")
        for layout in ("debian", None):
            with (
                self.subTest(layout=layout),
                mock.patch.object(stage_runtime.os, "geteuid", return_value=0),
            ):
                with self.assertRaisesRegex(sealer.SealError, "closure root is not a Debian root"):
                    stage_runtime.stage(self.staging.options(root, layout))

    def test_a_root_with_the_database_goes_on_to_verify_the_inputs(self) -> None:
        stop = RuntimeError("inputs are verified next")
        for layout, root in (
            ("arch", arch_root(self.directory / "arch")),
            ("debian", debian_root(self.directory / "debian")),
        ):
            with (
                self.subTest(layout=layout),
                mock.patch.object(stage_runtime.os, "geteuid", return_value=0),
                mock.patch.object(sealer, "run", side_effect=stop),
            ):
                with self.assertRaises(RuntimeError) as raised:
                    stage_runtime.stage(self.staging.options(root, layout))
                self.assertIs(raised.exception, stop)

    def test_an_arch_stage_records_its_layout_and_its_pacman_base(self) -> None:
        root = arch_root(self.directory / "root")
        summary, receipt, guest = self.staging.stage("arch", root)
        self.assertEqual(
            receipt["architecture"],
            {
                "debian": "amd64",
                "triplet": TRIPLET,
                "library_directory": "/usr/lib",
                "layout": "arch",
            },
        )
        self.assertEqual(
            receipt["closure_base"],
            {
                "distribution": 'NAME="Arch Linux"',
                "required_libraries": ["/usr/lib/ld-linux-x86-64.so.2", "/usr/lib/libc.so.6"],
                "packages": {"glibc": "2.42-1"},
            },
        )
        self.assertEqual(summary["closure_packages"], ["glibc"])
        self.assertEqual(receipt["toolchain"]["container_or_vm"], "native-amd64-arch-none")
        self.assertNotIn("debian", json.dumps(receipt["toolchain"]).lower())
        self.assertEqual(json.dumps(receipt).count(TRIPLET), 1)
        paths = [record["path"] for record in receipt["mesa"]["files"]]
        self.assertIn("/usr/lib/libvulkan_virtio.so", paths)
        self.assertEqual(
            receipt["vulkan_loader"]["runtime"]["path"], "/usr/lib/libvulkan.so.1.4.363"
        )
        self.assertEqual(receipt["symlinks"]["/usr/lib/libvulkan.so"], "libvulkan.so.1")
        self.assertTrue(
            all(record["consumer"].startswith("/usr/lib/") for record in receipt["install_closure"])
        )
        for tree in (self.staging.directory / "runtime", root):
            self.assertTrue((tree / "usr/lib/libvulkan_virtio.so").is_file())
            self.assertTrue((tree / "usr/lib/libvulkan.so").is_symlink())
            self.assertFalse((tree / "usr/lib" / TRIPLET).exists())
        self.assertIn(["chroot", str(root), "/sbin/ldconfig"], guest.commands)

    def test_a_debian_stage_keeps_its_receipt_shape(self) -> None:
        for layout in ("debian", None):
            with self.subTest(layout=layout):
                staging = Staging(self.directory / f"debian-{layout}")
                root = debian_root(self.directory / f"root-{layout}")
                summary, receipt, _ = staging.stage(layout, root)
                self.assertEqual(
                    receipt["architecture"],
                    {
                        "debian": "amd64",
                        "triplet": TRIPLET,
                        "library_directory": f"/usr/lib/{TRIPLET}",
                    },
                )
                self.assertEqual(
                    receipt["closure_base"],
                    {
                        "distribution": 'PRETTY_NAME="Debian GNU/Linux 13 (trixie)"',
                        "required_libraries": [
                            f"/usr/lib/{TRIPLET}/ld-linux-x86-64.so.2",
                            f"/usr/lib/{TRIPLET}/libc.so.6",
                        ],
                        "packages": {"libc6:amd64": "2.41-12"},
                    },
                )
                self.assertEqual(summary["closure_packages"], ["libc6:amd64"])
                self.assertEqual(
                    receipt["toolchain"]["container_or_vm"], "native-amd64-debian-none"
                )
                self.assertEqual(receipt["toolchain"]["os"], "The Builder")
                paths = [record["path"] for record in receipt["mesa"]["files"]]
                self.assertIn(f"/usr/lib/{TRIPLET}/libvulkan_virtio.so", paths)

    def test_an_i386_stage_is_its_own_receipt_beside_the_amd64_one(self) -> None:
        root = add_lib32(arch_root(self.directory / "root"))
        staging = Staging(self.directory / "i386", "i386")
        summary, receipt, guest = staging.stage("arch", root)
        self.assertEqual(
            receipt["architecture"],
            {
                "debian": "i386",
                "triplet": I386_TRIPLET,
                "library_directory": "/usr/lib32",
                "layout": "arch",
            },
        )
        self.assertNotIn("vulkan_loader", receipt)
        paths = [record["path"] for record in receipt["mesa"]["files"]]
        self.assertEqual(summary["files"], len(paths))
        self.assertTrue(paths)
        self.assertTrue(
            all(path.startswith("/usr/lib32/") for path in paths + list(receipt["symlinks"]))
        )
        shared = {record["path"]: record for record in receipt["shared_files"]}
        self.assertEqual(
            set(shared),
            {
                f"/{path}"
                for path in sealer.architecture_profile("i386", "arch")["mesa_shared_files"]
            },
        )
        manifest = shared["/usr/share/vulkan/icd.d/virtio_icd.json"]
        self.assertEqual(
            manifest["sha256"],
            hashlib.sha256(b"mesa usr/share/vulkan/icd.d/virtio_icd.json").hexdigest(),
        )
        self.assertEqual(
            receipt["mesa"]["cross_file"], sealer.architecture_profile("i386", "arch")["cross_file"]
        )
        self.assertEqual(
            receipt["closure_base"]["required_libraries"],
            ["/usr/lib32/ld-linux.so.2", "/usr/lib32/libc.so.6"],
        )
        self.assertEqual(receipt["closure_base"]["packages"], {"lib32-glibc": "2.42-1"})
        for tree in (staging.directory / "runtime", root):
            self.assertTrue((tree / "usr/lib32/libvulkan_virtio.so").is_file())
            self.assertFalse((tree / "usr/lib32/libvulkan.so").exists())
        self.assertFalse((staging.directory / "runtime/usr/share").exists())
        self.assertIn(["chroot", str(root), "/sbin/ldconfig"], guest.commands)

    def test_the_stage_hands_a_cross_builds_cross_file_to_the_verifier(self) -> None:
        for architecture, root in (
            ("i386", add_lib32(arch_root(self.directory / "i386-root"))),
            ("amd64", arch_root(self.directory / "amd64-root")),
        ):
            with self.subTest(architecture=architecture):
                staging = Staging(self.directory / architecture, architecture)
                staging.stage("arch", root)
                self.assertEqual(
                    staging.verifier.call_args.args[5],
                    staging.work / sealer.MESON_CROSS_FILE_NAME if architecture == "i386" else None,
                )

    def test_the_architecture_record_adds_the_layout_only_for_arch(self) -> None:
        debian = stage_runtime.architecture_record(sealer.architecture_profile("amd64"))
        arch = stage_runtime.architecture_record(sealer.architecture_profile("amd64", "arch"))
        self.assertEqual(set(debian), {"debian", "triplet", "library_directory"})
        self.assertEqual(set(arch), {"debian", "triplet", "library_directory", "layout"})
        self.assertEqual(arch["debian"], "amd64")


class InstallRuntime(unittest.TestCase):
    """install-runtime.py installs where the receipt says, under the layout it names."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.source = self.directory / "source"
        self.target = self.directory / "root"
        self.target.mkdir()
        self.commands: list[list[str]] = []

    def receipt(self, layout: str | None, libraries: str) -> Path:
        files = []
        for relative in (f"{libraries}/libvulkan_virtio.so", f"{libraries}/libvulkan.so.1.4.363"):
            content = f"payload {relative}".encode()
            write(self.source / relative.lstrip("/"), content)
            files.append(
                {
                    "path": relative,
                    "size": len(content),
                    "sha256": hashlib.sha256(content).hexdigest(),
                }
            )
        architecture = {"debian": "amd64", "triplet": TRIPLET, "library_directory": libraries}
        if layout is not None:
            architecture["layout"] = layout
        path = self.directory / "receipt.json"
        path.write_text(
            json.dumps(
                {
                    "schema_version": importer.SCHEMA_VERSION,
                    "artifact": importer.ARTIFACT,
                    "architecture": architecture,
                    "mesa": {"portability_driver": False, "files": files[:1]},
                    "protocol": {"base_commit": "c" * 40},
                    "vulkan_headers": {"base_commit": "a" * 40, "base_tree": "b" * 40},
                    "vulkan_loader": {"runtime": files[1]},
                    "symlinks": {f"{libraries}/libvulkan.so.1": "libvulkan.so.1.4.363"},
                    "selected_icd_manifest": "/usr/share/vulkan/icd.d/virtio_icd.json",
                }
            ),
            encoding="utf-8",
        )
        return path

    def install(self, receipt: Path, layout: str | None = None) -> dict:
        def run(command, **kwargs):
            self.commands.append([str(part) for part in command])
            return subprocess.CompletedProcess(command, 0, stdout="")

        with mock.patch.object(importer.subprocess, "run", run):
            return importer.install(self.source, receipt, self.target, "amd64", layout)

    def test_an_arch_receipt_installs_into_usr_lib(self) -> None:
        receipt = self.receipt("arch", "/usr/lib")
        for layout in (None, "arch"):
            with self.subTest(layout=layout):
                self.install(receipt, layout)
                self.assertEqual(
                    (self.target / "usr/lib/libvulkan_virtio.so").read_bytes(),
                    b"payload /usr/lib/libvulkan_virtio.so",
                )
                self.assertEqual(
                    os.readlink(self.target / "usr/lib/libvulkan.so.1"), "libvulkan.so.1.4.363"
                )
                self.assertFalse((self.target / "usr/lib" / TRIPLET).exists())
        self.assertIn(["chroot", str(self.target), "ldconfig"], self.commands)
        self.assertIn(
            ["chroot", str(self.target), "ldd", "/usr/lib/libvulkan_virtio.so"], self.commands
        )
        recorded = json.loads(
            (self.target / importer.METADATA.lstrip("/")).read_text(encoding="utf-8")
        )
        self.assertEqual(
            recorded["architecture"],
            json.loads(receipt.read_text(encoding="utf-8"))["architecture"],
        )
        self.assertEqual(recorded["architecture"]["layout"], "arch")

    def test_a_layout_other_than_the_receipts_fails_before_the_root_changes(self) -> None:
        arch = self.receipt("arch", "/usr/lib")
        with self.assertRaisesRegex(
            importer.RuntimeImportError, "describes the arch layout, not debian"
        ):
            self.install(arch, "debian")
        self.assertEqual(list(self.target.rglob("*")), [])
        self.assertEqual(self.commands, [])
        debian = self.receipt(None, f"/usr/lib/{TRIPLET}")
        with self.assertRaisesRegex(
            importer.RuntimeImportError, "describes the debian layout, not arch"
        ):
            self.install(debian, "arch")
        self.assertEqual(list(self.target.rglob("*")), [])
        self.install(debian, "debian")
        self.install(debian)
        self.assertTrue((self.target / f"usr/lib/{TRIPLET}/libvulkan_virtio.so").is_file())

    def test_the_command_line_checks_the_layout_against_the_receipt(self) -> None:
        receipt = self.receipt("arch", "/usr/lib")
        common = [
            "--source",
            str(self.source),
            "--receipt",
            str(receipt),
            "--root",
            str(self.target),
            "--architecture",
            "amd64",
        ]
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(importer.main([*common, "--layout", "debian"]), 1)
        self.assertIn("describes the arch layout, not debian", stderr.getvalue())
        self.assertEqual(list(self.target.rglob("*")), [])
        with (
            contextlib.redirect_stdout(io.StringIO()),
            mock.patch.object(
                importer.subprocess,
                "run",
                return_value=subprocess.CompletedProcess([], 0, stdout=""),
            ),
        ):
            self.assertEqual(importer.main([*common, "--layout", "arch"]), 0)
            self.assertEqual(importer.main(common), 0)
        self.assertTrue((self.target / "usr/lib/libvulkan_virtio.so").is_file())

    def test_a_receipt_naming_an_unknown_layout_is_refused(self) -> None:
        receipt = self.receipt("ubuntu", "/usr/lib")
        with self.assertRaisesRegex(importer.RuntimeImportError, "unknown library layout"):
            self.install(receipt)
        self.assertEqual(list(self.target.rglob("*")), [])

    def test_an_arch_receipt_may_not_install_into_a_multiarch_directory(self) -> None:
        receipt = self.receipt("arch", f"/usr/lib/{TRIPLET}")
        with self.assertRaisesRegex(importer.RuntimeImportError, "library directory is not"):
            self.install(receipt)
        value = json.loads(receipt.read_text(encoding="utf-8"))
        value["architecture"]["library_directory"] = "/usr/lib"
        receipt.write_text(json.dumps(value), encoding="utf-8")
        with self.assertRaisesRegex(importer.RuntimeImportError, "multiarch directory"):
            self.install(receipt)
        self.assertEqual(list(self.target.rglob("*")), [])

    def test_a_staged_arch_runtime_installs_from_its_own_receipt(self) -> None:
        """The receipt stage-runtime.py writes for an Arch root is the one the importer takes."""
        staging = Staging(self.directory / "staging")
        root = arch_root(self.directory / "closure")
        _, receipt, _ = staging.stage("arch", root)
        image = self.directory / "image"
        image.mkdir()
        with mock.patch.object(
            importer.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, stdout="")
        ):
            result = importer.install(
                staging.directory / "runtime",
                staging.directory / "receipt.json",
                image,
                "amd64",
                "arch",
            )
        self.assertEqual(result["architecture"], "amd64")
        self.assertEqual(result["installed_files"], len(receipt["mesa"]["files"]) + 1)
        self.assertTrue((image / "usr/lib/libvulkan_virtio.so").is_file())
        self.assertTrue((image / "usr/lib/libgallium-26.3.1.so").is_file())
        self.assertFalse((image / "usr/lib" / TRIPLET).exists())
        recorded = json.loads((image / importer.METADATA.lstrip("/")).read_text(encoding="utf-8"))
        self.assertEqual(recorded["architecture"], receipt["architecture"])


class CrossBuild(unittest.TestCase):
    """The sealer checks a cross build against the profile's cross file and records it."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.profile = sealer.architecture_profile("i386", "arch")
        self.build = self.directory / "build"
        self.stage = self.directory / "stage"
        self.cross = self.directory / sealer.MESON_CROSS_FILE_NAME

    def verify(self, cross: Path | None) -> list[str]:
        installed = {
            str(write(self.build / relative, relative)): f"/{relative}"
            for relative in self.profile["mesa_stage_files"]
        }
        plan = {"targets": {source: {"tag": "runtime"} for source in installed}}
        introspection = json.dumps({"installed": installed, "install_plan": plan})
        with (
            mock.patch.object(sealer, "verify_mesa_build", return_value=("nofallback", [])),
            mock.patch.object(sealer, "verify_mesa_stage_inventory"),
            mock.patch.object(sealer, "run"),
            mock.patch.object(sealer, "output", return_value=introspection),
            mock.patch.object(sealer, "sha256", return_value="s" * 64),
        ):
            return sealer.verify_mesa_build_stage(
                self.directory / "tree",
                self.build,
                self.stage,
                self.directory / "protocol",
                self.profile,
                cross,
            )

    def test_the_configure_record_names_the_cross_file(self) -> None:
        write(self.cross, self.profile["cross_file"])
        self.assertIn(f"--cross-file={self.cross}", self.verify(self.cross))

    def test_a_cross_build_without_its_cross_file_is_refused(self) -> None:
        with self.assertRaisesRegex(sealer.SealError, "needs its Meson cross file"):
            self.verify(None)
        with self.assertRaisesRegex(sealer.SealError, "not a regular file"):
            self.verify(self.cross)
        write(self.cross, self.profile["cross_file"].replace("-m32", "-m64"))
        with self.assertRaisesRegex(sealer.SealError, "differs from the profile's"):
            self.verify(self.cross)


class TwoRuntimes(unittest.TestCase):
    """One Arch image takes the amd64 runtime and the i386 one beside it, from their own receipts."""

    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        closure = add_lib32(arch_root(self.directory / "closure"))
        self.stagings = {}
        for architecture in ("amd64", "i386"):
            staging = Staging(self.directory / architecture, architecture)
            staging.stage("arch", closure)
            self.stagings[architecture] = staging
        self.image = self.directory / "image"
        self.image.mkdir()

    def install(self, architecture: str) -> dict:
        staging = self.stagings[architecture]
        with mock.patch.object(
            importer.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, stdout="")
        ):
            return importer.install(
                staging.directory / "runtime",
                staging.directory / "receipt.json",
                self.image,
                architecture,
                "arch",
            )

    def record(self, name: str) -> dict:
        return json.loads((self.image / name.lstrip("/")).read_text(encoding="utf-8"))

    def snapshot(self) -> dict[str, str]:
        return {
            path.relative_to(self.image).as_posix(): os.readlink(path)
            if path.is_symlink()
            else path.read_text(encoding="utf-8")
            for path in self.image.rglob("*")
            if path.is_symlink() or path.is_file()
        }

    def edit_receipt(self, architecture: str, change) -> None:
        path = self.stagings[architecture].directory / "receipt.json"
        value = json.loads(path.read_text(encoding="utf-8"))
        change(value)
        path.chmod(0o644)
        path.write_text(json.dumps(value), encoding="utf-8")

    def test_the_two_records_never_share_a_path(self) -> None:
        self.install("amd64")
        amd64 = self.record(importer.METADATA)
        result = self.install("i386")
        self.assertEqual(result["metadata"], importer.I386_METADATA)
        self.assertNotEqual(importer.I386_METADATA, importer.METADATA)
        # The amd64 record is untouched, byte for byte, and so is everything it names.
        self.assertEqual(self.record(importer.METADATA), amd64)
        i386 = self.record(importer.I386_METADATA)

        def paths(record: dict) -> set[str]:
            return {entry["path"] for entry in record["installed_files"]} | set(record["symlinks"])

        self.assertEqual(paths(amd64) & paths(i386), set())
        self.assertTrue(all(path.startswith("/usr/lib32/") for path in paths(i386)))
        self.assertFalse([path for path in paths(amd64) if path.startswith("/usr/lib32/")])
        self.assertNotIn("vulkan_loader", i386)
        self.assertEqual({entry["path"] for entry in i386["shared_files"]} - paths(amd64), set())
        for entry in amd64["installed_files"]:
            self.assertEqual(
                hashlib.sha256((self.image / entry["path"].lstrip("/")).read_bytes()).hexdigest(),
                entry["sha256"],
            )

    def test_the_i386_runtime_leaves_the_shared_data_as_the_amd64_one_left_it(self) -> None:
        self.install("amd64")
        write(self.image / "usr/share/vulkan/icd.d/another_icd.json", "{}")
        before = {
            name: content
            for name, content in self.snapshot().items()
            if name.startswith("usr/share/vulkan/")
            or name.startswith(("usr/share/drirc.d/", "usr/share/glvnd/"))
        }
        self.install("i386")
        self.assertEqual(
            {name: content for name, content in self.snapshot().items() if name in before}, before
        )
        self.assertEqual(
            sorted(path.name for path in (self.image / "usr/share/vulkan/icd.d").iterdir()),
            ["another_icd.json", "virtio_icd.json"],
        )

    def test_the_i386_runtime_needs_the_amd64_one_there_first(self) -> None:
        with self.assertRaisesRegex(importer.RuntimeImportError, "install the amd64 runtime first"):
            self.install("i386")
        self.assertEqual(self.snapshot(), {})

    def test_a_shared_file_of_another_build_is_refused_before_anything_changes(self) -> None:
        self.install("amd64")
        write(self.image / "usr/share/drirc.d/00-zink-defaults.conf", "another driver set")
        before = self.snapshot()
        with self.assertRaisesRegex(importer.RuntimeImportError, "00-zink-defaults.conf"):
            self.install("i386")
        self.assertEqual(self.snapshot(), before)

    def test_an_i386_receipt_may_not_install_outside_lib32(self) -> None:
        self.install("amd64")
        before = self.snapshot()
        self.edit_receipt(
            "i386",
            lambda value: value["symlinks"].update({"/usr/lib/libgbm.so.1": "libgbm.so.1.0.0"}),
        )
        with self.assertRaisesRegex(importer.RuntimeImportError, "outside /usr/lib32"):
            self.install("i386")
        self.assertEqual(self.snapshot(), before)

    def test_an_amd64_receipt_may_not_install_into_lib32(self) -> None:
        self.edit_receipt(
            "amd64",
            lambda value: value["symlinks"].update({"/usr/lib32/libgbm.so.1": "libgbm.so.1.0.0"}),
        )
        with self.assertRaisesRegex(importer.RuntimeImportError, "inside /usr/lib32"):
            self.install("amd64")
        self.assertEqual(self.snapshot(), {})

    def test_an_i386_receipt_names_its_manifest_and_carries_no_loader(self) -> None:
        self.install("amd64")
        before = self.snapshot()
        original = self.stagings["i386"].directory / "receipt.json"
        text = original.read_text(encoding="utf-8")
        for change, message in (
            (lambda value: value.update(vulkan_loader={}), "carries no Vulkan loader"),
            (lambda value: value.pop("shared_files"), "names no shared Vulkan manifest"),
            (
                lambda value: value["shared_files"].__delitem__(
                    next(
                        index
                        for index, entry in enumerate(value["shared_files"])
                        if entry["path"].endswith("virtio_icd.json")
                    )
                ),
                "names no shared Vulkan manifest",
            ),
        ):
            with self.subTest(message=message):
                self.edit_receipt("i386", change)
                with self.assertRaisesRegex(importer.RuntimeImportError, message):
                    self.install("i386")
                self.assertEqual(self.snapshot(), before)
                original.write_text(text, encoding="utf-8")


if __name__ == "__main__":
    unittest.main()
