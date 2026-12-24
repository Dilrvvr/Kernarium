#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The packages the image builds itself: the table's pins, the recipes, each row's outcome and the receipt.

The package files are real tar archives that a stub `zstd` decompresses (gzip here) and the recipe checkout
is a real Git repository; only makepkg is a stand-in.
"""

from __future__ import annotations

import io
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools/rootfs/steam-x86_64"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import arch_repo  # noqa: E402
import omitted  # noqa: E402
import package_stage  # noqa: E402
import rebuilt_packages as own  # noqa: E402
import steam_inputs as lockfile  # noqa: E402
from steam_release_fixture import git  # noqa: E402

ZSTD = '#!/bin/sh\nfor last; do :; done\nexec gzip -dc "$last"\n'
ARCH_FLAGS = (
    "-march=x86-64 -mtune=generic -O2 -pipe -fno-plt -fcf-protection -fstack-clash-protection "
    "-fno-omit-frame-pointer -mno-omit-leaf-frame-pointer"
)
PKGBUILD = "pkgname=thing\npkgver=1.2\npkgrel=3\n"
SRCINFO = (
    "pkgbase = thing\n\tpkgver = 1.2\n\tpkgrel = 3\n\tmakedepends = meson\n\npkgname = thing\n"
)


def elf(needed: str) -> bytes:
    """An i386 ELF file whose dynamic section names `needed`."""
    import struct

    strings = b"\0" + needed.encode() + b"\0"
    base, program_at, dynamic_at = 0x10000, 52, 52 + 2 * 32
    dynamic_size = 8 * 3
    total = dynamic_at + dynamic_size + len(strings)
    header = bytearray(52)
    header[:6] = b"\x7fELF\x01\x01"
    struct.pack_into("<I", header, 28, program_at)
    struct.pack_into("<HH", header, 42, 32, 2)
    load = struct.pack("<8I", 1, 0, base, base, total, total, 5, 0x1000)
    dynamic = struct.pack(
        "<8I", 2, dynamic_at, base + dynamic_at, base + dynamic_at, dynamic_size, dynamic_size, 6, 4
    )
    entries = [(1, 1), (5, base + dynamic_at + dynamic_size), (0, 0)]
    body = b"".join(struct.pack("<iI", tag, value) for tag, value in entries)
    return bytes(header) + load + dynamic + body + strings


def package(
    path: Path, name: str, version: str, files: dict[str, bytes], pkgbuild: str = "0" * 64
) -> None:
    members = {
        ".PKGINFO": f"pkgname = {name}\npkgver = {version}\n".encode(),
        ".BUILDINFO": f"pkgbuild_sha256sum = {pkgbuild}\n".encode(),
        **files,
    }
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as stream:
        for member, data in members.items():
            entry = tarfile.TarInfo(member)
            entry.size = len(data)
            stream.addfile(entry, io.BytesIO(data))
    path.write_bytes(buffer.getvalue())


class Case(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        stubs = self.directory / "bin"
        stubs.mkdir()
        (stubs / "zstd").write_text(ZSTD)
        (stubs / "zstd").chmod(0o755)
        self.enterContext(
            mock.patch.dict(os.environ, {"PATH": f"{stubs}{os.pathsep}{os.environ['PATH']}"})
        )


class Table(Case):
    def read(self, *rows: str) -> list[own.Row]:
        path = self.directory / "table.tsv"
        path.write_text("# a table\n" + own.HEADER + "\n" + "".join(row + "\n" for row in rows))
        return own.read_table(path)

    def row(
        self,
        base="thing",
        commit="a" * 40,
        pkgbuild="b" * 64,
        setting="default",
        sums_only="-",
        offline="-",
        reason="-",
    ) -> str:
        return "\t".join((base, commit, pkgbuild, setting, sums_only, offline, reason))

    def test_the_tracked_table_reads(self) -> None:
        rows = own.read_table()
        self.assertTrue(rows)
        self.assertEqual({row.setting for row in rows}, set(own.SETTINGS))

    def test_a_row_without_a_pinned_commit_or_digest_is_refused(self) -> None:
        for field, message in (
            ("commit", "no pinned recipe commit"),
            ("pkgbuild", "no pinned PKGBUILD digest"),
        ):
            with self.subTest(field), self.assertRaisesRegex(own.RebuiltError, message):
                self.read(self.row(**{field: "-"}))

    def test_an_exception_and_only_an_exception_says_why(self) -> None:
        self.assertEqual(self.read(self.row(setting="o3", reason="faster"))[0].setting, "o3")
        self.assertEqual(
            self.read(self.row(sums_only="a.tar.xz", reason="no key"))[0].sums_only, "a.tar.xz"
        )
        for row in (
            self.row(setting="o3"),
            self.row(reason="why"),
            self.row(sums_only="a.tar.xz"),
            self.row(offline="wraps:glm"),
        ):
            with self.subTest(row), self.assertRaisesRegex(own.RebuiltError, "reason"):
                self.read(row)

    def test_a_change_to_build_without_a_network_is_one_of_the_known_kinds(self) -> None:
        for offline, wraps in (("meson:a-b=disabled", []), ("wraps:glm,stb", ["glm", "stb"])):
            with self.subTest(offline):
                rows = self.read(self.row(offline=offline, reason="why"))
                self.assertEqual((rows[0].offline, rows[0].wraps), (offline, wraps))
        for offline in ("meson:a=b c", "meson:a=$(x)", "wraps:", "wraps:a;b", "pip:x"):
            with self.subTest(offline), self.assertRaisesRegex(own.RebuiltError, "offline value"):
                self.read(self.row(offline=offline, reason="why"))

    def test_a_package_the_image_does_not_install_is_refused(self) -> None:
        rows = self.read(self.row("thing"), self.row("zlib"))
        with self.assertRaisesRegex(own.RebuiltError, "installs no package of zlib"):
            own.require_in_image(rows, {"thing": {}})


class Flags(unittest.TestCase):
    def test_a_setting_replaces_the_machine_the_level_and_the_frame_pointers_and_keeps_the_hardening(
        self,
    ) -> None:
        flags = own.flags(ARCH_FLAGS, "default").split()
        self.assertEqual(flags[:2], ["-march=x86-64-v3", "-mprefer-vector-width=128"])
        self.assertIn("-O2", flags)
        self.assertIn("-fomit-frame-pointer", flags)
        self.assertNotIn("-fno-omit-frame-pointer", flags)
        for hardening in ("-fno-plt", "-fcf-protection", "-fstack-clash-protection"):
            self.assertIn(hardening, flags)
        self.assertIn("-O3", own.flags(ARCH_FLAGS, "o3").split())
        vect = own.flags(ARCH_FLAGS, "vect").split()
        self.assertEqual(vect[-2:], ["-fvect-cost-model=dynamic", "-funswitch-loops"])
        self.assertNotIn("-mfpmath=sse", vect)

    def test_a_link_takes_no_more_parts_than_the_jobs_and_never_every_cpu(self) -> None:
        for jobs, links in ((1, 1), (3, 3), (24, 4)):
            conf = package_stage.makepkg_conf("-O2", "-O2", jobs)
            self.assertIn(f"\nMAKEFLAGS=-j{jobs}\n", conf)
            self.assertIn(f"\nLTOFLAGS=-flto={links}\n", conf)

    def test_flags_without_what_a_setting_replaces_are_refused(self) -> None:
        for flags in (
            "-march=nocona -O2",
            ARCH_FLAGS.replace("-O2", "-O1"),
            ARCH_FLAGS.replace("-fno-omit-frame-pointer", ""),
        ):
            with self.subTest(flags), self.assertRaises(own.RebuiltError):
                own.flags(flags, "default")


class Recipes(Case):
    def checkout(self, pkgbuild: str = PKGBUILD) -> own.Row:
        self.recipe = self.directory / "recipe"
        self.recipe.mkdir()
        git(self.recipe, "init", "-q", ".")
        (self.recipe / "PKGBUILD").write_text(pkgbuild)
        (self.recipe / ".SRCINFO").write_text(SRCINFO)
        git(self.recipe, "add", ".")
        git(self.recipe, "commit", "-q", "-m", "recipe")
        head = git(self.recipe, "rev-parse", "HEAD").strip()
        return own.Row(
            "thing", head, lockfile.sha256_bytes(PKGBUILD.encode()), "default", "-", "-", "-"
        )

    def test_the_pinned_recipe_is_read(self) -> None:
        recipe = package_stage.check_recipe(self.checkout(), self.recipe)
        self.assertEqual(
            (recipe.base, recipe.version, recipe.needs), ("thing", "1.2-3", ("meson",))
        )

    def test_a_changed_pkgbuild_digest_is_refused(self) -> None:
        row = self.checkout(PKGBUILD + "# another\n")
        with self.assertRaisesRegex(own.RebuiltError, "PKGBUILD digest changed"):
            package_stage.check_recipe(row, self.recipe)

    def test_a_checkout_that_is_not_the_pinned_commit_unchanged_is_refused(self) -> None:
        row = self.checkout()
        (self.recipe / "PKGBUILD").write_text(PKGBUILD + "# edited\n")
        with self.assertRaisesRegex(own.RebuiltError, "not the pinned commit"):
            package_stage.check_recipe(row, self.recipe)


def makepkg_log(sums: str, *signatures: str, kind: str = "sha512") -> str:
    """What `makepkg --verifysource` prints: the checksums of `sums` (name result), then the signatures."""
    return "".join(
        [
            f"==> Validating source files with {kind}sums...\n",
            *(f"    {line}\n" for line in sums.split(";")),
        ]
        + [
            "==> Verifying source file signatures with gpg...\n",
            *(f"    {line}\n" for line in signatures),
        ]
        + ["==> ERROR: One or more PGP signatures could not be verified!\n"]
    )


MISSING = "a.tar.xz ... FAILED (unknown public key B6B1CEAE5103DB07)"
SUMS = "a.tar.xz ... Passed;a.tar.xz.sig ... Skipped"


class SumsAlone(unittest.TestCase):
    """When a source may stand on its checksum: the table names it, the recipe's strong sum of that very file
    passed, and its signer's key is missing. Anything else stays a failure."""

    def test_a_named_source_with_a_strong_sum_and_a_missing_key_stands_on_the_sum(self) -> None:
        for kind in ("sha256", "sha512", "b2"):
            with self.subTest(kind):
                log = makepkg_log(SUMS, MISSING, kind=kind)
                self.assertEqual(own.held_by_sums(log, "a.tar.xz"), ["a.tar.xz"])

    def test_nothing_else_does(self) -> None:
        cases = {
            "a bad signature": makepkg_log(
                SUMS, "a.tar.xz ... FAILED (bad signature from public key 1)"
            ),
            "a revoked key": makepkg_log(
                SUMS, "a.tar.xz ... FAILED (public key 1 has been revoked)"
            ),
            "another error": makepkg_log(
                SUMS, "a.tar.xz ... FAILED (error during signature verification)"
            ),
            "one bad among the missing": makepkg_log(
                SUMS + ";b.tar.xz ... Passed",
                MISSING,
                "b.tar.xz ... FAILED (bad signature from public key 1)",
            ),
            "md5": makepkg_log(SUMS, MISSING, kind="md5"),
            "sha1": makepkg_log(SUMS, MISSING, kind="sha1"),
            "no sum of it": makepkg_log("a.tar.xz ... Skipped", MISSING),
            "a sum of another file": makepkg_log("b.tar.xz ... Passed", MISSING),
            "a git source": makepkg_log(SUMS, "a git repo ... FAILED (unknown public key 1)"),
            "no signature failure": makepkg_log(SUMS, "a.tar.xz ... Passed"),
            "a checksum failure": "==> Validating source files with sha512sums...\n    a.tar.xz ... FAILED\n",
        }
        for name, log in cases.items():
            with self.subTest(name):
                self.assertEqual(
                    own.held_by_sums(
                        log, "a.tar.xz b.tar.xz" if "bad among" in name else "a.tar.xz"
                    ),
                    [],
                )

    def test_a_source_the_table_does_not_name_stays_a_failure(self) -> None:
        for declared in ("-", "other.tar.xz"):
            with self.subTest(declared):
                self.assertEqual(own.held_by_sums(makepkg_log(SUMS, MISSING), declared), [])


