#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The guest graphics runtime's binding to the prepared roots it was built in.

The graphics build records the preparation policy and the package inventories of the builder and base
roots in its receipt; `build.sh`, `provenance.py`, the publisher and the release verifier refuse a
runtime built against other ones. Each case works on synthetic prepared inputs, receipts and releases.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

__import__("sys").dont_write_bytecode = True

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/rootfs/steam-x86_64"))
import graphics_inputs  # noqa: E402  (the module the producer's tools import)
import steam_release_fixture as fx  # noqa: E402
from steam_release_fixture import image_release  # noqa: E402

ROOT = fx.ROOT
PRODUCER = fx.PRODUCER
BOUND = "vulkan_runtime_prepared_roots"
POLICY_A = "a1" * 32
POLICY_B = "b2" * 32
BUILDER = "gcc\t15.2.1-1\nmeson\t1.9.1-1\n"
BASE = "glibc\t2.42-1\nmesa\t25.2.1-1\n"
SOURCE_RECEIPT = {
    "schema_version": 1,
    "artifact": "uml-vulkan-guest-runtime",
    "mesa": {"release": "m"},
}
record = fx.load_tool("steam_graphics_provenance", "provenance.py")


def digest(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def prepared(
    directory: Path, *, policy: str = POLICY_A, builder: str = BUILDER, base: str = BASE
) -> Path:
    """Prepared inputs as preparation leaves them: the receipt and the two roots' package inventories."""
    directory.mkdir(parents=True, exist_ok=True)
    payloads = [
        {
            "url": "https://example.invalid/p",
            "file": "arch/packages/p.pkg.tar.zst",
            "sha256": "11" * 32,
        }
    ]
    for name, text in (("builder.packages.tsv", builder), ("base.packages.tsv", base)):
        (directory / name).write_text(text)
        payloads.append({"url": "prepared:arch-2026/12/15", "file": name, "sha256": digest(text)})
    (directory / "inputs.json").write_text(
        json.dumps({"policy_sha256": policy, "payloads": payloads})
    )
    return directory


def built_in(inputs: Path, receipt: Path) -> Path:
    """The receipt of a graphics runtime built in `inputs`, as build-graphics.sh leaves it."""
    receipt.write_text(json.dumps(SOURCE_RECEIPT))
    graphics_inputs.bind(receipt, graphics_inputs.prepared_identity(inputs))
    return receipt


def run_main(*arguments: object) -> tuple[int, str, str]:
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        try:
            status = graphics_inputs.main([str(argument) for argument in arguments])
        except SystemExit as stop:
            status = int(stop.code)
    return status, out.getvalue(), err.getvalue()


class Case(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def refused(self, needle: str):
        return self.assertRaisesRegex(graphics_inputs.BindingError, needle)


class PreparedIdentity(Case):
    def test_the_identity_is_the_policy_and_the_two_inventories(self) -> None:
        inputs = prepared(self.root / "inputs")
        self.assertEqual(
            graphics_inputs.prepared_identity(inputs),
            {
                "policy_sha256": POLICY_A,
                "builder_packages_sha256": digest(BUILDER),
                "base_packages_sha256": digest(BASE),
            },
        )

    def test_an_inventory_that_differs_from_the_receipt_is_refused(self) -> None:
        for name in ("builder.packages.tsv", "base.packages.tsv"):
            with self.subTest(name):
                inputs = prepared(self.root / name)
                (inputs / name).write_text("gcc\t16.0.0-1\n")
                with self.refused(f"{name} differs from the prepared inputs receipt"):
                    graphics_inputs.prepared_identity(inputs)

    def test_a_missing_or_linked_inventory_is_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        elsewhere = self.root / "elsewhere"
        elsewhere.write_text(BASE)
        (inputs / "base.packages.tsv").unlink()
        with self.refused("base.packages.tsv is missing or is a link"):
            graphics_inputs.prepared_identity(inputs)
        (inputs / "base.packages.tsv").symlink_to(elsewhere)
        with self.refused("base.packages.tsv is missing or is a link"):
            graphics_inputs.prepared_identity(inputs)

    def test_a_receipt_that_lacks_or_repeats_an_inventory_is_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = json.loads((inputs / "inputs.json").read_text())
        cases = {
            "builder.packages.tsv 0 times": lambda p: p.pop(1),
            "base.packages.tsv 0 times": lambda p: p.pop(2),
            "base.packages.tsv 2 times": lambda p: p.append(dict(p[2])),
        }
        for message, change in cases.items():
            with self.subTest(message):
                changed = json.loads(json.dumps(receipt))
                change(changed["payloads"])
                (inputs / "inputs.json").write_text(json.dumps(changed))
                with self.refused(message):
                    graphics_inputs.prepared_identity(inputs)

    def test_a_receipt_with_no_valid_policy_is_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = json.loads((inputs / "inputs.json").read_text())
        for name, value in (("absent", None), ("short", "ab"), ("upper", "AB" * 32), ("number", 7)):
            with self.subTest(name):
                changed = {**receipt, "policy_sha256": value}
                if value is None:
                    changed.pop("policy_sha256")
                (inputs / "inputs.json").write_text(json.dumps(changed))
                with self.refused("not exactly the policy and the two package inventory"):
                    graphics_inputs.prepared_identity(inputs)

    def test_inputs_without_a_receipt_are_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        elsewhere = self.root / "elsewhere.json"
        (inputs / "inputs.json").rename(elsewhere)
        (inputs / "inputs.json").symlink_to(elsewhere)
        with self.refused("no receipt"):
            graphics_inputs.prepared_identity(inputs)
        (inputs / "inputs.json").unlink()
        with self.refused("no receipt"):
            graphics_inputs.prepared_identity(inputs)


class Binding(Case):
    def test_binding_adds_the_roots_and_keeps_the_rest_of_the_receipt(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = built_in(inputs, self.root / "runtime.receipt.json")
        recorded = json.loads(receipt.read_text())
        self.assertEqual(recorded.pop("prepared_roots"), graphics_inputs.prepared_identity(inputs))
        self.assertEqual(recorded, SOURCE_RECEIPT)
        self.assertEqual(receipt.stat().st_mode & 0o777, 0o444)
        self.assertEqual(
            sorted(path.name for path in self.root.iterdir()), ["inputs", receipt.name]
        )

    def test_a_receipt_is_bound_once_and_only_to_a_well_formed_identity(self) -> None:
        inputs = prepared(self.root / "inputs")
        identity = graphics_inputs.prepared_identity(inputs)
        receipt = built_in(inputs, self.root / "runtime.receipt.json")
        with self.refused("without prepared roots"):
            graphics_inputs.bind(receipt, identity)
        plain = self.root / "plain.json"
        plain.write_text(json.dumps(SOURCE_RECEIPT))
        for name, value in (
            ("a missing field", {k: v for k, v in identity.items() if k != "policy_sha256"}),
            ("an extra field", {**identity, "other": "00" * 32}),
            ("a short digest", {**identity, "policy_sha256": "ab"}),
        ):
            with self.subTest(name), self.refused("not exactly the policy"):
                graphics_inputs.bind(plain, value)
        self.assertEqual(json.loads(plain.read_text()), SOURCE_RECEIPT)

    def test_a_runtime_built_in_the_prepared_roots_is_accepted(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = built_in(inputs, self.root / "runtime.receipt.json")
        self.assertEqual(
            graphics_inputs.verify_receipt(receipt, inputs),
            graphics_inputs.prepared_identity(inputs),
        )
        # The same roots made again for the same policy are the same roots.
        again = prepared(self.root / "again")
        self.assertEqual(graphics_inputs.verify_receipt(receipt, again)["policy_sha256"], POLICY_A)

    def test_a_runtime_built_under_another_policy_is_refused(self) -> None:
        receipt = built_in(prepared(self.root / "a", policy=POLICY_A), self.root / "a.json")
        other = prepared(self.root / "b", policy=POLICY_B)
        with self.refused("other prepared inputs: preparation policy") as refused:
            graphics_inputs.verify_receipt(receipt, other)
        message = str(refused.exception)
        self.assertIn(POLICY_A[:12], message)
        self.assertIn(POLICY_B[:12], message)
        self.assertNotIn("inventory", message)

    def test_a_changed_toolchain_with_the_same_base_is_refused(self) -> None:
        receipt = built_in(prepared(self.root / "a"), self.root / "a.json")
        newer = prepared(self.root / "b", builder="gcc\t15.3.0-1\nmeson\t1.9.1-1\n")
        with self.refused("builder package inventory") as refused:
            graphics_inputs.verify_receipt(receipt, newer)
        self.assertNotIn("base package inventory", str(refused.exception))
        self.assertNotIn("preparation policy", str(refused.exception))

    def test_a_changed_base_with_the_same_toolchain_is_refused(self) -> None:
        receipt = built_in(prepared(self.root / "a"), self.root / "a.json")
        newer = prepared(self.root / "b", base="glibc\t2.43-1\nmesa\t25.2.1-1\n")
        with self.refused("base package inventory") as refused:
            graphics_inputs.verify_receipt(receipt, newer)
        self.assertNotIn("builder package inventory", str(refused.exception))
        self.assertNotIn("preparation policy", str(refused.exception))

    def test_every_difference_is_named(self) -> None:
        receipt = built_in(prepared(self.root / "a"), self.root / "a.json")
        newer = prepared(
            self.root / "b", policy=POLICY_B, builder="gcc\t16-1\n", base="glibc\t3-1\n"
        )
        with self.refused(
            "preparation policy .*builder package inventory .*base package inventory"
        ):
            graphics_inputs.verify_receipt(receipt, newer)

    def test_a_receipt_without_the_binding_is_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        for name, value in (("an old receipt", SOURCE_RECEIPT), ("a list", []), ("a number", 7)):
            with self.subTest(name):
                receipt = self.root / "old.json"
                receipt.write_text(json.dumps(value))
                with self.refused("records no prepared roots"):
                    graphics_inputs.verify_receipt(receipt, inputs)

    def test_a_receipt_whose_binding_was_altered_is_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        good = json.loads(built_in(inputs, self.root / "runtime.receipt.json").read_text())
        current = good["prepared_roots"]
        cases = {
            "another policy": ({**current, "policy_sha256": POLICY_B}, "preparation policy"),
            "another toolchain": ({**current, "builder_packages_sha256": "cd" * 32}, "builder"),
            "another base": ({**current, "base_packages_sha256": "ef" * 32}, "base"),
            "a truncated digest": ({**current, "policy_sha256": POLICY_A[:-1]}, "not exactly"),
            "an upper-case digest": ({**current, "policy_sha256": POLICY_A.upper()}, "not exactly"),
            "a digest that is no string": ({**current, "policy_sha256": 5}, "not exactly"),
            "a field missing": (
                {k: v for k, v in current.items() if k != "base_packages_sha256"},
                "not exactly",
            ),
            "an extra field": ({**current, "extra": POLICY_A}, "not exactly"),
            "no object": ("x", "not exactly"),
            "nothing": (None, "not exactly"),
        }
        for name, (value, message) in cases.items():
            with self.subTest(name):
                altered = self.root / "altered.json"
                altered.write_text(json.dumps({**good, "prepared_roots": value}))
                with self.refused(message):
                    graphics_inputs.verify_receipt(altered, inputs)

    def test_the_binding_is_the_roots_as_they_were_before_the_build(self) -> None:
        """The identity is taken first: inputs prepared again during the build leave it bound to the old."""
        inputs = prepared(self.root / "inputs")
        status, _, _ = run_main("--inputs", inputs, "--write-identity", self.root / "identity.json")
        self.assertEqual(status, 0)
        shutil.rmtree(inputs)
        prepared(inputs, builder="gcc\t16-1\n")
        receipt = self.root / "runtime.receipt.json"
        receipt.write_text(json.dumps(SOURCE_RECEIPT))
        status, _, _ = run_main("--bind", receipt, "--identity", self.root / "identity.json")
        self.assertEqual(status, 0)
        status, _, error = run_main("--verify", receipt, "--inputs", inputs)
        self.assertEqual(status, 1)
        self.assertIn("builder package inventory", error)


class CommandLine(Case):
    def test_a_runtime_is_bound_and_verified_through_the_command_line(self) -> None:
        inputs = prepared(self.root / "inputs")
        identity = self.root / "identity.json"
        receipt = self.root / "runtime.receipt.json"
        receipt.write_text(json.dumps(SOURCE_RECEIPT))
        self.assertEqual(run_main("--inputs", inputs, "--write-identity", identity)[0], 0)
        self.assertEqual(
            json.loads(identity.read_text()), graphics_inputs.prepared_identity(inputs)
        )
        self.assertEqual(run_main("--bind", receipt, "--identity", identity)[0], 0)
        status, out, _ = run_main("--verify", receipt, "--inputs", inputs)
        self.assertEqual(status, 0)
        self.assertIn("built against the prepared inputs", out)

    def test_another_policys_inputs_refuse_the_runtime_with_a_status_and_a_message(self) -> None:
        receipt = built_in(prepared(self.root / "a", policy=POLICY_A), self.root / "a.json")
        other = prepared(self.root / "b", policy=POLICY_B)
        status, out, error = run_main("--verify", receipt, "--inputs", other)
        self.assertEqual((status, out), (1, ""))
        self.assertIn("graphics_inputs.py: the graphics runtime was built against other", error)
        self.assertIn("preparation policy", error)

    def test_unreadable_files_and_missing_options_are_refused(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = self.root / "runtime.receipt.json"
        receipt.write_text(json.dumps(SOURCE_RECEIPT))
        self.assertEqual(run_main("--verify", self.root / "absent.json", "--inputs", inputs)[0], 1)
        self.assertEqual(run_main("--bind", receipt, "--identity", self.root / "absent")[0], 1)
        receipt.write_text("not json")
        self.assertEqual(run_main("--verify", receipt, "--inputs", inputs)[0], 1)
        self.assertEqual(run_main("--verify", receipt)[0], 2)
        self.assertEqual(run_main("--inputs", inputs)[0], 2)
        self.assertEqual(run_main("--bind", receipt)[0], 2)

    def test_an_identity_file_is_never_replaced(self) -> None:
        inputs = prepared(self.root / "inputs")
        identity = self.root / "identity.json"
        identity.write_text("kept")
        status, _, error = run_main("--inputs", inputs, "--write-identity", identity)
        self.assertEqual(status, 1)
        self.assertIn("File exists", error)
        self.assertEqual(identity.read_text(), "kept")


class Provenance(Case):
    """provenance.py records the binding it finds and refuses a runtime of other roots."""

    def record(self, inputs: Path, receipt: Path) -> Path:
        output = self.root / "provenance.json"
        sample = self.root / "build-inputs.json"
        if not sample.exists():
            with mock.patch.object(sys, "argv", ["provenance.py", "--sample-inputs", str(sample)]):
                record.main()
        arguments = ["provenance.py", "--inputs", inputs, "--root", self.root / "root"]
        arguments += ["--inputs-sample", sample, "--graphics-receipt", receipt, "--output", output]
        with mock.patch.object(sys, "argv", [str(argument) for argument in arguments]):
            record.main()
        return output

    def test_the_record_carries_the_binding_of_the_receipt_it_names(self) -> None:
        inputs = prepared(self.root / "inputs")
        output = self.record(inputs, built_in(inputs, self.root / "runtime.receipt.json"))
        recorded = json.loads(output.read_text())
        self.assertEqual(recorded[BOUND], graphics_inputs.prepared_identity(inputs))
        graphics_inputs.check_provenance(recorded)

    def test_a_runtime_built_in_other_roots_is_refused_and_nothing_is_recorded(self) -> None:
        built = built_in(prepared(self.root / "a"), self.root / "runtime.receipt.json")
        cases = {
            "preparation policy": prepared(self.root / "policy", policy=POLICY_B),
            "builder package inventory": prepared(self.root / "toolchain", builder="gcc\t16-1\n"),
            "base package inventory": prepared(self.root / "base", base="glibc\t3-1\n"),
        }
        for name, inputs in cases.items():
            with self.subTest(name), self.assertRaisesRegex(SystemExit, f"provenance.py: .*{name}"):
                self.record(inputs, built)
            self.assertFalse((self.root / "provenance.json").exists())

    def test_a_receipt_without_the_binding_is_refused_and_nothing_is_recorded(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = self.root / "runtime.receipt.json"
        receipt.write_text(json.dumps(SOURCE_RECEIPT))
        with self.assertRaisesRegex(SystemExit, "records no prepared roots"):
            self.record(inputs, receipt)
        self.assertFalse((self.root / "provenance.json").exists())

    def test_the_digest_and_the_binding_are_those_of_one_reading_of_the_receipt(self) -> None:
        inputs = prepared(self.root / "inputs")
        receipt = built_in(inputs, self.root / "runtime.receipt.json")
        recorded = json.loads(self.record(inputs, receipt).read_text())
        self.assertEqual(
            recorded["vulkan_runtime_receipt_sha256"],
            hashlib.sha256(receipt.read_bytes()).hexdigest(),
        )


class ProvenanceRecord(Case):
    """What a later verifier checks from the provenance alone."""

    def good(self) -> dict:
        inputs = prepared(self.root / "inputs")
        return {
            **json.loads((inputs / "inputs.json").read_text()),
            BOUND: graphics_inputs.prepared_identity(inputs),
        }

    def test_a_record_that_binds_its_own_inputs_is_accepted(self) -> None:
        graphics_inputs.check_provenance(self.good())

    def test_every_difference_between_the_binding_and_the_recorded_inputs_is_refused(self) -> None:
        def payload(provenance: dict, name: str) -> dict:
            return next(entry for entry in provenance["payloads"] if entry["file"] == name)

        cases = {
            "the policy": (lambda p: p.update(policy_sha256=POLICY_B), "preparation policy"),
            "the builder inventory": (
                lambda p: payload(p, "builder.packages.tsv").update(sha256="12" * 32),
                "builder package inventory",
            ),
            "the base inventory": (
                lambda p: payload(p, "base.packages.tsv").update(sha256="34" * 32),
                "base package inventory",
            ),
            "the bound policy": (
                lambda p: p[BOUND].update(policy_sha256=POLICY_B),
                "preparation policy",
            ),
            "the bound toolchain": (
                lambda p: p[BOUND].update(builder_packages_sha256="56" * 32),
                "builder package inventory",
            ),
            "the bound base": (
                lambda p: p[BOUND].update(base_packages_sha256="78" * 32),
                "base package inventory",
            ),
            "a missing binding": (lambda p: p.pop(BOUND), "records no prepared roots"),
            "an empty binding": (lambda p: p.update({BOUND: None}), "records no prepared roots"),
            "a binding of one digest": (
                lambda p: p.update({BOUND: {"policy_sha256": POLICY_A}}),
                "not exactly",
            ),
            "a record without the inventories": (
                lambda p: p.update(payloads=[]),
                "builder.packages.tsv 0 times",
            ),
            "a record without payloads": (lambda p: p.pop("payloads"), "lists no payloads"),
        }
        for name, (change, message) in cases.items():
            with self.subTest(name):
                provenance = self.good()
                change(provenance)
                with self.refused(message):
                    graphics_inputs.check_provenance(provenance)


def failure(context: unittest.TestCase, needle: str):
    return context.assertRaisesRegex(SystemExit, needle)


class Release(unittest.TestCase):
    """The publisher and the verifier of a release compare the binding the provenance records."""

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.fixture = fx.Fixture(self.root)
        self.repo = self.fixture.repo

    def candidate_with(self, change) -> None:
        """Replace the candidate's provenance by one `change` altered, and its sums."""
        provenance = self.fixture.provenance()
        change(provenance)
        path = self.fixture.candidate / "common/provenance.json"
        path.write_text(json.dumps(provenance, indent=2) + "\n")
        self.fixture.sum(self.fixture.candidate)

    def rebind(self, release: Path) -> None:
        manifest = json.loads((release / "release-manifest.json").read_text())
        for entry in manifest["inventory"]:
            path = release / entry["path"]
            entry.update(size=path.stat().st_size, sha256=image_release.sha256_file(path))
        (release / "release-manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n"
        )

    @staticmethod
    def cases() -> dict:
        def payload(provenance: dict, name: str) -> dict:
            return next(entry for entry in provenance["payloads"] if entry["file"] == name)

        return {
            "a runtime built under another policy": (
                lambda p: p[BOUND].update(policy_sha256="9a" * 32),
                "preparation policy",
            ),
            "a runtime built with another toolchain": (
                lambda p: p[BOUND].update(builder_packages_sha256="9b" * 32),
                "builder package inventory",
            ),
            "a runtime built on another base": (
                lambda p: p[BOUND].update(base_packages_sha256="9c" * 32),
                "base package inventory",
            ),
            "a record of other prepared inputs": (
                lambda p: p.update(policy_sha256="9d" * 32),
                "preparation policy",
            ),
            "another recorded toolchain": (
                lambda p: payload(p, "builder.packages.tsv").update(sha256="9e" * 32),
                "builder package inventory",
            ),
            "another recorded base": (
                lambda p: payload(p, "base.packages.tsv").update(sha256="9f" * 32),
                "base package inventory",
            ),
            "no recorded toolchain": (
                lambda p: p.update(
                    payloads=[e for e in p["payloads"] if e["file"] != "builder.packages.tsv"]
                ),
                "builder.packages.tsv 0 times",
            ),
            "a repeated base": (
                lambda p: p["payloads"].append(dict(payload(p, "base.packages.tsv"))),
                "base.packages.tsv 2 times",
            ),
            "no binding": (lambda p: p.pop(BOUND), "records no prepared roots"),
            "a binding of one digest": (
                lambda p: p.update({BOUND: {"policy_sha256": "9a" * 32}}),
                "not exactly",
            ),
        }

    def test_a_candidate_whose_runtime_matches_its_inputs_is_published_and_verified(self) -> None:
        release = self.fixture.publish()
        provenance = json.loads((release / "inventory/provenance.json").read_text())
        self.assertEqual(provenance[BOUND]["policy_sha256"], provenance["policy_sha256"])
        image_release.verify_release(release, self.repo)

    def test_the_publisher_refuses_a_runtime_bound_to_other_inputs(self) -> None:
        for name, (change, message) in self.cases().items():
            with self.subTest(name):
                self.candidate_with(change)
                # The publisher's own check, before the image is copied: not the verifier's after it.
                with failure(self, f"^Deckarium image release: (?!invalid release).*{message}"):
                    self.fixture.publish(release_id="x-" + "".join(filter(str.isalnum, name)))
        released = self.fixture.release_root
        self.assertEqual(list(released.iterdir()) if released.exists() else [], [])

    def test_the_verifier_refuses_a_release_whose_provenance_binds_another_runtime(self) -> None:
        release = self.fixture.publish()
        path = release / "inventory/provenance.json"
        original = path.read_bytes()
        for name, (change, message) in self.cases().items():
            with self.subTest(name):
                provenance = json.loads(original)
                change(provenance)
                path.write_text(json.dumps(provenance, indent=2, sort_keys=True) + "\n")
                self.rebind(release)
                with failure(self, f"invalid release graphics provenance: .*{message}"):
                    image_release.verify_release(release, self.repo)
                path.write_bytes(original)
                self.rebind(release)
        image_release.verify_release(release, self.repo)

    def test_a_release_before_the_arch_image_has_no_such_record(self) -> None:
        release, _ = self.fixture.debian_release(self.fixture.publish())
        path = release / "inventory/provenance.json"
        provenance = json.loads(path.read_text())
        for key in (BOUND, "payloads"):
            provenance.pop(key)
        path.write_text(json.dumps(provenance, indent=2, sort_keys=True) + "\n")
        self.rebind(release)
        manifest = image_release.load_manifest(release)
        self.assertLess(manifest["schema_version"], image_release.ARCH_SCHEMA)
        fx.write(
            self.repo,
            image_release.DESCRIPTOR,
            self.fixture.descriptor_text(
                manifest, image_release.sha256_file(release / image_release.MANIFEST)
            ),
        )
        fx.commit(self.repo, "accept the Debian release")
        image_release.verify_release(
            release, self.repo, descriptor=self.repo / image_release.DESCRIPTOR
        )


class BuildScript(unittest.TestCase):
    """build.sh, run on a copy of its directory with stubs for what needs a build host."""

    def setUp(self) -> None:
        if os.geteuid() == 0:
            self.skipTest("build.sh refuses to run as root")
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        producer = self.root / "tree/tools/rootfs/steam-x86_64"
        producer.mkdir(parents=True)
        shutil.copy(ROOT / "tools/rootfs/producer.sh", producer.parent / "producer.sh")
        for name in ("build.sh", "graphics_inputs.py"):
            shutil.copy(PRODUCER / name, producer / name)
        (producer / "prepare-inputs.py").write_text("raise SystemExit(0)\n")
        # The package stage's output check: it passes unless a test lays a refusal in that folder.
        (producer / "rebuilt_packages.py").write_text(
            "import pathlib, sys\n"
            'refusal = pathlib.Path(sys.argv[sys.argv.index("--packages") + 1]) / "refusal"\n'
            "sys.exit(refusal.read_text() if refusal.exists() else 0)\n"
        )
        (self.root / "packages").mkdir()
        stubs = self.root / "bin"
        stubs.mkdir()
        scripts = {
            "uname": 'case "$1" in -m) echo x86_64 ;; *) echo Linux ;; esac\n',
            "sudo": "exit 0\n",
            "mkfs.erofs": "exit 0\n",
            "fsck.erofs": "exit 0\n",
            "unshare": "exit 0\n",
            "zstd": "exit 0\n",
        }
        for name, body in scripts.items():
            (stubs / name).write_text("#!/bin/sh\n" + body)
            (stubs / name).chmod(0o755)
        self.build = producer / "build.sh"
        self.environment = {**os.environ, "PATH": f"{stubs}{os.pathsep}{os.environ['PATH']}"}

    def run_build(self, inputs: Path, graphics: Path) -> subprocess.CompletedProcess:
        return subprocess.run(
            [
                "bash",
                str(self.build),
                "--inputs",
                str(inputs),
                "--graphics",
                str(graphics),
                "--packages",
                str(self.root / "packages"),
                "--work",
                str(self.root / "work"),
                "--output-dir",
                str(self.root / "out"),
            ],
            env=self.environment,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=60,
            check=False,
        )

    def graphics(self, receipt_inputs: Path, i386_inputs: Path | None = None) -> Path:
        graphics = self.root / "graphics"
        for name, inputs in (
            ("runtime", receipt_inputs),
            ("runtime-i386", i386_inputs or receipt_inputs),
        ):
            (graphics / name).mkdir(parents=True)
            built_in(inputs, graphics / f"{name}.receipt.json")
        return graphics

    def test_the_import_is_refused_before_any_work_when_the_roots_differ(self) -> None:
        graphics = self.graphics(prepared(self.root / "a", policy=POLICY_A))
        current = prepared(self.root / "b", policy=POLICY_B, builder="gcc\t16-1\n")
        result = self.run_build(current, graphics)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("built against other prepared inputs", result.stderr)
        self.assertIn("preparation policy", result.stderr)
        self.assertIn("builder package inventory", result.stderr)
        self.assertFalse((self.root / "work").exists())
        self.assertFalse((self.root / "out").exists())

    def test_a_runtime_built_in_the_prepared_roots_passes_the_gate(self) -> None:
        inputs = prepared(self.root / "a")
        result = self.run_build(inputs, self.graphics(inputs))
        self.assertNotIn("built against other prepared inputs", result.stderr)
        # The stubbed tree has no provenance.py: the build got past the gate to the step that needs it.
        self.assertTrue((self.root / "work").is_dir())
        self.assertIn("provenance.py", result.stderr)

    def test_a_runtime_of_an_older_graphics_build_is_refused(self) -> None:
        inputs = prepared(self.root / "a")
        graphics = self.graphics(inputs)
        for name in ("runtime", "runtime-i386"):
            with self.subTest(name):
                receipt = graphics / f"{name}.receipt.json"
                bound = receipt.read_text()
                receipt.unlink()
                receipt.write_text(json.dumps(SOURCE_RECEIPT))
                result = self.run_build(inputs, graphics)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("records no prepared roots", result.stderr)
                self.assertFalse((self.root / "work").exists())
                receipt.write_text(bound)

    def test_the_i386_runtime_is_bound_to_the_same_roots(self) -> None:
        current = prepared(self.root / "b")
        graphics = self.graphics(current, prepared(self.root / "a", builder="gcc\t16-1\n"))
        result = self.run_build(current, graphics)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("builder package inventory", result.stderr)
        self.assertFalse((self.root / "work").exists())

    def test_a_package_stage_output_that_does_not_hold_stops_the_build_before_any_work(
        self,
    ) -> None:
        inputs = prepared(self.root / "a")
        (self.root / "packages/refusal").write_text(
            "the table changed since the packages were built"
        )
        result = self.run_build(inputs, self.graphics(inputs))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("the table changed since the packages were built", result.stderr)
        self.assertFalse((self.root / "work").exists())
        self.assertFalse((self.root / "out").exists())

    def test_the_image_build_needs_both_runtimes(self) -> None:
        inputs = prepared(self.root / "a")
        graphics = self.graphics(inputs)
        for name in ("runtime", "runtime-i386"):
            with self.subTest(name):
                (graphics / name).rmdir()
                result = self.run_build(inputs, graphics)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"no guest graphics runtime in {graphics}: {name}", result.stderr)
                self.assertFalse((self.root / "work").exists())
                (graphics / name).mkdir()


class Scripts(unittest.TestCase):
    """The order of the steps in the scripts, which only a build host runs whole."""

    def test_the_graphics_build_takes_its_identity_before_it_extracts_a_root(self) -> None:
        script = (PRODUCER / "build-graphics.sh").read_text()
        identity = script.index('graphics_inputs.py" --inputs "$inputs" --write-identity')
        self.assertLess(script.index('prepare-inputs.py" --root "$inputs" --verify'), identity)
        self.assertLess(identity, script.index('"$inputs/builder.tar.zst"'))
        self.assertLess(identity, script.index('"$inputs/base.tar.zst"'))

    def test_the_graphics_build_binds_the_receipt_it_publishes(self) -> None:
        script = (PRODUCER / "build-graphics.sh").read_text()
        bind = script.index(
            'sudo -n python3 -B "$here/graphics_inputs.py" --bind "$stage/runtime.receipt.json"'
        )
        self.assertIn('--identity "$work_dir/prepared-roots.json"', script[bind : bind + 200])
        self.assertLess(script.index("--measure-graphics"), bind)
        self.assertLess(bind, script.index("--verify-graphics"))
        self.assertLess(bind, script.index('producer_publish "$stage" "$output"'))

    def test_the_image_build_checks_the_roots_before_it_extracts_or_imports(self) -> None:
        script = (PRODUCER / "build.sh").read_text()
        gate = script.index(
            'graphics_inputs.py" --inputs "$inputs" --verify "$graphics/runtime.receipt.json"'
        )
        i386_gate = script.index(
            'graphics_inputs.py" --inputs "$inputs" --verify "$graphics/runtime-i386.receipt.json"'
        )
        for later in (
            'mkdir -p "$work_dir"',
            "--sample-inputs",
            "tar --zstd --xattrs --xattrs-include='*' --numeric-owner -xf \"$inputs/base.tar.zst\"",
            "install-runtime.py",
            'provenance.py" --inputs',
        ):
            self.assertLess(gate, script.index(later), later)
            self.assertLess(i386_gate, script.index(later), later)
        self.assertLess(script.index('prepare-inputs.py" --root "$inputs" --verify'), gate)
        # The i386 runtime needs files of the x86-64 one.
        self.assertLess(script.index("--architecture amd64"), script.index("--architecture i386"))


if __name__ == "__main__":
    unittest.main()
