#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The arm64 LTP derivation checks its inputs and its result, and shares the x86-64 pins."""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import hashlib
import importlib.util
import json
import os
import pathlib
import tempfile
import unittest

ROOTFS = pathlib.Path(__file__).resolve().parents[3] / "tools/rootfs"
PRODUCER = ROOTFS / "ltp-arm64"
SOURCE = (PRODUCER / "derive.py").read_text(encoding="utf-8")
README = (PRODUCER / "README.md").read_text(encoding="utf-8")

SPEC = importlib.util.spec_from_file_location("ltp_arm64_derive", PRODUCER / "derive.py")
derive = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(derive)


class ReleasePinTests(unittest.TestCase):
    def test_the_shared_release_file_names_a_tag_and_its_commit(self) -> None:
        pins = derive.read_release()
        self.assertRegex(pins["LTP_TAG"], r"^[0-9]{8}$")
        self.assertRegex(pins["LTP_COMMIT"], r"^[0-9a-f]{40}$")
        self.assertTrue(pins["LTP_REPOSITORY"].startswith("https://"))

    def test_a_release_file_without_a_full_commit_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "release.env"
            path.write_text("LTP_TAG=20260930\nLTP_COMMIT=2279d708\nLTP_REPOSITORY=https://x\n")
            with self.assertRaises(derive.DerivationError):
                derive.read_release(path)
            path.write_text("LTP_TAG=20260930\n")
            with self.assertRaises(derive.DerivationError):
                derive.read_release(path)

    def test_the_x86_64_producer_reads_the_same_file(self) -> None:
        script = (ROOTFS / "ltp-x86_64/build.sh").read_text(encoding="utf-8")
        self.assertIn('. "$SCRIPT_DIR/../ltp-release.env"', script)


class SourceCheckTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = pathlib.Path(self.directory.name)
        self.image = self.path / "rootfs.erofs"
        self.image.write_bytes(b"not an image")
        self.manifest = self.path / "manifest.json"

    def write_manifest(self, size: int, digest: str) -> None:
        self.manifest.write_text(
            json.dumps({"image": "rootfs.erofs", "size": size, "sha256": digest})
        )

    def test_the_pinned_image_is_accepted(self) -> None:
        digest = hashlib.sha256(b"not an image").hexdigest()
        self.write_manifest(12, digest)
        self.assertEqual(derive.check_source(self.image, self.manifest), digest)

    def test_a_wrong_size_or_digest_is_refused(self) -> None:
        self.write_manifest(13, hashlib.sha256(b"not an image").hexdigest())
        with self.assertRaisesRegex(derive.DerivationError, "size"):
            derive.check_source(self.image, self.manifest)
        self.write_manifest(12, "0" * 64)
        with self.assertRaisesRegex(derive.DerivationError, "digest"):
            derive.check_source(self.image, self.manifest)


class TreeComparisonTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = pathlib.Path(self.directory.name)
        (self.root / "opt/ltp").mkdir(parents=True)
        (self.root / "opt/ltp/Version").write_text("20260529\n")
        (self.root / "usr/bin").mkdir(parents=True)
        (self.root / "usr/bin/tool").write_text("binary")
        os.symlink("tool", self.root / "usr/bin/alias")

    def snapshot(self) -> dict:
        return derive.snapshot(self.root, ("opt/ltp",))

    def test_changes_below_the_replaced_path_are_not_differences(self) -> None:
        before = self.snapshot()
        (self.root / "opt/ltp/Version").write_text("20260930\n")
        (self.root / "opt/ltp/extra").write_text("new")
        self.assertEqual(derive.differences(before, self.snapshot()), [])

    def test_a_changed_added_or_removed_entry_elsewhere_is_reported(self) -> None:
        before = self.snapshot()
        (self.root / "usr/bin/tool").write_text("a longer binary")
        (self.root / "usr/bin/new").write_text("x")
        (self.root / "usr/bin/alias").unlink()
        os.symlink("other", self.root / "usr/bin/alias")
        self.assertEqual(
            derive.differences(before, self.snapshot()),
            ["changed usr/bin/alias", "added usr/bin/new", "changed usr/bin/tool"],
        )

    def test_a_directory_time_alone_is_not_a_difference(self) -> None:
        before = self.snapshot()
        os.utime(self.root / "usr/bin", (1, 1))
        self.assertEqual(derive.differences(before, self.snapshot()), [])


class OrderingTests(unittest.TestCase):
    def test_every_input_is_checked_before_the_extraction(self) -> None:
        body = SOURCE[SOURCE.index("def derive_tree") :]
        extraction = body.index("extract(source, root, reserve)")
        self.assertLess(body.index("check_source(source)"), extraction)
        self.assertLess(body.index('pins["LTP_COMMIT"]'), extraction)
        self.assertLess(body.index("compr_algs"), extraction)

    def test_the_tree_is_compared_after_the_chroot_mounts_are_gone(self) -> None:
        body = SOURCE[SOURCE.index("def derive_tree") :]
        self.assertLess(body.index("umount"), body.index("differences(before"))
        self.assertLess(body.index("differences(before"), body.index("tree.json"))

    def test_the_output_is_never_replaced(self) -> None:
        self.assertIn("refusing to replace", SOURCE)
        self.assertIn("os.link(temporary, output)", SOURCE)

    def test_the_readme_names_the_selector_and_the_pin_file(self) -> None:
        self.assertIn("UML_LTP_ROOTFS", README)
        self.assertIn("ltp-release.env", README)


if __name__ == "__main__":
    unittest.main()
