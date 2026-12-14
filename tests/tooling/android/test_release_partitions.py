#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The partition record of the release manifest and of its accepted descriptor.

From schema 9 a release records the SHA-256 of every partition of its system disk, and
the descriptor that accepts it binds them. Older releases carry none and stay valid
against the descriptors that accepted them. A release is refused when its record lacks
a partition or names another one, differs from its partition layout or from its
descriptor, or has been rewritten as an older schema.
"""

from __future__ import annotations

import argparse
import contextlib
import copy
import hashlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import test_release_root as fixtures

ROOT = Path(__file__).resolve().parents[3]
OTHER = "a" * 64


def policy_partitions() -> list[str]:
    policy = json.loads((ROOT / "android/lineage-24/support/image/disk-policy.json").read_text())
    system = policy["system_disk"]
    return [p["name"] for p in (*system["boot_partitions"], *system["filesystem_partitions"])]


class PartitionTest(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def make(self, **options) -> fixtures.ReleaseFixture:
        options.setdefault("root", False)
        return fixtures.ReleaseFixture(Path(tempfile.mkdtemp(dir=self.directory)), **options)

    def layout_of(self, fixture) -> dict:
        return json.loads((fixture.release / "guest/partition-layout.json").read_text())

    def write_layout(self, fixture, layout: dict | str) -> None:
        """Replace the layout and keep the inventory's size of it, and the descriptor."""
        text = layout if isinstance(layout, str) else json.dumps(layout)
        (fixture.release / "guest/partition-layout.json").write_text(text)
        fixture.write()

    def entry(self, layout: dict, name: str) -> dict:
        return next(p for p in layout["system_disk"]["partitions"] if p["name"] == name)

    def write_manifest_only(self, fixture, manifest: dict) -> None:
        """Change the release and keep the descriptor that accepted it."""
        (fixture.release / "release-manifest.json").write_text(json.dumps(manifest))