class Fetching(Case):
    """fetch_sources with a root that answers as makepkg does."""

    def fetch(self, sums_only: str, *logs: str) -> tuple[dict, dict, dict, list[str]]:
        row = own.Row(
            "thing",
            "a" * 40,
            "b" * 64,
            "default",
            sums_only,
            "-",
            "-" if sums_only == "-" else "no key",
        )
        (self.directory / "recipes/thing").mkdir(parents=True, exist_ok=True)
        (self.directory / "sources").mkdir(exist_ok=True)
        commands, answers = [], list(logs)

        def run(command: str, **_) -> tuple[int, str]:
            commands.append(command)
            return (1, answers.pop(0)) if answers else (0, "")

        chroot = SimpleNamespace(
            path=self.directory / "root",
            run=run,
            put=lambda *_: None,
            write=lambda *_: None,
            directories=lambda *_: None,
        )
        with mock.patch.object(package_stage, "sudo", self.sudo), mock.patch("builtins.print"):
            sources, failed, held, _ = package_stage.fetch_sources(
                [row], chroot, self.directory, self.directory
            )
        return sources, failed, held, commands

    def sudo(self, *argv: str) -> None:
        if argv[0] == "cp":
            Path(argv[-1]).mkdir()
            (Path(argv[-1]) / "a.tar.xz").write_text("source")

    def test_a_named_source_is_fetched_again_without_the_signature_check(self) -> None:
        sources, failed, held, commands = self.fetch("a.tar.xz", makepkg_log(SUMS, MISSING))
        self.assertEqual((failed, held), ({}, {"thing": ["a.tar.xz"]}))
        self.assertEqual(["--skippgpcheck" in command for command in commands], [False, True])
        self.assertEqual(sorted(sources["thing"]), ["a.tar.xz"])

    def test_an_unnamed_source_and_a_bad_signature_fail(self) -> None:
        bad = makepkg_log(SUMS, "a.tar.xz ... FAILED (bad signature from public key 1)")
        for name, sums_only, log in (
            ("unnamed", "-", makepkg_log(SUMS, MISSING)),
            ("bad", "a.tar.xz", bad),
        ):
            with self.subTest(name):
                _, failed, held, commands = self.fetch(sums_only, log)
                self.assertEqual((list(failed), held, len(commands)), (["thing"], {}, 1))

    def test_sources_checked_for_another_declaration_are_checked_again(self) -> None:
        self.fetch("a.tar.xz", makepkg_log(SUMS, MISSING))
        self.assertEqual(self.fetch("a.tar.xz")[3], [])
        _, failed, _, commands = self.fetch("-", makepkg_log(SUMS, MISSING))
        self.assertEqual((list(failed), len(commands)), (["thing"], 1))


