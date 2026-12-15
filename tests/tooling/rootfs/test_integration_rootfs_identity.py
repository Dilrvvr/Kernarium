#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The integration tree refuses a root filesystem image other than the pinned one.

cmake/UmlIntegrationRootfs.cmake compares the size of UML_INTEGRATION_ROOTFS with
the size tools/rootfs/manifest.json records, and tests/integration/CMakeLists.txt
calls it before it registers a row. The rows run the function with `cmake -P`
on synthetic images (sparse files, so no row writes gigabytes): the pinned size
passes, any other size stops with a message that names the expected and the
found identity and the variable to set, a manifest the function cannot read
stops it, and the same rows must fail a module whose comparison is turned round
or removed. The real manifest is read the way the function reads it, and the
size of the derived desktop image that failed a guest row is refused. Then they
check the integration tree makes the call before any row.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ARGUMENTS: argparse.Namespace

PINNED_SIZE = 3 * 4096
PINNED_DIGEST = "ab" * 32
# The desktop set-up variant of the pinned image is one 4 KiB block larger.
DERIVED_OFFSET = 4096


def cmake(
    module: str, image: Path, manifest: Path, expression: str | None = None
) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory() as directory:
        probe = Path(directory) / "probe.cmake"
        probe.write_text(
            f'include("{module}")\n'
            + (expression or 'uml_check_integration_rootfs("${IMAGE}" "${MANIFEST}")')
            + '\nmessage("checked")\n',
            encoding="utf-8",
        )
        return subprocess.run(
            [
                ARGUMENTS.cmake,
                f"-DIMAGE={image}",
                f"-DMANIFEST={manifest}",
                "-P",
                str(probe),
            ],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )


def sparse(path: Path, size: int) -> Path:
    with path.open("wb") as image:
        image.truncate(size)
    return path


def manifest_text(size: int | str = PINNED_SIZE, **fields: object) -> str:
    value: dict[str, object] = {
        "schema_version": 4,
        "image": "rootfs.erofs",
        "sha256": PINNED_DIGEST,
        "size": size,
    }
    value.update(fields)
    return json.dumps(value)


class Fixture(unittest.TestCase):
    module: str

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.module = ARGUMENTS.module
        self.manifest = self.root / "manifest.json"
        self.manifest.write_text(manifest_text(), encoding="utf-8")

    def image(self, size: int, name: str = "rootfs.erofs") -> Path:
        return sparse(self.root / name, size)

    def check(self, image: Path, module: str | None = None) -> subprocess.CompletedProcess[str]:
        return cmake(module or self.module, image, self.manifest)


def rows_failing(module: str) -> list[str]:
    """What `module` gets wrong: the pinned size must pass, any other fail."""
    failures = []
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        manifest = root / "manifest.json"
        manifest.write_text(manifest_text(), encoding="utf-8")
        for size, accepted in (
            (PINNED_SIZE, True),
            (PINNED_SIZE + DERIVED_OFFSET, False),
            (PINNED_SIZE - DERIVED_OFFSET, False),
            (0, False),
        ):
            result = cmake(module, sparse(root / f"image-{size}", size), manifest)
            if (result.returncode == 0) != accepted:
                failures.append(
                    f"size {size}: {'refused' if accepted else 'accepted'} "
                    f"({result.stderr.strip()})"
                )
    return failures


class SizeTests(Fixture):
    def test_the_pinned_size_passes(self) -> None:
        result = self.check(self.image(PINNED_SIZE))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("checked", result.stderr)

    def test_a_different_name_of_the_pinned_size_passes(self) -> None:
        # Worktrees link the pinned image under another name.
        result = self.check(self.image(PINNED_SIZE, "rootfs-source.erofs"))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_link_to_the_pinned_image_passes(self) -> None:
        link = self.root / "link.erofs"
        link.symlink_to(self.image(PINNED_SIZE, "target.erofs"))
        result = self.check(link)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_larger_image_is_refused_with_both_identities_and_the_variable(self) -> None:
        image = self.image(PINNED_SIZE + DERIVED_OFFSET, "kde-derived.erofs")
        result = self.check(image)
        self.assertNotEqual(result.returncode, 0)
        message = re.sub(r"\s+", " ", result.stderr)
        self.assertIn(
            "UML_INTEGRATION_ROOTFS is not the image the integration rows expect", message
        )
        self.assertIn(f"expected: {PINNED_SIZE} bytes, sha256 {PINNED_DIGEST}", message)
        self.assertIn(f"found: {PINNED_SIZE + DERIVED_OFFSET} bytes, {image}", message)
        self.assertIn("Set UML_INTEGRATION_ROOTFS to the pinned image", message)
        self.assertIn("tools/rootfs/verify.py --image", message)
        self.assertNotIn("checked", result.stderr)

    def test_a_smaller_or_empty_image_is_refused(self) -> None:
        for size in (PINNED_SIZE - DERIVED_OFFSET, 0):
            with self.subTest(size=size):
                result = self.check(self.image(size))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"found:    {size} bytes", result.stderr)

    def test_a_missing_image_and_a_directory_are_refused(self) -> None:
        for image in (self.root / "absent.erofs", self.root):
            with self.subTest(image=image.name):
                result = self.check(image)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("UML_INTEGRATION_ROOTFS is not a file", result.stderr)


