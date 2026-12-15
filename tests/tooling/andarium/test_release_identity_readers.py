#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The tools' reading of a release's identity agrees with the launcher's.

Andarium/scripts/runtime_release_identity.py mirrors the launcher's reader
(darwin/device/block/android_release_identity.cpp), so that staging and the
archive check can say before a launch whether an AOT blob will be entered. Both
readers are tested against tests/support/android/release_identity_cases.txt:
every manifest (and layout edit) there has one expected identity, whichever
reader reads it. The launcher's side is
tests/unit/block/android_release_identity_tests.cpp.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import atexit
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "Andarium/scripts"))
import runtime_release_identity as reader  # noqa: E402

CASES = REPOSITORY / "tests/support/android/release_identity_cases.txt"
DISK_FIXTURE = REPOSITORY / "tests/support/android/android_release_fixture.py"
_TEMPLATE: list[pathlib.Path] = []


def parse_cases(path: pathlib.Path = CASES) -> list[dict]:
    """The cases of the table: name, expectation ("none" for no identity, else
    (ID, staged-from digest or None)), layout edits and the manifest's bytes."""
    cases: list[dict] = []
    lines = path.read_text(encoding="utf-8").split("\n")
    index = 0
    while index < len(lines):
        line = lines[index]
        index += 1
        if line.startswith("case "):
            current: dict = {"name": line[5:], "replaces": [], "expect": None, "manifest": None}
            cases.append(current)
        elif line.startswith("expect "):
            words = line[7:].split(" ")
            current["expect"] = (
                "none" if words == ["none"] else (words[0], None if words[1] == "-" else words[1])
            )
        elif line.startswith("replace "):
            old, new = line[8:].split(" ==> ")
            current["replaces"].append((old, new))
        elif line == "layout-link":
            current["link"] = True
        elif line.startswith("manifest-hex "):
            current["manifest"] = bytes.fromhex(line[13:])
        elif line == "manifest":
            body = []
            while lines[index] != "end":
                body.append(lines[index])
                index += 1
            index += 1
            current["manifest"] = "\n".join(body).encode("utf-8")
    for case in cases:
        assert case["manifest"] is not None and case["expect"] is not None, case["name"]
    return cases


def layout_template() -> pathlib.Path:
    """A real small release (with its layout), made once."""
    if not _TEMPLATE:
        scratch = pathlib.Path(tempfile.mkdtemp(prefix="identity-template."))
        atexit.register(shutil.rmtree, scratch, ignore_errors=True)
        subprocess.run(
            [
                sys.executable,
                "-B",
                str(DISK_FIXTURE),
                "--android-root",
                str(REPOSITORY / "android/lineage-24"),
                "--output",
                str(scratch),
            ],
            check=True,
            capture_output=True,
            stdin=subprocess.DEVNULL,
        )
        _TEMPLATE.append(scratch / "release")
    return _TEMPLATE[0]


def system_digest(layout_text: str) -> str:
    layout = json.loads(layout_text)
    return next(
        item["sha256"] for item in layout["system_disk"]["partitions"] if item["name"] == "system"
    )


def disk_digest(layout_text: str) -> str:
    return json.loads(layout_text)["system_disk"]["sha256"]


