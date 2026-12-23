#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The licence inventory of the x86-64 boot ramdisk, and how Deckarium's acknowledgements bind it.

The tracked inventory must cover the accepted base. Each change to a copy of it
must either leave the base without notices, which holds a Release back, or be
refused. The generated list is built with the image, host and runtime entries
replaced, so no source tree or accepted image is needed.
"""

from __future__ import annotations

import hashlib
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

# Importing from the tree leaves no bytecode caches beside the sources.
sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
import deckarium_acknowledgements as notices  # noqa: E402

PACKAGES = ("busybox", "e2fsprogs", "musl", "util-linux")
IDS = [f"ramdisk-{package}" for package in PACKAGES]
MISMATCH = "the boot ramdisk: expected exactly the notices from"


def entry(identifier: str) -> dict:
    return notices.ack.project_entry(
        id=identifier,
        group="system",
        name=identifier,
        copyright="holders",
        license="terms",
        spdx="MIT",
        texts=[{"text": "Permission is granted. No warranty."}],
    )


class TrackedInventory(unittest.TestCase):
    def test_it_covers_the_accepted_base(self) -> None:
        projects, pending = notices.boot_base_inventory(ROOT)
        self.assertIsNone(pending)
        self.assertEqual([project["id"] for project in projects], IDS)
        self.assertEqual(
            {project["name"]: project["spdx"] for project in projects},
            {
                "BusyBox": "GPL-2.0-only AND BSD-3-Clause AND MIT",
                "e2fsprogs": "GPL-2.0-only AND LGPL-2.0-only AND MIT",
                "musl": "MIT",
                "util-linux": "LGPL-2.1-or-later AND BSD-3-Clause AND BSD-2-Clause AND MIT",
            },
        )
        for project in projects:
            [text] = project["texts"]
            with self.subTest(project["id"]):
                self.assertIn(f"{project['name']} ", text["title"])
                self.assertRegex(text["text"], r"(?i)\b(permission|redistribut\w*|warranty)\b")


class ChangedCopy(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = Path(self.enterContext(tempfile.TemporaryDirectory()))
        shutil.copytree(ROOT / notices.BOOT_BASE_LICENCES, self.repo / notices.BOOT_BASE_LICENCES)
        for relative in (notices.BOOT_BASE_DESCRIPTOR, notices.LICENCE_NAMES):
            (self.repo / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(ROOT / relative, self.repo / relative)
        self.inventory = self.repo / notices.BOOT_BASE_INVENTORY
        self.lines = self.inventory.read_text(encoding="utf-8").splitlines()

    def write_rows(self, lines: list[str]) -> None:
        self.inventory.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")

    def row(self, package: str) -> str:
        return next(line for line in self.lines if line.startswith(f"{package}\t"))

    def refused(self, message: str) -> None:
        with self.assertRaisesRegex(notices.ack.Problem, message):
            notices.boot_base_inventory(self.repo)

    def test_the_copy_is_accepted(self) -> None:
        self.assertEqual(
            notices.boot_base_inventory(self.repo), notices.boot_base_inventory(ROOT)
        )

    def test_without_an_inventory_the_base_has_no_notices(self) -> None:
        self.inventory.unlink()
        self.assertEqual(notices.boot_base_inventory(self.repo), ([], notices.BOOT_BASE_PENDING))

    def test_another_accepted_base_is_not_covered(self) -> None:
        descriptor = self.repo / notices.BOOT_BASE_DESCRIPTOR
        values = notices.verify_base.read_descriptor(descriptor)
        other = hashlib.sha256(b"another base").hexdigest()
        descriptor.write_text(
            descriptor.read_text(encoding="utf-8").replace(values["SHA256"], other),
            encoding="utf-8",
        )
        self.assertEqual(notices.boot_base_inventory(self.repo), ([], notices.BOOT_BASE_PENDING))

    def test_an_edited_notice_is_refused(self) -> None:
        with (self.repo / notices.BOOT_BASE_LICENCES / "musl.txt").open("ab") as stream:
            stream.write(b"added\n")
        self.refused(r"musl\.txt differs from its inventory digest")

    def test_a_missing_or_extra_notice_file_is_refused(self) -> None:
        directory = self.repo / notices.BOOT_BASE_LICENCES
        (directory / "dropbear.txt").write_text("notice\n", encoding="utf-8")
        self.refused("notice files differ")
        (directory / "dropbear.txt").unlink()
        (directory / "busybox.txt").unlink()
        self.refused("notice files differ")

    def test_the_packages_are_exactly_the_ramdisks(self) -> None:
        busybox = self.row("busybox")
        for name, lines in (
            ("missing", [line for line in self.lines if line != busybox]),
            ("repeated", [*self.lines, busybox]),
            ("unknown", [*self.lines, busybox.replace("busybox", "dropbear")]),
        ):
            with self.subTest(name):
                self.write_rows(lines)
                self.refused("expected one row for each of")

    def test_an_unnamed_licence_or_another_architecture_is_refused(self) -> None:
        musl = self.row("musl")
        for changed, message in (
            (musl.replace("MIT; public-domain", "MIT; some terms"), "unnamed licence"),
            (musl.replace("x86_64", "aarch64"), "not an x86_64 row"),
        ):
            with self.subTest(message):
                self.write_rows([changed if line == musl else line for line in self.lines])
                self.refused(message)


class Acknowledgements(unittest.TestCase):
    def check(self, projects: list[dict], repo: Path = ROOT) -> bool:
        """Whether check_document refuses the ramdisk entries of a list carrying PROJECTS."""
        document = {
            "schema": notices.ack.SCHEMA,
            "groups": notices.ack.GROUPS,
            "licenses": {},
            "projects": projects,
            notices.ack.GENERATED_FROM: {notices.IMAGE_DIGEST: "0" * 64},
        }
        with (
            mock.patch.object(notices, "component_contracts", return_value=(set(), set())),
            mock.patch.object(notices, "generated_from", return_value={}),
        ):
            problems = notices.check_document(repo, document, {}, "0" * 64)
        return any(problem.startswith(MISMATCH) for problem in problems)

    def test_a_list_must_carry_exactly_the_bound_notices(self) -> None:
        bound, _ = notices.boot_base_inventory(ROOT)
        self.assertFalse(self.check(bound))
        self.assertTrue(self.check([]))
        self.assertTrue(self.check(bound[1:]))
        edited = [{**bound[0], "texts": [{"text": "Permission. No warranty."}]}, *bound[1:]]
        self.assertTrue(self.check(edited))

    def test_the_generated_list_carries_them_outside_the_host_digest(self) -> None:
        with (
            mock.patch.object(
                notices, "component_contracts", return_value=({"KRuntime_X86_64_6_18_4K"}, set())
            ),
            mock.patch.object(notices, "generated_from", return_value={"x86_notices_sha256": {}}),
            mock.patch.object(notices, "x86_projects", return_value=[]),
            mock.patch.object(notices.ack, "llvm_notices", return_value=(entry("llvm"), "")),
            mock.patch.object(notices.ack, "host_projects", return_value=[entry("mesa")]),
            mock.patch.object(notices.ack, "linux_project", return_value=entry("linux")),
            mock.patch.object(notices.ack, "runtime_licenses", return_value={}),
        ):
            document = notices.generate(ROOT, None, entry(notices.IMAGE_PROJECT), "", {}, None)
        self.assertEqual(
            [project["id"] for project in document["projects"]],
            ["linux", notices.IMAGE_PROJECT, *IDS, "mesa", "llvm"],
        )
        without = {
            **document,
            "projects": [p for p in document["projects"] if p["id"] not in IDS],
        }
        self.assertEqual(
            notices.host_notice_digest(document), notices.host_notice_digest(without)
        )


if __name__ == "__main__":
    unittest.main()