def selected(name: str, *depends: str, provides: tuple[str, ...] = ()) -> SimpleNamespace:
    return SimpleNamespace(
        package=SimpleNamespace(name=name, version="1-1", depends=depends, provides=provides)
    )


class CleanRoot(Case):
    """Each recipe sees what Arch's clean root would hold: base-devel, what it names, and what those need."""

    def test_a_recipe_sees_base_devel_its_own_dependencies_and_theirs(self) -> None:
        selection = [
            selected("base-devel", "gcc"),
            selected("gcc"),
            selected("meson", "python"),
            selected("python"),
            selected("jack2", provides=("libjack.so=0",)),
            selected("lib32-gcc-libs"),
            selected("docbook-utils"),
        ]
        recipe = own.Recipe("thing", "1-1", ("thing",), ("libjack.so", "meson>=1"))
        self.assertEqual(
            package_stage.visible_names(recipe, selection, set()),
            ["base-devel", "gcc", "jack2", "meson", "python"],
        )
        # What Arch's build had beside them counts too, when the selection holds it.
        self.assertEqual(
            package_stage.visible_names(recipe, selection, {"lib32-gcc-libs", "multilib-devel"}),
            ["base-devel", "gcc", "jack2", "lib32-gcc-libs", "meson", "python"],
        )

    def test_a_dependency_the_selection_does_not_hold_stops_the_fetch(self) -> None:
        with self.assertRaisesRegex(arch_repo.RepositoryError, "base-devel"):
            package_stage.visible_names(own.Recipe("thing", "1-1", ("thing",), ()), [], set())

    def test_archs_record_of_its_build_names_what_was_installed(self) -> None:
        members = io.BytesIO()
        data = b"format = 2\ninstalled = gcc-16.2.1+r1-1-x86_64\ninstalled = lib32-gcc-libs-1:2-3-x86_64\n"
        with tarfile.open(fileobj=members, mode="w:gz") as stream:
            entry = tarfile.TarInfo(".BUILDINFO")
            entry.size = len(data)
            stream.addfile(entry, io.BytesIO(data))
        path = self.directory / "thing.pkg.tar.zst"
        path.write_bytes(members.getvalue())
        self.assertEqual(own.buildinfo_installed(path), {"gcc", "lib32-gcc-libs"})

    def installed(self, name: str, *files: str) -> None:
        entry = self.directory / f"var/lib/pacman/local/{name}-1-1"
        entry.mkdir(parents=True)
        (entry / "desc").write_text(f"%NAME%\n{name}\n\n%VERSION%\n1-1\n")
        (entry / "files").write_text(
            "%FILES%\n" + "".join(f"{f}\n" for f in files) + "\n%BACKUP%\n"
        )

    def test_what_other_packages_alone_have_below_usr_is_hidden_directories_whole(self) -> None:
        both = ("usr/", "usr/bin/", "usr/lib/", "usr/lib/py/")
        self.installed("seen", *both, "usr/bin/cc", "usr/lib/py/yaml/", "usr/lib/py/yaml/a.py")
        self.installed(
            "other",
            "etc/x.conf",
            *both,
            "usr/bin/docbook2man",
            "usr/lib/py/jinja2/",
            "usr/lib/py/jinja2/__init__.py",
            "usr/share/",
            "usr/share/a b",
        )
        self.assertEqual(
            package_stage.hidden_files(self.directory, {"seen"}),
            ["bin/docbook2man", "lib/py/jinja2", "share"],
        )

    def test_each_hidden_name_gets_a_whiteout_below_directories_like_the_lower_ones(self) -> None:
        lower, upper = self.directory / "lower", self.directory / "upper"
        (lower / "lib/private").mkdir(parents=True)
        (lower / "lib/private").chmod(0o700)
        (lower / "lib/private/x").write_text("x")
        (lower / "lib/private/whole/inside").mkdir(parents=True)
        upper.mkdir()
        # The device node needs root; a file stands for it.
        stub = "import os\nos.mknod = lambda path, *_: open(path, 'x').close()\n"
        subprocess.run(
            [sys.executable, "-I", "-c", stub + package_stage.WHITEOUTS, str(lower), str(upper)],
            input="lib/private/x\nlib/private/gone\nlib/private/whole\n",
            text=True,
            check=True,
        )
        self.assertEqual(sorted(p.name for p in (upper / "lib/private").iterdir()), ["whole", "x"])
        self.assertTrue((upper / "lib/private/whole").is_file())
        self.assertEqual((upper / "lib/private").stat().st_mode & 0o777, 0o700)