class ReleaseIdentityReaderTests(unittest.TestCase):
    def setUp(self):
        self._scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self._scratch.cleanup)
        self.root = pathlib.Path(self._scratch.name)
        self.layout_text = (layout_template() / "guest/partition-layout.json").read_text()
        self.system = system_digest(self.layout_text)
        self.disk = disk_digest(self.layout_text)

    def stand_in(self, text: str) -> str:
        """The table's placeholders: the unedited layout's digests."""
        return (
            text.replace("@SYSTEM_UPPER@", self.system.upper())
            .replace("@SYSTEM@", self.system)
            .replace("@DISK_UPPER@", self.disk.upper())
            .replace("@DISK@", self.disk)
        )

    def manifest(self, case: dict) -> bytes:
        return self.stand_in(case["manifest"].decode("latin-1")).encode("latin-1")

    def release(self, case: dict) -> pathlib.Path:
        directory = self.root / case["name"]
        (directory / "guest").mkdir(parents=True)
        layout = self.layout_text
        for old, new in case["replaces"]:
            old, new = self.stand_in(old), self.stand_in(new)
            self.assertIn(old, layout, f"{case['name']}: the layout has no {old}")
            layout = layout.replace(old, new, 1)
        if case.get("link"):
            (directory / "layout-text.json").write_bytes(layout.encode("utf-8"))
            (directory / "guest/partition-layout.json").symlink_to("../layout-text.json")
        else:
            (directory / "guest/partition-layout.json").write_bytes(layout.encode("utf-8"))
        (directory / "release-manifest.json").write_bytes(self.manifest(case))
        return directory

    def test_the_table_is_not_empty_and_names_its_cases_once(self):
        cases = parse_cases()
        self.assertGreater(len(cases), 50)
        names = [case["name"] for case in cases]
        self.assertEqual(len(names), len(set(names)))

    def test_every_case_of_the_table_has_the_identity_it_expects(self):
        for case in parse_cases():
            with self.subTest(case["name"]):
                directory = self.release(case)
                if case["expect"] == "none":
                    with self.assertRaises(reader.IdentityError):
                        reader.read_identity(directory)
                    continue
                identity = reader.read_identity(directory)
                release_id, as_built = case["expect"]
                self.assertEqual(identity["release_id"], release_id)
                self.assertEqual(
                    identity["release_manifest_sha256"],
                    hashlib.sha256(self.manifest(case)).hexdigest(),
                )
                self.assertEqual(identity["system_partition_sha256"], self.system)
                self.assertEqual(identity[reader.AS_BUILT_KEY], as_built)

    def test_a_staged_proof_has_two_acceptable_manifest_digests_and_no_other_release_has(self):
        by_name = {case["name"]: case for case in parse_cases()}
        staged = reader.read_identity(self.release(by_name["staged-proof"]))
        own = staged["release_manifest_sha256"]
        built = staged[reader.AS_BUILT_KEY]
        self.assertEqual(reader.manifest_digests(staged), (own, built))
        blob = {key: staged[key] for key in reader.RELEASE_KEYS}
        for digest, differing in ((own, []), (built, []), ("c" * 64, ["release_manifest_sha256"])):
            with self.subTest(digest=digest[:12]):
                self.assertEqual(
                    reader.differing(staged, {**blob, "release_manifest_sha256": digest}), differing
                )
        plain = reader.read_identity(self.release(by_name["plain-release"]))
        self.assertEqual(reader.manifest_digests(plain), (plain["release_manifest_sha256"],))
        self.assertEqual(
            reader.differing(plain, {**plain, "release_manifest_sha256": built}),
            ["release_manifest_sha256"],
        )

    def test_a_file_that_cannot_be_read_is_the_readers_own_error_not_an_os_error(self):
        by_name = {case["name"]: case for case in parse_cases()}
        for name in ("release-manifest.json", "guest/partition-layout.json"):
            for how in ("unreadable", "a directory", "missing", "too large"):
                with self.subTest(name, how=how):
                    directory = self.release(
                        {**by_name["plain-release"], "name": f"{name}-{how}".replace("/", "-")}
                    )
                    path = directory / name
                    if how == "unreadable":
                        path.chmod(0)
                        self.addCleanup(path.chmod, 0o644)
                        if os.access(path, os.R_OK):
                            self.skipTest(
                                "the file is readable whatever its mode (running as root)"
                            )
                    elif how == "a directory":
                        path.unlink()
                        path.mkdir()
                    elif how == "missing":
                        path.unlink()
                    else:
                        path.write_bytes(b" " * ((4 << 20) + 1))
                    with self.assertRaises(reader.IdentityError):
                        reader.read_identity(directory)

    def test_the_other_parts_still_have_to_match(self):
        by_name = {case["name"]: case for case in parse_cases()}
        staged = reader.read_identity(self.release(by_name["staged-proof"]))
        blob = {key: staged[key] for key in reader.RELEASE_KEYS}
        for key, other in (
            ("release_id", "unsigned-proof-x2"),
            ("system_partition_sha256", "e" * 64),
        ):
            with self.subTest(key=key):
                self.assertEqual(reader.differing(staged, {**blob, key: other}), [key])


if __name__ == "__main__":
    unittest.main()