class RecordTests(PartitionTest):
    def test_the_fixed_partitions_are_the_disk_policys(self) -> None:
        self.assertEqual(list(android_image.SYSTEM_PARTITIONS), policy_partitions())

    def test_a_release_records_every_partition_and_the_descriptor_binds_them(self) -> None:
        fixture = self.make()
        manifest = fixture.verify()
        layout = self.layout_of(fixture)
        self.assertEqual(manifest["schema_version"], 9)
        self.assertEqual(
            manifest["partitions"],
            {name: self.entry(layout, name)["sha256"] for name in policy_partitions()},
        )
        descriptor = release_common.parse_env(fixture.acceptance)
        self.assertEqual(
            descriptor["LINEAGE24_ACCEPTED_PARTITION_DIGESTS"],
            " ".join(
                f"{name}={manifest['partitions'][name]}" for name in sorted(policy_partitions())
            ),
        )

    def test_a_record_that_lacks_a_partition_is_refused(self) -> None:
        fixture = self.make()
        for name in policy_partitions():
            with self.subTest(name):
                manifest = copy.deepcopy(fixture.manifest)
                del manifest["partitions"][name]
                self.write_manifest_only(fixture, manifest)
                fixture.refuses(self, rf"missing: {name}; unknown: none")

    def test_a_record_that_names_another_partition_is_refused(self) -> None:
        fixture = self.make()
        manifest = copy.deepcopy(fixture.manifest)
        manifest["partitions"]["vendor_dlkm"] = OTHER
        self.write_manifest_only(fixture, manifest)
        fixture.refuses(self, "missing: none; unknown: vendor_dlkm")

    def test_a_record_that_is_no_digest_map_is_refused(self) -> None:
        fixture = self.make()
        for label, value, pattern in (
            ("capitals", "A" * 64, "no SHA-256 for partition vendor"),
            ("short", "a" * 63, "no SHA-256 for partition vendor"),
            ("a number", 7, "no SHA-256 for partition vendor"),
        ):
            with self.subTest(label):
                manifest = copy.deepcopy(fixture.manifest)
                manifest["partitions"]["vendor"] = value
                self.write_manifest_only(fixture, manifest)
                fixture.refuses(self, pattern)
        manifest = copy.deepcopy(fixture.manifest)
        manifest["partitions"] = list(policy_partitions())
        self.write_manifest_only(fixture, manifest)
        fixture.refuses(self, "names no partition digests")

    def test_a_record_that_differs_from_the_layout_is_refused(self) -> None:
        # The descriptor is the changed manifest's own: only the layout can object.
        for name in policy_partitions():
            with self.subTest(name):
                fixture = self.make()
                manifest = copy.deepcopy(fixture.manifest)
                manifest["partitions"][name] = OTHER
                fixture.write(manifest)
                fixture.refuses(self, f"partition {name} differs from the release record")

    def test_a_release_that_differs_from_its_descriptor_is_refused(self) -> None:
        # Record and layout agree with each other and not with the reviewed release.
        for name in policy_partitions():
            with self.subTest(name):
                fixture = self.make()
                descriptor = fixture.acceptance.read_text()
                layout = self.layout_of(fixture)
                self.entry(layout, name)["sha256"] = OTHER
                fixture.manifest["partitions"][name] = OTHER
                self.write_layout(fixture, layout)
                fixture.verify()
                fixture.acceptance.write_text(descriptor)
                fixture.refuses(
                    self, "accepted descriptor field LINEAGE24_ACCEPTED_PARTITION_DIGESTS"
                )

    def test_a_layout_that_lacks_a_partition_is_refused(self) -> None:
        for name in policy_partitions():
            with self.subTest(name):
                fixture = self.make()
                layout = self.layout_of(fixture)
                layout["system_disk"]["partitions"].remove(self.entry(layout, name))
                self.write_layout(fixture, layout)
                fixture.refuses(self, f"the partition layout lacks {name}")

    def test_a_layout_with_another_or_a_repeated_partition_is_refused(self) -> None:
        fixture = self.make()
        layout = self.layout_of(fixture)
        vendor = self.entry(layout, "vendor")
        layout["system_disk"]["partitions"].append({**vendor, "name": "vendor_dlkm"})
        self.write_layout(fixture, layout)
        fixture.refuses(self, "the partition layout holds vendor_dlkm")
        layout["system_disk"]["partitions"][-1] = dict(vendor)
        self.write_layout(fixture, layout)
        fixture.refuses(self, "repeats a partition")
        layout["system_disk"]["partitions"].pop()
        text = json.dumps(layout).replace('"name": "odm"', '"name": "odm", "name": "odm"')
        self.write_layout(fixture, text)
        fixture.refuses(self, "cannot read the partition digests")


