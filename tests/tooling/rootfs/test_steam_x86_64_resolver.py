#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the Steam x86-64 pin resolver and the parsers its inputs share."""

from __future__ import annotations

import contextlib
import datetime
import hashlib
import importlib.util
import io
import json
import lzma
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
PRODUCER = ROOT / "tools/rootfs/steam-x86_64"
sys.path.insert(0, str(PRODUCER))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import arch_repo  # noqa: E402
import steam_inputs as inputs  # noqa: E402
from arch_list_fixture import desc, write_list  # noqa: E402


def load(name: str, file: str):
    spec = importlib.util.spec_from_file_location(name, PRODUCER / file)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


resolver = load("steam_x86_resolver", "resolve-pins.py")
prepare = load("steam_x86_resolver_prepare", "prepare-inputs.py")
UTC = datetime.UTC
NOW = datetime.datetime(2026, 12, 16, 6, 0, tzinfo=UTC)
MASTERS = [f"{number:040X}" for number in range(1, 6)]
CURRENT = {"arch_keyring": {"master_keys": MASTERS}}


class FakeFetcher:
    def __init__(self, answers: dict[str, tuple[int, bytes]]) -> None:
        self.answers = answers
        self.requested: list[str] = []

    def get(self, url: str, limit: int = 0, timeout: int = 0) -> tuple[int, bytes]:
        self.requested.append(url)
        return self.answers.get(url, (404, b""))


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class Parsers(unittest.TestCase):
    def test_snapshot_listing_and_age(self) -> None:
        html = (
            '<a href="20261125T034512Z/">a</a> <a href="20261126T040000Z/">b</a>'
            ' <a href="/archive/debian/20261126T100000Z/">c</a> <a href="?year=2026&month=10">x</a>'
        )
        stamps = inputs.parse_snapshot_listing(html)
        self.assertEqual(stamps, ["20261125T034512Z", "20261126T040000Z", "20261126T100000Z"])
        now = datetime.datetime(2026, 11, 26, 12, 0, tzinfo=UTC)
        chosen = inputs.newest_before(stamps, now, datetime.timedelta(hours=24))
        self.assertEqual(chosen, "20261125T034512Z")
        self.assertIsNone(inputs.newest_before(stamps, now, datetime.timedelta(days=30)))

    def test_package_lists_are_plain_and_distinct(self) -> None:
        base = inputs.package_list("base")
        self.assertIn("systemd", base)
        image = inputs.image_packages()
        others = inputs.package_list("desktop") + inputs.package_list("fonts")
        lib32 = inputs.package_list("lib32")
        self.assertEqual(image, base + others + lib32)
        # The 32-bit libraries are in their own list and nowhere else: the audit tells them by name.
        self.assertTrue(lib32)
        self.assertTrue(all(name.startswith("lib32-") for name in lib32))
        self.assertFalse([name for name in base + others if name.startswith("lib32-")])
        self.assertIn("plasma-desktop", image)
        self.assertIn("flatpak", image)
        self.assertIn("noto-fonts", image)
        self.assertFalse(set(image) & set(inputs.package_list("builder")))
        self.assertTrue(set(inputs.package_list("first")) <= set(base))
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "bad.txt").write_text("fine\nnot fine\n")
            with self.assertRaisesRegex(ValueError, "unsafe package name"):
                inputs.package_list("bad", Path(directory))
            (Path(directory) / "twice.txt").write_text("a\n# note\nb\na\n")
            with self.assertRaisesRegex(ValueError, "repeats"):
                inputs.package_list("twice", Path(directory))
            for name, text in (
                ("base", "a\nb\n"),
                ("desktop", "c\nb\n"),
                ("fonts", "d\n"),
                ("lib32", "e\n"),
            ):
                (Path(directory) / f"{name}.txt").write_text(text)
            with self.assertRaisesRegex(ValueError, "two of the lists"):
                inputs.image_packages(Path(directory))
            (Path(directory) / "desktop.txt").write_text("c\n")
            self.assertEqual(inputs.image_packages(Path(directory)), ["a", "b", "c", "d", "e"])

    def test_a_day_has_the_archive_form_and_a_verification_time(self) -> None:
        self.assertEqual(inputs.arch_day("2026/12/15"), datetime.date(2026, 12, 15))
        for bad in ("2026-12-15", "2026/1/5", "latest", "2026/12/15/", "../2026/12/15"):
            with self.subTest(bad), self.assertRaises(ValueError):
                inputs.arch_day(bad)
        # The last second of the day: a key that expired after the day still signed what the day held.
        self.assertEqual(inputs.arch_verify_time({"arch_snapshot": "2026/12/15"}), 1797379199)
        self.assertEqual(
            inputs.arch_repository_url({"arch_snapshot": "2026/12/15"}, "core"),
            "https://archive.archlinux.org/repos/2026/12/15/core/os/x86_64",
        )
        self.assertEqual(
            inputs.arch_repository_url({"arch_snapshot": "2026/12/15"}, "multilib"),
            "https://archive.archlinux.org/repos/2026/12/15/multilib/os/x86_64",
        )
        with self.assertRaises(ValueError):
            inputs.arch_repository_url({"arch_snapshot": "2026/12/15"}, "testing")