class Wraps(Case):
    """The meson wraps the table names: pinned by the recipe's sources, fetched once, used offline."""

    URL = "https://example.invalid/glm.git"
    REVISION = "c" * 40

    def wrap(self, url: str = URL, revision: str = REVISION) -> Path:
        path = self.directory / "glm.wrap"
        path.write_text(
            f"[wrap-git]\ndirectory = glm\nurl = {url}\nrevision = {revision}\ndepth = 1\n"
        )
        return path

    def test_a_wrap_that_does_not_name_one_commit_of_a_repository_stops_the_stage(self) -> None:
        self.assertEqual(package_stage.read_wrap(self.wrap(), "thing"), (self.URL, self.REVISION))
        for change in (
            {"revision": "main"},
            {"revision": "abc1234"},
            {"url": "http://example.invalid/glm.git"},
            {"url": "https://example.invalid/$(x)"},
        ):
            with self.subTest(change), self.assertRaisesRegex(own.RebuiltError, "one commit"):
                package_stage.read_wrap(self.wrap(**change), "thing")

    def fetch_wraps(self, head: str, status: int = 0) -> tuple[dict | None, list[tuple[str, bool]]]:
        row = own.Row("thing", "a" * 40, "b" * 64, "default", "-", "wraps:glm", "why")
        subprojects = self.directory / "root/build/work/thing/src/thing/subprojects"
        commands: list[tuple[str, bool]] = []

        def run(command: str, *, network: bool = False, **_) -> tuple[int, str]:
            commands.append((command, network))
            if "makepkg" in command:
                subprojects.mkdir(parents=True, exist_ok=True)
                self.wrap().rename(subprojects / "glm.wrap")
                return 0, ""
            return status, head + "\n"

        chroot = SimpleNamespace(path=self.directory / "root", run=run, directories=lambda *_: None)
        with mock.patch.object(package_stage, "sudo", lambda *_: None):
            return package_stage.fetch_wraps(chroot, row, self.directory / "log"), commands

    def test_a_wrap_is_fetched_at_its_commit_and_only_the_fetch_has_the_network(self) -> None:
        wraps, commands = self.fetch_wraps(self.REVISION)
        self.assertEqual(wraps, {"glm": {"url": self.URL, "revision": self.REVISION}})
        self.assertEqual([network for _, network in commands], [False, True])
        self.assertIn(f"fetch -q --depth=1 {self.URL} {self.REVISION}", commands[1][0])
        self.assertIsNone(self.fetch_wraps(self.REVISION, status=128)[0])
        with self.assertRaisesRegex(own.RebuiltError, "not at the commit"):
            self.fetch_wraps("d" * 40)

    def make(self, offline: str) -> tuple[list, list]:
        """One run of the builder for a row with `offline`: what it writes below the root and runs in it."""
        row = own.Row("thing", "a" * 40, "b" * 64, "default", "-", offline, "why")
        written, ran = [], []
        chroot = SimpleNamespace(
            path=self.directory,
            write=lambda name, text, append=False: written.append((name, text, append)),
            put=lambda _, name: self.directory / name,
            directories=lambda *_: None,
            view=lambda visible: ("view", sorted(visible)),
            run=lambda command, **options: (ran.append((command, options["view"])), (1, ""))[1],
        )
        record = {"visible": {"thing": ["b", "a"]}, "wraps": {"thing": {"glm": {"url": self.URL}}}}
        builder = package_stage.MakepkgBuilder(
            chroot, self.directory, self.directory, {"default": ("-O2", "-O2")}, 1, 60, record
        )
        with mock.patch.object(package_stage, "sudo", lambda *_: None):
            builder(row, 1)
        return written, ran

    def test_the_build_sees_its_own_packages_and_finds_the_wraps_without_a_network(self) -> None:
        written, [(command, view)] = self.make("wraps:glm")
        self.assertEqual(view, ("view", ["a", "b"]))
        self.assertIn(
            "GIT_CONFIG_KEY_0=url.file:///build/sources/current/wrap-glm.git.insteadOf "
            f"GIT_CONFIG_VALUE_0={self.URL}",
            command,
        )
        self.assertFalse([text for _, text, append in written if append])

    def test_a_meson_option_of_the_table_is_passed_to_the_recipes_own_call(self) -> None:
        written, [(command, _)] = self.make("meson:fonts=disabled")
        self.assertEqual(
            [(name, text) for name, text, append in written if append],
            [
                (
                    "build/recipes/thing/PKGBUILD",
                    'arch-meson() { command arch-meson "$@" -D fonts=disabled; }\n',
                )
            ],
        )
        self.assertNotIn("GIT_CONFIG", command)