class SchemaTests(PartitionTest):
    def test_the_schema_number_alone_says_whether_there_is_a_record(self) -> None:
        fixture = self.make()
        manifest = copy.deepcopy(fixture.manifest)
        del manifest["partitions"]
        self.write_manifest_only(fixture, manifest)
        fixture.refuses(self, "names no partition digests")
        for schema in (6, 7, 8):
            with self.subTest(schema):
                older = self.make(schema=schema)
                self.assertNotIn("partitions", older.verify())
                manifest = copy.deepcopy(older.manifest)
                manifest["partitions"] = fixture.manifest["partitions"]
                self.write_manifest_only(older, manifest)
                older.refuses(self, "cannot carry a partition record")

    def test_an_older_release_stays_valid_against_its_own_descriptor(self) -> None:
        for schema, keys in (
            (6, "LEGACY_ACCEPTANCE_KEYS"),
            (7, "INPUT_TREES_ACCEPTANCE_KEYS"),
            (8, "ROOT_ACCEPTANCE_KEYS"),
            (9, "ACCEPTANCE_KEYS"),
        ):
            with self.subTest(schema):
                fixture = self.make(schema=schema)
                fixture.verify()
                self.assertEqual(
                    set(release_common.parse_env(fixture.acceptance)),
                    getattr(release_common, keys),
                )

    def test_a_record_cannot_be_rewritten_as_an_older_schema(self) -> None:
        fixture = self.make()
        for schema in (6, 7, 8):
            with self.subTest(schema):
                older = copy.deepcopy(fixture.manifest)
                older["schema_version"] = schema
                del older["partitions"]
                if schema == 6:
                    del older["outer"]["input_trees"]
                self.write_manifest_only(fixture, older)
                fixture.refuses(self, "accepted-release descriptor keys differ")
                with self.assertRaisesRegex(SystemExit, "tracked tree's own release"):
                    release_common.verify_tracked_identity(older, fixture.android_root)

    def test_a_descriptor_that_drops_or_adds_the_line_is_refused(self) -> None:
        line = "LINEAGE24_ACCEPTED_PARTITION_DIGESTS="
        newer, older = self.make(), self.make(schema=8)
        text = newer.acceptance.read_text()
        added = next(row for row in text.splitlines() if row.startswith(line))
        newer.acceptance.write_text(
            "".join(row for row in text.splitlines(True) if not row.startswith(line))
        )
        newer.refuses(self, "accepted-release descriptor keys differ")
        older.acceptance.write_text(older.acceptance.read_text() + added + "\n")
        older.refuses(self, "accepted-release descriptor keys differ")

    def run_installer(self, *arguments: str) -> str:
        installer = fixtures.load_installer()
        with (
            fixtures.tools_stubbed(),
            mock.patch.object(sys, "argv", ["install-release.py", *arguments]),
            contextlib.redirect_stdout(io.StringIO()) as printed,
        ):
            installer.main()
        return printed.getvalue()

    def test_only_a_release_with_the_record_can_be_accepted_anew(self) -> None:
        newer = self.make()
        printed = self.run_installer("--source", str(newer.release), "--print-acceptance")
        self.assertIn("LINEAGE24_ACCEPTED_PARTITION_DIGESTS='init_boot=", printed)
        for schema in (6, 7, 8):
            with self.subTest(schema):
                older = self.make(schema=schema)
                with self.assertRaisesRegex(SystemExit, "cannot be accepted anew"):
                    self.run_installer("--source", str(older.release), "--print-acceptance")
                # Its own descriptor still installs it.
                destination = older.directory / "releases"
                self.run_installer(
                    "--source",
                    str(older.release),
                    "--destination-root",
                    str(destination),
                    "--acceptance",
                    str(older.acceptance),
                )
                self.assertTrue((destination / older.name / "release-manifest.json").is_file())

    def test_the_descriptor_decides_for_the_consumers_that_read_it_themselves(self) -> None:
        newer, older = self.make(), self.make(schema=8)
        new_values = release_common.parse_env(newer.acceptance)
        old_values = release_common.parse_env(older.acceptance)
        check = android_image.check_accepted_record
        error = release_common.error
        self.assertEqual(check(new_values, newer.manifest, error), newer.manifest["partitions"])
        self.assertIsNone(check(old_values, older.manifest, error))
        # An installed manifest of the older tests has no schema number: still old.
        self.assertIsNone(check(old_values, {}, error))
        unbound = {k: v for k, v in new_values.items() if "PARTITION" not in k}
        dropped = {k: v for k, v in newer.manifest.items() if k != "partitions"}
        for label, acceptance, manifest, pattern in (
            ("new descriptor, old release", new_values, older.manifest, "release is 8"),
            ("new descriptor, no number", new_values, {}, "release is None"),
            ("new descriptor, no line", unbound, newer.manifest, "differs from accepted"),
            ("new descriptor, no record", new_values, dropped, "names no partition digests"),
            ("old descriptor, new release", old_values, newer.manifest, "admits no partition"),
            (
                "old descriptor, with a record",
                old_values,
                {**older.manifest, "partitions": newer.manifest["partitions"]},
                "admits no partition",
            ),
            (
                "old descriptor, with the line",
                {**old_values, "LINEAGE24_ACCEPTED_PARTITION_DIGESTS": "x"},
                older.manifest,
                "admits no partition",
            ),
            ("no schema", {}, newer.manifest, "names no schema"),
        ):
            with self.subTest(label), self.assertRaisesRegex(SystemExit, pattern):
                check(acceptance, manifest, error)