class ManifestTests(Fixture):
    def refused(self, text: str | None, reason: str) -> None:
        self.manifest.unlink()
        if text is not None:
            self.manifest.write_text(text, encoding="utf-8")
        result = self.check(self.image(PINNED_SIZE))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(reason, re.sub(r"\s+", " ", result.stderr))

    def test_a_missing_manifest_is_refused(self) -> None:
        self.refused(None, "does not exist")

    def test_a_manifest_of_another_schema_is_refused(self) -> None:
        self.refused(manifest_text(schema_version=3), "is not a schema 4 manifest")

    def test_a_manifest_that_is_not_json_is_refused(self) -> None:
        self.refused("rootfs.erofs 4096\n", "is not a schema 4 manifest")

    def test_a_manifest_without_a_size_or_digest_is_refused(self) -> None:
        for text in (
            manifest_text("many"),
            manifest_text(-1),
            manifest_text(sha256="not hexadecimal"),
            json.dumps({"schema_version": 4, "image": "rootfs.erofs", "sha256": PINNED_DIGEST}),
        ):
            with self.subTest(text=text):
                self.refused(text, "records no integer size and hexadecimal sha256")


class CheckedInManifestTests(unittest.TestCase):
    """The function reads the manifest that tools/rootfs/verify.py reads."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.manifest = Path(ARGUMENTS.manifest)
        self.pinned = json.loads(self.manifest.read_text(encoding="utf-8"))

    def test_the_pinned_size_of_the_checked_in_manifest_passes(self) -> None:
        self.assertIsInstance(self.pinned["size"], int)
        image = sparse(self.root / "rootfs.erofs", self.pinned["size"])
        result = cmake(ARGUMENTS.module, image, self.manifest)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_derived_desktop_image_size_is_refused(self) -> None:
        image = sparse(self.root / "kde.erofs", self.pinned["size"] + DERIVED_OFFSET)
        result = cmake(ARGUMENTS.module, image, self.manifest)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(self.pinned["sha256"], result.stderr)


class MutantTests(unittest.TestCase):
    """The rows above are what catches a module that stops comparing."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.text = Path(ARGUMENTS.module).read_text(encoding="utf-8")

    def test_the_unmodified_module_passes_every_row(self) -> None:
        self.assertEqual(rows_failing(ARGUMENTS.module), [])

    def mutant(self, name: str, old: str, new: str) -> str:
        mutated = self.text.replace(old, new)
        self.assertNotEqual(mutated, self.text, f"the module no longer holds: {old}")
        path = self.root / name
        path.write_text(mutated, encoding="utf-8")
        return str(path)

    def test_a_module_that_turns_the_comparison_round_fails_the_rows(self) -> None:
        mutant = self.mutant(
            "Turned.cmake",
            "if(NOT _found_size EQUAL _expected_size)",
            "if(_found_size EQUAL _expected_size)",
        )
        self.assertNotEqual(rows_failing(mutant), [])

    def test_a_module_that_never_compares_fails_the_rows(self) -> None:
        mutant = self.mutant("Never.cmake", "if(NOT _found_size EQUAL _expected_size)", "if(FALSE)")
        self.assertNotEqual(rows_failing(mutant), [])


class WiringTests(unittest.TestCase):
    """The integration tree stops at configure, before it registers a row."""

    def setUp(self) -> None:
        self.text = Path(ARGUMENTS.integration_lists).read_text(encoding="utf-8")

    def test_the_tree_includes_the_module_and_calls_it_with_the_variable_and_manifest(self) -> None:
        call = re.search(r"uml_check_integration_rootfs\(([^)]*)\)", self.text)
        self.assertIsNotNone(call, "tests/integration/CMakeLists.txt does not make the check")
        self.assertEqual(
            call.group(1).split(),
            ['"${UML_INTEGRATION_ROOTFS}"', '"${PROJECT_SOURCE_DIR}/tools/rootfs/manifest.json"'],
        )
        self.assertIn("include(UmlIntegrationRootfs)", self.text)
        self.assertLess(
            self.text.index("include(UmlIntegrationRootfs)"),
            call.start(),
            "included after the call",
        )

    def test_the_check_comes_after_the_existence_check_and_before_any_registration(self) -> None:
        call = self.text.index("uml_check_integration_rootfs(")
        exists = self.text.index('if(NOT EXISTS "${UML_INTEGRATION_ROOTFS}")')
        first_definition = re.search(r"^(function|macro|uml_add_\w+|add_\w+)\(", self.text, re.M)
        self.assertIsNotNone(first_definition)
        self.assertLess(exists, call)
        self.assertLess(call, first_definition.start())


def main() -> int:
    global ARGUMENTS
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", required=True)
    parser.add_argument("--module", required=True)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--integration-lists", required=True)
    ARGUMENTS, rest = parser.parse_known_args()
    result = unittest.main(argv=[sys.argv[0], *rest], exit=False).result
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