class ArchDay(unittest.TestCase):
    def setUp(self) -> None:
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.report = resolver.Report(echo=False)

    def lists(self, day: str, *, keyring: bool = True) -> dict[str, tuple[int, bytes]]:
        directory = self.work / "build" / day.replace("/", "-")
        directory.mkdir(parents=True, exist_ok=True)
        lock = {"arch_snapshot": day}
        core = [desc("glibc", "2.40-1")]
        if keyring:
            core.append(desc("archlinux-keyring", "20261204-1", csize=1273506))
        core_path = write_list(directory / "core.db", core)
        extra_path = write_list(directory / "extra.db", [desc("bash", "5.2-1")])
        multilib_path = write_list(directory / "multilib.db", [desc("lib32-glibc", "2.40-1")])
        return {
            f"{inputs.arch_repository_url(lock, 'core')}/core.db": (200, core_path.read_bytes()),
            f"{inputs.arch_repository_url(lock, 'extra')}/extra.db": (200, extra_path.read_bytes()),
            f"{inputs.arch_repository_url(lock, 'multilib')}/multilib.db": (
                200,
                multilib_path.read_bytes(),
            ),
        }

    def test_the_newest_eligible_day_with_every_list_is_chosen(self) -> None:
        answers = self.lists("2026/12/13")
        # The newest eligible day lacks extra.db and multilib.db: the search goes on to the day before.
        answers[f"{inputs.ARCHIVE}/2026/12/14/core/os/x86_64/core.db"] = (200, b"x" * 100)
        fetcher = FakeFetcher(answers)
        found, repository = resolver.resolve_arch(fetcher, self.work, CURRENT, NOW, self.report)
        self.assertEqual(found["day"], "2026/12/13")
        self.assertEqual(sorted(found["lists"]), ["core", "extra", "multilib"])
        for repository_name, digest in found["lists"].items():
            body = answers[
                f"{inputs.ARCHIVE}/2026/12/13/{repository_name}/os/x86_64/{repository_name}.db"
            ][1]
            self.assertEqual(digest, sha(body))
        self.assertEqual(found["keyring"]["package"], "archlinux-keyring")
        self.assertEqual(
            (found["keyring"]["version"], found["keyring"]["size"]), ("20261204-1", 1273506)
        )
        self.assertEqual(
            found["keyring"]["sha256"], repository.packages["archlinux-keyring"].sha256
        )
        self.assertEqual(found["keyring"]["master_keys"], MASTERS)
        self.assertTrue(any("2026/12/14" in url for url in fetcher.requested))
        self.assertFalse(
            any("2026/12/15" in url or "2026/12/16" in url for url in fetcher.requested)
        )

    def test_the_master_keys_come_from_the_current_lock_only(self) -> None:
        found, _ = resolver.resolve_arch(
            FakeFetcher(self.lists("2026/12/14")), self.work, CURRENT, NOW, self.report
        )
        self.assertEqual(found["keyring"]["master_keys"], MASTERS)
        self.assertIsNot(found["keyring"]["master_keys"], CURRENT["arch_keyring"]["master_keys"])

    def test_a_named_day_without_every_list_is_an_error(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "no Arch Linux Archive day"):
            resolver.resolve_arch(
                FakeFetcher(self.lists("2026/12/14")),
                self.work,
                CURRENT,
                NOW,
                self.report,
                day="2026/12/10",
            )
        found, _ = resolver.resolve_arch(
            FakeFetcher(self.lists("2026/12/10")),
            self.work,
            CURRENT,
            NOW,
            self.report,
            day="2026/12/10",
        )
        self.assertEqual(found["day"], "2026/12/10")

    def test_no_day_among_the_candidates_is_an_error(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "no Arch Linux Archive day"):
            resolver.resolve_arch(FakeFetcher({}), self.work, CURRENT, NOW, self.report)

    def test_lists_without_the_keyring_are_an_error(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "archlinux-keyring"):
            resolver.resolve_arch(
                FakeFetcher(self.lists("2026/12/14", keyring=False)),
                self.work,
                CURRENT,
                NOW,
                self.report,
            )

    def test_a_day_that_is_not_a_day_is_refused_before_any_request(self) -> None:
        fetcher = FakeFetcher({})
        with self.assertRaises(ValueError):
            resolver.resolve_arch(fetcher, self.work, CURRENT, NOW, self.report, day="../../x")
        self.assertEqual(fetcher.requested, [])

    def test_candidate_days_are_a_day_old_and_newest_first(self) -> None:
        days = resolver.candidate_days(NOW)
        self.assertEqual(days[0], "2026/12/14")
        self.assertEqual(days, sorted(days, reverse=True))
        self.assertEqual(len(set(days)), len(days))
        # A day is eligible only once its last second is a whole day old.
        exact = datetime.datetime(2026, 12, 17, 0, 0, tzinfo=UTC)
        self.assertEqual(resolver.candidate_days(exact)[0], "2026/12/15")
        self.assertEqual(
            resolver.candidate_days(exact - datetime.timedelta(seconds=1))[0], "2026/12/14"
        )