class KitInventoryTests(unittest.TestCase):
    """The release kit compares the previous release's disk with its record."""

    def setUp(self) -> None:
        data = bytearray(512)
        self.partitions = []
        for index, name in enumerate(policy_partitions(), 1):
            contents = bytes([index]) * 4096
            self.partitions.append(
                {
                    "name": name,
                    "start_bytes": len(data),
                    "size_bytes": len(contents),
                    "sha256": hashlib.sha256(contents).hexdigest(),
                }
            )
            data.extend(contents)
        self.disk = bytes(data)
        self.manifest = {
            "schema_version": 9,
            "partitions": {p["name"]: p["sha256"] for p in self.partitions},
        }

    def check(self, *, manifest=None, partitions=None, disk=None) -> None:
        inventory.check_record(
            io.BytesIO(self.disk if disk is None else disk),
            self.manifest if manifest is None else manifest,
            {"partitions": self.partitions if partitions is None else partitions},
        )

    def test_the_kit_names_the_recorded_partitions(self) -> None:
        self.assertEqual(inventory.RECORDED, android_image.SYSTEM_PARTITIONS)
        self.assertEqual(inventory.RECORD_SCHEMA, android_image.PARTITION_RECORD_SCHEMA)

    def test_a_disk_that_matches_the_record_passes(self) -> None:
        self.check()

    def test_each_partition_is_compared_with_the_disk_and_the_layout(self) -> None:
        for entry in self.partitions:
            name = entry["name"]
            with self.subTest(name):
                disk = bytearray(self.disk)
                disk[entry["start_bytes"] + 5] ^= 1
                with self.assertRaisesRegex(ValueError, f"{name} partition SHA-256 differs"):
                    self.check(disk=bytes(disk))
                other = [dict(p, sha256=OTHER) if p is entry else p for p in self.partitions]
                with self.assertRaisesRegex(ValueError, f"{name} differs from the release record"):
                    self.check(partitions=other)

    def test_a_record_or_layout_without_every_partition_is_refused(self) -> None:
        record = self.manifest["partitions"]
        for name in record:
            with self.subTest(name):
                lacking = {k: v for k, v in record.items() if k != name}
                with self.assertRaisesRegex(ValueError, "release record does not name exactly"):
                    self.check(manifest={**self.manifest, "partitions": lacking})
                with self.assertRaisesRegex(ValueError, "layout does not name"):
                    self.check(partitions=[p for p in self.partitions if p["name"] != name])
        with self.assertRaisesRegex(ValueError, "release record does not name exactly"):
            self.check(manifest={**self.manifest, "partitions": {**record, "vendor_dlkm": OTHER}})
        with self.assertRaisesRegex(ValueError, "layout does not name"):
            self.check(partitions=[*self.partitions, self.partitions[0]])
        with self.assertRaisesRegex(ValueError, "release record does not name exactly"):
            self.check(manifest={"schema_version": 9})

    def test_only_an_older_release_goes_without_a_record(self) -> None:
        self.check(manifest={"schema_version": 8}, partitions=[])
        self.check(manifest={}, partitions=[])
        with self.assertRaisesRegex(ValueError, "an older release manifest records"):
            self.check(manifest={**self.manifest, "schema_version": 8})


def main() -> None:
    global ROOT, release_common, android_image, inventory
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, default=ROOT)
    arguments, rest = parser.parse_known_args()
    ROOT = arguments.source_root.resolve()
    fixtures.configure(ROOT)
    release_common = fixtures.release_common
    android_image = release_common.android_image
    sys.path.insert(0, str(ROOT / "tools/android-release-request/host"))
    import inventory

    unittest.main(argv=[sys.argv[0], *rest], verbosity=2)


if __name__ == "__main__":
    main()