class Outcomes(Case):
    """One row against Arch's package `thing` 1.2-3, with a stand-in for makepkg."""

    FILES = {"usr/lib/libthing.so": elf("libc.so.6"), "usr/share/thing": b"data"}

    def setUp(self) -> None:
        super().setUp()
        self.archives = self.directory / "arch"
        self.archives.mkdir()
        self.output = self.directory / "output"
        self.row = own.Row("thing", "a" * 40, "b" * 64, "default", "-", "-", "-")
        self.recipe = own.Recipe("thing", "1.2-3", ("thing",), ())
        package(
            self.archives / "thing.pkg.tar.zst", "thing", "1.2-3", self.FILES, pkgbuild="b" * 64
        )
        self.installed = {"thing": SimpleNamespace(version="1.2-3", filename="thing.pkg.tar.zst")}
        self.attempts: list[int] = []

    def builder(self, *outcomes, version="1.2-3.1", files=None):
        outcomes = list(outcomes)

        def build(row, attempt):
            self.attempts.append(attempt)
            failed = outcomes.pop(0) if outcomes else ""
            if failed:
                return package_stage.Attempt(False, failed, detail="status 4")
            made = self.directory / f"made{attempt}.pkg.tar.zst"
            package(made, "thing", version, self.FILES if files is None else files)
            split = self.directory / "split.pkg.tar.zst"
            package(split, "thing-docs", version, {})
            return package_stage.Attempt(True, files=[made, split])

        return build

    def build(self, builder) -> dict:
        return package_stage.build_row(
            self.row, self.recipe, self.installed, self.archives, self.output, builder
        )

    def test_what_is_built_is_kept_with_its_digest_and_only_what_the_image_installs(self) -> None:
        entry = self.build(self.builder())
        self.assertEqual(
            (entry["outcome"], entry["attempts"], sorted(entry["files"])), ("built", 1, ["thing"])
        )
        record = entry["files"]["thing"]
        self.assertEqual(record["version"], "1.2-3.1")
        self.assertEqual(
            record["sha256"], lockfile.sha256_file(self.output / "packages" / record["file"])
        )

    def test_a_result_of_another_view_of_the_root_is_built_again(self) -> None:
        keys = [
            package_stage.result_key(self.row, self.installed, "root", ("-O2", "-O2"), visible)
            for visible in (["gcc"], ["gcc", "lib32-gcc-libs"])
        ]
        self.assertNotEqual(*keys)

    def test_a_failed_check_runs_once_more(self) -> None:
        entry = self.build(self.builder("check"))
        self.assertEqual((entry["outcome"], entry["attempts"], self.attempts), ("built", 2, [1, 2]))

    def test_a_check_that_fails_twice_takes_archs_package(self) -> None:
        entry = self.build(self.builder("check", "check"))
        self.assertEqual(
            (entry["outcome"], entry["fallback"], entry["files"]), ("arch", "check", {})
        )
        self.assertEqual(self.attempts, [1, 2])

    def test_a_failed_build_takes_archs_package_at_once(self) -> None:
        entry = self.build(self.builder("build"))
        self.assertEqual(
            (entry["outcome"], entry["fallback"], self.attempts), ("arch", "build", [1])
        )

    def test_a_release_number_other_than_archs_with_point_one_is_refused(self) -> None:
        for version in ("1.2-3", "1.2-3.2", "1.2-4.1"):
            with self.subTest(version), self.assertRaisesRegex(own.RebuiltError, "not 1.2-3.1"):
                self.build(self.builder(version=version))

    def test_a_package_unlike_archs_in_its_files_or_libraries_takes_archs(self) -> None:
        for files, said in (
            ({"usr/lib/libthing.so": elf("libc.so.6")}, "usr/share/thing: only in Arch's"),
            ({**self.FILES, "usr/lib/libthing.so": elf("libicu.so")}, "libicu.so"),
        ):
            with self.subTest(said):
                entry = self.build(self.builder(files=files))
                self.assertEqual((entry["outcome"], entry["fallback"]), ("arch", "contents"))
                self.assertIn(said, entry["detail"])

    def test_only_the_compilers_own_libraries_may_differ(self) -> None:
        def needs(*names: str) -> dict[str, str]:
            return {"usr/lib/libthing.so": " ".join(("elf2", *names))}

        c, m, atomic = "libc.so.6", "libm.so.6", "libatomic.so.1"
        for ours, theirs in (((c,), (c, m)), ((c, m), (c,)), ((c,), (atomic, c))):
            with self.subTest(ours=ours, theirs=theirs):
                self.assertEqual(own.compare_shapes(needs(*ours), needs(*theirs)), [])
        for ours, theirs in (((c,), (c, "libz.so.1")), ((atomic, c), (c,)), ((), (c,))):
            with self.subTest(ours=ours, theirs=theirs):
                self.assertTrue(own.compare_shapes(needs(*ours), needs(*theirs)))

    def test_a_recipe_at_another_version_than_the_pinned_one_takes_archs_without_a_build(
        self,
    ) -> None:
        self.installed["thing"].version = "1.3-1"
        entry = self.build(self.builder())
        self.assertEqual(
            (entry["outcome"], entry["fallback"], self.attempts), ("arch", "version", [])
        )

    def test_a_recipe_arch_did_not_build_from_takes_archs_without_a_build(self) -> None:
        package(
            self.archives / "thing.pkg.tar.zst", "thing", "1.2-3", self.FILES, pkgbuild="c" * 64
        )
        entry = self.build(self.builder())
        self.assertEqual(
            (entry["outcome"], entry["fallback"], self.attempts), ("arch", "recipe", [])
        )


