#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The packages the image builds itself: the table's pins, the recipes, each row's outcome and the receipt.

The package files are real tar archives that a stub `zstd` decompresses (gzip here) and the recipe checkout
is a real Git repository; only makepkg is a stand-in.
"""

from __future__ import annotations

import inspect
import io
import json
import os
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
import venv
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
from arch_list_fixture import desc, write_list  # noqa: E402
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
        for offline, wraps, unseen, renamed, without in (
            ("meson:a-b=disabled", [], [], [], []),
            ("wraps:glm,stb", ["glm", "stb"], [], [], []),
            ("unseen:Lib/test/test_a.py,b.py", [], ["Lib/test/test_a.py", "b.py"], [], []),
            ("rename:src/a.c:_s1=text", [], [], ["src/a.c", "_s1", "text"], []),
            ("without:thing-doc,thing-tools=d.zip", [], [], [], ["thing-doc,thing-tools", "d.zip"]),
        ):
            with self.subTest(offline):
                row = self.read(self.row(offline=offline, reason="why"))[0]
                self.assertEqual((row.offline, row.wraps, row.unseen), (offline, wraps, unseen))
                self.assertEqual((row.renamed, row.without), (renamed, without))
        for offline in (
            "meson:a=b c",
            "meson:a=$(x)",
            "wraps:",
            "wraps:a;b",
            "pip:x",
            "unseen:",
            "unseen:/etc/passwd",
            "unseen:a/../b",
            "unseen:a b",
            "unseen:test_*.py",
            "rename:src/a.c",
            "rename:src/a.c:a=b c",
            "rename:/etc/a.c:a=b",
            "rename:src/a.c:a=$(x)",
            "without:thing-doc",
            "without:thing-doc=a/b.zip",
            "without:$(x)=a.zip",
            "without:thing-doc=a.zip;x",
        ):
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

    def test_a_fetch_that_was_dropped_is_done_again(self) -> None:
        row = self.checkout()
        upstream, self.recipe = self.recipe, self.directory / "cache/thing"
        real = subprocess.run
        dropped = [True]

        def run(argv: list[str], **kwargs):
            if "fetch" in argv and dropped:
                dropped.pop()
                raise subprocess.CalledProcessError(128, argv)
            return real(argv, **kwargs)

        with (
            mock.patch.object(package_stage.subprocess, "run", run),
            mock.patch.object(package_stage, "RECIPE_URL", str(upstream)),
        ):
            with self.assertRaises(subprocess.CalledProcessError):
                package_stage.fetch_recipe(row, self.recipe, fetch=True)
            self.assertFalse(self.recipe.exists())
            recipe = package_stage.fetch_recipe(row, self.recipe, fetch=True)
        self.assertEqual(recipe.base, "thing")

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

    def setUp(self) -> None:
        super().setUp()
        (self.directory / "recipes/thing").mkdir(parents=True)
        (self.directory / "sources").mkdir()

    def fetch(
        self, sums_only: str, *logs: str, network: bool = True
    ) -> tuple[dict, list[tuple[str, bool]]]:
        row = own.Row(
            "thing",
            "a" * 40,
            "b" * 64,
            "default",
            sums_only,
            "-",
            "-" if sums_only == "-" else "no key",
        )
        commands, answers = [], list(logs)

        def run(command: str, *, network: bool = False, **_) -> tuple[int, str]:
            commands.append((command, network))
            return (1, answers.pop(0)) if answers else (0, "")

        chroot = SimpleNamespace(
            path=self.directory / "root",
            run=run,
            clear=lambda: None,
            put=lambda *_: None,
            write=lambda *_: None,
            directories=lambda *_: None,
            sudo=self.sudo,
        )
        with mock.patch("builtins.print"):
            records = package_stage.fetch_sources(
                [row], chroot, self.directory, self.directory, fetch=network
            )
        return records["thing"], commands

    def sudo(self, *argv: str) -> None:
        if argv[0] == "cp":
            Path(argv[-1]).mkdir()
            (Path(argv[-1]) / "a.tar.xz").write_text("source")
        elif argv[0] == "rm":
            shutil.rmtree(argv[-1], ignore_errors=True)

    def test_a_package_left_out_is_left_out_of_the_fetch(self) -> None:
        written = []
        row = own.Row("thing", "a" * 40, "b" * 64, "default", "-", "without:thing-doc=d.zip", "why")
        chroot = SimpleNamespace(
            path=self.directory / "root",
            run=lambda *_, **__: (0, ""),
            clear=lambda: None,
            put=lambda *_: None,
            write=lambda name, text, append=False: written.append((name, text, append)),
            directories=lambda *_: None,
            sudo=self.sudo,
        )
        with mock.patch("builtins.print"):
            package_stage.fetch_sources([row], chroot, self.directory, self.directory, fetch=True)
        self.assertIn(
            ("build/recipes/thing/PKGBUILD", package_stage.leave_out("thing-doc", "d.zip"), True),
            written,
        )

    def test_a_named_source_is_fetched_again_without_the_signature_check(self) -> None:
        record, commands = self.fetch("a.tar.xz", makepkg_log(SUMS, MISSING))
        self.assertEqual(record["sums_only"], ["a.tar.xz"])
        self.assertEqual(["--skippgpcheck" in command for command, _ in commands], [False, True])
        self.assertEqual(sorted(record["files"]), ["a.tar.xz"])

    def test_an_unnamed_source_with_a_missing_key_fails(self) -> None:
        record, commands = self.fetch("-", makepkg_log(SUMS, MISSING))
        self.assertEqual((record["failed"], len(commands)), ("status 1", 1))

    def test_a_signature_that_does_not_hold_stops_the_stage_and_nothing_is_recorded(self) -> None:
        bad = "a.tar.xz ... FAILED (bad signature from public key 1)"
        for name, log in (
            ("bad", makepkg_log(SUMS, bad)),
            ("bad before a missing key of the same file", makepkg_log(SUMS, bad, MISSING)),
            (
                "a key the recipe does not name",
                makepkg_log(SUMS, "a.tar.xz ... FAILED (invalid public key 1)"),
            ),
        ):
            with self.subTest(name):
                with self.assertRaisesRegex(own.RebuiltError, "does not hold"):
                    self.fetch("a.tar.xz", log)
                self.assertEqual(list((self.directory / "sources").iterdir()), [])

    def test_cached_sources_are_taken_only_as_they_were_fetched(self) -> None:
        self.fetch("a.tar.xz", makepkg_log(SUMS, MISSING))
        self.assertEqual(self.fetch("a.tar.xz", network=False)[1], [])
        source = self.directory / "sources/thing/a.tar.xz"
        for name, change in (
            ("changed", lambda: source.write_text("other")),
            ("gone", source.unlink),
            ("one more", lambda: (source.parent / "extra").write_text("x")),
        ):
            with self.subTest(name):
                change()
                with self.assertRaisesRegex(own.RebuiltError, "not cached"):
                    self.fetch("a.tar.xz", network=False)
                self.assertEqual(len(self.fetch("a.tar.xz")[1]), 1)

    def test_without_the_network_a_recorded_failure_stands_and_nothing_else_is_tried(self) -> None:
        self.fetch("-", makepkg_log(SUMS, MISSING))
        record, commands = self.fetch("-", network=False)
        self.assertEqual((record["failed"], commands), ("status 1", []))
        # Online the failure is tried again.
        record, commands = self.fetch("-")
        self.assertEqual((record.get("failed"), len(commands)), (None, 1))

    def test_sources_checked_for_another_declaration_are_checked_again(self) -> None:
        self.fetch("a.tar.xz", makepkg_log(SUMS, MISSING))
        self.assertEqual(self.fetch("a.tar.xz")[1], [])
        record, commands = self.fetch("-", makepkg_log(SUMS, MISSING))
        self.assertEqual((record["failed"], len(commands)), ("status 1", 1))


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
            [
                "etc/x.conf",
                "usr/bin/docbook2man",
                "usr/lib/py/jinja2",
                "usr/share",
                "var/lib/pacman/local/other-1-1",
            ],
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


class Entering(Case):
    """ENTER, with stand-ins for the mounts and for chroot."""

    def enter(self, mount: int = 0, command: int = 0) -> tuple[int, int, str]:
        """(exit status, the entering shell's process, the parent of what it entered)."""
        tools = self.directory / "tools"
        tools.mkdir(exist_ok=True)
        said = self.directory / "parent"
        said.unlink(missing_ok=True)
        for name, body in (
            ("mount", f"exit {mount}"),
            ("ip", "exit 0"),
            ("chroot", f'echo "$PPID" > "{said}"; exit {command}'),
        ):
            (tools / name).write_text(f"#!/bin/sh\n{body}\n")
            (tools / name).chmod(0o755)
        process = subprocess.Popen(
            ["sh", "-c", package_stage.ENTER, "sh", str(self.directory), "no", "true", ""],
            env={"PATH": f"{tools}:/usr/bin:/bin"},
        )
        status = process.wait(timeout=60)
        return status, process.pid, said.read_text().strip() if said.is_file() else ""

    def test_the_shell_stays_as_process_one_and_gives_the_commands_status(self) -> None:
        for command in (0, 4, 137):
            with self.subTest(command):
                status, shell, parent = self.enter(command=command)
                self.assertEqual((status, parent), (command, str(shell)))

    def test_a_root_that_cannot_be_set_up_runs_no_command(self) -> None:
        status, _, parent = self.enter(mount=1)
        self.assertEqual((status, parent), (package_stage.NOT_SET_UP, ""))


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
            clear=lambda: None,
            directories=lambda *_: None,
            sudo=lambda *_: None,
            view=lambda visible: ("view", sorted(visible)),
            run=lambda command, **options: (ran.append((command, options["view"])), (1, ""))[1],
        )
        record = {"visible": {"thing": ["b", "a"]}, "wraps": {"thing": {"glm": {"url": self.URL}}}}
        builder = package_stage.MakepkgBuilder(
            chroot, self.directory, self.directory, {"default": ("-O2", "-O2")}, 1, 60, record
        )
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

    def test_files_the_table_takes_from_check_are_appended_to_the_recipe(self) -> None:
        written, _ = self.make("unseen:Lib/test/test_a.py")
        self.assertEqual(
            [(name, text) for name, text, append in written if append],
            [("build/recipes/thing/PKGBUILD", package_stage.check_without(["Lib/test/test_a.py"]))],
        )

    def test_a_rename_and_a_package_left_out_are_appended_to_the_recipe(self) -> None:
        for offline, appended in (
            ("rename:a.c:_s1=text", package_stage.rename_in("a.c", "_s1", "text")),
            ("without:thing-doc=doc.zip", package_stage.leave_out("thing-doc", "doc.zip")),
        ):
            with self.subTest(offline):
                written, _ = self.make(offline)
                self.assertEqual(
                    [(name, text) for name, text, append in written if append],
                    [("build/recipes/thing/PKGBUILD", appended)],
                )

    def run_recipe(self, text: str, script: str) -> tuple[int, str]:
        """`script` after makepkg's way of reading a recipe `text`, with `srcdir`; its status and output."""
        recipe = self.directory / "PKGBUILD"
        recipe.write_text(text)
        done = subprocess.run(
            [
                "bash",
                "-e",
                "-c",
                f'srcdir=$2; cd "$srcdir"; . "$1"; {script}',
                "-",
                str(recipe),
                str(self.directory),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        return done.returncode, done.stdout

    def test_a_name_is_renamed_in_its_file_after_the_recipes_own_prepare(self) -> None:
        source = self.directory / "Thing-1/a.c"
        source.parent.mkdir()
        rename = package_stage.rename_in("a.c", "_s1", "text")
        for prepare in ('prepare() { echo "int _s1, a_s1;" >> Thing-1/a.c; }\n', ""):
            with self.subTest(prepare):
                source.write_text("" if prepare else "int _s1, a_s1;\n")
                self.assertEqual(self.run_recipe(prepare + rename, "prepare")[0], 0)
                self.assertEqual(source.read_text(), "int text, a_s1;\n")
        source.write_text("int a_s1;\n")
        self.assertNotEqual(self.run_recipe(rename, "prepare")[0], 0)

    def test_a_package_is_left_out_with_its_source_and_that_sources_checksum(self) -> None:
        recipe = (
            "pkgname=(thing thing-doc thing-tools thing-gen)\n"
            "_v=1\n"
            "source=(https://example.invalid/thing-$_v.tar thing-doc-$_v.zip::https://example.invalid/d\n"
            "        keep.zip::https://example.invalid/thing-doc-$_v.zip fix.patch)\n"
            "sha256sums=(aaa bbb ccc ddd)\n"
            "b2sums=(eee fff ggg hhh)\n"
        )
        said = 'echo "${pkgname[@]}|${source[@]##*/}|${sha256sums[@]}|${b2sums[@]}|${#md5sums[@]}"'
        status, output = self.run_recipe(
            recipe + package_stage.leave_out("thing-doc,thing-gen", "thing-doc-1.zip"), said
        )
        self.assertEqual(
            (status, output),
            (
                0,
                "thing thing-tools|thing-1.tar thing-doc-1.zip fix.patch|aaa ccc ddd|eee ggg hhh|0\n",
            ),
        )
        status, _ = self.run_recipe(recipe + package_stage.leave_out("thing-doc", "gone.zip"), said)
        self.assertNotEqual(status, 0)

    def check(self, *unseen: str) -> tuple[int, str]:
        """A recipe's check() under `unseen`, as makepkg runs it; its status and the tests it saw."""
        source = self.directory / "src/Thing-1/Lib/test"
        source.mkdir(parents=True, exist_ok=True)
        for name in ("a.py", "b.py", "c.py"):
            (source / name).write_text(name)
        recipe = self.directory / "PKGBUILD"
        recipe.write_text(
            'check() {\n  cd Thing-1/Lib/test\n  ls *.py > "$srcdir/seen"\n}\n'
            + package_stage.check_without([f"Lib/test/{name}" for name in unseen])
        )
        script = 'srcdir=$2; cd "$srcdir"; . "$1"; check'
        done = subprocess.run(
            ["bash", "-e", "-c", script, "-", str(recipe), str(self.directory / "src")],
            capture_output=True,
            check=False,
        )
        self.assertEqual(sorted(path.name for path in source.iterdir())[-1], "c.py")
        seen = self.directory / "src/seen"
        return done.returncode, seen.read_text() if seen.is_file() else ""

    def test_check_does_not_see_the_files_taken_from_it_and_they_come_back(self) -> None:
        self.assertEqual(self.check("a.py", "b.py"), (0, "c.py\n"))
        self.assertEqual(
            sorted(path.name for path in (self.directory / "src/Thing-1/Lib/test").iterdir()),
            ["a.py", "b.py", "c.py"],
        )

    def test_a_file_to_take_from_check_that_is_not_there_fails_it(self) -> None:
        status, seen = self.check("d.py")
        self.assertNotEqual(status, 0)
        self.assertEqual(seen, "")


class Stage(Case):
    """build() and the import on two bases that are the two widths of one library, with a stand-in for the build
    root that runs makepkg as told. The builder, the stage's files and the receipt are real."""

    BASES = ("lib32-thing", "thing")

    def setUp(self) -> None:
        super().setUp()
        self.inputs, self.work, self.output = (
            self.directory / name for name in ("inputs", "work", "output")
        )
        self.rows = [
            own.Row(base, "a" * 40, "b" * 64, "default", "-", "-", "-") for base in self.BASES
        ]
        (self.inputs / "arch/packages").mkdir(parents=True)
        self.packages, cache = {}, {}
        for base in self.BASES:
            filename = f"{base}.pkg.tar.zst"
            package(
                self.inputs / "arch/packages" / filename,
                base,
                "1.2-3",
                {f"usr/lib/{base}": b"arch"},
                pkgbuild="b" * 64,
            )
            self.packages[base] = SimpleNamespace(version="1.2-3", base=base, filename=filename)
            sources = self.inputs / own.DIRECTORY / "sources" / base
            sources.mkdir(parents=True)
            (sources / "a.tar.xz").write_text(base)
            cache[base] = package_stage.cache_digest(sources)
        self.record = {
            "arch_snapshot": lockfile.read_lock()["arch_snapshot"],
            "table_sha256": own.table_digest(),
            "root_sha256": "c" * 64,
            "tools": {"gcc": "1-1"},
            "visible": {base: ["gcc"] for base in self.BASES},
            "sources": {base: {"a.tar.xz": "d" * 64} for base in self.BASES},
            "cache": cache,
            "sums_only": {},
            "wraps": {},
            "failed_sources": {},
        }
        self.flags, self.failing, self.ran, self.cpus = ARCH_FLAGS, {}, [], set()
        for patch in (
            mock.patch.object(own, "read_table", lambda: self.rows),
            mock.patch.object(
                own,
                "image_packages",
                lambda _: (set(self.packages), SimpleNamespace(packages=self.packages)),
            ),
            mock.patch.object(
                package_stage,
                "check_recipe",
                lambda row, _: own.Recipe(row.base, "1.2-3", (row.base,), ()),
            ),
            mock.patch.object(package_stage, "Chroot", self.root),
            mock.patch("builtins.print"),
        ):
            self.enterContext(patch)

    def root(self, _archive: Path, _digest: str, work: Path) -> SimpleNamespace:
        path = work / "packages-root"

        def clear() -> None:
            shutil.rmtree(path / "build", ignore_errors=True)
            for name in ("home", "out"):
                (path / "build" / name).mkdir(parents=True)

        def run(command: str, *, cpus: int = 0, **_) -> tuple[int, str]:
            base = command.split("cd /build/recipes/")[1].split(" ")[0]
            self.ran.append(base)
            self.cpus.add(cpus)
            self.assertEqual(list((path / "build/home").iterdir()), [], "another attempt's home")
            (path / "build/home/left").write_text(base)
            how = self.failing.get(base)
            if how == "disk":
                raise OSError(28, "No space left on device")
            if how != "missing":
                made = path / f"build/out/{base}-1.2-3.1.pkg.tar.zst"
                package(made, base, "1.2-3.1", {f"usr/lib/{base}": b"ours"})
            return (1 if how == "build" else 0), ""

        return SimpleNamespace(
            path=path,
            arch_flags=lambda: (self.flags, self.flags),
            clear=clear,
            write=lambda *_, **__: None,
            put=lambda _, name: path / name,
            view=lambda _: None,
            sudo=lambda *_: None,
            run=run,
        )

    def stage(self, jobs: int = 1, only: tuple[str, ...] = ()) -> int:
        (self.inputs / own.DIRECTORY / "inputs.json").write_text(json.dumps(self.record))
        self.ran.clear()
        return package_stage.build(
            self.inputs,
            self.work,
            self.output,
            only=list(only),
            budget=0,
            timeout=60,
            jobs=jobs,
        )

    def imported(self) -> tuple[dict, list[str]]:
        receipt, ours = own.verified(self.inputs, self.output)
        return {entry["base"]: entry for entry in receipt["packages"]}, sorted(ours)

    def test_what_is_built_is_imported_with_the_build_tools_and_on_the_jobs_asked_for(self) -> None:
        self.assertEqual(self.stage(jobs=3), 0)
        entries, ours = self.imported()
        self.assertEqual((ours, self.cpus), (list(self.BASES), {3}))
        self.assertEqual(own.read_receipt(self.output)["build_tools"], {"gcc": "1-1"})

    def test_a_resume_builds_nothing_and_any_change_of_what_a_row_was_made_from_builds_it_again(
        self,
    ) -> None:
        self.assertEqual(self.stage(), 0)
        self.assertEqual(self.ran, list(self.BASES))
        self.assertEqual(self.stage(), 0)
        self.assertEqual(self.ran, [])
        cached = self.inputs / own.DIRECTORY / "sources/thing"

        def fetched_again() -> None:
            (cached / "a.tar.xz").write_text("another")
            self.record["cache"]["thing"] = package_stage.cache_digest(cached)

        for name, change, rebuilt in (
            ("sources", lambda: self.record["sources"]["thing"].update(x="e" * 64), ["thing"]),
            ("cached bytes", fetched_again, ["thing"]),
            ("wraps", lambda: self.record["wraps"].update(thing={"glm": {}}), ["thing"]),
            ("visible", lambda: self.record["visible"].update(thing=["gcc", "nasm"]), ["thing"]),
            ("root", lambda: self.record.update(root_sha256="e" * 64), list(self.BASES)),
            ("flags", lambda: setattr(self, "flags", ARCH_FLAGS + " -g1"), list(self.BASES)),
            (
                "the stage's code",
                lambda: self.enterContext(
                    mock.patch.object(own, "producer_digest", lambda: "another")
                ),
                list(self.BASES),
            ),
        ):
            with self.subTest(name):
                change()
                self.assertEqual(self.stage(), 0)
                self.assertEqual(self.ran, rebuilt)
                self.imported()
        self.assertEqual(self.stage(jobs=4), 0)
        self.assertEqual(self.ran, list(self.BASES))

    def test_a_source_that_now_fails_takes_archs_without_a_build(self) -> None:
        self.assertEqual(self.stage(), 0)
        self.record["failed_sources"] = {"thing": "status 1"}
        self.assertEqual(self.stage(), 0)
        entries, ours = self.imported()
        self.assertEqual((self.ran, entries["thing"]["fallback"], ours), ([], "sources", []))

    def test_cached_sources_that_changed_stop_the_build(self) -> None:
        (self.inputs / own.DIRECTORY / "sources/thing/a.tar.xz").write_text("changed")
        with self.assertRaisesRegex(own.RebuiltError, "not the ones fetched"):
            self.stage()

    def test_no_receipt_stands_during_a_rebuild_and_an_old_one_is_not_imported(self) -> None:
        self.assertEqual(self.stage(), 0)
        old = (self.output / own.RECEIPT).read_text()
        self.record["root_sha256"] = "e" * 64
        self.failing = {"thing": "disk"}
        with self.assertRaisesRegex(OSError, "No space"):
            self.stage()
        self.assertFalse((self.output / own.RECEIPT).exists())
        (self.output / own.RECEIPT).write_text(old)
        with self.assertRaisesRegex(own.RebuiltError, "another build root"):
            self.imported()
        self.record["root_sha256"] = "c" * 64
        self.record["sources"]["thing"] = {"a.tar.xz": "e" * 64}
        (self.inputs / own.DIRECTORY / "inputs.json").write_text(json.dumps(self.record))
        with self.assertRaisesRegex(own.RebuiltError, "thing: not built from the prepared inputs"):
            self.imported()
        with (
            mock.patch.object(own, "producer_digest", lambda: "another"),
            self.assertRaisesRegex(own.RebuiltError, "another version of the stage"),
        ):
            self.imported()
        receipt = json.loads(old)
        receipt["packages"][1]["commit"] = "f" * 40
        (self.output / own.RECEIPT).write_text(json.dumps(receipt))
        self.record["sources"]["thing"] = {"a.tar.xz": "d" * 64}
        (self.inputs / own.DIRECTORY / "inputs.json").write_text(json.dumps(self.record))
        with self.assertRaisesRegex(own.RebuiltError, "not the recipe"):
            self.imported()

    def test_both_widths_take_archs_when_either_does_and_a_mix_is_refused(self) -> None:
        for fallen, follower in (self.BASES, self.BASES[::-1]):
            with self.subTest(fallen):
                shutil.rmtree(self.output, ignore_errors=True)
                self.failing = {fallen: "build"}
                self.assertEqual(self.stage(), 0)
                entries, ours = self.imported()
                self.assertEqual((entries[fallen]["fallback"], ours), ("build", []))
                self.assertEqual(
                    [entries[follower][key] for key in ("outcome", "fallback", "detail")],
                    ["arch", "partner", f"{fallen}: build"],
                )
        # Its own result is kept, and a receipt that takes it beside Arch's other width is refused.
        built = json.loads((self.output / f"results/{self.BASES[0]}.json").read_text())
        self.assertEqual(built["outcome"], "built")
        built.pop("seconds")
        receipt = json.loads((self.output / own.RECEIPT).read_text())
        receipt["packages"][0] = built
        (self.output / own.RECEIPT).write_text(json.dumps(receipt))
        with self.assertRaisesRegex(own.RebuiltError, "ours while thing is Arch's"):
            self.imported()

    def test_a_package_that_was_not_made_takes_archs(self) -> None:
        self.failing = {"thing": "missing"}
        self.assertEqual(self.stage(), 0)
        entry = self.imported()[0]["thing"]
        self.assertEqual((entry["fallback"], entry["detail"]), ("contents", "not made: thing"))

    def test_a_torn_result_and_a_damaged_package_are_made_again(self) -> None:
        self.assertEqual(self.stage(), 0)
        (self.output / "results/thing.json").write_text('{"base":')
        self.assertEqual(self.stage(), 0)
        self.assertEqual(self.ran, ["thing"])
        next((self.output / "packages").glob("lib32-thing-*")).write_bytes(b"torn")
        self.assertEqual(self.stage(only=("thing",)), 3)
        self.assertFalse((self.output / own.RECEIPT).exists())
        self.assertEqual(self.stage(), 0)
        self.assertEqual(self.ran, ["lib32-thing"])

    def test_one_run_at_a_time_uses_a_work_root(self) -> None:
        self.work.mkdir()
        with package_stage.stage_lock(self.work):
            with self.assertRaisesRegex(own.RebuiltError, "another run"):
                self.stage()

    def test_limits_below_what_they_bound_are_refused(self) -> None:
        for option, value in (("--jobs", "0"), ("--timeout", "0"), ("--budget", "-1")):
            place = str(self.directory / "place")
            argv = ["stage", "--inputs", place, "--work", place, "--output", place, option, value]
            with (
                self.subTest(option),
                mock.patch.object(sys, "argv", argv),
                mock.patch("sys.stderr", io.StringIO()),
                self.assertRaises(SystemExit),
            ):
                package_stage.main()


class RunLine(Case):
    """What a command in the root is started with."""

    MARK = f"{package_stage.STARTED}\n".encode()

    def argv(
        self, *, status: int = 0, started: bool = True, said: bytes = b"", **options
    ) -> list[str]:
        seen: list[list[str]] = []
        chroot = package_stage.Chroot.__new__(package_stage.Chroot)
        chroot.path, chroot.commands = self.directory / "root", self.directory / "commands.lock"

        def run(argv: list[str], **kwargs) -> SimpleNamespace:
            seen.append(argv)
            said_first = self.MARK if started else b""
            if "stdout" in kwargs and hasattr(kwargs["stdout"], "write"):
                kwargs["stdout"].write(said_first + b"x" * 30000 + b"the end")
            return SimpleNamespace(returncode=status, stdout=said_first + said)

        with mock.patch.object(package_stage.subprocess, "run", run):
            self.output = chroot.run("true", **options)[1]
        return seen[0]

    def test_only_a_fetch_has_the_network_and_the_jobs_bound_every_process(self) -> None:
        self.assertIn("--net", self.argv())
        self.assertNotIn("--net", self.argv(network=True))
        self.assertNotIn("taskset", self.argv())
        allowed = mock.patch.object(
            package_stage.os, "sched_getaffinity", lambda _: {9, 3, 7, 4}, create=True
        )
        with allowed:
            for jobs, cpus in ((3, "3,4,7"), (8, "3,4,7,9")):
                argv = self.argv(cpus=jobs)
                self.assertEqual(
                    argv[argv.index("taskset") + 1 :][:3], ["--cpu-list", cpus, "unshare"]
                )
        self.assertEqual(argv[:3], ["sudo", "-n", "flock"])

    def test_no_failure_is_the_commands_before_the_inside_of_the_root_said_it_started(self) -> None:
        for status, log in ((1, None), (0, None), (137, self.directory / "log")):
            with self.assertRaisesRegex(own.RebuiltError, "never started"):
                self.argv(status=status, started=False, log=log)
        argv = self.argv(said=b"output\n")
        self.assertEqual(self.output, "output\n", "the mark is no part of what the command said")
        # The mark is what the shell in the root says first, and the command's status stays its own.
        command = argv[-2].replace("true", "false")
        done = subprocess.run(["bash", "-c", command], capture_output=True, check=False)
        self.assertEqual((done.returncode, done.stdout), (1, self.MARK))

    def test_every_writer_of_root_holds_the_commands_lock(self) -> None:
        chroot = package_stage.Chroot.__new__(package_stage.Chroot)
        chroot.path, chroot.commands = self.directory / "root", self.directory / "commands.lock"
        (chroot.path / "var/lib/pacman/local").mkdir(parents=True)
        seen: list[list[str]] = []

        def run(argv: list[str], **_) -> SimpleNamespace:
            seen.append(argv)
            return SimpleNamespace(returncode=0, check_returncode=lambda: None)

        with mock.patch.object(package_stage.subprocess, "run", run):
            chroot.add_user()
            chroot.clear()
            chroot.put(self.directory, "build/recipes/thing")
            chroot.write("build/makepkg.conf", "text")
            chroot.view(set())
        prefix = ["sudo", "-n", *package_stage.locked(chroot.commands)]
        self.assertEqual([argv for argv in seen if argv[: len(prefix)] != prefix], [])
        self.assertGreater(len(seen), 12)
        with self.assertRaisesRegex(own.RebuiltError, "earlier command"):
            with mock.patch.object(
                package_stage.subprocess,
                "run",
                lambda *_, **__: SimpleNamespace(returncode=package_stage.LOCK_HELD),
            ):
                chroot.clear()

    def test_a_command_that_never_ran_for_a_held_lock_is_no_result(self) -> None:
        with self.assertRaisesRegex(own.RebuiltError, "earlier command"):
            self.argv(status=package_stage.LOCK_HELD)

    def test_a_root_that_could_not_be_set_up_is_no_result(self) -> None:
        with self.assertRaisesRegex(own.RebuiltError, "could not be set up"):
            self.argv(status=package_stage.NOT_SET_UP)

    def test_only_a_setup_that_failed_has_that_status(self) -> None:
        for mount, status in ((1, package_stage.NOT_SET_UP), (0, 5)):
            # Stand-ins for what needs root; the command ends with 5.
            for name, code in (("mount", mount), ("ip", 0), ("chroot", 5)):
                (self.directory / "bin" / name).write_text(f"#!/bin/sh\nexit {code}\n")
                (self.directory / "bin" / name).chmod(0o755)
            argv = ["sh", "-c", package_stage.ENTER, "sh", str(self.directory), "no", "true", ""]
            done = subprocess.run(argv, capture_output=True, check=False)
            self.assertEqual(done.returncode, status, done.stderr)

    def test_a_log_is_read_from_its_end(self) -> None:
        self.argv(log=self.directory / "log")
        self.assertEqual(len(self.output), package_stage.LOG_TAIL)
        self.assertTrue(self.output.endswith("the end"))


class KilledRun(Case):
    """The stage killed during a command: what it started still holds the work root."""

    def stub(self, name: str, text: str) -> None:
        path = self.directory / "bin" / name
        path.write_text(text)
        path.chmod(0o755)

    def killed_while(self, script: str, pid_file: Path, work: Path, archive: Path) -> None:
        """A run of `script` killed once `pid_file` names what it started; the work root is refused until
        that process is gone."""
        digest = lockfile.sha256_file(archive)
        self.stub("sudo", '#!/bin/sh\nshift\nexec "$@"\n')
        self.stub("timeout", '#!/bin/sh\nshift 2\nexec "$@"\n')
        # flock(1) --wait SECONDS --conflict-exit-code STATUS FILE COMMAND: the command inherits the locked file.
        self.stub(
            "flock",
            f"#!{sys.executable}\n"
            "import fcntl, os, sys, time\n"
            "wait, held_status, name, command = float(sys.argv[2]), int(sys.argv[4]), sys.argv[5], sys.argv[6:]\n"
            "held = os.open(name, os.O_RDWR | os.O_CREAT)\n"
            "deadline = time.monotonic() + wait\n"
            "while True:\n"
            "    try:\n"
            "        fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
            "        break\n"
            "    except BlockingIOError:\n"
            "        if time.monotonic() >= deadline:\n"
            "            sys.exit(held_status)\n"
            "        time.sleep(0.01)\n"
            "os.set_inheritable(held, True)\n"
            "os.execvp(command[0], command)\n",
        )
        driver = subprocess.Popen(
            [
                sys.executable,
                "-B",
                "-c",
                "import sys\nfrom pathlib import Path\nsys.path.insert(0, sys.argv[1])\n"
                "import package_stage\n"
                "work, archive = Path(sys.argv[2]), Path(sys.argv[3])\n"
                "root = package_stage.Chroot(archive, sys.argv[4], work)\n" + script,
                str(ROOT / "tools/rootfs/steam-x86_64"),
                str(work),
                str(archive),
                digest,
            ]
        )
        self.addCleanup(driver.wait, 5)
        self.addCleanup(driver.kill)
        deadline = time.monotonic() + 20
        while not (pid_file.is_file() and pid_file.read_text().strip()):
            self.assertLess(time.monotonic(), deadline, "the command did not start")
            time.sleep(0.02)
        left = int(pid_file.read_text())
        try:
            driver.kill()
            driver.wait(5)
            with (
                mock.patch.object(package_stage, "LOCK_WAIT", 0.2),
                self.assertRaisesRegex(own.RebuiltError, "earlier run"),
            ):
                package_stage.Chroot(archive, digest, work)
        finally:
            os.kill(left, signal.SIGKILL)
        # The kill is not waited for: the check waits for the lock itself.
        package_stage.Chroot(archive, digest, work)

    def test_a_work_root_is_not_used_while_a_command_of_a_killed_run_lives(self) -> None:
        pid_file = self.directory / "pid"
        self.stub("unshare", f'#!/bin/sh\necho $$ > "{pid_file}"\nexec sleep 60\n')
        work = self.directory / "work"
        (work / "packages-root").mkdir(parents=True)
        (self.directory / "archive").write_text("archive")
        (work / ".packages-root").write_text(lockfile.sha256_file(self.directory / "archive"))
        self.killed_while(
            "root.run('true', log=work / 'log')\n", pid_file, work, self.directory / "archive"
        )

    def test_a_work_root_is_not_used_while_an_extraction_of_a_killed_run_lives(self) -> None:
        pid_file = self.directory / "pid"
        # The first extraction stays; the one that follows the refusal ends.
        self.stub(
            "tar",
            '#!/bin/sh\nfor last; do :; done\nmkdir -p "$last/etc"\n'
            f'[ -e "{pid_file}" ] && exit 0\necho $$ > "{pid_file}"\nexec sleep 60\n',
        )
        work = self.directory / "work"
        work.mkdir()
        (self.directory / "archive").write_text("archive")
        self.killed_while("", pid_file, work, self.directory / "archive")


# Loaded in every process of FromACopy's Python; it acts in the copy's alone. The build root and the recipe's
# checkout stand in, and what the process reads of the checkout, but to compare, is written down. STAGE_TEST
# says where, and what to do to the run.
HOOK = r"""
import atexit, io, json, os, sys, tarfile
from pathlib import Path


def arm():
    told = json.loads(os.environ["STAGE_TEST"])
    checkout = os.path.realpath(told["checkout"]) + os.sep
    read = []

    def audit(event, arguments):
        if event != "open" or not isinstance(arguments[0], str) or set(arguments[1] or "r") & set("wa+"):
            return
        if os.path.realpath(arguments[0]).startswith(checkout):
            frame = sys._getframe()
            while frame and frame.f_code.co_name != "changed_files":
                frame = frame.f_back
            if not frame:
                read.append(arguments[0])

    def report():
        files = [getattr(module, "__file__", None) for module in list(sys.modules.values())]
        ours = [file for file in files if file and (file.startswith(checkout) or "/producer/" in file)]
        table = sys.modules.get("rebuilt_packages")
        found = {"read": read, "modules": ours, "own": str(table and table.HERE), "path": sys.path}
        Path(told["report"]).write_text(json.dumps(found))

    class Root:
        def __init__(self, _archive, _digest, work):
            self.path = work / "packages-root"
            (self.path / "build/out").mkdir(parents=True, exist_ok=True)
            if told.get("update"):
                with open(told["update"], "ab") as stream:
                    stream.write(told["more"].encode())

        def arch_flags(self):
            return told["flags"], told["flags"]

        def clear(self):
            for file in (self.path / "build/out").iterdir():
                file.unlink()

        def put(self, _, name):
            return self.path / name

        def write(self, *_, **__):
            pass

        sudo = view = write

        def run(self, command, **_):
            base = command.split("cd /build/recipes/")[1].split(" ")[0]
            print("building", base, flush=True)
            made = self.path / f"build/out/{base}-1.2-3.1.pkg.tar.zst"
            package(made, base, "1.2-3.1", {f"usr/lib/{base}": b"ours"})
            return 0, ""

    def profile(frame, event, _):
        code = frame.f_code
        if event == "call" and code.co_qualname == "build" and code.co_filename.endswith("package_stage.py"):
            sys.setprofile(None)
            stage = frame.f_globals
            stage["Chroot"] = Root
            stage["check_recipe"] = lambda row, _: stage["own"].Recipe(row.base, "1.2-3", (row.base,), ())

    if told.get("preload"):
        directory, module = told["preload"]
        sys.path.insert(0, directory)
        __import__(module)
        sys.path.pop(0)
    sys.addaudithook(audit)
    atexit.register(report)
    sys.setprofile(profile)


if os.environ.get("DECKARIUM_STAGE_CHECKOUT"):
    arm()
"""


class FromACopy(Case):
    """build-packages.sh's own command in fresh processes, from a checkout made of the repository's files with a
    synthetic day, its lists and inputs. The build root and the recipe's checkout are stand-ins."""

    STAGE = "tools/rootfs/steam-x86_64"
    BASES = ("lib32-thing", "thing")

    def setUp(self) -> None:
        super().setUp()
        self.inputs, self.work, self.output, self.checkout = (
            self.directory / name for name in ("inputs", "work", "output", "checkout")
        )
        self.stage = self.checkout / self.STAGE
        shutil.copytree(ROOT / self.STAGE, self.stage, ignore=shutil.ignore_patterns("__pycache__"))
        imported = "tools/rootfs/vulkan/build_archives.py"
        (self.checkout / imported).parent.mkdir()
        shutil.copyfile(ROOT / imported, self.checkout / imported)
        lists = {"base": "thing", "desktop": "", "fonts": "", "lib32": "lib32-thing", "builder": ""}
        for name, names in lists.items():
            (self.stage / f"packages/{name}.txt").write_text(f"{names}\n")
        table = self.stage / "metadata/rebuilt-packages.tsv"
        rows = [[base, "a" * 40, "b" * 64, "default", "-", "-", "-"] for base in self.BASES]
        table.write_text("".join("\t".join(row) + "\n" for row in [own.HEADER.split("\t"), *rows]))
        (self.stage / "metadata/omitted.tsv").write_text(f"{omitted.HEADER}\n")

        (self.inputs / "arch/packages").mkdir(parents=True)
        lock = lockfile.read_lock()
        for repository in lockfile.ARCH_REPOSITORIES:
            listed = [desc(base, "1.2-3") for base in self.BASES] if repository == "core" else []
            listed = listed or [desc(f"{repository}-filler")]
            path = write_list(self.inputs / f"arch/{repository}.db", listed)
            lock["arch_repositories"][repository] = lockfile.sha256_file(path)
        (self.stage / "sources.json").write_text(json.dumps(lock))
        cache = {}
        for base in self.BASES:
            package(
                self.inputs / f"arch/packages/{base}-1.2-3-x86_64.pkg.tar.zst",
                base,
                "1.2-3",
                {f"usr/lib/{base}": b"arch"},
                pkgbuild="b" * 64,
            )
            sources = self.inputs / own.DIRECTORY / "sources" / base
            sources.mkdir(parents=True)
            (sources / "a.tar.xz").write_text(base)
            cache[base] = package_stage.cache_digest(sources)
        self.record = {
            "arch_snapshot": lock["arch_snapshot"],
            "table_sha256": lockfile.sha256_file(table),
            "root_sha256": "c" * 64,
            "tools": {"gcc": "1-1"},
            "visible": {base: ["gcc"] for base in self.BASES},
            "sources": {base: {"a.tar.xz": "d" * 64} for base in self.BASES},
            "cache": cache,
            "sums_only": {},
            "wraps": {},
            "failed_sources": {},
        }

        venv.EnvBuilder(with_pip=False, symlinks=True).create(self.directory / "python")
        [site] = (self.directory / "python").glob("lib/python*/site-packages")
        (site / "stage_hook.py").write_text(HOOK + "\n\n" + inspect.getsource(package))
        (site / "stage_hook.pth").write_text("import stage_hook\n")

    def run_stage(self, **told) -> tuple[subprocess.CompletedProcess, dict]:
        (self.inputs / own.DIRECTORY / "inputs.json").write_text(json.dumps(self.record))
        report = self.directory / "report.json"
        report.unlink(missing_ok=True)
        told |= {"checkout": str(self.checkout), "report": str(report), "flags": ARCH_FLAGS}
        command = [
            str(self.directory / "python/bin/python"),
            "-B",
            str(self.stage / "package_stage.py"),
        ]
        for name in ("inputs", "work", "output"):
            command += [f"--{name}", str(getattr(self, name))]
        done = subprocess.run(
            [*command, "--jobs", "1"],
            capture_output=True,
            text=True,
            check=False,
            timeout=60,
            # The checkout on the module path of whoever starts a run.
            env={**os.environ, "PYTHONPATH": str(self.stage), "STAGE_TEST": json.dumps(told)},
        )
        return done, json.loads(report.read_text()) if report.is_file() else {}

    def imported(self) -> list[str]:
        """What the image's build would take, asked of the checkout in a fresh process."""
        script = (
            "import sys\nfrom pathlib import Path\nsys.path.insert(0, sys.argv[1])\n"
            "import rebuilt_packages as own\n"
            "print(*sorted(own.verified(Path(sys.argv[2]), Path(sys.argv[3]))[1]))\n"
        )
        done = subprocess.run(
            [
                sys.executable,
                "-B",
                "-c",
                script,
                str(self.stage),
                str(self.inputs),
                str(self.output),
            ],
            capture_output=True,
            text=True,
            check=False,
            timeout=60,
        )
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.split()

    def copied(self) -> tuple[Path, list[str]]:
        [copy] = (self.work / "producer").iterdir()
        files = (path for path in copy.rglob("*") if path.is_file())
        return copy, sorted(path.relative_to(copy).as_posix() for path in files)

    def test_a_run_takes_nothing_of_the_checkout_but_to_compare(self) -> None:
        done, report = self.run_stage()
        self.assertEqual(done.returncode, 0, done.stderr)
        copy, _ = self.copied()
        self.assertEqual(report["own"], str(copy / self.STAGE))
        self.assertEqual(report["read"], [])
        self.assertEqual(
            [entry for entry in report["path"] if entry.startswith(str(self.checkout))], []
        )
        self.assertEqual(
            [file for file in report["modules"] if not file.startswith(f"{copy}/")], []
        )
        loaded = {Path(file).name for file in report["modules"]}
        self.assertLessEqual({"package_files.py", "prepare-inputs.py", "build_archives.py"}, loaded)
        self.assertEqual(self.imported(), list(self.BASES))

    def test_a_change_of_any_copied_file_during_a_run_leaves_no_receipt(self) -> None:
        done, _ = self.run_stage()
        self.assertEqual(done.returncode, 0, done.stderr)
        _, names = self.copied()
        self.assertIn(f"{self.STAGE}/build-packages.sh", names)
        for name in names:
            with self.subTest(name):
                shutil.rmtree(self.output)
                more = "\n" if name.endswith(".json") else "# the next version\n"
                done, _ = self.run_stage(update=str(self.checkout / name), more=more)
                self.assertEqual(done.returncode, 1, done.stdout + done.stderr)
                self.assertIn(f"no receipt: {name} changed in the checkout", done.stderr)
                self.assertEqual(done.stdout.count("building "), 2)
                self.assertFalse((self.output / own.RECEIPT).exists())
                # The next run is of the new files: nothing the old ones built stands for them.
                table = self.stage / "metadata/rebuilt-packages.tsv"
                self.record["table_sha256"] = lockfile.sha256_file(table)
                done, _ = self.run_stage()
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
                self.assertEqual(done.stdout.count("building "), 2)
                self.assertEqual(self.imported(), list(self.BASES))

    def test_a_module_from_elsewhere_stops_the_run(self) -> None:
        elsewhere = self.directory / "elsewhere"
        elsewhere.mkdir()
        shutil.copyfile(self.stage / "arch_repo.py", elsewhere / "arch_repo.py")
        (self.stage / "unlisted.py").write_text("")
        # From the checkout one the copy holds, the one that says where the repository is, and one the copy does
        # not hold; and one of the copy's names from anywhere else.
        for directory, module in (
            (self.stage, "arch_repo"),
            (self.stage, "steam_inputs"),
            (self.stage, "unlisted"),
            (elsewhere, "arch_repo"),
        ):
            with self.subTest(f"{directory.name}/{module}"):
                done, _ = self.run_stage(preload=[str(directory), module])
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn(f"not of this run's copy: {directory / module}.py", done.stderr)
                self.assertNotIn("building", done.stdout)
                self.assertFalse((self.output / own.RECEIPT).exists())


class Preparing(Case):
    """fetch() on a synthetic day: the lists, the package files and the recipe's commit are real; the build root
    is a stand-in, and prepare-base.sh is not run."""

    def setUp(self) -> None:
        super().setUp()
        self.inputs = self.directory / "inputs"
        own_inputs = self.inputs / own.DIRECTORY
        recipe = own_inputs / "recipes/thing"
        recipe.mkdir(parents=True)
        git(recipe, "init", "-q", ".")
        (recipe / "PKGBUILD").write_text(PKGBUILD)
        (recipe / ".SRCINFO").write_text(
            "pkgbase = thing\n\tpkgver = 1.2\n\tpkgrel = 3\n\npkgname = thing\n"
        )
        git(recipe, "add", ".")
        git(recipe, "commit", "-q", "-m", "recipe")
        self.row = own.Row(
            "thing",
            git(recipe, "rev-parse", "HEAD").strip(),
            lockfile.sha256_bytes(PKGBUILD.encode()),
            "default",
            "-",
            "-",
            "-",
        )
        cache = self.inputs / "arch/packages"
        cache.mkdir(parents=True)
        listed = []
        # gcc is also the builder root's and lib32-left an image package that metadata/omitted.tsv drops.
        for name in ("base-devel", "gcc", "thing", "lib32-left", "tool"):
            path = cache / f"{name}-1-1-x86_64.pkg.tar.zst"
            package(path, name, "1-1", {".BUILDINFO": b"installed = gcc-1-1-x86_64\n"})
            Path(f"{path}.sig").write_bytes(f"signature of {name}".encode())
            listed.append(
                desc(
                    name,
                    csize=path.stat().st_size,
                    sha256=lockfile.sha256_file(path),
                    depends=("gcc",) if name == "base-devel" else (),
                )
            )
        lock = lockfile.read_lock()
        for repository, rows in (
            ("core", listed),
            ("extra", [desc("unused")]),
            ("multilib", [desc("lib32-unused")]),
        ):
            listing = write_list(self.inputs / "arch" / f"{repository}.db", rows)
            lock["arch_repositories"][repository] = lockfile.sha256_file(listing)
        lists = {
            "first": ["thing"],
            "builder": ["gcc"],
            "packager": ["base-devel", "tool", "lib32-left"],
        }
        self.commands: list[bool] = []
        real = subprocess.run

        def process(argv: list[str], **kwargs):
            if argv[0] != "bash":
                return real(argv, **kwargs)
            (own_inputs / ".sums").write_text("a" * 64 + "  own-packages/packages-root.tar.zst\n")
            return subprocess.CompletedProcess(argv, 0)

        for patch in (
            mock.patch.object(lockfile, "read_lock", lambda: lock),
            mock.patch.object(lockfile, "package_list", lambda name: lists[name]),
            mock.patch.object(lockfile, "image_packages", lambda: ["thing", "lib32-left"]),
            mock.patch.object(
                omitted,
                "read",
                lambda: [omitted.Entry("package", "lib32-left", "lib32-left", "1-1", "a test")],
            ),
            mock.patch.object(own, "read_table", lambda: [self.row]),
            mock.patch.object(package_stage, "Chroot", self.root),
            mock.patch.object(package_stage.subprocess, "run", process),
            mock.patch("builtins.print"),
        ):
            self.enterContext(patch)
        self.lock = lock

    def root(self, _archive: Path, _digest: str, work: Path) -> SimpleNamespace:
        path = work / "packages-root"
        current = path / "build/sources/current"

        def run(command: str, *, network: bool = False, **_) -> tuple[int, str]:
            self.commands.append(network)
            (current / "a.tar.xz").write_text("source")
            return 0, ""

        def sudo(command: str, *args: str) -> None:
            if command == "rm":
                shutil.rmtree(args[-1], ignore_errors=True)
            elif command == "cp":
                shutil.copytree(args[-2], args[-1])

        return SimpleNamespace(
            path=path,
            run=run,
            sudo=sudo,
            clear=lambda: shutil.rmtree(path, ignore_errors=True),
            write=lambda *_: None,
            put=lambda *_: None,
            directories=lambda *_: current.mkdir(parents=True),
        )

    def prepare(self, *, fetch: bool = True) -> dict:
        self.commands.clear()
        package_stage.fetch(self.inputs, self.lock, "policy", 0, fetch=fetch)
        return json.loads((self.inputs / own.DIRECTORY / "inputs.json").read_text())

    def test_the_build_tools_are_what_the_build_root_has_and_the_image_does_not(self) -> None:
        record = self.prepare()
        self.assertEqual(sorted(record["tools"]), ["base-devel", "gcc", "lib32-left", "tool"])

    def test_an_offline_preparation_runs_no_command_with_the_network(self) -> None:
        first = self.prepare()
        self.assertEqual(self.commands, [True])
        self.assertEqual(self.prepare(fetch=False), first)
        self.assertEqual(self.commands, [])
        (self.inputs / own.DIRECTORY / "sources/thing/a.tar.xz").unlink()
        with self.assertRaisesRegex(own.RebuiltError, "not cached"):
            self.prepare(fetch=False)
        self.assertEqual(self.commands, [])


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

    def test_a_script_that_no_longer_runs_differs(self) -> None:
        shapes = []
        for mode in (0o755, 0o644):
            archive = self.directory / f"{mode}.pkg.tar.zst"
            with tarfile.open(archive, "w:gz") as stream:
                entry = tarfile.TarInfo("usr/bin/tool")
                entry.mode = mode
                stream.addfile(entry, io.BytesIO())
            shapes.append(own.shape(archive))
        self.assertEqual(
            own.compare_shapes(*shapes), ["usr/bin/tool: file+x where Arch's has file"]
        )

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

    def test_a_library_that_another_one_of_the_package_brings_in_may_go_unnamed(self) -> None:
        def shape(*extension: str, core: tuple[str, ...] = ("libXau.so.6", "libc.so.6")) -> dict:
            return {
                "usr/lib32/libxcb-dbe.so.0": " ".join(("elf1+x", *extension)),
                "usr/lib32/libxcb.so.1": "link libxcb.so.1.1.0",
                "usr/lib32/libxcb.so.1.1.0": " ".join(("elf1+x", *core)),
            }

        arch = shape("libXau.so.6", "libc.so.6", "libxcb.so.1")
        self.assertEqual(own.compare_shapes(shape("libc.so.6", "libxcb.so.1"), arch), [])
        for ours, theirs in (
            # Nothing that stays needed brings it in.
            (shape("libc.so.6"), arch),
            # What brings it in is Arch's library, not ours.
            (shape("libc.so.6", "libxcb.so.1", core=("libc.so.6",)), arch),
            # A library of ours alone is still a difference.
            (shape("libc.so.6", "libxcb.so.1", "libz.so.1"), shape("libc.so.6", "libxcb.so.1")),
        ):
            with self.subTest(ours=ours):
                said = own.compare_shapes(ours, theirs)
                self.assertIn("usr/lib32/libxcb-dbe.so.0", [line.split(":")[0] for line in said])

    def test_what_our_release_names_is_what_archs_release_names(self) -> None:
        def shape(release: str) -> dict[str, str]:
            return {
                f"usr/lib/nm/{release}/plugin.so": "elf2 libc.so.6",
                "usr/lib/plugin.so": f"link nm/{release}/plugin.so",
                f"usr/lib/libthing-shared-{release}.so": "elf2 libc.so.6",
                "usr/bin/tool": f"elf2+x libc.so.6 libthing-shared-{release}.so",
            }

        ours = own.released_as(shape("1.58.1-2.1"), "1:1.58.1-2.1", "1:1.58.1-2")
        self.assertEqual(own.compare_shapes(ours, shape("1.58.1-2")), [])
        # Only our own release, whole: any other name is a difference as before.
        for release in ("1.58.1-3", "1.58.1-2.1x", "11.58.1-2.1"):
            with self.subTest(release):
                said = own.released_as(shape(release), "1.58.1-2.1", "1.58.1-2")
                self.assertTrue(own.compare_shapes(said, shape("1.58.1-2")))
                self.assertEqual(said, shape(release))

    def test_a_bytecode_cache_of_a_source_both_packages_have_may_be_ours_alone(self) -> None:
        source = {"usr/lib/python3.14/config/tool.py": "file"}
        caches = [
            f"usr/lib/python3.14/config/__pycache__/tool.cpython-314{level}.pyc"
            for level in ("", ".opt-1", ".opt-2")
        ]
        with_caches = {**source, **dict.fromkeys(caches, "file")}
        self.assertEqual(own.compare_shapes(with_caches, source), [])
        # One that only Arch's has would be missing from the image, and one without its source is a new file.
        self.assertEqual(len(own.compare_shapes(source, with_caches)), 3)
        self.assertEqual(len(own.compare_shapes(with_caches, {})), 4)
        self.assertEqual(len(own.compare_shapes(dict.fromkeys(caches, "file"), {})), 3)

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
            (lambda r: r["packages"][1].update(offline="wraps:glm"), "change to the recipe"),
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
