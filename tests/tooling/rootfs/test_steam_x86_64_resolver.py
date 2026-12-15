#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the Steam x86-64 pin resolver and the parsers its inputs share."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import datetime
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[3]
PRODUCER = ROOT / "tools/rootfs/steam-x86_64"
sys.path.insert(0, str(PRODUCER))
import steam_inputs as inputs  # noqa: E402


def load(name: str, file: str):
    spec = importlib.util.spec_from_file_location(name, PRODUCER / file)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


resolver = load("steam_x86_resolver", "resolve-pins.py")
UTC = datetime.timezone.utc
NOW = datetime.datetime(2026, 11, 26, 12, 0, tzinfo=UTC)
DIGEST = "ab" * 32


class FakeFetcher:
    def __init__(self, answers: dict[str, tuple[int, bytes]]) -> None:
        self.answers = answers
        self.redirects: dict[str, str] = {}
        self.requested: list[str] = []

    def get(self, url: str, limit: int = 0, timeout: int = 0) -> tuple[int, bytes]:
        self.requested.append(url)
        return self.answers.get(url, (404, b""))

    def final_url(self, url: str, timeout: int = 0) -> str | None:
        return self.redirects.get(url)


class Parsers(unittest.TestCase):
    def test_snapshot_listing_and_age(self) -> None:
        html = (
            '<a href="20261125T034512Z/">a</a> <a href="20261126T040000Z/">b</a>'
            ' <a href="/archive/debian/20261126T100000Z/">c</a> <a href="?year=2026&month=10">x</a>'
        )
        stamps = inputs.parse_snapshot_listing(html)
        self.assertEqual(stamps, ["20261125T034512Z", "20261126T040000Z", "20261126T100000Z"])
        chosen = inputs.newest_before(stamps, NOW, datetime.timedelta(hours=24))
        self.assertEqual(chosen, "20261125T034512Z")
        self.assertIsNone(inputs.newest_before(stamps, NOW, datetime.timedelta(days=30)))

    def test_snapshot_source_lines_name_every_suite_once(self) -> None:
        lock = {
            "debian_snapshot": "20261125T034512Z",
            "debian_security_snapshot": "20261125T040000Z",
        }
        lines = inputs.snapshot_source_lines(lock)
        self.assertEqual(len(lines), 4)
        self.assertTrue(all("check-valid-until=no" in line for line in lines))
        self.assertIn("/debian-security/20261125T040000Z/ trixie-security", " ".join(lines))
        self.assertIn("/debian/20261125T034512Z/ trixie-backports", " ".join(lines))

    def test_print_uris_sums_package_sizes(self) -> None:
        output = (
            "'https://x/a.deb' a_1_amd64.deb 100 SHA256:aa\n"
            "'https://x/b.deb' b_2_amd64.deb 2000 SHA256:bb\nnoise\n"
        )
        self.assertEqual(
            resolver.parse_print_uris(output), [("a_1_amd64.deb", 100), ("b_2_amd64.deb", 2000)]
        )

    def test_package_lists_are_plain_and_distinct(self) -> None:
        base = inputs.package_list("base")
        self.assertIn("systemd-sysv", base)
        self.assertEqual(inputs.package_list("backports"), ["gamescope"])
        self.assertFalse(set(base) & set(inputs.package_list("builder")))
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "bad.txt").write_text("fine\nnot fine\n")
            with self.assertRaisesRegex(ValueError, "unsafe package name"):
                inputs.package_list("bad", Path(directory))


class Resolution(unittest.TestCase):
    def listing(self, archive: str, stamps: list[str]) -> dict[str, tuple[int, bytes]]:
        html = "".join(f'<a href="{stamp}/">{stamp}</a>' for stamp in stamps).encode()
        answers = {url: (200, html) for url in resolver.month_listings(NOW, archive)}
        for stamp in stamps:
            for suite in ("trixie", "trixie-updates", "trixie-backports", "trixie-security"):
                answers[f"{inputs.SNAPSHOT}/{archive}/{stamp}/dists/{suite}/InRelease"] = (
                    200,
                    b"Origin: Debian\nDate: Thu, 26 Nov 2026 03:00:00 UTC\n",
                )
        return answers

    def test_snapshot_is_the_newest_old_enough(self) -> None:
        report = resolver.Report(echo=False)
        fetcher = FakeFetcher(self.listing("debian", ["20261125T034512Z", "20261126T100000Z"]))
        found = resolver.resolve_snapshot(fetcher, "debian", inputs.DEBIAN_SUITES, NOW, report)
        self.assertEqual(found["timestamp"], "20261125T034512Z")
        self.assertEqual(set(found["releases"]), set(inputs.DEBIAN_SUITES))
        self.assertIsNotNone(found["releases"]["trixie"]["date"])
        with self.assertRaisesRegex(RuntimeError, "no debian snapshot"):
            resolver.resolve_snapshot(FakeFetcher({}), "debian", inputs.DEBIAN_SUITES, NOW, report)

    def test_a_listing_without_timestamps_falls_back_to_the_archive_redirect(self) -> None:
        fetcher = FakeFetcher(
            {url: (200, b"<html></html>") for url in resolver.month_listings(NOW, "debian")}
        )
        probe = f"{inputs.SNAPSHOT}/debian/20261125T120000Z/dists/trixie/InRelease"
        fetcher.redirects[probe] = (
            f"{inputs.SNAPSHOT}/debian/20261125T091500Z/dists/trixie/InRelease"
        )
        fetcher.answers[f"{inputs.SNAPSHOT}/debian/20261125T091500Z/dists/trixie/InRelease"] = (
            200,
            b"Date: x\n",
        )
        found = resolver.resolve_snapshot(
            fetcher, "debian", ("trixie",), NOW, resolver.Report(echo=False)
        )
        self.assertEqual(found["timestamp"], "20261125T091500Z")

    def test_missing_release_file_is_an_error(self) -> None:
        answers = self.listing("debian", ["20261125T034512Z"])
        del answers[f"{inputs.SNAPSHOT}/debian/20261125T034512Z/dists/trixie-backports/InRelease"]
        with self.assertRaisesRegex(RuntimeError, "no trixie-backports Release"):
            resolver.resolve_snapshot(
                FakeFetcher(answers),
                "debian",
                inputs.DEBIAN_SUITES,
                NOW,
                resolver.Report(echo=False),
            )

    def test_proposed_lock_carries_every_key(self) -> None:
        index_digests = {
            "trixie": DIGEST,
            "trixie-updates": "ef" * 32,
            "trixie-backports": "12" * 32,
            "trixie-security": "cd" * 32,
        }
        pins = {
            "debian": {
                "timestamp": "20261125T034512Z",
                "releases": {
                    suite: {"sha256": index_digests[suite]} for suite in inputs.DEBIAN_SUITES
                },
            },
            "debian_security": {
                "timestamp": "20261125T040000Z",
                "releases": {"trixie-security": {"sha256": index_digests["trixie-security"]}},
            },
        }
        lock = resolver.proposed_lock(pins, inputs.GRAPHICS_SOURCES)
        self.assertEqual(tuple(lock), inputs.LOCK_KEYS)
        self.assertEqual(lock["debian_inrelease_sha256"], index_digests)
        self.assertEqual(
            lock["guest_graphics_sources_sha256"], inputs.sha256_file(inputs.GRAPHICS_SOURCES)
        )
        json.dumps(lock)


if __name__ == "__main__":
    unittest.main()
