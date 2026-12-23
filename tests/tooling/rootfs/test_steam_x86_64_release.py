#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Deckarium image release: manifest, schema, input list, publish, verify, accept and stage.

Each case builds a synthetic repository and build output (steam_release_fixture.py),
publishes a release from them and changes one thing.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.append(str(Path(__file__).resolve().parents[1] / "kernarium"))
import automation_shards  # noqa: E402
import steam_release_fixture as fx  # noqa: E402
from steam_release_fixture import image_release  # noqa: E402

release_inputs = image_release.release_inputs

ROOT = fx.ROOT
PRODUCER = fx.PRODUCER


def slug(name: str) -> str:
    """A release ID made of a test case's name."""
    return re.sub(r"[^a-z0-9]+", "-", name.lower())


def failure(context: unittest.TestCase, needle: str):
    return context.assertRaisesRegex(SystemExit, needle)


class InputList(unittest.TestCase):
    """The tracked list that decides which files a release is a function of."""

    def setUp(self) -> None:
        self.rows = release_inputs.read_rows(ROOT / image_release.INPUT_LIST)

    def tracked(self) -> list[str]:
        listed = subprocess.run(
            [
                "git",
                "-C",
                str(ROOT),
                "ls-files",
                "--cached",
                "--others",
                "--exclude-standard",
                "-z",
                "--",
                "tools/rootfs/producer.sh",
                "tools/rootfs/steam-x86_64",
                "tools/rootfs/vulkan",
                "tools/video/va-v4l2",
                "dependencies/patches/mesa",
                "dependencies/patches/virglrenderer",
            ],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        return [path for path in listed.split("\0") if path and (ROOT / path).exists()]

    def test_every_file_of_the_producer_and_its_sources_is_classified(self) -> None:
        unclassified = [
            path for path in self.tracked() if release_inputs.covering_row(self.rows, path) is None
        ]
        self.assertEqual(unclassified, [], "add a row to metadata/input-paths.tsv for each")

    def test_every_listed_path_exists(self) -> None:
        for kind, path, _ in self.rows:
            with self.subTest(path=path):
                self.assertTrue((ROOT / path).exists(), f"{kind} {path}")

    def test_no_excluded_row_lies_inside_an_input_directory(self) -> None:
        # A directory's object ID covers every file below it, so an exclusion
        # there would still move the release's input trees.
        inputs = [path for kind, path, _ in self.rows if kind == "input"]
        for kind, path, _ in self.rows:
            if kind != "excluded":
                continue
            with self.subTest(path=path):
                inside = [item for item in inputs if path.startswith(item + "/")]
                self.assertEqual(inside, [])

    def test_the_release_tooling_is_listed_by_what_it_decides(self) -> None:
        by_path = {path: kind for kind, path, _ in self.rows}
        self.assertEqual(by_path[f"{fx.RELATIVE}/publish-release.py"], "input")
        self.assertEqual(by_path[f"{fx.RELATIVE}/image_release.py"], "input")
        self.assertEqual(by_path[f"{fx.RELATIVE}/accept-release.py"], "excluded")
        self.assertEqual(by_path[f"{fx.RELATIVE}/metadata/accepted-release.env"], "excluded")
        self.assertEqual(by_path[f"{fx.RELATIVE}/metadata/disk-policy.json"], "input")

    def test_shared_controller_sources_and_notice_are_release_inputs(self) -> None:
        by_path = {path: kind for kind, path, _ in self.rows}
        shared = "android/lineage-24/overlay/gamepad"
        for name in ("main.cpp", "Relay.cpp", "Relay.h", "gamepad_protocol.hpp"):
            self.assertEqual(by_path[f"{shared}/{name}"], "input")
        self.assertEqual(by_path["LICENSES/Apache-2.0.txt"], "input")

    def test_the_tracked_descriptor_is_well_formed(self) -> None:
        values = image_release.read_acceptance(ROOT / image_release.DESCRIPTOR)
        if values is not None:
            expected = set(image_release.ACCEPTANCE_KEYS)
            if int(values[image_release.PREFIX + "SCHEMA"]) < image_release.NO_INSTALLER_SCHEMA:
                expected.add(image_release.PREFIX + "INSTALLER_SHA256")
            self.assertEqual(set(values), expected)

    def test_the_disk_policy_matches_the_storage_stage(self) -> None:
        policy = json.loads((ROOT / image_release.DISK_POLICY).read_text())
        storage = (PRODUCER / "overlay/usr/local/libexec/kernarium-storage.py").read_text()
        self.assertIn(f"DATA_LAYOUT = {policy['data_layout']}\n", storage)
        sizes = policy["data_disk_gib"]
        self.assertLessEqual(sizes["minimum"], sizes["default"])
        self.assertLessEqual(sizes["default"], sizes["maximum"])


class Schema(unittest.TestCase):
    """The schema file and the verifier describe the same manifest, for each family and schema."""

    def setUp(self) -> None:
        self.schema = json.loads((PRODUCER / "metadata/release-manifest.schema.json").read_text())

    def resolve(self, node: dict) -> dict:
        while "$ref" in node:
            reference = node["$ref"]
            self.assertTrue(reference.startswith("#/$defs/"), reference)
            node = self.schema["$defs"][reference.removeprefix("#/$defs/")]
        return node

    def branches(self, version: int) -> list[dict]:
        """The `allOf` branches that apply to a manifest of this schema version.

        Every condition tests the schema version alone, by `const` or `enum`.
        """
        applying = []
        for clause in self.schema["allOf"]:
            test = clause["if"]["properties"]["schema_version"]
            self.assertEqual(set(test), {"const"} if "const" in test else {"enum"})
            matches = version == test["const"] if "const" in test else version in test["enum"]
            applying.append(clause.get("then" if matches else "else", {}))
        return applying

    def required(self, version: int) -> tuple[set[str], set[str]]:
        required = set(self.schema["required"])
        forbidden: set[str] = set()
        for branch in self.branches(version):
            required |= set(branch.get("required", []))
            forbidden |= set(branch.get("not", {}).get("required", []))
        return required, forbidden

    def property_of(self, version: int, *path: str) -> dict:
        """The property at `path` as the branches of this schema version describe it."""
        found = None
        for branch in self.branches(version):
            node = branch
            for name in path:
                node = node.get("properties", {}).get(name)
                if node is None:
                    break
                node = self.resolve(node)
            if node is not None and node is not branch:
                self.assertIsNone(found, f"two branches describe {path} for schema {version}")
                found = node
        self.assertIsNotNone(found, f"no branch describes {path} for schema {version}")
        return found

    def test_top_level_keys_are_the_verifiers_for_each_schema(self) -> None:
        for version in image_release.SUPPORTED_SCHEMAS:
            with self.subTest(schema=version):
                required, forbidden = self.required(version)
                expected = image_release.top_level_keys(version)
                self.assertEqual(required, expected)
                self.assertEqual(forbidden, {"installer", "pending_licences"} - expected)
        self.assertEqual(
            set(self.schema["properties"]),
            image_release.LEGACY_TOP_LEVEL_KEYS | image_release.TOP_LEVEL_KEYS,
        )
        self.assertFalse(self.schema["additionalProperties"])
        self.assertEqual(self.schema["title"], "Deckarium x86-64 4 KiB image release manifest")

    def test_nested_keys_are_the_verifiers(self) -> None:
        properties = self.schema["properties"]
        expected = {
            "kernel": image_release.KERNEL_KEYS,
            "image": image_release.IMAGE_KEYS,
            "installer": image_release.INSTALLER_KEYS,
            "outer": image_release.OUTER_KEYS,
        }
        for name, keys in expected.items():
            with self.subTest(section=name):
                self.assertEqual(set(properties[name]["required"]), keys)
                self.assertEqual(set(properties[name]["properties"]), keys)
        producer = properties["producer"]
        self.assertEqual(set(producer["required"]), image_release.PRODUCER_KEYS)
        self.assertEqual(set(producer["properties"]), image_release.PRODUCER_KEYS)
        self.assertEqual(
            set(properties["image"]["properties"]["compression"]["required"]),
            image_release.COMPRESSION_KEYS,
        )
        self.assertEqual(
            set(properties["inventory"]["items"]["required"]), image_release.INVENTORY_KEYS
        )

    def test_the_source_and_builder_keys_are_the_verifiers_for_each_schema(self) -> None:
        for version in image_release.SUPPORTED_SCHEMAS:
            with self.subTest(schema=version):
                source = self.property_of(version, "source")
                keys = image_release.source_keys(version)
                self.assertEqual(set(source["required"]), keys)
                self.assertEqual(set(source["properties"]), keys)
                self.assertFalse(source["additionalProperties"])
                graphics = self.resolve(source["properties"]["guest_graphics"])
                self.assertEqual(set(graphics["required"]), image_release.GRAPHICS_KEYS)
                self.assertEqual(set(graphics["properties"]), image_release.GRAPHICS_KEYS)
                builder = self.property_of(version, "producer", "builder")
                keys = image_release.builder_keys(version)
                self.assertEqual(set(builder["required"]), keys)
                self.assertEqual(set(builder["properties"]), keys)
                self.assertFalse(builder["additionalProperties"])
        self.assertEqual(
            image_release.source_keys(6), {"arch_snapshot", "lock_sha256", "guest_graphics"}
        )
        self.assertEqual(
            image_release.builder_keys(6), {"os", "architecture", "mkfs_erofs", "pacman"}
        )
        self.assertEqual(image_release.source_keys(5), image_release.LEGACY_SOURCE_KEYS)
        self.assertEqual(image_release.builder_keys(5), image_release.LEGACY_BUILDER_KEYS)

    def test_the_family_and_directory_are_the_verifiers_for_each_schema(self) -> None:
        for version in image_release.SUPPORTED_SCHEMAS:
            with self.subTest(schema=version):
                family = "arch" if version == 6 else "debian13"
                self.assertEqual(
                    self.property_of(version, "product_family")["const"],
                    image_release.product_family(version),
                )
                self.assertEqual(
                    image_release.product_family(version), f"deckarium-{family}-x86_64-4k"
                )
                pattern = self.property_of(version, "directory_name")["pattern"]
                self.assertTrue(pattern.startswith("^" + image_release.directory_prefix(version)))
                self.assertEqual(
                    image_release.directory_prefix(version), f"deckarium-{family}-x86_64-4k-"
                )
                for release_id in ("20261201-x1", "a", "x.y_z-0"):
                    name = image_release.directory_prefix(version) + release_id
                    self.assertRegex(name, pattern)
                    other = image_release.directory_prefix(6 if version != 6 else 5) + release_id
                    self.assertNotRegex(other, pattern)
        self.assertEqual(image_release.PRODUCT_FAMILY, image_release.product_family(6))
        self.assertEqual(image_release.DIRECTORY_PREFIX, image_release.directory_prefix(6))
        self.assertEqual(image_release.LEGACY_PRODUCT_FAMILY, image_release.product_family(5))
        self.assertEqual(image_release.LEGACY_DIRECTORY_PREFIX, image_release.directory_prefix(3))

    def test_the_pending_list_is_the_verifiers_for_each_schema(self) -> None:
        definitions = self.schema["$defs"]
        arch = self.property_of(6, "pending_licences")
        self.assertNotIn("maxItems", arch)
        self.assertTrue(arch["uniqueItems"])
        item = self.resolve(arch["items"])
        self.assertEqual(item["pattern"], "^" + image_release.PACKAGE_NAME_RE.pattern + "$")
        self.assertEqual(definitions["packageName"], item)
        for name in ("bash", "lib32-zlib", "gtk3", "g++-fixture", "@scope_x", "_x", "a.b-c+d"):
            self.assertRegex(name, item["pattern"])
            self.assertEqual(image_release.pending_licences([name]), [name])
        for name in ("", "Bash", "-x", ".x", "a b", "a/b", "../x", "ünï"):
            self.assertNotRegex(name, item["pattern"])
            with failure(self, "invalid pending_licences"):
                image_release.pending_licences([name])
        # A trailing newline is no part of a name; a schema pattern's `$` already says so.
        with failure(self, "invalid pending_licences"):
            image_release.pending_licences(["x\n"])
        installer = self.property_of(4, "pending_licences")
        self.assertEqual(installer["maxItems"], 1)
        self.assertEqual(installer["items"], {"const": image_release.licences.INSTALLER_ROW})
        self.assertEqual(self.property_of(5, "pending_licences")["maxItems"], 0)
        self.assertEqual(self.schema["properties"]["pending_licences"]["type"], "array")

    def test_the_snapshot_is_the_verifiers(self) -> None:
        source = self.property_of(6, "source")
        pattern = self.resolve(source["properties"]["arch_snapshot"])["pattern"]
        self.assertEqual(pattern, "^[0-9]{4}/[0-9]{2}/[0-9]{2}$")
        digits = image_release.ARCH_SNAPSHOT_RE.pattern.replace("(", "").replace(")", "")
        self.assertEqual(pattern, f"^{digits}$")
        for day in ("2026/12/15", "2000/01/01"):
            self.assertRegex(day, pattern)
            image_release.require_arch_snapshot(day)
        # The pattern is the shape; the verifier also wants a real date.
        for day in ("2026/02/30", "2026/13/01", "2026/00/10"):
            self.assertRegex(day, pattern)
            with failure(self, "snapshot date"):
                image_release.require_arch_snapshot(day)
        for day in ("yesterday", "20261215", "2026-12-15", "2026/1/5", "2026/12/15/"):
            self.assertNotRegex(day, pattern)
            with failure(self, "snapshot date"):
                image_release.require_arch_snapshot(day)
        legacy = self.property_of(5, "source")["properties"]["debian_snapshot"]
        self.assertEqual(self.resolve(legacy)["pattern"], "^[0-9]{8}T[0-9]{6}Z$")

    def test_the_variants_and_constants_are_the_verifiers(self) -> None:
        compression = self.schema["properties"]["image"]["properties"]["compression"]["properties"]
        self.assertEqual(set(compression["variant"]["enum"]), set(image_release.VARIANTS))
        self.assertEqual(
            self.schema["properties"]["schema_version"]["enum"],
            list(image_release.SUPPORTED_SCHEMAS),
        )
        self.assertEqual(image_release.SCHEMA_VERSION, max(image_release.SUPPORTED_SCHEMAS))
        self.assertEqual(image_release.SUPPORTED_SCHEMAS, (3, 4, 5, 6))
        self.assertEqual(
            self.schema["properties"]["producer"]["properties"]["entry_point"]["const"],
            f"{image_release.PRODUCER}/build.sh",
        )


class ReleaseCase(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = fx.Fixture(self.root)
        self.repo = self.fixture.repo

    def manifest_of(self, release: Path) -> dict:
        return json.loads((release / "release-manifest.json").read_text())

    def rewrite(self, release: Path, change) -> None:
        manifest = self.manifest_of(release)
        change(manifest)
        (release / "release-manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n"
        )

    def rebind(self, release: Path) -> None:
        """Make the manifest's sizes and digests describe the files as they now are."""

        def update(manifest: dict) -> None:
            for entry in manifest["inventory"]:
                path = release / entry["path"]
                entry.update(size=path.stat().st_size, sha256=image_release.sha256_file(path))
            manifest["image"]["system"].update(
                size=(release / "guest/system.erofs").stat().st_size,
                sha256=image_release.sha256_file(release / "guest/system.erofs"),
            )

        self.rewrite(release, update)

    def carried(self, release: Path, name: str = "carried") -> Path:
        """The files an application carries, copied from the release."""
        staged = self.root / name
        for relative in image_release.STAGED_FILES:
            (staged / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(release / relative, staged / relative)
        return staged


class LegacyAudit(ReleaseCase):
    """A release whose image carried the boot screen's program keeps its audit receipt valid."""

    LEGACY = "kernarium-screen"

    def receipt(self, **components: dict) -> dict:
        receipt = json.loads(self.fixture.audit_receipt(b"image", b"binaries"))
        receipt["direct_licences"].update(components)
        return receipt

    def test_a_current_receipt_has_no_row_for_the_program_and_still_parses(self) -> None:
        receipt = self.receipt()
        self.assertNotIn(self.LEGACY, receipt["direct_licences"])
        self.assertIs(image_release.parse_audit(receipt), receipt)

    def test_an_earlier_receipt_with_its_row_still_parses(self) -> None:
        row = dict(next(iter(self.receipt()["direct_licences"].values())))
        receipt = self.receipt(**{self.LEGACY: row})
        self.assertIs(image_release.parse_audit(receipt), receipt)

    def test_a_row_for_anything_else_does_not(self) -> None:
        row = dict(next(iter(self.receipt()["direct_licences"].values())))
        with failure(self, "audit direct licences"):
            image_release.parse_audit(self.receipt(**{"kernarium-invented": row}))

    def test_a_missing_current_row_does_not_parse_either(self) -> None:
        receipt = self.receipt()
        receipt["direct_licences"].pop("kernarium-gamepad")
        with failure(self, "audit direct licences"):
            image_release.parse_audit(receipt)

    def test_a_malformed_legacy_row_does_not_parse(self) -> None:
        with failure(self, f"audit licence for {self.LEGACY}"):
            image_release.parse_audit(self.receipt(**{self.LEGACY: {"version": "-"}}))

    def test_the_acknowledgements_want_the_row_only_where_the_inventory_has_it(self) -> None:
        acknowledgements = fx.load_tool(
            "legacy_acknowledgements", "deckarium_acknowledgements.py", ROOT / "scripts"
        )
        self.addCleanup(sys.modules.pop, "legacy_acknowledgements", None)
        manifest = {
            "schema_version": image_release.SCHEMA_VERSION,
            "source": {"guest_graphics": {"mesa_release": "26.0"}},
        }
        current = acknowledgements.image_component_versions(manifest, {}, True)
        earlier = acknowledgements.image_component_versions(
            manifest, {}, True, frozenset({self.LEGACY})
        )
        self.assertNotIn(self.LEGACY, current)
        self.assertEqual(earlier.keys() - current.keys(), {self.LEGACY})
        self.assertEqual(acknowledgements.LEGACY_IMAGE_PROGRAMS, (self.LEGACY,))
        self.assertNotIn(self.LEGACY, acknowledgements.IMAGE_PROGRAMS)
        listed = [["uml-va-v4l2", "-"], [self.LEGACY, "-"], ["unrelated", "-"]]
        self.assertEqual(acknowledgements.legacy_programs(listed), frozenset({self.LEGACY}))
        self.assertEqual(acknowledgements.legacy_programs(listed[:1] + listed[2:]), frozenset())


class Acknowledgements(ReleaseCase):
    """Deckarium's acknowledgements read the accepted image's inventory, of either family."""

    def setUp(self) -> None:
        super().setUp()
        self.tool = fx.load_tool(
            "arch_acknowledgements", "deckarium_acknowledgements.py", ROOT / "scripts"
        )
        self.addCleanup(sys.modules.pop, "arch_acknowledgements", None)

    def titles(self, inventory) -> list[str]:
        return [text.get("title", text["text"][:20]) for text in inventory.project["texts"]]

    def test_an_arch_release_reads_as_notices_without_a_problem(self) -> None:
        release = self.fixture.publish()
        inventory = self.tool.read_inventory(ROOT, image_release.load_manifest(release), release)
        self.assertEqual((inventory.problems, inventory.producer_pending), ([], []))
        self.assertIn("bash 5.2 (x86_64) · MIT", self.titles(inventory))
        self.assertTrue(self.titles(inventory)[0].startswith("Steam is downloaded"))

    def test_a_schema_5_release_still_reads(self) -> None:
        release, _ = self.fixture.debian_release(self.fixture.publish())
        manifest = image_release.load_manifest(release)
        self.assertEqual(manifest["schema_version"], image_release.NO_INSTALLER_SCHEMA)
        inventory = self.tool.read_inventory(ROOT, manifest, release)
        self.assertEqual((inventory.problems, inventory.producer_pending), ([], []))
        self.assertTrue(self.titles(inventory)[0].startswith("Steam is downloaded"))
        self.assertNotIn(
            self.tool.INSTALLER_ROW, self.tool.image_component_versions(manifest, {}, True)
        )

    def test_only_a_release_before_schema_5_has_the_installer_component(self) -> None:
        manifest = {
            "installer": {"manifest_version": "1"},
            "source": {"guest_graphics": {"mesa_release": "26.0"}},
        }
        for schema, wanted in ((3, True), (4, True), (5, False), (6, False)):
            versions = self.tool.image_component_versions(
                {**manifest, "schema_version": schema}, {}, True
            )
            self.assertEqual(self.tool.INSTALLER_ROW in versions, wanted, schema)

    def test_an_installer_row_is_refused_from_schema_5_on(self) -> None:
        for debian in (False, True):
            with self.subTest(debian=debian):
                self.setUp()
                release = self.fixture.publish()
                if debian:
                    release, _ = self.fixture.debian_release(release)
                path = release / "inventory/licences.tsv"
                row = next(
                    line for line in path.read_text().splitlines() if line.startswith("bash\t")
                )
                path.write_text(
                    path.read_text() + row.replace("bash", self.tool.INSTALLER_ROW, 1) + "\n"
                )
                self.rebind(release)
                with self.assertRaisesRegex(
                    self.tool.ack.Problem, "carries an installer licence row"
                ):
                    self.tool.read_inventory(ROOT, image_release.load_manifest(release), release)

    def test_a_release_that_lists_pending_licences_reads_with_them_pending(self) -> None:
        self.fixture.candidate = self.fixture.make_candidate(pending=("zlib",))
        release = self.fixture.publish()
        manifest = image_release.load_manifest(release)
        self.assertEqual(manifest["pending_licences"], ["zlib"])
        inventory = self.tool.read_inventory(ROOT, manifest, release)
        self.assertEqual(inventory.problems, [])
        self.assertEqual(
            [line.partition(":")[0] for line in inventory.producer_pending], ["zlib 5.2 (x86_64)"]
        )

    def test_a_pending_list_other_than_the_rows_without_terms_is_refused(self) -> None:
        for pending, listed in ((("zlib",), []), ((), ["bash"])):
            with self.subTest(pending=pending, listed=listed):
                self.fixture.candidate = self.fixture.make_candidate(pending=pending)
                release = self.fixture.publish(release_id=f"listed-{len(listed)}")
                manifest = image_release.load_manifest(release)
                manifest["pending_licences"] = listed
                with self.assertRaisesRegex(self.tool.ack.Problem, "pending licences differ"):
                    self.tool.read_inventory(ROOT, manifest, release)

    def test_a_package_name_may_carry_what_the_repositories_allow(self) -> None:
        for name in (
            "libsigc++-3.0",
            "python_pip",
            "gtk-update-icon-cache",
            "lib32-zlib",
            "7zip",
            "a@b",
        ):
            self.assertEqual(self.tool.package_name(name), name)
        for name in ("", "Upper", "-dash", ".dot", "a b", "a/b"):
            with self.assertRaises(self.tool.ack.Problem, msg=name):
                self.tool.package_name(name)

    def test_an_architecture_may_be_x86_64_or_any(self) -> None:
        header = self.tool.PACKAGE_HEADER + "\n"
        data = (header + "bash\t5.2\tx86_64\nfilesystem\t2026-1\tany\n").encode()
        self.assertEqual(
            self.tool.installed_packages(data, True),
            {("bash", "x86_64"): "5.2", ("filesystem", "any"): "2026-1"},
        )
        for arch in ("X86", "-x", "x 86"):
            with self.assertRaises(self.tool.ack.Problem, msg=arch):
                self.tool.installed_packages((header + f"bash\t5.2\t{arch}\n").encode(), True)

    def test_the_catalogue_names_every_licence_the_producer_may_write(self) -> None:
        names, exceptions = self.tool.licence_names(ROOT, schema4=True)
        licences = image_release.licences
        missing = sorted(n for n in licences.CANONICAL_NAMES if n.lower() not in names)
        self.assertEqual(missing, [])
        for expression in (
            "GPL-3.0-or-later WITH GCC-exception-3.1",
            "BSD-3-Clause WITH PCRE2-exception",
            "GPL-2.0-or-later WITH Linux-syscall-note",
            "MIT AND BSD-3-Clause AND SGI-B-2.0",
        ):
            self.assertTrue(self.tool.named_licence(expression, names, exceptions), expression)
        self.assertFalse(self.tool.named_licence("custom", names, exceptions))
        self.assertFalse(self.tool.named_licence("GPL3", names, exceptions))

    def test_the_producer_takes_the_pairs_and_references_the_catalogue_names_and_no_other(
        self,
    ) -> None:
        # What acceptance takes is what the list of acknowledgements can show: the pairs of an exception, the
        # references and the reviewed-only names are the catalogue's, in both directions.
        names, exceptions = self.tool.licence_names(ROOT, schema4=True)
        licences = image_release.licences
        self.assertEqual({(a.lower(), b.lower()) for a, b in licences.EXCEPTION_PAIRS}, exceptions)
        self.assertEqual(
            {n.lower() for n in licences.LICENCE_REFERENCES},
            {n for n in names if n.startswith("licenseref-")},
        )
        self.assertEqual(
            licences.LICENCE_REFERENCES,
            frozenset(n for n in licences.LICENCE_REFERENCES if n.startswith("LicenseRef-")),
        )
        for name in licences.REVIEWED_ONLY_NAMES:
            self.assertIn(name.lower(), names)
        self.assertLessEqual(licences.DEBIAN_EXCEPTION_PAIRS, licences.EXCEPTION_PAIRS)

    def test_acceptance_reads_an_expression_as_the_acknowledgements_do(self) -> None:
        names, exceptions = self.tool.licence_names(ROOT, schema4=True)
        licences = image_release.licences
        every = sorted(
            licences.CANONICAL_NAMES | licences.REVIEWED_ONLY_NAMES | licences.LICENCE_REFERENCES
        )
        every_exception = sorted(licences.CANONICAL_EXCEPTIONS) + ["Made-Up-exception"]
        checked = 0
        for name in every:
            for exception in (None, *every_exception):
                expression = name if exception is None else f"{name} WITH {exception}"
                producer = licences.canonical_expression(
                    expression,
                    licences.CANONICAL_NAMES | licences.REVIEWED_ONLY_NAMES,
                    references=True,
                )
                reader = self.tool.named_licence(expression, names, exceptions)
                checked += 1
                if reader != (producer == expression):
                    self.fail(f"{expression}: acceptance says {producer!r}, the list says {reader}")
        self.assertGreater(checked, 1000)
        # Each pair of the catalogue is taken, and no licence pairs with the exception of another.
        for name, exception in licences.EXCEPTION_PAIRS:
            self.assertEqual(
                licences.canonical_expression(f"({name} WITH {exception}) AND MIT"),
                f"({name} WITH {exception}) AND MIT",
            )

    def test_the_catalogue_names_every_term_of_a_reviewed_row(self) -> None:
        names, exceptions = self.tool.licence_names(ROOT, schema4=True)
        reviewed = image_release.licences.reviewed_licences()
        self.assertTrue(reviewed)
        for (package, _), terms in sorted(reviewed.items()):
            for term in terms.split("; "):
                with self.subTest(package=package, term=term):
                    self.assertTrue(self.tool.named_licence(term, names, exceptions))
        # An accepted Debian release reads the catalogue without the schema 4 rows.
        legacy, _ = self.tool.licence_names(ROOT)
        for name in ("LicenseRef-tz", "WTFPL", "NCSA", "OFL-1.1-no-RFN"):
            self.assertIn(name.lower(), names)
            self.assertNotIn(name.lower(), legacy)


class Publish(ReleaseCase):
    def test_a_release_is_published_and_verifies(self) -> None:
        release = self.fixture.publish()
        self.assertEqual(release.name, fx.DIRECTORY)
        manifest = image_release.verify_release(release, self.repo)
        self.assertEqual(
            manifest["acceptance"], "candidate", "only the committed descriptor accepts"
        )
        self.assertEqual(manifest["pending_licences"], [])
        self.assertEqual(manifest["product_family"], image_release.PRODUCT_FAMILY)
        self.assertEqual(
            manifest["image"]["compression"],
            {"algorithm": "zstd", "level": 15, "cluster_bytes": 65536, "variant": "zstd15-64k"},
        )
        self.assertEqual(manifest["image"]["data_layout"], fx.DISK_POLICY["data_layout"])
        self.assertNotIn("installer", manifest)
        self.assertEqual(manifest["schema_version"], image_release.ARCH_SCHEMA)
        self.assertEqual(manifest["source"]["arch_snapshot"], fx.ARCH_SNAPSHOT)
        self.assertEqual(manifest["producer"]["builder"]["pacman"], "pacman 7.0.0")
        self.assertEqual(manifest["kernel"]["slice"], "x86_64")
        self.assertEqual(manifest["kernel"]["release_id"], "order3-fix-x1")
        self.assertEqual(manifest["source"]["guest_graphics"]["mesa_release"], "mesa-26.3.1")
        self.assertFalse(manifest["outer"]["dirty"])
        self.assertEqual(manifest["outer"]["revision"], fx.git(self.repo, "rev-parse", "HEAD"))
        self.assertEqual(
            [entry["path"] for entry in manifest["inventory"]], sorted(image_release.PAYLOADS)
        )
        for entry in manifest["inventory"]:
            self.assertEqual(
                entry["sha256"], image_release.sha256_file(release / entry["path"]), entry["path"]
            )
            self.assertEqual(entry["size"], (release / entry["path"]).stat().st_size, entry["path"])
        self.assertEqual(
            manifest["image"]["system"]["sha256"],
            image_release.sha256_file(self.fixture.candidate / "variants/zstd15-64k/system.erofs"),
        )
        self.assertEqual(
            sorted(
                path.relative_to(release).as_posix()
                for path in release.rglob("*")
                if path.is_file()
            ),
            sorted([*image_release.PAYLOADS, "release-manifest.json"]),
        )

    def test_the_variant_selects_its_own_images_and_parameters(self) -> None:
        digests = {}
        for variant, (level, cluster) in image_release.VARIANTS.items():
            release = self.fixture.publish(variant, f"x-{variant}")
            manifest = image_release.verify_release(release, self.repo)
            self.assertEqual(
                (
                    manifest["image"]["compression"]["level"],
                    manifest["image"]["compression"]["cluster_bytes"],
                ),
                (level, cluster),
            )
            digests[variant] = manifest["image"]["system"]["sha256"]
        self.assertEqual(len(set(digests.values())), 3)

    def test_the_input_trees_are_this_commits(self) -> None:
        manifest = image_release.verify_release(self.fixture.publish(), self.repo)
        paths = release_inputs.input_paths(self.repo / image_release.INPUT_LIST)
        self.assertEqual(
            manifest["outer"]["input_trees"], release_inputs.object_ids(self.repo, paths)
        )
        self.assertNotIn(f"{fx.RELATIVE}/README.md", manifest["outer"]["input_trees"])

    def test_an_unknown_variant_and_an_unsafe_release_id_are_refused(self) -> None:
        with failure(self, "unknown compression variant"):
            self.fixture.publish("zstd9")
        with failure(self, "release ID"):
            self.fixture.publish(release_id="Bad ID")

    def test_an_existing_release_is_not_replaced(self) -> None:
        self.fixture.publish()
        with failure(self, "already exists"):
            self.fixture.publish()

    def test_a_failed_publication_leaves_nothing_behind(self) -> None:
        self.fixture.replace_image(b"not an image" * 200)
        with failure(self, "not an EROFS image"):
            self.fixture.publish()
        self.assertEqual(list(self.fixture.release_root.iterdir()), [])

    def test_an_input_with_an_uncommitted_change_is_refused(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/build.sh", "#!/bin/sh\necho changed\n")
        with failure(self, "uncommitted"):
            self.fixture.publish()

    def test_an_image_built_from_another_input_is_refused(self) -> None:
        self.fixture.candidate = self.fixture.make_candidate()
        fx.write(self.repo, f"{fx.RELATIVE}/build.sh", "#!/bin/sh\necho changed\n")
        fx.commit(self.repo, "change an input")
        with failure(
            self, "other inputs than this commit has.*changed since the build: .*build.sh"
        ):
            self.fixture.publish()

    def test_a_change_to_a_file_the_host_never_runs_needs_no_new_build(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/publish-release.py", "# a newer publisher\n")
        fx.commit(self.repo, "change the publisher")
        image_release.verify_release(self.fixture.publish(), self.repo)

    def test_a_change_to_an_excluded_file_needs_no_new_build(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/README.md", "new docs\n")
        fx.commit(self.repo, "document")
        image_release.verify_release(self.fixture.publish(), self.repo)

    def test_an_image_built_from_another_lock_is_refused(self) -> None:
        self.fixture.candidate = self.fixture.make_candidate(arch_snapshot="2020/01/01")
        with failure(self, "another lock: arch_snapshot"):
            self.fixture.publish()

    def test_the_build_must_have_consumed_exactly_the_commits_inputs(self) -> None:
        overlay = f"{fx.RELATIVE}/overlay/etc"
        cases = {
            "a file added after the build": (
                lambda: fx.write(self.repo, f"{overlay}/added", "new\n"),
                "added since the build: .*overlay/etc/added",
            ),
            "a file removed after the build": (
                lambda: (self.repo / f"{overlay}/example").unlink(),
                "removed since the build: .*overlay/etc/example",
            ),
            "a file changed after the build": (
                lambda: fx.write(self.repo, f"{overlay}/example", "changed\n"),
                "changed since the build: .*overlay/etc/example",
            ),
            "an audit script changed after the build": (
                lambda: fx.write(self.repo, f"{fx.RELATIVE}/verify-image.py", "# another audit\n"),
                "changed since the build: .*verify-image.py",
            ),
        }
        for name, (change, message) in cases.items():
            with self.subTest(name):
                self.fixture.candidate = self.fixture.make_candidate()
                change()
                fx.commit(self.repo, name)
                with failure(self, message):
                    self.fixture.publish(release_id=slug(name))
                fx.git(self.repo, "reset", "-q", "--hard", "HEAD~1")

    def test_a_mode_change_is_a_changed_input(self) -> None:
        self.fixture.candidate = self.fixture.make_candidate()
        (self.repo / f"{fx.RELATIVE}/build.sh").chmod(0o755)
        fx.git(self.repo, "add", f"{fx.RELATIVE}/build.sh")
        fx.git(self.repo, "commit", "-q", "-m", "executable")
        with failure(self, "changed since the build: .*build.sh"):
            self.fixture.publish()

    def test_a_provenance_without_the_build_inputs_is_refused(self) -> None:
        for value in (None, {}, []):
            with self.subTest(value=value):
                provenance = self.fixture.provenance()
                provenance.pop("build_inputs")
                self.fixture.candidate = self.fixture.make_candidate(
                    **({"build_inputs": value} if value is not None else {})
                )
                (self.fixture.candidate / "common/provenance.json").write_text(
                    json.dumps({k: v for k, v in provenance.items()})
                )
                self.fixture.sum(self.fixture.candidate)
                with failure(self, "no build inputs"):
                    self.fixture.publish(release_id=f"x-{type(value).__name__.lower()}")

    def test_the_graphics_runtime_must_be_built_from_the_pinned_sources(self) -> None:
        good = self.fixture.provenance()
        cases = {
            "another Mesa tree": lambda p: p["vulkan_runtime"]["mesa"].update(base_tree="0" * 40),
            "a Mesa that is not its series' tree": lambda p: p["vulkan_runtime"]["mesa"].update(
                patched_tree="1" * 40
            ),
            "another protocol": lambda p: p["vulkan_runtime"]["protocol"].update(
                release_object="2" * 40
            ),
            "another loader": lambda p: p["vulkan_runtime"]["vulkan_loader"].update(
                base_commit="3" * 40
            ),
            "other headers in the supplied receipt": lambda p: p["vulkan_runtime"][
                "vulkan_headers"
            ].update(base_commit="8" * 40),
            "a headers tree that is not the pin": lambda p: p["vulkan_runtime"][
                "vulkan_headers"
            ].update(base_tree="9" * 40),
            "no headers in the supplied receipt": lambda p: p["vulkan_runtime"].pop(
                "vulkan_headers"
            ),
            "a section missing": lambda p: p["vulkan_runtime"].pop("protocol"),
            "another headers source": lambda p: p["graphics_sources"][2].update(tree="4" * 40),
            "another headers commit": lambda p: p["graphics_sources"][2].update(commit="6" * 40),
            "another source tag object": lambda p: p["graphics_sources"][0].update(
                release_object="7" * 40
            ),
            "a source missing": lambda p: p["graphics_sources"].pop(),
            "a receipt other than the staged one": lambda p: p["vulkan_runtime"].update(
                source_receipt_sha256="5" * 64
            ),
        }
        for name, change in cases.items():
            with self.subTest(name):
                provenance = json.loads(json.dumps(good))
                change(provenance)
                self.fixture.candidate = self.fixture.make_candidate(**provenance)
                with failure(
                    self, "pinned sources|receipt the build supplied|no guest graphics runtime"
                ):
                    self.fixture.publish(release_id=slug(name))

    def test_a_provenance_without_the_graphics_runtime_is_refused(self) -> None:
        self.fixture.candidate = self.fixture.make_candidate(vulkan_runtime={})
        with failure(self, "no guest graphics runtime"):
            self.fixture.publish()

    def test_publish_refuses_provenance_with_a_bundled_installer(self) -> None:
        self.fixture.candidate = self.fixture.make_candidate(
            steam_installer={"member_sha256": "00" * 32}
        )
        with failure(self, "current provenance records a bundled installer"):
            self.fixture.publish()

    def test_a_candidate_that_differs_from_its_checksums_is_refused(self) -> None:
        (self.fixture.candidate / "common/packages.tsv").write_text("tampered\n")
        with failure(self, "differs from its SHA256SUMS"):
            self.fixture.publish()

    def test_publish_refuses_package_rows_that_disagree_with_the_notice_inventory(self) -> None:
        packages = self.fixture.candidate / "common/packages.tsv"
        packages.write_text(packages.read_text().replace("5.2", "7.0"))
        self.fixture.sum(self.fixture.candidate)
        with failure(self, "licence rows differ from the package inventory"):
            self.fixture.publish()

    def test_publish_refuses_tampered_direct_component_rows(self) -> None:
        fixture = self.fixture
        path = fixture.candidate / "common/licences.tsv"
        original = path.read_text().splitlines()
        rows = {line.split("\t")[0]: line.split("\t") for line in original[1:]}
        for name, column, value in (
            ("kernarium-gamepad", 3, "INVENTED"),
            ("deckarium-image-files", 1, "invented"),
            ("mesa", 1, "unrelated-release"),
            ("vulkan-loader", 4, rows["mesa"][4]),
            ("kernarium-gamepad", 4, rows["deckarium-image-files"][4]),
        ):
            with self.subTest(component=name, field=column):
                fields = rows[name].copy()
                fields[column] = value
                path.write_text(
                    "\n".join(
                        "\t".join(fields) if line == "\t".join(rows[name]) else line
                        for line in original
                    )
                    + "\n"
                )
                fixture.sum(fixture.candidate)
                with failure(self, f"{name}: licence version, identifier or notice differs"):
                    fixture.publish()

    def test_publish_refuses_a_graphics_notice_that_differs_between_provenance_and_audit(
        self,
    ) -> None:
        fixture = self.fixture
        path = fixture.candidate / "common/provenance.json"
        provenance = json.loads(path.read_text())
        provenance["vulkan_runtime"]["mesa"]["licence"] = image_release.licences.notice_record(
            b"Another notice", "MIT"
        )
        path.write_text(json.dumps(provenance))
        fixture.sum(fixture.candidate)
        with failure(self, "mesa: audited licence differs from the producer record"):
            fixture.publish()

    def test_publish_refuses_an_installer_row_even_with_no_pending_flag(self) -> None:
        candidate = self.fixture.candidate
        path = candidate / "common/licences.tsv"
        with path.open("a") as output:
            output.write("steam-client-installer\t1\t-\t\t\n")
        self.fixture.sum(candidate)
        with failure(self, "licence inventory has a bundled installer"):
            self.fixture.publish()

    def test_publish_refuses_a_pending_name_that_no_row_backs(self) -> None:
        candidate = self.fixture.candidate
        path = candidate / image_release.licences.CANDIDATE_MANIFEST
        path.write_text(json.dumps({"pending_licences": ["steam-client-installer"]}))
        self.fixture.sum(candidate)
        with failure(self, "pending_licences differ from the packages"):
            self.fixture.publish()

    def test_a_candidate_with_a_file_its_checksums_omit_is_refused(self) -> None:
        (self.fixture.candidate / "common/extra.txt").write_text("x\n")
        with failure(self, "does not list exactly"):
            self.fixture.publish()

    def test_an_image_with_the_wrong_format_is_refused(self) -> None:
        cases = (
            ("sixteen-k", 14, 1 << 3, "not on 4 KiB blocks"),
            ("raw", 12, 0, "not compressed with zstd"),
        )
        for tag, bits, algorithms, message in cases:
            with self.subTest(message=message):
                self.fixture.replace_image(
                    fx.erofs("uml-steam-x86", tag.encode(), block_bits=bits, algorithms=algorithms)
                )
                with failure(self, message):
                    self.fixture.publish()

    def test_an_image_with_the_wrong_volume_label_is_refused(self) -> None:
        self.fixture.replace_image(fx.erofs("uml-steam-seed", b"system"))
        with failure(self, "volume label"):
            self.fixture.publish()

    def test_a_header_only_image_is_refused_even_with_a_receipt_that_names_it(self) -> None:
        # Codex probe: a labelled superblock and nothing else once published and printed its acceptance.
        header = fx.synthetic_erofs_image(block_bits=12, algorithms=1 << 3)
        for name, data, message in (
            ("the bare header", header, "does not account for the whole file"),
            ("a padded header without inodes", fx.erofs("uml-steam-x86", b"", inodes=2), "inodes"),
            (
                "a superblock that counts fewer blocks",
                fx.erofs("uml-steam-x86", b"tag", blocks=1),
                "whole file",
            ),
            # Codex probe: 8 KiB claiming 5,000 inodes, which cannot hold 5,000 x 32 bytes.
            (
                "8 KiB claiming 5,000 inodes",
                fx.erofs("uml-steam-x86", b"tag", inodes=5000, table=False),
                "cannot hold",
            ),
            (
                "an inode table that starts beyond the file",
                fx.erofs(
                    "uml-steam-x86", bytes(32768 - 4096), inodes=1024, table=False, first_block=8
                ),
                "cannot hold",
            ),
            (
                "one inode more than the file can hold",
                fx.erofs("uml-steam-x86", bytes(32768 - 4096), inodes=1025, table=False),
                "cannot hold",
            ),
        ):
            with self.subTest(name):
                self.fixture.replace_image(data)
                with failure(self, message):
                    self.fixture.publish(release_id=slug(name))
        self.assertEqual(list(self.fixture.release_root.iterdir()), [])

    def test_the_positive_fixture_has_a_root_directory_and_the_zstd_configuration_it_announces(
        self,
    ) -> None:
        image = fx.erofs("uml-steam-x86", b"tag")
        block = int.from_bytes(image[1024 + 36 : 1024 + 40], "little")
        self.assertEqual(block << 12, len(image))
        root = int.from_bytes(image[1024 + 14 : 1024 + 16], "little")
        offset = int.from_bytes(image[1024 + 40 : 1024 + 44], "little") * 4096 + root * 32
        self.assertGreaterEqual(
            offset, 1024 + 128 + 6, "the root inode is behind the superblock and its configuration"
        )
        self.assertEqual(
            int.from_bytes(image[1024 + 128 : 1024 + 130], "little"),
            4,
            "the zstd configuration is four bytes",
        )
        fmt, mode, links, size = (
            int.from_bytes(image[offset : offset + 2], "little"),
            int.from_bytes(image[offset + 4 : offset + 6], "little"),
            int.from_bytes(image[offset + 6 : offset + 8], "little"),
            int.from_bytes(image[offset + 8 : offset + 12], "little"),
        )
        self.assertEqual(
            (fmt >> 1, mode >> 12, links), (2, 0o04, 2), "a directory with its tail inline"
        )
        entries = image[offset + 32 : offset + 32 + size]
        self.assertEqual(
            [(int.from_bytes(entries[at : at + 8], "little"), entries[at + 10]) for at in (0, 12)],
            [(root, 2), (root, 2)],
            "'.' and '..' of the root, both directories",
        )
        self.assertEqual(entries[24:], b"...", "their names, behind the entries")

    def test_the_positive_fixture_is_extracted_by_a_fsck_that_reads_zstd(self) -> None:
        # The tool is tried, not judged by its version text: an older one that lists no zstd still extracts a
        # fixture with no compressed data. Only its own refusal of the compression skips.
        tool = shutil.which("fsck.erofs")
        if tool is None:
            self.skipTest("no fsck.erofs on this host")
        with tempfile.TemporaryDirectory() as work:
            image = Path(work) / "system.erofs"
            image.write_bytes(fx.erofs("uml-steam-x86", b"tag"))
            result = subprocess.run(
                [tool, f"--extract={Path(work) / 'tree'}", str(image)],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if result.returncode != 0 and re.search(
                r"unsupported|not supported|unknown compress|zstd",
                result.stdout + result.stderr,
                re.IGNORECASE,
            ):
                self.skipTest("this fsck.erofs cannot read the fixture's compression")
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(list((Path(work) / "tree").iterdir()), [])

    def test_an_image_whose_inode_table_exactly_fits_is_accepted(self) -> None:
        # 32,768 bytes hold 1,024 inodes of 32 bytes: the boundary of the geometry rule.
        self.fixture.replace_image(
            fx.erofs("uml-steam-x86", bytes(32768 - 4096), inodes=1024, table=False)
        )
        self.fixture.publish(release_id="fits")

    # ---- the image published is the image audited

    def test_a_candidate_without_an_audit_receipt_is_refused(self) -> None:
        (self.fixture.candidate / "variants/zstd15-64k/audit.json").unlink()
        self.fixture.sum(self.fixture.candidate)
        with failure(self, "audit receipt is missing or unsafe"):
            self.fixture.publish()

    def test_an_image_other_than_the_audited_one_is_refused(self) -> None:
        # The image was replaced after the audit; its sums were refreshed, the receipt was not.
        self.fixture.replace_image(fx.erofs("uml-steam-x86", b"swapped"), receipt=False)
        with failure(self, "another image than the one being published"):
            self.fixture.publish()

    def test_an_image_that_differs_from_the_candidates_sums_is_refused(self) -> None:
        stale = (self.fixture.candidate / "SHA256SUMS").read_text()
        (self.fixture.candidate / "variants/zstd15-64k/system.erofs").write_bytes(
            fx.erofs("uml-steam-x86", b"swapped")
        )
        (self.fixture.candidate / "SHA256SUMS").write_text(stale)
        with failure(self, "system image differs from its SHA256SUMS"):
            self.fixture.publish()

    def test_an_image_replaced_while_it_is_being_published_is_refused(self) -> None:
        # Between the checks and the copy: the digest that counts is the one of the bytes copied.
        image = self.fixture.candidate / "variants/zstd15-64k/system.erofs"
        real = self.fixture.publisher.copy_hashing

        def swapping(source, destination):
            if source == image:
                image.write_bytes(fx.erofs("uml-steam-x86", b"swapped during"))
            return real(source, destination)

        with (
            mock.patch.object(self.fixture.publisher, "copy_hashing", swapping),
            failure(self, "system image differs from its SHA256SUMS"),
        ):
            self.fixture.publish()
        self.assertEqual(list(self.fixture.release_root.iterdir()), [])

    def test_the_audit_receipt_must_name_this_commits_audit_and_lock_and_the_candidates_inventory(
        self,
    ) -> None:
        image = (self.fixture.candidate / "variants/zstd15-64k/system.erofs").read_bytes()
        binaries = (self.fixture.candidate / "common/binaries.tsv").read_bytes()
        cases = {
            "another audit script": (
                {
                    "audit": {
                        "script_sha256": "6" * 64,
                        "lock_sha256": hashlib.sha256(
                            (self.repo / image_release.LOCK).read_bytes()
                        ).hexdigest(),
                    }
                },
                "another audit script than this commit's: build it again",
            ),
            "another lock": (
                {
                    "audit": {
                        "script_sha256": hashlib.sha256(
                            (self.repo / fx.RELATIVE / "verify-image.py").read_bytes()
                        ).hexdigest(),
                        "lock_sha256": "7" * 64,
                    }
                },
                "another lock than this commit's: build it again",
            ),
            "another inventory": (
                {"inventory": {"sha256": "8" * 64, "binaries": 1}},
                "another binary inventory than the candidate's",
            ),
        }
        for name, (change, message) in cases.items():
            with self.subTest(name):
                (self.fixture.candidate / "variants/zstd15-64k/audit.json").write_text(
                    self.fixture.audit_receipt(image, binaries, **change)
                )
                self.fixture.sum(self.fixture.candidate)
                with failure(self, message):
                    self.fixture.publish(release_id=slug(name))

    def test_a_malformed_audit_receipt_is_refused(self) -> None:
        path = self.fixture.candidate / "variants/zstd15-64k/audit.json"
        good = json.loads(path.read_text())
        for name, change in (
            ("an extra key", lambda r: r.update(extra=1)),
            ("a missing key", lambda r: r.pop("extractor")),
            ("another schema", lambda r: r.update(schema=99)),
            ("a short digest", lambda r: r["image"].update(sha256="ab")),
            ("no binaries", lambda r: r["inventory"].update(binaries=0)),
        ):
            with self.subTest(name):
                receipt = json.loads(json.dumps(good))
                change(receipt)
                path.write_text(json.dumps(receipt))
                self.fixture.sum(self.fixture.candidate)
                with failure(self, "keys differ|unsupported schema|64 lowercase|at least 1"):
                    self.fixture.publish(release_id=slug(name))

    def test_the_command_line_publishes_and_verifies(self) -> None:
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(PRODUCER / "publish-release.py"),
                "--candidate",
                str(self.fixture.candidate),
                "--variant",
                "zstd3-1m",
                "--release-id",
                "cli-1",
                "--release-root",
                str(self.fixture.release_root),
                "--repository",
                str(self.repo),
            ],
            check=False,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        release = self.fixture.release_root / f"{image_release.DIRECTORY_PREFIX}cli-1"
        verified = subprocess.run(
            [
                sys.executable,
                "-B",
                str(PRODUCER / "verify-release.py"),
                "--release",
                str(release),
                "--repository",
                str(self.repo),
            ],
            check=False,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
        )
        self.assertEqual(verified.returncode, 0, verified.stderr)
        self.assertIn("zstd3-1m", verified.stdout)

    def test_the_command_line_qualifies_an_image_with_a_kernel_candidate(self) -> None:
        kernel = self.root / "proposed-kernel.env"
        kernel_text = (
            fx.KERNEL_DESCRIPTOR.replace("order3-fix-x1", "kernel-candidate")
            + "UML_KERNEL_ARTIFACT_FAMILY='mainline-6.18'\n"
            "UML_KERNEL_ARTIFACT_SLICE='x86_64'\n"
            "UML_KERNEL_ARTIFACT_PAGE_SIZE=4096\n"
        )
        kernel.write_text(kernel_text)

        def run(tool: str, *arguments: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(PRODUCER / tool),
                    "--repository",
                    str(self.repo),
                    *arguments,
                ],
                check=False,
                capture_output=True,
                text=True,
                stdin=subprocess.DEVNULL,
                timeout=30,
            )

        proposal = ("--kernel-descriptor", str(kernel))
        published = run(
            "publish-release.py",
            "--candidate",
            str(self.fixture.candidate),
            "--variant",
            "zstd15-64k",
            "--release-id",
            "cli-candidate",
            "--release-root",
            str(self.fixture.release_root),
            *proposal,
        )
        self.assertEqual(published.returncode, 0, published.stderr)
        release = self.fixture.release_root / f"{image_release.DIRECTORY_PREFIX}cli-candidate"
        self.assertEqual(self.manifest_of(release)["kernel"]["release_id"], "kernel-candidate")

        rejected = run("verify-release.py", "--release", str(release))
        self.assertNotEqual(rejected.returncode, 0)
        self.assertIn("kernel identity differs", rejected.stderr)
        verified = run("verify-release.py", "--release", str(release), *proposal)
        self.assertEqual(verified.returncode, 0, verified.stderr)
        printed = run(
            "accept-release.py", "--source", str(release), "--print-acceptance", *proposal
        )
        self.assertEqual(printed.returncode, 0, printed.stderr)
        acceptance = self.root / "proposed-release.env"
        acceptance.write_text(printed.stdout)
        verified = run(
            "verify-release.py", "--release", str(release), "--acceptance", str(acceptance)
        )
        self.assertEqual(verified.returncode, 0, verified.stderr)

        destination = self.root / "installed"
        rejected = run(
            "accept-release.py",
            "--source",
            str(release),
            "--install",
            *proposal,
            "--acceptance",
            str(acceptance),
            "--destination-root",
            str(destination),
        )
        self.assertEqual(rejected.returncode, 2, rejected.stderr)
        self.assertIn("--kernel-descriptor requires --print-acceptance", rejected.stderr)
        self.assertFalse(destination.exists())

        rejected = run(
            "verify-release.py",
            "--release",
            str(release),
            "--acceptance",
            str(acceptance),
            *proposal,
        )
        self.assertEqual(rejected.returncode, 2, rejected.stderr)
        self.assertIn("not allowed with argument --acceptance", rejected.stderr)
        with failure(self, "a release acceptance already records the kernel identity"):
            image_release.verify_release(
                release, self.repo, descriptor=acceptance, kernel_descriptor=kernel
            )

        for current, wrong in (
            ("SLICE='x86_64'", "SLICE='arm64'"),
            ("FAMILY='mainline-6.18'", "FAMILY='android-6.18'"),
            ("PAGE_SIZE=4096", "PAGE_SIZE=16384"),
        ):
            with self.subTest(field=current.partition("=")[0]):
                kernel.write_text(kernel_text.replace(current, wrong))
                rejected = run("verify-release.py", "--release", str(release), *proposal)
                self.assertNotEqual(rejected.returncode, 0)
                self.assertIn("mainline x86_64 4 KiB slice", rejected.stderr)

        missing_field = "UML_KERNEL_ARTIFACT_RELEASE_ID"
        kernel.write_text(kernel_text.replace(f"{missing_field}='kernel-candidate'\n", ""))
        rejected = run("verify-release.py", "--release", str(release), *proposal)
        self.assertEqual(rejected.returncode, 1, rejected.stderr)
        expected = f"Deckarium image release: the kernel descriptor is missing {missing_field}"
        self.assertEqual(rejected.stderr.strip(), expected)
        self.assertEqual(
            (self.repo / image_release.KERNEL_DESCRIPTOR).read_text(), fx.KERNEL_DESCRIPTOR
        )


def swapped_record(provenance: dict) -> None:
    """The x86-64 runtime's record and receipt in the i386 fields: every value in it is true of itself."""
    provenance["vulkan_runtime_i386"] = json.loads(json.dumps(provenance["vulkan_runtime"]))
    provenance["vulkan_runtime_i386_receipt_sha256"] = provenance["vulkan_runtime_receipt_sha256"]


# Each way a provenance can give a runtime that is not the one its field names, and what says so.
WRONG_GRAPHICS_RECORDS = {
    "the x86-64 record in the i386 fields": (
        swapped_record,
        "vulkan_runtime_i386 is not the i386 runtime",
    ),
    "the i386 record in the x86-64 field": (
        lambda p: p.update(vulkan_runtime=json.loads(json.dumps(p["vulkan_runtime_i386"]))),
        "vulkan_runtime is not the amd64 runtime",
    ),
    "a record of no architecture": (
        lambda p: p["vulkan_runtime_i386"].pop("architecture"),
        "vulkan_runtime_i386 is not the i386 runtime",
    ),
    "another i386 receipt": (
        lambda p: p.update(vulkan_runtime_i386_receipt_sha256="9" * 64),
        "installed i386 graphics runtime was not staged from the receipt",
    ),
    "another x86-64 receipt": (
        lambda p: p.update(vulkan_runtime_receipt_sha256="9" * 64),
        "installed graphics runtime was not staged from the receipt",
    ),
    "no i386 receipt digest": (
        lambda p: p.update(vulkan_runtime_i386_receipt_sha256=None),
        "no i386 guest graphics receipt",
    ),
    "another cross file": (
        lambda p: p["vulkan_runtime_i386"]["mesa"].update(cross_file="[binaries]\n"),
        "i386 graphics runtime was not built with the tree's cross file",
    ),
    "no cross file": (
        lambda p: p["vulkan_runtime_i386"]["mesa"].pop("cross_file"),
        "i386 graphics runtime was not built with the tree's cross file",
    ),
    "a cross file for the x86-64 runtime": (
        lambda p: p["vulkan_runtime"]["mesa"].update(
            cross_file=p["vulkan_runtime_i386"]["mesa"]["cross_file"]
        ),
        "amd64 graphics runtime was not built with the tree's cross file",
    ),
}
WRONG_I386_INVENTORIES = {
    "no i386 row": "usr/bin/bash\tELF\tAMD64\n",
    "the i386 library as x86-64": f"usr/bin/bash\tELF\tAMD64\n{fx.I386_LIBRARY}\tELF\tAMD64\n",
    "other i386 rows alone": "usr/bin/bash\tELF\tAMD64\nusr/lib32/libc.so.6\tELF\tI386\n",
}


class GraphicsRecords(ReleaseCase):
    """Both runtimes of a current candidate, at the publisher and at the verification of a release."""

    def test_the_sealer_is_where_the_cross_file_is_read_from(self) -> None:
        sealer = fx.load_tool("deckarium_sealer", "seal-in-vm.py", ROOT / "tools/rootfs/vulkan")
        self.assertEqual(
            image_release.i386_cross_file(ROOT),
            sealer.architecture_profile("i386", "arch")["cross_file"],
        )
        self.assertIsNone(sealer.architecture_profile("amd64", "arch")["cross_file"])
        fx.write(self.repo, image_release.SEALER, "I386_CROSS_FILE = 1 + 1\n")
        with failure(self, "cannot read the i386 cross file"):
            image_release.i386_cross_file(self.repo)
        fx.write(self.repo, image_release.SEALER, "OTHER = 1\n")
        with failure(self, "writes no i386 cross file"):
            image_release.i386_cross_file(self.repo)

    def test_the_publisher_holds_each_record_to_its_field(self) -> None:
        good = self.fixture.provenance()
        for name, (change, message) in WRONG_GRAPHICS_RECORDS.items():
            with self.subTest(name):
                provenance = json.loads(json.dumps(good))
                change(provenance)
                self.fixture.candidate = self.fixture.make_candidate(**provenance)
                with failure(self, message):
                    self.fixture.publish(release_id=slug(name))

    def test_the_verification_of_a_release_holds_each_record_to_its_field(self) -> None:
        release = self.fixture.publish()
        path = release / "inventory/provenance.json"
        good = path.read_text()
        for name, (change, message) in WRONG_GRAPHICS_RECORDS.items():
            with self.subTest(name):
                provenance = json.loads(good)
                change(provenance)
                path.write_text(json.dumps(provenance))
                self.rebind(release)
                with failure(self, message):
                    image_release.verify_release(release, self.repo)
        path.write_text(good)
        self.rebind(release)
        image_release.verify_release(release, self.repo)

    def test_a_candidate_lists_its_i386_libraries_as_i386(self) -> None:
        release = self.fixture.publish()
        for name, rows in WRONG_I386_INVENTORIES.items():
            with self.subTest(name, gate="publisher"):
                self.fixture.candidate = self.fixture.make_candidate(binaries=rows)
                with failure(self, "does not list the i386 runtime's libraries as i386"):
                    self.fixture.publish(release_id=slug(name))
            with self.subTest(name, gate="release"):
                binaries = ("path\tformat\tarchitecture\n" + rows).encode()
                (release / "inventory/binaries.tsv").write_bytes(binaries)
                (release / "inventory/image-audit.json").write_text(
                    self.fixture.audit_receipt(
                        (release / "guest/system.erofs").read_bytes(), binaries
                    )
                )
                self.rebind(release)
                with failure(self, "does not list the i386 runtime's libraries as i386"):
                    image_release.verify_release(release, self.repo)

    def test_an_accepted_release_without_the_32_bit_half_still_verifies(self) -> None:
        release = self.fixture.publish()
        path = release / "inventory/provenance.json"
        provenance = json.loads(path.read_text())
        for key in ("vulkan_runtime_i386", "vulkan_runtime_i386_receipt_sha256"):
            del provenance[key]
        path.write_text(json.dumps(provenance))
        binaries = b"path\tformat\tarchitecture\nusr/bin/bash\tELF\tAMD64\n"
        (release / "inventory/binaries.tsv").write_bytes(binaries)
        (release / "inventory/image-audit.json").write_text(
            self.fixture.audit_receipt((release / "guest/system.erofs").read_bytes(), binaries)
        )
        self.rebind(release)
        with failure(self, "no i386 guest graphics runtime"):
            image_release.verify_release(release, self.repo)
        descriptor = self.root / "accepted.env"
        descriptor.write_text(
            self.fixture.descriptor_text(
                self.manifest_of(release),
                image_release.sha256_file(release / image_release.MANIFEST),
            )
        )
        image_release.verify_release(release, self.repo, descriptor=descriptor)


class Verify(ReleaseCase):
    def setUp(self) -> None:
        super().setUp()
        self.release = self.fixture.publish()

    def test_a_release_for_another_tree_fails_after_an_input_changes(self) -> None:
        fx.write(self.repo, f"{fx.RELATIVE}/overlay/etc/example", "two\n")
        fx.commit(self.repo, "change the overlay")
        with failure(self, "input trees|identity differs"):
            image_release.verify_release(self.release, self.repo)

    def test_a_release_for_another_lock_fails(self) -> None:
        lock = self.repo / image_release.LOCK
        lock.write_text(lock.read_text().replace(fx.ARCH_SNAPSHOT, "2026/12/16"))
        fx.commit(self.repo, "change the lock")
        with failure(self, "identity differs from tracked"):
            image_release.verify_release(self.release, self.repo)

    def test_a_release_for_another_kernel_fails(self) -> None:
        fx.write(
            self.repo, image_release.KERNEL_DESCRIPTOR, fx.KERNEL_DESCRIPTOR.replace("29", "30")
        )
        fx.commit(self.repo, "another kernel")
        with failure(self, "kernel identity differs"):
            image_release.verify_release(self.release, self.repo)

    def test_a_release_for_another_data_layout_fails(self) -> None:
        fx.write(
            self.repo,
            f"{fx.RELATIVE}/metadata/disk-policy.json",
            json.dumps({**fx.DISK_POLICY, "data_layout": fx.DISK_POLICY["data_layout"] + 1}) + "\n",
        )
        fx.commit(self.repo, "another data layout")
        with failure(self, "image identity differs"):
            image_release.verify_release(self.release, self.repo)

    def test_the_directory_must_carry_the_manifests_name(self) -> None:
        moved = self.release.with_name(f"{image_release.DIRECTORY_PREFIX}other")
        self.release.rename(moved)
        with failure(self, "basename differs"):
            image_release.verify_release(moved, self.repo)

    def test_an_extra_or_missing_file_fails(self) -> None:
        (self.release / "guest/extra").write_text("x")
        with failure(self, "file set differs"):
            image_release.verify_release(self.release, self.repo)
        (self.release / "guest/extra").unlink()
        (self.release / "inventory/packages.tsv").unlink()
        with failure(self, "file set differs"):
            image_release.verify_release(self.release, self.repo)

    def test_a_symlinked_payload_fails(self) -> None:
        target = self.release / "inventory/packages.tsv"
        data = target.read_bytes()
        target.unlink()
        (self.root / "elsewhere").write_bytes(data)
        target.symlink_to(self.root / "elsewhere")
        with failure(self, "unsafe release payload"):
            image_release.verify_release(self.release, self.repo)

    def test_an_image_changed_after_publication_fails(self) -> None:
        with (self.release / "guest/system.erofs").open("r+b") as stream:
            stream.seek(-1, 2)
            stream.write(b"!")
        with failure(self, "payload digest differs for guest/system.erofs"):
            image_release.verify_release(self.release, self.repo)

    def test_a_size_that_differs_from_the_inventory_fails(self) -> None:
        with (self.release / "inventory/packages.tsv").open("ab") as stream:
            stream.write(b"more\n")
        with failure(self, "size differs"):
            image_release.verify_release(self.release, self.repo)

    def test_a_disk_policy_that_is_not_the_tracked_one_fails(self) -> None:
        # Codex probe: the default capacity changed from 32 to 64 GiB and the same descriptor still verified.
        policy = self.release / "guest/disk-policy.json"
        changed = json.loads(policy.read_text())
        changed["data_disk_gib"]["default"] = 64
        policy.write_text(json.dumps(changed, indent=2) + "\n")
        with failure(self, "payload digest differs for guest/disk-policy.json"):
            image_release.verify_release(self.release, self.repo)
        self.rebind(self.release)
        with failure(self, "not the tracked disk policy"):
            image_release.verify_release(self.release, self.repo)

    def test_the_images_own_record_must_be_the_inventorys(self) -> None:
        # The manifest names the image twice: as the image record and as a payload of the inventory.
        manifest = (self.release / "release-manifest.json").read_bytes()
        for field, value in (("sha256", "9" * 64), ("size", 1 << 20)):
            with self.subTest(field):
                self.rewrite(
                    self.release, lambda m, f=field, v=value: m["image"]["system"].update({f: v})
                )
                with failure(self, "the system image does not match the digest in the manifest"):
                    image_release.verify_release(self.release, self.repo)
                (self.release / "release-manifest.json").write_bytes(manifest)
        image_release.verify_release(self.release, self.repo)

    def test_an_extra_empty_directory_fails(self) -> None:
        for relative in ("extra", "guest/extra"):
            with self.subTest(relative):
                (self.release / relative).mkdir()
                with failure(self, "directory set differs from its manifest"):
                    image_release.verify_release(self.release, self.repo)
                (self.release / relative).rmdir()
        image_release.verify_release(self.release, self.repo)

    def test_a_licence_inventory_changed_by_one_letter_fails(self) -> None:
        licences = self.release / "inventory/licences.tsv"
        text = licences.read_text()
        licences.write_text(text.replace("5.2", "5.3"))
        self.assertEqual(
            len(text), licences.stat().st_size, "same length, so the size check alone sees nothing"
        )
        with failure(self, "payload digest differs for inventory/licences.tsv"):
            image_release.verify_release(self.release, self.repo)

    def test_every_payload_is_bound_by_its_digest(self) -> None:
        for relative in sorted(image_release.PAYLOADS):
            with self.subTest(relative=relative):
                path = self.release / relative
                original = path.read_bytes()
                path.write_bytes(bytes([original[0] ^ 1]) + original[1:])
                with failure(self, f"payload digest differs for {relative}"):
                    image_release.verify_release(self.release, self.repo)
                path.write_bytes(original)
        image_release.verify_release(self.release, self.repo)

    def test_the_manifests_snapshot_is_the_locks(self) -> None:
        self.rewrite(self.release, lambda m: m["source"].update(arch_snapshot="2026/12/14"))
        with failure(self, "source differs from the lock: arch_snapshot"):
            image_release.verify_release(self.release, self.repo)

    def test_the_manifests_graphics_sources_are_the_locks(self) -> None:
        self.rewrite(
            self.release, lambda m: m["source"]["guest_graphics"].update(sources_sha256="d" * 64)
        )
        with failure(self, "graphics sources differ from the lock"):
            image_release.verify_release(self.release, self.repo)

    def test_current_provenance_must_have_no_installer(self) -> None:
        path = self.release / "inventory/provenance.json"
        original = path.read_bytes()
        provenance = json.loads(original)
        for message, change in (
            ("installer digest", lambda p: p.update(steam_installer={"member_sha256": "e" * 64})),
            ("installer version", lambda p: p.update(steam_installer_manifest_version=999999)),
        ):
            with self.subTest(message):
                changed = json.loads(json.dumps(provenance))
                change(changed)
                path.write_text(json.dumps(changed, indent=2, sort_keys=True) + "\n")
                self.rebind(self.release)
                with failure(self, "current provenance records a bundled installer"):
                    image_release.verify_release(self.release, self.repo)
                path.write_bytes(original)
                self.rebind(self.release)
        image_release.verify_release(self.release, self.repo)

    def test_a_release_carries_the_receipt_of_the_audit_of_its_own_image(self) -> None:
        receipt = self.release / "inventory/image-audit.json"
        original = json.loads(receipt.read_text())
        for name, change, message in (
            (
                "another image",
                lambda r: r["image"].update(sha256="9" * 64),
                "another image than the manifest's",
            ),
            (
                "another size",
                lambda r: r["image"].update(size=r["image"]["size"] + 1),
                "another image than the manifest's",
            ),
            (
                "another inventory",
                lambda r: r["inventory"].update(sha256="a" * 64),
                "another binary inventory",
            ),
            (
                "another audit script",
                lambda r: r["audit"].update(script_sha256="b" * 64),
                "another audit script",
            ),
            ("another lock", lambda r: r["audit"].update(lock_sha256="c" * 64), "another lock"),
        ):
            with self.subTest(name):
                altered = json.loads(json.dumps(original))
                change(altered)
                receipt.write_text(json.dumps(altered, indent=2, sort_keys=True) + "\n")
                self.rebind(self.release)
                with failure(self, message):
                    image_release.verify_release(self.release, self.repo)
        receipt.write_text(json.dumps(original, indent=2, sort_keys=True) + "\n")
        self.rebind(self.release)
        image_release.verify_release(self.release, self.repo)

    def test_the_audit_script_of_a_later_commit_does_not_unaccept_an_accepted_release(self) -> None:
        # Against the descriptor the tree has moved on: the digest of the manifest binds the receipt.
        self.fixture.accept(self.release)
        fx.write(self.repo, f"{fx.RELATIVE}/verify-image.py", "# a later audit\n")
        fx.commit(self.repo, "a later audit")
        image_release.verify_release(
            self.release, self.repo, descriptor=self.repo / image_release.DESCRIPTOR
        )

    def test_manifest_fields_are_checked(self) -> None:
        cases = {
            "a manifest that calls itself accepted": (
                lambda m: m.update(acceptance="accepted"),
                "records a candidate",
            ),
            "another family": (lambda m: m.update(product_family="other"), "product family"),
            "a dirty outer tree": (lambda m: m["outer"].update(dirty=True), "dirty"),
            "a 16 KiB kernel": (lambda m: m["kernel"].update(page_size=16384), "page size"),
            "another kernel slice": (lambda m: m["kernel"].update(slice="arm64"), "x86_64 slice"),
            "another variant": (
                lambda m: m["image"]["compression"].update(variant="zstd1"),
                "variant",
            ),
            "parameters of another variant": (
                lambda m: m["image"]["compression"].update(level=3),
                "parameters",
            ),
            "a bundled installer": (lambda m: m.update(installer={}), "keys differ"),
            "an image section from the earlier schema": (
                lambda m: m["image"].update(home_mode="overlay"),
                "keys differ",
            ),
            "a seed section from the earlier schema": (lambda m: m.update(seed={}), "keys differ"),
            "an unknown key": (lambda m: m.update(extra=1), "keys differ"),
            "a builder path": (
                lambda m: m["producer"]["builder"].update(os="Linux /opt/tool/x"),
                "absolute",
            ),
            "an arm64 builder": (
                lambda m: m["producer"]["builder"].update(architecture="aarch64"),
                "x86_64 builder",
            ),
            "a short digest": (lambda m: m["image"]["system"].update(sha256="ab"), "SHA-256"),
            "a bad snapshot": (
                lambda m: m["source"].update(arch_snapshot="yesterday"),
                "snapshot date",
            ),
            "a builder of the earlier family": (
                lambda m: m["producer"]["builder"].update(mmdebstrap="mmdebstrap 1.5.7"),
                "builder keys differ",
            ),
            "another directory name": (lambda m: m.update(directory_name="x"), "directory name"),
            "an undeclared payload": (
                lambda m: m["inventory"].append(
                    {
                        "path": "guest/other",
                        "role": "r",
                        "format": "f",
                        "size": 1,
                        "sha256": "0" * 64,
                    }
                ),
                "undeclared",
            ),
            "a payload without a digest": (
                lambda m: m["inventory"][0].pop("sha256"),
                "keys differ",
            ),
            "a short payload digest": (
                lambda m: m["inventory"][0].update(sha256="ab"),
                "64 lowercase",
            ),
            "an empty input tree list": (
                lambda m: m["outer"].update(input_trees={}),
                "input_trees",
            ),
        }
        pristine = (self.release / "release-manifest.json").read_text()
        for name, (change, message) in cases.items():
            with self.subTest(name):
                (self.release / "release-manifest.json").write_text(pristine)
                self.rewrite(self.release, change)
                with failure(self, message):
                    image_release.verify_release(self.release, self.repo)

    def test_a_repeated_key_in_the_manifest_is_refused(self) -> None:
        text = (self.release / "release-manifest.json").read_text()
        (self.release / "release-manifest.json").write_text(
            text.replace('"acceptance"', '"acceptance": "x", "acceptance"', 1)
        )
        with failure(self, "repeats the key"):
            image_release.verify_release(self.release, self.repo)

    def test_a_manifest_that_is_a_link_or_too_large_is_refused(self) -> None:
        manifest = self.release / "release-manifest.json"
        data = manifest.read_bytes()
        manifest.write_bytes(data + b" " * (image_release.MAX_MANIFEST + 1))
        with failure(self, "larger than"):
            image_release.verify_release(self.release, self.repo)
        manifest.unlink()
        (self.root / "m.json").write_bytes(data)
        manifest.symlink_to(self.root / "m.json")
        with failure(self, "missing or unsafe"):
            image_release.verify_release(self.release, self.repo)

    def test_a_relative_release_path_is_refused(self) -> None:
        with failure(self, "absolute"):
            image_release.verify_release(Path("relative"), self.repo)


class Arch(ReleaseCase):
    """What the release of the current (Arch Linux) schema records beyond the earlier family's."""

    def setUp(self) -> None:
        super().setUp()
        self.release = self.fixture.publish()

    def test_a_bad_snapshot_date_is_refused(self) -> None:
        for name, day in (
            ("not a day of the calendar", "2026/02/30"),
            ("a month beyond the year", "2026/13/01"),
            ("month zero", "2026/00/10"),
            ("a word", "yesterday"),
            ("no separators", "20261215"),
            ("dashes", "2026-12-15"),
            ("a short field", "2026/1/5"),
            ("a Debian snapshot", "20261203T144808Z"),
            ("a number", 20261215),
            ("nothing", ""),
        ):
            with self.subTest(name):
                self.rewrite(self.release, lambda m, d=day: m["source"].update(arch_snapshot=d))
                with failure(self, "snapshot date|must be a nonempty string"):
                    image_release.verify_release(self.release, self.repo)

    def test_the_snapshot_of_another_day_is_not_the_locks(self) -> None:
        self.rewrite(self.release, lambda m: m["source"].update(arch_snapshot="2026/12/14"))
        with failure(self, "release source differs from the lock: arch_snapshot"):
            image_release.verify_release(self.release, self.repo)

    def test_the_builders_package_manager_is_a_nonempty_string_without_a_path(self) -> None:
        for value, message in (
            ("", "nonempty string"),
            (7, "nonempty string"),
            ("pacman /opt/tool/pacman", "absolute"),
        ):
            with self.subTest(value=value):
                self.rewrite(
                    self.release, lambda m, v=value: m["producer"]["builder"].update(pacman=v)
                )
                with failure(self, message):
                    image_release.verify_release(self.release, self.repo)

    def test_the_descriptor_is_of_the_arch_image(self) -> None:
        manifest = image_release.load_manifest(self.release)
        text = image_release.render_acceptance(manifest, manifest.sha256)
        self.assertEqual(
            text.splitlines()[1],
            "# Reviewed static Deckarium Arch Linux x86-64 4 KiB image release identity.",
        )
        self.assertIn(f"{image_release.PREFIX}SCHEMA=6\n", text)
        self.assertIn(f"{image_release.PREFIX}PRODUCT_FAMILY='deckarium-arch-x86_64-4k'\n", text)
        self.assertIn(f"{image_release.PREFIX}DIRECTORY_NAME='{fx.DIRECTORY}'\n", text)
        self.assertNotIn("INSTALLER", text)
        # Nothing accepted is written at the current schema too.
        path = self.root / "none.env"
        path.write_text(image_release.render_no_release())
        self.assertIn(f"{image_release.PREFIX}SCHEMA=6\n", path.read_text())
        self.assertIsNone(image_release.read_acceptance(path))

    def test_an_earlier_schemas_release_is_not_a_current_acceptance(self) -> None:
        debian = self.fixture.debian_manifest(
            image_release.load_manifest(self.release), image_release.NO_INSTALLER_SCHEMA
        )
        with failure(self, "new releases require schema 6"):
            image_release.render_acceptance(debian, "0" * 64)


class Families(ReleaseCase):
    """Debian 13 (schemas 3 to 5) and Arch Linux (schema 6) are told apart by what they record."""

    def setUp(self) -> None:
        super().setUp()
        self.release = self.fixture.publish()
        self.arch = json.loads((self.release / image_release.MANIFEST).read_text())

    def of_schema(self, schema: int) -> dict:
        if schema == image_release.ARCH_SCHEMA:
            return json.loads(json.dumps(self.arch))
        return self.fixture.debian_manifest(self.arch, schema)

    def test_each_schema_validates_as_its_own_family(self) -> None:
        for schema in image_release.SUPPORTED_SCHEMAS:
            with self.subTest(schema=schema):
                manifest = self.of_schema(schema)
                self.assertIs(image_release.validate_manifest(manifest), manifest)
                self.assertEqual(manifest["product_family"], image_release.product_family(schema))
                self.assertEqual(
                    manifest["directory_name"],
                    image_release.directory_prefix(schema) + manifest["release_id"],
                )

    def test_the_families_names_are_the_two_products(self) -> None:
        self.assertEqual(image_release.PRODUCT_FAMILY, "deckarium-arch-x86_64-4k")
        self.assertEqual(image_release.DIRECTORY_PREFIX, "deckarium-arch-x86_64-4k-")
        self.assertEqual(image_release.LEGACY_PRODUCT_FAMILY, "deckarium-debian13-x86_64-4k")
        self.assertEqual(image_release.LEGACY_DIRECTORY_PREFIX, "deckarium-debian13-x86_64-4k-")
        self.assertEqual(image_release.SCHEMA_VERSION, 6)

    def test_the_wrong_family_for_a_schema_is_refused_by_name(self) -> None:
        for schema in image_release.SUPPORTED_SCHEMAS:
            other = (
                image_release.LEGACY_PRODUCT_FAMILY
                if schema == image_release.ARCH_SCHEMA
                else image_release.PRODUCT_FAMILY
            )
            named = "Debian 13" if schema < image_release.ARCH_SCHEMA else "Arch Linux"
            with self.subTest(schema=schema):
                manifest = self.of_schema(schema)
                manifest["product_family"] = other
                message = f"product family is not the Deckarium {named} x86-64 4 KiB image"
                with failure(self, message):
                    image_release.validate_manifest(manifest)

    def test_the_wrong_directory_prefix_for_a_schema_is_refused(self) -> None:
        for schema in image_release.SUPPORTED_SCHEMAS:
            other = (
                image_release.LEGACY_DIRECTORY_PREFIX
                if schema == image_release.ARCH_SCHEMA
                else image_release.DIRECTORY_PREFIX
            )
            with self.subTest(schema=schema):
                manifest = self.of_schema(schema)
                manifest["directory_name"] = other + manifest["release_id"]
                with failure(self, "directory name does not match the release ID"):
                    image_release.validate_manifest(manifest)

    def test_a_schema_6_manifest_with_debian_only_keys_is_refused(self) -> None:
        debian = self.fixture.debian_manifest(self.arch, image_release.NO_INSTALLER_SCHEMA)
        cases = {
            "the Debian snapshots": (
                lambda m: m["source"].update(
                    debian_snapshot=debian["source"]["debian_snapshot"],
                    debian_security_snapshot=debian["source"]["debian_security_snapshot"],
                ),
                "source keys differ",
            ),
            "the Debian snapshots instead of the Arch one": (
                lambda m: m.update(source=debian["source"]),
                "source keys differ",
            ),
            "mmdebstrap": (
                lambda m: m["producer"]["builder"].update(mmdebstrap="mmdebstrap 1.5.7"),
                "producer.builder keys differ",
            ),
            "mmdebstrap instead of pacman": (
                lambda m: m["producer"].update(builder=debian["producer"]["builder"]),
                "producer.builder keys differ",
            ),
            "Valve's installer": (
                lambda m: m.update(installer=dict(fx.INSTALLER)),
                "release manifest keys differ",
            ),
            "no pending list": (
                lambda m: m.pop("pending_licences"),
                "release manifest keys differ",
            ),
        }
        for name, (change, message) in cases.items():
            with self.subTest(name):
                manifest = self.of_schema(image_release.ARCH_SCHEMA)
                change(manifest)
                with failure(self, message):
                    image_release.validate_manifest(manifest)

    def test_a_debian_manifest_with_arch_only_keys_is_refused(self) -> None:
        for schema in (
            image_release.LEGACY_SCHEMA_VERSION,
            image_release.LICENCE_ARCHIVE_SCHEMA,
            image_release.NO_INSTALLER_SCHEMA,
        ):
            cases = {
                "the Arch snapshot": (
                    lambda m: m["source"].update(arch_snapshot=fx.ARCH_SNAPSHOT),
                    "source keys differ",
                ),
                "the Arch snapshot instead of the Debian ones": (
                    lambda m: m.update(source=self.arch["source"]),
                    "source keys differ",
                ),
                "pacman": (
                    lambda m: m["producer"]["builder"].update(pacman="pacman 7.0.0"),
                    "producer.builder keys differ",
                ),
                "pacman instead of mmdebstrap": (
                    lambda m: m["producer"].update(builder=self.arch["producer"]["builder"]),
                    "producer.builder keys differ",
                ),
                "a package named pending": (
                    lambda m: m.update(pending_licences=["bash"]),
                    "invalid pending_licences|release manifest keys differ",
                ),
            }
            for name, (change, message) in cases.items():
                with self.subTest(schema=schema, case=name):
                    manifest = self.of_schema(schema)
                    change(manifest)
                    with failure(self, message):
                        image_release.validate_manifest(manifest)

    def test_an_earlier_schemas_release_is_not_read_against_the_tracked_tree(self) -> None:
        for schema in (3, 4, 5):
            with self.subTest(schema=schema):
                with failure(self, "new releases require schema 6"):
                    image_release.verify_tracked_identity(self.of_schema(schema), self.repo)

    def test_the_arch_manifest_of_an_earlier_schema_is_refused(self) -> None:
        for schema in (3, 4, 5):
            with self.subTest(schema=schema):
                manifest = self.of_schema(6)
                manifest["schema_version"] = schema
                with failure(self, "keys differ|directory name|product family"):
                    image_release.validate_manifest(manifest)

    def test_a_schema_4_release_lists_the_installer_or_nothing(self) -> None:
        for pending, accepted in (
            ([], True),
            (["steam-client-installer"], True),
            (["bash"], False),
        ):
            with self.subTest(pending=pending):
                manifest = self.of_schema(image_release.LICENCE_ARCHIVE_SCHEMA)
                manifest["pending_licences"] = pending
                if accepted:
                    image_release.validate_manifest(manifest)
                else:
                    with failure(self, "invalid pending_licences"):
                        image_release.validate_manifest(manifest)

    def test_a_schema_4_candidate_is_never_a_candidate_with_a_pending_licence(self) -> None:
        manifest = self.of_schema(image_release.LICENCE_ARCHIVE_SCHEMA)
        manifest["pending_licences"] = ["steam-client-installer"]
        for candidate in (False, True):
            with failure(self, "pending licence: steam-client-installer"):
                image_release.require_no_pending_licences(manifest, candidate=candidate)

    def test_what_an_application_carries_lists_no_installer_as_pending_either(self) -> None:
        carried = self.carried(self.release)
        manifest = self.of_schema(image_release.LICENCE_ARCHIVE_SCHEMA)
        manifest["pending_licences"] = ["steam-client-installer"]
        (carried / image_release.MANIFEST).write_text(json.dumps(manifest, indent=2) + "\n")
        with failure(self, "pending licence: steam-client-installer"):
            image_release.verify_staged(carried)

    def test_a_schema_5_list_names_nothing(self) -> None:
        manifest = self.of_schema(image_release.NO_INSTALLER_SCHEMA)
        for pending in (["steam-client-installer"], ["bash"]):
            manifest["pending_licences"] = pending
            with failure(self, "invalid pending_licences"):
                image_release.validate_manifest(manifest)
        manifest["pending_licences"] = []
        image_release.require_no_pending_licences(manifest, candidate=True)

    def test_only_a_schema_6_candidate_may_list_a_pending_package(self) -> None:
        manifest = self.of_schema(image_release.ARCH_SCHEMA)
        manifest["pending_licences"] = ["bash"]
        image_release.validate_manifest(manifest)
        image_release.require_no_pending_licences(manifest, candidate=True)
        with failure(self, "pending licence: bash"):
            image_release.require_no_pending_licences(manifest)


class PendingLicences(ReleaseCase):
    """A candidate may list the packages whose licence awaits review. Nothing that accepts a release
    or that an application carries may."""

    PENDING = ["lib32-fixture", "python-fixture"]
    MESSAGE = "pending licence: lib32-fixture, python-fixture"

    def setUp(self) -> None:
        super().setUp()
        self.fixture.candidate = self.fixture.make_candidate(pending=tuple(reversed(self.PENDING)))
        self.release = self.fixture.publish()

    def run_tool(self, tool: str, *arguments: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(PRODUCER / tool),
                "--repository",
                str(self.repo),
                *arguments,
            ],
            check=False,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=60,
        )

    def listed(self, release: Path) -> list[str]:
        return json.loads((release / image_release.MANIFEST).read_text())["pending_licences"]

    def test_the_inventory_has_exactly_the_rows_without_terms(self) -> None:
        rows = image_release.licences.read_tsv(
            self.release / "inventory/licences.tsv", image_release.licences.LICENCE_HEADER, 5
        )
        self.assertEqual(
            sorted(row[0] for row in rows if row[2] != "-" and not row[3]), self.PENDING
        )
        self.assertEqual(image_release.licences.pending_names(rows), self.PENDING)

    def test_a_candidate_with_pending_licences_publishes_and_verifies_as_a_candidate(self) -> None:
        manifest = image_release.verify_release(self.release, self.repo)
        self.assertEqual(manifest["pending_licences"], self.PENDING)
        self.assertEqual(manifest["acceptance"], "candidate")
        self.assertEqual(manifest["schema_version"], image_release.ARCH_SCHEMA)
        image_release.verify_release(self.release, self.repo, semantic=False)
        verified = self.run_tool("verify-release.py", "--release", str(self.release))
        self.assertEqual(verified.returncode, 0, verified.stderr)

    def test_the_publisher_reads_the_list_from_the_candidate_and_says_how_many_are_pending(
        self,
    ) -> None:
        published = self.run_tool(
            "publish-release.py",
            "--candidate",
            str(self.fixture.candidate),
            "--variant",
            "zstd15-64k",
            "--release-id",
            "cli-pending",
            "--release-root",
            str(self.fixture.release_root),
        )
        self.assertEqual(published.returncode, 0, published.stderr)
        self.assertIn("2 package licences pending review", published.stdout)
        release = self.fixture.release_root / f"{image_release.DIRECTORY_PREFIX}cli-pending"
        self.assertEqual(self.listed(release), self.PENDING)
        self.fixture.candidate = self.fixture.make_candidate(pending=("python-fixture",))
        one = self.run_tool(
            "publish-release.py",
            "--candidate",
            str(self.fixture.candidate),
            "--variant",
            "zstd15-64k",
            "--release-id",
            "cli-one",
            "--release-root",
            str(self.fixture.release_root),
        )
        self.assertEqual(one.returncode, 0, one.stderr)
        self.assertIn("1 package licence pending review", one.stdout)
        self.fixture.candidate = self.fixture.make_candidate()
        clean = self.run_tool(
            "publish-release.py",
            "--candidate",
            str(self.fixture.candidate),
            "--variant",
            "zstd15-64k",
            "--release-id",
            "cli-clean",
            "--release-root",
            str(self.fixture.release_root),
        )
        self.assertEqual(clean.returncode, 0, clean.stderr)
        self.assertNotIn("pending", clean.stdout)

    def test_the_acceptance_of_a_candidate_with_pending_licences_is_refused(self) -> None:
        manifest = image_release.load_manifest(self.release)
        for operation in (
            lambda: image_release.acceptance_values(manifest, manifest.sha256),
            lambda: image_release.render_acceptance(manifest, manifest.sha256),
            lambda: self.fixture.accepter.print_acceptance(self.release, self.repo),
            lambda: self.fixture.accept(self.release),
        ):
            with failure(self, self.MESSAGE):
                operation()
        printed = self.run_tool(
            "accept-release.py", "--source", str(self.release), "--print-acceptance"
        )
        self.assertEqual(printed.returncode, 1)
        self.assertEqual(printed.stdout, "")
        self.assertIn(self.MESSAGE, printed.stderr)

    def test_a_release_with_pending_licences_is_refused_against_a_descriptor(self) -> None:
        # A descriptor whose every field names this release, as an owner who ignored the pending
        # list would write it.
        manifest = image_release.load_manifest(self.release)
        descriptor = self.root / "pending.env"
        descriptor.write_text(
            image_release.render_acceptance({**manifest, "pending_licences": []}, manifest.sha256)
        )
        with failure(self, self.MESSAGE):
            image_release.verify_release(self.release, self.repo, descriptor=descriptor)
        verified = self.run_tool(
            "verify-release.py", "--release", str(self.release), "--acceptance", str(descriptor)
        )
        self.assertEqual(verified.returncode, 1)
        self.assertIn(self.MESSAGE, verified.stderr)
        with failure(self, "no release is accepted|pending licence"):
            self.fixture.install(self.release)

    def test_what_an_application_carries_has_no_pending_licence(self) -> None:
        carried = self.carried(self.release)
        with failure(self, self.MESSAGE):
            image_release.verify_staged(carried, self.release)
        with failure(self, self.MESSAGE):
            image_release.verify_staged(carried)

    def test_a_pending_candidate_is_not_staged(self) -> None:
        output = self.root / "staged"
        with failure(self, self.MESSAGE):
            self.fixture.stager.main(
                [
                    "--release",
                    str(self.release),
                    "--repository",
                    str(self.repo),
                    "--output",
                    str(output),
                ]
            )
        self.assertFalse(output.exists())

    def test_a_carried_manifest_that_hides_a_pending_row_is_refused(self) -> None:
        carried = self.carried(self.release)
        manifest = json.loads((carried / image_release.MANIFEST).read_text())
        manifest["pending_licences"] = []
        (carried / image_release.MANIFEST).write_text(json.dumps(manifest, indent=2) + "\n")
        with failure(self, self.MESSAGE):
            image_release.verify_staged(carried)

    def test_a_manifest_that_hides_a_pending_row_is_refused(self) -> None:
        for name, listed in (("none", []), ("one of two", ["python-fixture"])):
            with self.subTest(name):
                self.rewrite(self.release, lambda m, v=listed: m.update(pending_licences=v))
                with failure(self, "pending_licences differ from the packages"):
                    image_release.verify_release(self.release, self.repo)

    def test_a_manifest_that_names_a_row_with_terms_is_refused(self) -> None:
        for name, listed in (
            ("a package with terms", ["bash", *self.PENDING]),
            ("only that package", ["bash"]),
            ("a package that is not installed", [*self.PENDING, "zzz-fixture"]),
        ):
            with self.subTest(name):
                self.rewrite(self.release, lambda m, v=listed: m.update(pending_licences=v))
                with failure(self, "pending_licences differ from the packages"):
                    image_release.verify_release(self.release, self.repo)

    def test_a_candidate_whose_list_disagrees_with_its_rows_is_not_published(self) -> None:
        cases = {
            "a list that omits a row without terms": ((*self.PENDING,), []),
            "a list that omits one of two": ((*self.PENDING,), ["python-fixture"]),
            "a list that names a row with terms": ((), ["bash"]),
            "a list with a package no row has": ((), ["zzz-fixture"]),
            "a list that adds a row with terms": (("python-fixture",), ["bash", "python-fixture"]),
        }
        for name, (pending, listed) in cases.items():
            with self.subTest(name):
                self.fixture.candidate = self.fixture.make_candidate(pending=pending, listed=listed)
                with failure(self, "pending_licences differ from the packages"):
                    self.fixture.publish(release_id=slug(name))
        self.assertEqual(
            sorted(path.name for path in self.fixture.release_root.iterdir()),
            [fx.DIRECTORY],
            "only the setUp release is there",
        )

    BAD_LISTS = {
        "unsorted": ["python-fixture", "lib32-fixture"],
        "a repeat": ["lib32-fixture", "lib32-fixture"],
        "a repeat of the other": ["lib32-fixture", "python-fixture", "python-fixture"],
        "an upper-case name": ["Python-fixture"],
        "a space": ["python fixture"],
        "a path": ["../python-fixture"],
        "a slash": ["usr/bin"],
        "an empty name": [""],
        "a leading dash": ["-python"],
        "a newline": ["python\nfixture"],
        "a number": [1],
        "null": [None],
        "a string": "python-fixture",
        "an object": {"python-fixture": True},
        "null list": None,
    }

    def test_a_malformed_list_is_refused_in_a_candidate_and_in_a_release(self) -> None:
        path = self.fixture.candidate / image_release.licences.CANDIDATE_MANIFEST
        for name, value in self.BAD_LISTS.items():
            with self.subTest("candidate: " + name):
                path.write_text(json.dumps({"pending_licences": value}))
                self.fixture.sum(self.fixture.candidate)
                with failure(self, "invalid pending_licences"):
                    self.fixture.publish(release_id=slug(name))
        self.assertEqual(
            [item.name for item in self.fixture.release_root.iterdir()], [fx.DIRECTORY]
        )
        original = (self.release / image_release.MANIFEST).read_bytes()
        for name, value in self.BAD_LISTS.items():
            with self.subTest("release: " + name):
                self.rewrite(self.release, lambda m, v=value: m.update(pending_licences=v))
                with failure(self, "invalid pending_licences"):
                    image_release.verify_release(self.release, self.repo)
                (self.release / image_release.MANIFEST).write_bytes(original)
        image_release.verify_release(self.release, self.repo)

    def test_a_candidate_manifest_has_only_the_pending_list(self) -> None:
        path = self.fixture.candidate / image_release.licences.CANDIDATE_MANIFEST
        path.write_text(json.dumps({"pending_licences": self.PENDING, "other": 1}))
        self.fixture.sum(self.fixture.candidate)
        with failure(self, "candidate manifest keys differ"):
            self.fixture.publish(release_id="extra-key")


class Acceptance(ReleaseCase):
    def setUp(self) -> None:
        super().setUp()
        self.release = self.fixture.publish()

    def test_the_rendered_descriptor_round_trips(self) -> None:
        manifest = image_release.load_manifest(self.release)
        manifest_sha256 = image_release.sha256_file(self.release / "release-manifest.json")
        text = image_release.render_acceptance(manifest, manifest_sha256)
        path = self.root / "accepted-release.env"
        path.write_text(text)
        values = image_release.read_acceptance(path)
        self.assertEqual(values, image_release.acceptance_values(manifest, manifest_sha256))
        self.assertNotIn(image_release.PREFIX + "INSTALLER_SHA256", values)
        self.assertEqual(values["DECKARIUM_IMAGE_ACCEPTED_MANIFEST_SHA256"], manifest_sha256)
        self.assertEqual(
            release_inputs.parse_trees(values["DECKARIUM_IMAGE_ACCEPTED_INPUT_TREES"]),
            manifest["outer"]["input_trees"],
        )
        image_release.verify_release(self.release, self.repo, descriptor=path)

    def test_a_pending_list_that_no_row_backs_is_neither_verified_nor_accepted(self) -> None:
        self.rewrite(self.release, lambda manifest: manifest.update(pending_licences=["bash"]))
        for operation in (
            lambda: image_release.verify_release(self.release, self.repo),
            lambda: self.fixture.accepter.print_acceptance(self.release, self.repo),
            lambda: self.fixture.install(self.release),
        ):
            with failure(self, "pending licence: bash|pending_licences differ"):
                operation()
        self.assertFalse((self.repo / ".build/deckarium/releases").exists())

    def downgrade(self, *, pending: bool) -> tuple[Path, str]:
        licences = self.release / "inventory/licences.tsv"
        lines = [
            [name, version, terms]
            for name, version, _, terms, _ in (
                line.split("\t") for line in licences.read_text().splitlines()
            )
        ]
        lines.append(["steam-client-installer", "1", "" if pending else "LicenseRef-Fixture"])
        return self.fixture.legacy_descriptor(
            self.release, "bash\t5.2\n", "".join("\t".join(row) + "\n" for row in lines)
        )

    def test_a_pending_release_cannot_be_verified_or_accepted_after_a_schema_downgrade(
        self,
    ) -> None:
        release, text = self.downgrade(pending=True)
        for operation in (
            lambda: image_release.verify_release(release, self.repo),
            lambda: self.fixture.accepter.print_acceptance(release, self.repo),
        ):
            with failure(self, f"new releases require schema {image_release.SCHEMA_VERSION}"):
                operation()
        fx.write(self.repo, image_release.DESCRIPTOR, text)
        with failure(self, "legacy releases require the committed acceptance descriptor"):
            self.fixture.install(release)

    def test_a_legacy_release_installs_its_declared_files_against_its_committed_descriptor(
        self,
    ) -> None:
        release, text = self.downgrade(pending=False)
        fx.write(self.repo, image_release.DESCRIPTOR, text)
        fx.commit(self.repo, "accept legacy fixture")
        installed = self.fixture.install(release)
        manifest = image_release.load_manifest(installed)
        self.assertEqual(manifest["schema_version"], image_release.LEGACY_SCHEMA_VERSION)
        self.assertEqual(manifest["product_family"], image_release.LEGACY_PRODUCT_FAMILY)
        self.assertEqual(installed.name, fx.LEGACY_DIRECTORY)

    def test_a_debian_schema_5_release_installs_and_stages_against_its_committed_descriptor(
        self,
    ) -> None:
        release, text = self.fixture.debian_release(self.release)
        fx.write(self.repo, image_release.DESCRIPTOR, text)
        fx.commit(self.repo, "accept the Debian release")
        installed = self.fixture.install(release)
        manifest = image_release.load_manifest(installed)
        self.assertEqual(manifest["schema_version"], image_release.NO_INSTALLER_SCHEMA)
        self.assertEqual(manifest["product_family"], image_release.LEGACY_PRODUCT_FAMILY)
        self.assertIn("debian_security_snapshot", manifest["source"])
        self.assertEqual(self.fixture.stage().name, "deckarium-system")
        image_release.verify_staged(self.repo / ".build/deckarium-system", installed)
        # Only a descriptor accepts it; against the tracked tree it is of an earlier schema.
        with failure(self, f"new releases require schema {image_release.SCHEMA_VERSION}"):
            image_release.verify_release(installed, self.repo)

    def test_a_descriptor_that_names_nothing_accepts_nothing(self) -> None:
        path = self.root / "none.env"
        path.write_text(image_release.render_no_release())
        self.assertIsNone(image_release.read_acceptance(path))
        with failure(self, "no release is accepted"):
            image_release.verify_release(self.release, self.repo, descriptor=path)

    def test_malformed_descriptors_are_refused(self) -> None:
        text = image_release.render_acceptance(
            image_release.load_manifest(self.release),
            image_release.sha256_file(self.release / "release-manifest.json"),
        )
        cases = {
            "another schema": (
                text.replace(f"SCHEMA={image_release.SCHEMA_VERSION}", "SCHEMA=2"),
                "schema",
            ),
            "a missing key": (
                text.replace("DECKARIUM_IMAGE_ACCEPTED_PAGE_SIZE=4096\n", ""),
                "keys differ",
            ),
            "a missing manifest digest": (
                "".join(line + "\n" for line in text.splitlines() if "MANIFEST_SHA256" not in line),
                "keys differ",
            ),
            "a key beside an empty release": (
                "DECKARIUM_IMAGE_ACCEPTED_SCHEMA=3\nDECKARIUM_IMAGE_ACCEPTED_RELEASE_ID=''\n"
                "DECKARIUM_IMAGE_ACCEPTED_PAGE_SIZE=4096\n",
                "carries other fields",
            ),
        }
        for name, (content, message) in cases.items():
            with self.subTest(name):
                path = self.root / "bad.env"
                path.write_text(content)
                with failure(self, message):
                    image_release.read_acceptance(path)

    def test_each_descriptor_field_binds_the_release(self) -> None:
        manifest = image_release.load_manifest(self.release)
        digest = image_release.sha256_file(self.release / "release-manifest.json")
        for key, value in image_release.acceptance_values(manifest, digest).items():
            with self.subTest(key=key):
                altered = dict(image_release.acceptance_values(manifest, digest))
                altered[key] = "0" if value != "0" else "1"
                with failure(self, key):
                    image_release.verify_acceptance(manifest, altered, digest)

    def test_the_descriptor_binds_the_whole_manifest(self) -> None:
        # A manifest edit that keeps every field the descriptor lists, and the files, consistent.
        self.fixture.accept(self.release)
        descriptor = self.repo / image_release.DESCRIPTOR
        image_release.verify_release(self.release, self.repo, descriptor=descriptor)
        self.rewrite(self.release, lambda m: m["producer"]["options"].append("another option"))
        with failure(self, "MANIFEST_SHA256"):
            image_release.verify_release(self.release, self.repo, descriptor=descriptor)

    def test_a_same_length_change_of_any_payload_fails_against_the_descriptor(self) -> None:
        self.fixture.accept(self.release)
        descriptor = self.repo / image_release.DESCRIPTOR
        for relative in ("guest/disk-policy.json", "inventory/licences.tsv"):
            with self.subTest(relative=relative):
                path = self.release / relative
                original = path.read_bytes()
                path.write_bytes(
                    original[:-2] + (b"x" if original[-2:-1] != b"x" else b"y") + original[-1:]
                )
                with failure(self, "payload digest differs"):
                    image_release.verify_release(self.release, self.repo, descriptor=descriptor)
                path.write_bytes(original)

    def test_print_acceptance_checks_and_prints_only_the_descriptor(self) -> None:
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(PRODUCER / "accept-release.py"),
                "--source",
                str(self.release),
                "--print-acceptance",
                "--repository",
                str(self.repo),
            ],
            check=False,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            result.stdout,
            image_release.render_acceptance(
                image_release.load_manifest(self.release),
                image_release.sha256_file(self.release / "release-manifest.json"),
            ),
        )
        self.assertFalse((self.repo / ".build/deckarium/releases").exists())

    def changes_after_the_first_read(self):
        """The manifest is replaced by another valid one right after the first time its bytes are read."""
        original = image_release.read_manifest_bytes
        reads = []

        def read(path: Path) -> bytes:
            data = original(path)
            reads.append(path)
            if len(reads) == 1:
                altered = json.loads(data)
                altered["published_at_utc"] = "2026-11-27T00:00:00Z"
                path.write_text(json.dumps(altered, indent=2, sort_keys=True) + "\n")
            return data

        return mock.patch.object(image_release, "read_manifest_bytes", read)

    def test_the_digest_is_that_of_the_manifest_bytes_that_were_checked(self) -> None:
        first = (self.release / "release-manifest.json").read_bytes()
        self.fixture.accept(self.release)
        descriptor = self.repo / image_release.DESCRIPTOR
        with self.changes_after_the_first_read():
            manifest = image_release.verify_release(self.release, self.repo, descriptor=descriptor)
        self.assertEqual(manifest.sha256, hashlib.sha256(first).hexdigest())
        self.assertNotEqual((self.release / "release-manifest.json").read_bytes(), first)
        self.assertEqual(
            image_release.load_manifest(self.release).sha256,
            image_release.sha256_file(self.release / "release-manifest.json"),
        )

    def test_print_acceptance_never_names_the_digest_of_another_read(self) -> None:
        with self.changes_after_the_first_read(), failure(self, "MANIFEST_SHA256"):
            self.fixture.accepter.print_acceptance(self.release, self.repo)

    def test_staging_a_release_judges_its_acceptance_by_the_bytes_it_checked(self) -> None:
        self.fixture.accept(self.release)
        stager = self.fixture.stager
        output = self.root / "staged"
        printed = io.StringIO()
        with self.changes_after_the_first_read(), contextlib.redirect_stdout(printed):
            self.assertEqual(
                stager.main(
                    [
                        "--release",
                        str(self.release),
                        "--repository",
                        str(self.repo),
                        "--output",
                        str(output),
                    ]
                ),
                0,
            )
        self.assertIn("staged", printed.getvalue())
        self.assertNotIn(
            "not accepted",
            printed.getvalue(),
            "the descriptor names the digest of the bytes that were checked",
        )

    def test_a_remote_source_is_refused(self) -> None:
        for source in (
            "https://example.invalid/release",
            "host:/release",
            "user@host/release",
            "relative",
        ):
            with self.subTest(source=source):
                result = subprocess.run(
                    [
                        sys.executable,
                        "-B",
                        str(PRODUCER / "accept-release.py"),
                        "--source",
                        source,
                        "--print-acceptance",
                        "--repository",
                        str(self.repo),
                    ],
                    check=False,
                    capture_output=True,
                    text=True,
                    stdin=subprocess.DEVNULL,
                )
                self.assertNotEqual(result.returncode, 0)

    def test_install_needs_a_descriptor_that_names_the_release(self) -> None:
        with failure(self, "no release is accepted"):
            self.fixture.install(self.release)
        other = self.fixture.publish("zstd3-1m", "other-1")
        self.fixture.accept(other)
        with failure(self, "RELEASE_ID"):
            self.fixture.install(self.release)

    def test_install_copies_the_declared_files_once(self) -> None:
        self.fixture.accept(self.release)
        installed = self.fixture.install(self.release)
        self.assertEqual(installed, self.repo / ".build/deckarium/releases" / fx.DIRECTORY)
        image_release.verify_release(
            installed, self.repo, descriptor=self.repo / image_release.DESCRIPTOR
        )
        with failure(self, "already installed"):
            self.fixture.install(self.release)

    def test_install_refuses_a_release_changed_since_acceptance(self) -> None:
        self.fixture.accept(self.release)
        with (self.release / "guest/system.erofs").open("r+b") as stream:
            stream.seek(-1, 2)
            stream.write(b"!")
        with failure(self, "payload digest differs"):
            self.fixture.install(self.release)
        self.assertEqual(list((self.repo / ".build/deckarium/releases").glob(".*")), [])


class Stage(ReleaseCase):
    def test_the_accepted_release_is_staged_as_the_installed_one(self) -> None:
        installed, staged, _ = self.fixture.accepted()
        self.assertEqual(
            sorted(
                path.relative_to(staged).as_posix() for path in staged.rglob("*") if path.is_file()
            ),
            sorted(image_release.STAGED_FILES),
        )
        for relative in image_release.STAGED_FILES:
            self.assertEqual((staged / relative).read_bytes(), (installed / relative).read_bytes())
        image_release.verify_staged(staged, installed)

    def test_nothing_accepted_stages_nothing(self) -> None:
        with failure(self, "no Deckarium image release is accepted"):
            self.fixture.stage()

    def test_an_accepted_release_that_is_not_installed_is_refused(self) -> None:
        self.fixture.accept(self.fixture.publish())
        with failure(self, "not installed"):
            self.fixture.stage()

    def test_a_published_candidate_can_be_staged_and_is_said_to_be_unaccepted(self) -> None:
        release = self.fixture.publish()
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(PRODUCER / "stage-system-image.py"),
                "--release",
                str(release),
                "--repository",
                str(self.repo),
                "--output",
                str(self.root / "staged"),
            ],
            check=False,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("not accepted", result.stdout)
        image_release.verify_staged(self.root / "staged", release)

    def test_staging_replaces_the_previous_output(self) -> None:
        self.fixture.accepted()
        output = self.repo / ".build/deckarium-system"
        (output / "stale").write_text("x")
        self.fixture.stage()
        self.assertFalse((output / "stale").exists())
        self.assertEqual(
            sorted(path.name for path in output.parent.iterdir() if path.name.startswith(".")), []
        )

    def test_a_tampered_staged_file_fails_verification(self) -> None:
        installed, staged, _ = self.fixture.accepted()
        with (staged / "guest/system.erofs").open("r+b") as stream:
            stream.seek(-1, 2)
            stream.write(b"!")
        with failure(self, "differs in digest"):
            image_release.verify_staged(staged)
        shutil.copyfile(installed / "guest/system.erofs", staged / "guest/system.erofs")
        (staged / "guest/disk-policy.json").write_text('{"data_layout": 2}\n')
        with failure(self, "differs in size|is not the release"):
            image_release.verify_staged(staged, installed)
        shutil.copyfile(installed / "guest/disk-policy.json", staged / "guest/disk-policy.json")
        policy = staged / "guest/disk-policy.json"
        original = policy.read_bytes()
        policy.write_bytes(
            original[:-2] + (b"x" if original[-2:-1] != b"x" else b"y") + original[-1:]
        )
        with failure(self, "differs in digest"):
            image_release.verify_staged(staged)

    def test_a_staged_layout_disagreement_fails_even_with_matching_payload_digest(self) -> None:
        _, staged, _ = self.fixture.accepted()
        relative = "guest/disk-policy.json"
        policy = staged / relative
        policy.write_text(
            json.dumps({**fx.DISK_POLICY, "data_layout": fx.DISK_POLICY["data_layout"] + 1})
        )

        def refresh_policy(manifest: dict) -> None:
            record = next(entry for entry in manifest["inventory"] if entry["path"] == relative)
            record.update(size=policy.stat().st_size, sha256=image_release.sha256_file(policy))

        self.rewrite(staged, refresh_policy)
        with failure(self, "the disk policy's data layout differs"):
            image_release.verify_staged(staged)

    def test_a_staged_manifest_that_is_not_the_releases_fails_against_the_release(self) -> None:
        # The staged files' digests come from the manifest, so only the release can vouch for the manifest itself.
        installed, staged, _ = self.fixture.accepted()
        manifest = json.loads((staged / "release-manifest.json").read_text())
        manifest["published_at_utc"] = "2020-01-01T00:00:00Z"
        (staged / "release-manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n"
        )
        image_release.verify_staged(staged)
        with failure(self, "the staged release-manifest.json is not the release's"):
            image_release.verify_staged(staged, installed)

    def test_an_extra_staged_file_fails_verification(self) -> None:
        _, staged, _ = self.fixture.accepted()
        (staged / "guest/extra").write_text("x")
        with failure(self, "files differ"):
            image_release.verify_staged(staged)


if __name__ == "__main__":
    automation_shards.main()