class DebianHostPackages(unittest.TestCase):
    STAMP = "20261125T034512Z"
    INDEX_URL = f"{inputs.DEBIAN_SNAPSHOT}/{STAMP}/dists/trixie/main/binary-amd64/Packages.xz"
    RELEASE_URL = f"{inputs.DEBIAN_SNAPSHOT}/{STAMP}/dists/trixie/InRelease"

    def setUp(self) -> None:
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.report = resolver.Report(echo=False)

    def stanza(self, name: str, version: str = "1.0-1") -> str:
        return (
            f"Package: {name}\nVersion: {version}\nArchitecture: amd64\n"
            f"Filename: pool/main/{name[0]}/{name}/{name}_{version}_amd64.deb\n"
            f"Size: {1000 + len(name)}\nSHA256: {sha(name.encode())}\nDescription: {name}\n a line\n\n"
        )

    def answers(self, *, hash_override: str | None = None, omit: str | None = None) -> dict:
        text = "".join(self.stanza(name) for name in inputs.HOST_PACKAGES if name != omit)
        text += self.stanza("other-package")
        index = lzma.compress(text.encode())
        release = (
            "Origin: Debian\nDate: Wed, 25 Nov 2026 03:00:00 UTC\nSHA256:\n"
            f" {'0' * 64} 5 main/binary-all/Packages.xz\n"
            f" {hash_override or sha(index)} {len(index)} main/binary-amd64/Packages.xz\n"
            f" {'1' * 64} 7 main/binary-amd64/Release\n"
        ).encode()
        listing = f'<a href="{self.STAMP}/">x</a> <a href="20261126T100000Z/">y</a>'.encode()
        now = NOW.replace(year=2026, month=11, day=26, hour=12)
        month = {
            f"{inputs.DEBIAN_SNAPSHOT}/?year={moment.year}&month={moment.month}": (200, listing)
            for moment in (now.replace(day=1), now.replace(day=1) - datetime.timedelta(days=1))
        }
        return {**month, self.RELEASE_URL: (200, release), self.INDEX_URL: (200, index)}

    def resolve(self, answers: dict) -> dict:
        now = datetime.datetime(2026, 11, 26, 12, 0, tzinfo=UTC)
        return resolver.resolve_host_packages(FakeFetcher(answers), self.work, now, self.report)

    def test_the_four_host_packages_come_from_the_snapshot_index(self) -> None:
        found = self.resolve(self.answers())
        self.assertEqual(found["snapshot"], self.STAMP)
        self.assertEqual([entry["name"] for entry in found["packages"]], list(inputs.HOST_PACKAGES))
        for entry in found["packages"]:
            self.assertEqual(sorted(entry), sorted(inputs.HOST_PACKAGE_KEYS))
            self.assertEqual(entry["sha256"], sha(entry["name"].encode()))
            self.assertEqual(entry["size"], 1000 + len(entry["name"]))
            self.assertTrue(entry["filename"].endswith(f"{entry['name']}_1.0-1_amd64.deb"))
        self.assertTrue((self.work / "debian" / self.STAMP / "InRelease").is_file())

    def test_whether_the_release_signature_was_checked_is_reported(self) -> None:
        original = resolver.verify_inrelease
        try:
            for verdict in (True, False):
                resolver.verify_inrelease = lambda path, report, verdict=verdict: verdict
                self.assertIs(self.resolve(self.answers())["signature_checked"], verdict)
        finally:
            resolver.verify_inrelease = original

    def test_an_index_that_differs_from_the_release_hash_is_refused(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "differs from the hash"):
            self.resolve(self.answers(hash_override="f" * 64))

    def test_a_missing_package_and_a_missing_release_are_errors(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "no package makepkg"):
            self.resolve(self.answers(omit="makepkg"))
        answers = self.answers()
        del answers[self.RELEASE_URL]
        with self.assertRaisesRegex(RuntimeError, "no trixie Release"):
            self.resolve(answers)

    def test_no_snapshot_a_day_old_is_an_error(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "no Debian snapshot"):
            self.resolve({})

    def test_the_release_file_names_each_index_once(self) -> None:
        release = (
            b"SHA256:\n "
            + b"a" * 64
            + b" 12 main/binary-amd64/Packages.xz\nSHA512:\n "
            + b"b" * 128
            + b" 12 main/binary-amd64/Packages.xz\n"
        )
        self.assertEqual(
            resolver.release_hash(release, "main/binary-amd64/Packages.xz"), ("a" * 64, 12)
        )
        # A path that only the SHA512 section lists is not recorded.
        only_longer = (
            b"SHA256:\n "
            + b"c" * 64
            + b" 9 main/binary-all/Packages.xz\nSHA512:\n "
            + b"b" * 128
            + b" 12 main/binary-amd64/Packages.xz\n"
        )
        with self.assertRaisesRegex(RuntimeError, "records no"):
            resolver.release_hash(only_longer, "main/binary-amd64/Packages.xz")

    def test_the_first_stanza_of_a_name_wins_and_folded_lines_are_skipped(self) -> None:
        stanzas = resolver.parse_packages(
            "Package: a\nVersion: 1\nDescription: x\n folded: line\n\nPackage: a\nVersion: 2\n\nPackage: b\nVersion: 3\n"
        )
        self.assertEqual(stanzas["a"]["Version"], "1")
        self.assertNotIn("folded", stanzas["a"])
        self.assertEqual(stanzas["b"]["Version"], "3")

    def run_gpgv(self, returncode: int) -> bool:
        path = self.work / "InRelease"
        path.write_bytes(b"x")
        keyring = self.work / "keyring.pgp"
        keyring.write_bytes(b"k")
        completed = subprocess.CompletedProcess([], returncode, "", "")
        with (
            mock.patch.object(resolver, "DEBIAN_KEYRING", keyring),
            mock.patch.object(resolver.shutil, "which", return_value="/bin/gpgv"),
            mock.patch.object(resolver.subprocess, "run", return_value=completed),
        ):
            return resolver.verify_inrelease(path, self.report)

    def test_a_release_signature_that_gpgv_accepts_is_checked(self) -> None:
        self.assertIs(self.run_gpgv(0), True)
        self.assertEqual(self.report.lines[-1], "InRelease signature: good")

    def test_a_release_signature_that_gpgv_rejects_is_an_error(self) -> None:
        with self.assertRaisesRegex(RuntimeError, "no good signature"):
            self.run_gpgv(2)
        self.assertEqual(self.report.lines[-1], "InRelease signature: BAD")

    def test_a_bad_release_signature_stops_the_resolution_of_the_host_packages(self) -> None:
        def bad(path: Path, report: object) -> bool:
            raise RuntimeError("the Debian InRelease file has no good signature")

        with mock.patch.object(resolver, "verify_inrelease", bad):
            with self.assertRaisesRegex(RuntimeError, "no good signature"):
                self.resolve(self.answers())

    def test_the_signature_is_reported_unchecked_without_gpgv(self) -> None:
        path = self.work / "InRelease"
        path.write_bytes(b"x")
        original = resolver.shutil.which
        resolver.shutil.which = lambda name: None
        try:
            self.assertFalse(resolver.verify_inrelease(path, self.report))
        finally:
            resolver.shutil.which = original
        self.assertIn("NOT checked", self.report.lines[-1])