class Receipts(Case):
    def setUp(self) -> None:
        super().setUp()
        self.rows = [
            own.Row("other", "d" * 40, "e" * 64, "default", "-", "-", "-"),
            own.Row("thing", "a" * 40, "b" * 64, "default", "-", "-", "-"),
        ]
        self.by_base = {
            "thing": {"thing": SimpleNamespace(version="1.2-3")},
            "other": {"other": SimpleNamespace(version="4-1")},
        }
        (self.directory / "packages").mkdir()
        path = self.directory / "packages/thing.pkg.tar.zst"
        package(path, "thing", "1.2-3.1", {})
        self.receipt = {
            "schema": own.RECEIPT_SCHEMA,
            "table_sha256": "t",
            "packages": [
                package_stage.arch_entry(self.rows[0], "build", "status 1", 1),
                package_stage.entry_for(
                    self.rows[1],
                    "built",
                    attempts=1,
                    files={
                        "thing": {
                            "file": path.name,
                            "sha256": lockfile.sha256_file(path),
                            "version": "1.2-3.1",
                        }
                    },
                ),
            ],
        }

    def errors(self) -> list[str]:
        return own.receipt_errors(self.receipt, self.rows, self.by_base, "t")

    def test_a_receipt_of_the_table_holds(self) -> None:
        self.assertEqual(self.errors(), [])
        self.assertEqual(own.record_errors(self.receipt, self.rows, "t"), [])

    def test_a_receipt_that_does_not_hold_says_what(self) -> None:
        cases = (
            (lambda r: r.update(table_sha256="u"), "another table"),
            (lambda r: r["packages"].pop(), "each row of the table once"),
            (lambda r: r["packages"][0].update(fallback=None), "without a reason"),
            (lambda r: r["packages"][1]["files"]["thing"].update(version="1.2-3"), "with .1"),
            (lambda r: r["packages"][1].update(files={}), "thing was not built"),
            (lambda r: r["packages"][1].update(commit="f" * 40), "not the recipe"),
            (lambda r: r["packages"][1].update(sums_only=["x.tar.xz"]), "does not name"),
            (lambda r: r["packages"][1].update(offline="wraps:glm"), "without a network"),
        )
        for change, said in cases:
            with self.subTest(said):
                self.setUp()
                change(self.receipt)
                self.assertIn(said, "; ".join(self.errors()))

    def test_the_publisher_refuses_a_record_that_is_not_there_or_not_with_point_one(self) -> None:
        self.assertTrue(own.record_errors(None, self.rows, "t"))
        self.receipt["packages"][1]["files"]["thing"]["version"] = "1.2-3"
        self.assertIn("with .1", "; ".join(own.record_errors(self.receipt, self.rows, "t")))

    def test_only_packages_of_the_image_are_taken_and_each_is_the_file_the_receipt_names(
        self,
    ) -> None:
        self.receipt["packages"][1]["files"]["cmake"] = {
            "file": "cmake.pkg.tar.zst",
            "sha256": "0" * 64,
            "version": "1-1.1",
        }
        ours = own.replacements(self.directory, self.receipt, {"thing", "other"})
        self.assertEqual(sorted(ours), ["thing"])
        package(
            self.directory / "packages/thing.pkg.tar.zst",
            "thing",
            "1.2-3.1",
            {"usr/bin/x": b"changed"},
        )
        with self.assertRaisesRegex(own.RebuiltError, "not the file the receipt records"):
            own.replacements(self.directory, self.receipt, {"thing"})


class OmittedPins(unittest.TestCase):
    """The omitted list pins versions; a package of ours carries the pinned one with `.1`, and only ours may."""

    ENTRIES = [omitted.Entry("file", "usr/lib/plugin.so", "thing", "2:1.2-3", "a test")]

    def installed(self, version: str) -> list:
        return [SimpleNamespace(name="thing", version=version, files=["usr/lib/plugin.so"])]

    def test_our_release_of_the_pinned_version_holds_for_our_packages_alone(self) -> None:
        omitted.check_pins(self.installed("2:1.2-3"), self.ENTRIES)
        omitted.check_pins(self.installed("2:1.2-3.1"), self.ENTRIES, {"thing": "2:1.2-3.1"})
        for version, ours in (
            ("2:1.2-3.1", None),
            ("2:1.2-4.1", {"thing": "2:1.2-4.1"}),
            ("2:1.2-3", {"thing": "2:1.2-3.1"}),
        ):
            with (
                self.subTest(version=version, ours=ours),
                self.assertRaisesRegex(ValueError, "does not hold"),
            ):
                omitted.check_pins(self.installed(version), self.ENTRIES, ours)


if __name__ == "__main__":
    unittest.main()