class Completeness(unittest.TestCase):
    @staticmethod
    def pins(signed: bool, **sources: dict) -> dict:
        return {"debian": {"signature_checked": signed}, "graphics_sources": sources}

    def test_pins_are_complete_only_with_a_checked_signature_and_matching_sources(self) -> None:
        self.assertEqual(
            resolver.incomplete_reasons(
                self.pins(True, mesa={"checked": True, "ok": True}, loader={"checked": False})
            ),
            [],
        )

    def test_an_unchecked_release_signature_leaves_the_pins_incomplete(self) -> None:
        reasons = resolver.incomplete_reasons(self.pins(False, mesa={"checked": True, "ok": True}))
        self.assertEqual(len(reasons), 1)
        self.assertIn("signature was not checked", reasons[0])

    def test_a_source_that_differs_from_its_tag_leaves_the_pins_incomplete(self) -> None:
        reasons = resolver.incomplete_reasons(
            self.pins(
                True, mesa={"checked": True, "ok": False}, loader={"checked": True, "ok": True}
            )
        )
        self.assertEqual(reasons, ["the pinned commit of mesa differs from its release tag"])

    def test_main_exits_with_three_unless_every_reason_is_cleared(self) -> None:
        for signed, code in ((True, 0), (False, 3)):
            with self.subTest(signed=signed):
                work = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
                pins_arch = ({"day": "2026/10/15", "lists": {}, "keyring": {}}, mock.Mock())
                hosts = {
                    "snapshot": "20261125T034512Z",
                    "signature_checked": signed,
                    "packages": [],
                }
                with (
                    mock.patch.object(resolver, "resolve_arch", return_value=pins_arch),
                    mock.patch.object(resolver, "resolve_host_packages", return_value=hosts),
                    mock.patch.object(resolver, "check_graphics_sources", return_value={}),
                    mock.patch.object(resolver, "proposed_lock", return_value={}),
                    mock.patch.object(
                        resolver, "estimate_arch", return_value={"download_bytes": 0}
                    ),
                    mock.patch.object(resolver.inputs, "read_lock", return_value={}),
                ):
                    with contextlib.redirect_stdout(io.StringIO()):
                        result = resolver.main(
                            ["--work", str(work / "w"), "--out", str(work / "o")]
                        )
                self.assertEqual(result, code)
                report = (work / "o" / "report.txt").read_text()
                self.assertIn("pins: complete" if signed else "pins: INCOMPLETE", report)
                self.assertEqual("INCOMPLETE:" in report, not signed)


class Proposal(unittest.TestCase):
    def setUp(self) -> None:
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()

    def arch(self) -> dict:
        return {
            "day": "2026/12/14",
            "lists": {"core": "ab" * 32, "extra": "cd" * 32, "multilib": "0a" * 32},
            "keyring": {
                "package": "archlinux-keyring",
                "version": "20261204-1",
                "sha256": "ef" * 32,
                "size": 1273506,
                "master_keys": list(MASTERS),
            },
        }

    def hosts(self) -> dict:
        return {
            "snapshot": "20261125T034512Z",
            "signature_checked": False,
            "packages": [
                {
                    "name": name,
                    "version": "1",
                    "filename": f"pool/main/{name[0]}/{name}/{name}_1_amd64.deb",
                    "sha256": "12" * 32,
                    "size": 100 + index,
                }
                for index, name in enumerate(inputs.HOST_PACKAGES)
            ],
        }

    def test_the_proposed_lock_has_exactly_the_lock_keys_and_passes_validation(self) -> None:
        lock = resolver.proposed_lock(self.arch(), self.hosts(), inputs.GRAPHICS_SOURCES)
        self.assertEqual(tuple(lock), inputs.LOCK_KEYS)
        self.assertEqual(lock["schema"], inputs.LOCK_SCHEMA)
        self.assertEqual(lock["arch_snapshot"], "2026/12/14")
        self.assertEqual(
            lock["guest_graphics_sources_sha256"], inputs.sha256_file(inputs.GRAPHICS_SOURCES)
        )
        json.dumps(lock)
        prepare.validate_lock(lock)

    def test_a_proposal_with_another_number_of_master_keys_fails_validation(self) -> None:
        arch = self.arch()
        arch["keyring"]["master_keys"] = MASTERS[:4]
        lock = resolver.proposed_lock(arch, self.hosts(), inputs.GRAPHICS_SOURCES)
        with self.assertRaisesRegex(RuntimeError, "five distinct master key"):
            prepare.validate_lock(lock)

    def test_the_estimate_totals_the_download_of_the_builder_root(self) -> None:
        packages = self.work / "packages"
        packages.mkdir()
        (packages / "base.txt").write_text("app\n")
        (packages / "desktop.txt").write_text("")
        (packages / "fonts.txt").write_text("")
        (packages / "lib32.txt").write_text("")
        (packages / "builder.txt").write_text("make\n")
        directory = self.work / "lists"
        directory.mkdir()
        repository = arch_repo.Repository.from_lists(
            [
                arch_repo.read_list(
                    write_list(
                        directory / "core.db",
                        [
                            desc("app", depends=("lib",), csize=100, isize=1000),
                            desc("lib", csize=200, isize=2000),
                            desc("make", csize=400, isize=4000),
                        ],
                    ),
                    "core",
                )
            ]
        )
        estimate = resolver.estimate_arch(
            repository, self.arch(), self.hosts(), packages, resolver.Report(echo=False)
        )
        self.assertEqual(estimate["base"], {"packages": 2, "bytes": 300, "installed_bytes": 3000})
        self.assertEqual(
            estimate["builder"], {"packages": 3, "bytes": 700, "installed_bytes": 7000}
        )
        signatures = sum(
            len(item.package.signature) for item in arch_repo.resolve(repository, ["app", "make"])
        )
        host = sum(entry["size"] for entry in self.hosts()["packages"])
        self.assertEqual(estimate["download_bytes"], 700 + signatures + 1273506 + host)

    def test_a_day_whose_gamescope_is_outside_the_supported_series_is_refused(self) -> None:
        packages = self.work / "packages"
        packages.mkdir()
        (packages / "base.txt").write_text("gamescope\n")
        (packages / "desktop.txt").write_text("")
        (packages / "fonts.txt").write_text("")
        (packages / "lib32.txt").write_text("")
        (packages / "builder.txt").write_text("make\n")
        directory = self.work / "lists"
        directory.mkdir()
        for version, supported in (("3.16.31-1", True), ("3.17.1-1", False), ("3.160.1-1", False)):
            with self.subTest(version=version):
                repository = arch_repo.Repository.from_lists(
                    [
                        arch_repo.read_list(
                            write_list(
                                directory / "core.db",
                                [desc("gamescope", version), desc("make")],
                            ),
                            "core",
                        )
                    ]
                )
                arguments = (
                    repository,
                    self.arch(),
                    self.hosts(),
                    packages,
                    resolver.Report(echo=False),
                )
                if supported:
                    resolver.estimate_arch(*arguments)
                else:
                    with self.assertRaisesRegex(ValueError, "outside the 3.16.x series"):
                        resolver.estimate_arch(*arguments)


class RootClosures(unittest.TestCase):
    def repository(self, version: str) -> arch_repo.Repository:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        rows = [desc("gamescope", version), desc("make")]
        return arch_repo.Repository.from_lists(
            [arch_repo.read_list(write_list(directory / "core.db", rows), "core")]
        )

    def lists(self, name: str, directory: Path = inputs.PACKAGES) -> list[str]:
        lists = {
            "base": ["gamescope"],
            "desktop": [],
            "fonts": [],
            "lib32": [],
            "builder": ["make"],
        }
        return lists[name]

    def test_the_roots_are_resolved_only_for_the_supported_gamescope_series(self) -> None:
        with mock.patch.object(inputs, "package_list", self.lists):
            selection, base = prepare.resolve_closures(self.repository("3.16.31-1"))
            self.assertEqual(sorted(item.package.name for item in selection), ["gamescope", "make"])
            self.assertEqual(base, {"gamescope"})
            with self.assertRaisesRegex(ValueError, "outside the 3.16.x series"):
                prepare.resolve_closures(self.repository("3.17.1-1"))


class GamescopeSeries(unittest.TestCase):
    def test_only_gamescope_is_held_to_the_series(self) -> None:
        inputs.require_gamescope_series([("gamescope", "3.16.0-1"), ("mesa", "26.3.1-1")])
        inputs.require_gamescope_series([("other", "9.9-1")])
        inputs.require_gamescope_series([])
        for version in ("3.17.0-1", "3.15.9-1", "4.0-1", "1:3.16.1-1", ""):
            with self.subTest(version=version), self.assertRaisesRegex(ValueError, "series"):
                inputs.require_gamescope_series([("gamescope", version)])


if __name__ == "__main__":
    unittest.main()
