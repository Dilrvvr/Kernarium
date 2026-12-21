#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A device build refuses a packaged runtime that is not from the commit it builds.

scripts/stamp-packaged-runtime.py writes PackagedFrom.json into every framework
slice a package holds, and scripts/check-packaged-runtime.py reads it back from
the frameworks of a built application. Each case builds a synthetic Git
repository that holds one file of each kind of input, packages frameworks from
it with the real stamping script, embeds them in a synthetic application, then
changes one thing and runs the real check. The "Check packaged runtime" build
phase of Andarium is run from its own text: a device build runs the check, an
archive refuses what an override would let a build carry, and a Simulator build
does not start it. BuildPhaseCase is the same test for Deckarium's project, which
Deckarium's own tooling tests run.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
CHECK = REPOSITORY / "scripts/check-packaged-runtime.py"
STAMP = REPOSITORY / "scripts/stamp-packaged-runtime.py"
sys.path.insert(0, str(REPOSITORY / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402
import test_package_framework_signatures as packaging  # noqa: E402

RUNTIME = "KRuntime_X86_64_6_18_4K"
GRAPHICS = ("MesaEGL", "MesaGallium", "KosmicKrisp")
FRAMEWORKS = (RUNTIME, *GRAPHICS)
ARGUMENTS = "--runtimes x86_64 --sdk device"
REPACKAGE = f"{record.PACKAGING_SCRIPT} {ARGUMENTS}"
# One tracked file of each kind of input, and files that no runtime is made of.
INPUT_FILE = "darwin/cpu/x86_64/cpu_state.hpp"
LINKED_FILES = (
    INPUT_FILE,
    "Kernarium/Runtime/KernariumRuntime.mm",
    "CMakeLists.txt",
    "kernel/common/abi/darwin_uml_abi.h",
)
OTHER_INPUTS = (
    "dependencies/manifest.tsv",
    "dependencies/patches/mesa/series.tsv",
    "Kernarium/scripts/package-ios-frameworks.sh",
)
NOT_INPUTS = (
    "darwin/README.md",
    "darwin/cpu/x86_64/README.md",
    "darwin/app/macos/main.mm",
    "Andarium/Andarium/App.swift",
    "docs/guide.md",
    "tools/rootfs/producer.sh",
)


def git(repo: Path, *arguments: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repo), *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
    ).stdout


def write(repo: Path, relative: str, text: str) -> None:
    path = repo / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def commit(repo: Path, message: str) -> str:
    git(repo, "add", "-A")
    git(
        repo,
        "-c",
        "user.name=Fixture",
        "-c",
        "user.email=fixture@example.invalid",
        "commit",
        "-q",
        "-m",
        message,
    )
    return git(repo, "rev-parse", "HEAD").strip()


def clean_environment() -> dict[str, str]:
    return {k: v for k, v in os.environ.items() if k != record.OVERRIDE_ENV}


class RuntimeFixture:
    """A repository, a build tree that links a runtime, a package stage and a built application."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.repo = root / "repo"
        self.repo.mkdir()
        git(self.repo, "init", "-q", ".")
        for relative in (*LINKED_FILES, *OTHER_INPUTS, *NOT_INPUTS):
            write(self.repo, relative, f"// {relative}\n")
        self.first = commit(self.repo, "the inputs")
        self.stage = root / "stage"
        self.tree = root / "tree"
        self.app = root / "Fixture.app"

    def link(self) -> Path:
        """The runtime of a build tree, linked now."""
        framework = self.tree / f"{RUNTIME}.framework"
        framework.mkdir(parents=True, exist_ok=True)
        (framework / RUNTIME).write_bytes(b"linked runtime\n")
        return framework

    def package(
        self, arguments: str = ARGUMENTS, repository: Path | None = None
    ) -> subprocess.CompletedProcess:
        """The packaging step's stamping, over fresh frameworks of both SDKs."""
        shutil.rmtree(self.stage, ignore_errors=True)
        for name in FRAMEWORKS:
            for slice_name in ("ios-arm64", "ios-arm64-simulator"):
                framework = self.stage / f"{name}.xcframework" / slice_name / f"{name}.framework"
                framework.mkdir(parents=True)
                (framework / name).write_bytes(f"binary of {name}\n".encode())
                (framework / "Info.plist").write_bytes(b"<plist/>\n")
        return self.stamp(self.link(), arguments, repository)

    def stamp(
        self, linked: Path, arguments: str = ARGUMENTS, repository: Path | None = None
    ) -> subprocess.CompletedProcess:
        """The stamping step over the stage, with the given runtime framework as the linked one."""
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(STAMP),
                "--repository",
                str(repository or self.repo),
                "--stage",
                str(self.stage),
                "--linked",
                str(linked),
                "--arguments",
                arguments,
            ],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            env=clean_environment(),
            timeout=120,
        )

    def embed(self, names: tuple[str, ...] = FRAMEWORKS) -> None:
        """What Xcode embeds: the device slice of each packaged framework."""
        shutil.rmtree(self.app, ignore_errors=True)
        (self.app / "Frameworks").mkdir(parents=True)
        for name in names:
            source = self.stage / f"{name}.xcframework/ios-arm64/{name}.framework"
            shutil.copytree(source, self.app / "Frameworks" / f"{name}.framework")

    def embed_without_a_record(self, names: tuple[str, ...]) -> None:
        shutil.rmtree(self.app, ignore_errors=True)
        for name in names:
            framework = self.app / "Frameworks" / f"{name}.framework"
            framework.mkdir(parents=True)
            (framework / name).write_bytes(b"binary\n")

    def packaged_and_embedded(self) -> None:
        result = self.package()
        assert result.returncode == 0, result.stderr
        self.embed()

    def stamp_of(self, name: str = RUNTIME) -> dict:
        return json.loads(
            (self.app / "Frameworks" / f"{name}.framework" / record.STAMP_NAME).read_text()
        )

    def check(
        self,
        *arguments: str,
        override: str | None = None,
        action: str | None = None,
    ) -> subprocess.CompletedProcess:
        environment = clean_environment()
        if override is not None:
            environment[record.OVERRIDE_ENV] = override
        options = ["--action", action] if action else []
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(CHECK),
                "--repository",
                str(self.repo),
                "--app",
                str(self.app),
                *options,
                *arguments,
            ],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            env=environment,
            timeout=120,
        )


class RuntimeCase(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="packaged-runtime.")))
        self.fixture = RuntimeFixture(self.root)
        self.fixture.packaged_and_embedded()

    def assert_stale(self, result: subprocess.CompletedProcess, *parts: str) -> None:
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("error: the packaged runtime in Fixture.app is stale", result.stderr)
        for part in parts:
            self.assertIn(part, result.stderr)

    def edit_input(self, text: str = "changed", relative: str = INPUT_FILE) -> str:
        write(self.fixture.repo, relative, f"// {text}\n")
        return commit(self.fixture.repo, f"change {relative}")


class StampTests(RuntimeCase):
    def test_every_slice_of_every_framework_records_the_commit_and_the_state_of_the_inputs(
        self,
    ) -> None:
        stamps = sorted(self.fixture.stage.glob(f"*.xcframework/*/*.framework/{record.STAMP_NAME}"))
        self.assertEqual(len(stamps), 2 * len(FRAMEWORKS))
        for path in stamps:
            data = json.loads(path.read_text())
            with self.subTest(path.relative_to(self.fixture.stage).as_posix()):
                self.assertEqual(data["format"], record.STAMP_FORMAT)
                self.assertEqual(data["commit"], self.fixture.first)
                self.assertEqual(data["dirty"], [])
                self.assertEqual(data["dirty_count"], 0)
                self.assertEqual(data["behind"], [])
                self.assertEqual(data["arguments"], ARGUMENTS)
                self.assertEqual(data["framework"], path.parent.name.removesuffix(".framework"))
                self.assertRegex(data["packaged_at"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")

    def test_the_binaries_and_the_plists_are_left_as_they_were(self) -> None:
        for name in FRAMEWORKS:
            framework = self.fixture.stage / f"{name}.xcframework/ios-arm64/{name}.framework"
            self.assertEqual((framework / name).read_bytes(), f"binary of {name}\n".encode())
            self.assertEqual((framework / "Info.plist").read_bytes(), b"<plist/>\n")
            self.assertEqual(
                sorted(path.name for path in framework.iterdir()),
                sorted([name, "Info.plist", record.STAMP_NAME]),
            )

    def test_a_package_with_uncommitted_inputs_says_so_and_still_publishes(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// not committed\n")
        write(self.fixture.repo, "darwin/new_file.cpp", "// not added\n")
        result = self.fixture.package()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("2 runtime input files have uncommitted changes", result.stderr)
        self.assertIn("a device build of an application refuses this runtime", result.stderr)
        self.fixture.embed()
        stamp = self.fixture.stamp_of()
        self.assertEqual(stamp["dirty_count"], 2)
        self.assertEqual(stamp["dirty"], ["darwin/cpu/x86_64/cpu_state.hpp", "darwin/new_file.cpp"])

    def test_a_package_outside_a_git_work_tree_records_no_commit(self) -> None:
        loose = self.root / "loose"
        loose.mkdir()
        result = self.fixture.package(repository=loose)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("not a Git work tree", result.stderr)
        self.fixture.embed()
        self.assertIsNone(self.fixture.stamp_of()["commit"])

    def test_a_runtime_linked_before_an_input_changed_is_recorded_as_behind(self) -> None:
        # Packaging without building again: the inputs are newer than the linked binary.
        framework = self.fixture.link()
        past = time.time() - 3600
        os.utime(framework / RUNTIME, (past, past))
        result = self.fixture.stamp(framework)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("the runtime was linked before", result.stderr)
        self.assertIn(INPUT_FILE, result.stderr)
        self.fixture.embed()
        behind = self.fixture.stamp_of()["behind"]
        self.assertEqual(behind, sorted(LINKED_FILES))
        # Only what the runtime links counts: not a pin of a prefix, nor the packaging script.
        for relative in OTHER_INPUTS + NOT_INPUTS:
            self.assertNotIn(relative, behind)

    def test_a_runtime_linked_after_its_inputs_is_not_behind(self) -> None:
        self.assertEqual(self.fixture.stamp_of()["behind"], [])
        # The same after an input is edited, once the runtime is linked again.
        write(self.fixture.repo, INPUT_FILE, "// edited\n")
        framework = self.fixture.link()
        future = time.time() + 60
        os.utime(framework / RUNTIME, (future, future))
        result = self.fixture.stamp(framework)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.fixture.embed()
        self.assertEqual(self.fixture.stamp_of()["behind"], [])

    def test_a_stage_with_no_framework_is_an_error(self) -> None:
        shutil.rmtree(self.fixture.stage)
        self.fixture.stage.mkdir()
        result = self.fixture.stamp(self.fixture.link())
        self.assertEqual(result.returncode, 1)
        self.assertIn("no framework below", result.stderr)


class CheckTests(RuntimeCase):
    def test_a_runtime_packaged_at_this_commit_passes(self) -> None:
        result = self.fixture.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertIn(
            f"{len(FRAMEWORKS)} frameworks in Fixture.app were packaged at {self.fixture.first[:12]}",
            result.stdout,
        )

    def test_an_older_commit_with_changed_inputs_fails_and_says_how_to_package_again(self) -> None:
        for relative in (*LINKED_FILES, *OTHER_INPUTS):
            with self.subTest(relative):
                self.fixture.packaged_and_embedded()
                packaged = git(self.fixture.repo, "rev-parse", "HEAD").strip()
                self.edit_input("edited", relative)
                result = self.fixture.check()
                self.assert_stale(
                    result,
                    ", ".join(sorted(FRAMEWORKS)),
                    "1 runtime input files changed since " + packaged[:12],
                    relative,
                    f"Build the runtime again and package it again: {REPACKAGE}",
                )
                # One finding for the four frameworks that share the reason, in one line.
                errors = [line for line in result.stderr.splitlines() if line.startswith("error:")]
                self.assertEqual(len(errors), 2, errors)  # the finding, and how to go on anyway

    def test_an_older_commit_with_unchanged_inputs_passes(self) -> None:
        for relative in NOT_INPUTS:
            self.edit_input("not an input", relative)
        result = self.fixture.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")

    def test_an_input_changed_and_changed_back_passes(self) -> None:
        original = (self.fixture.repo / INPUT_FILE).read_text()
        self.edit_input("detour")
        self.assertEqual(self.fixture.check().returncode, 1)
        write(self.fixture.repo, INPUT_FILE, original)
        commit(self.fixture.repo, "back")
        result = self.fixture.check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_uncommitted_inputs_fail(self) -> None:
        for what in ("a tracked file changed", "a file added", "a tracked file deleted"):
            with self.subTest(what):
                if what == "a tracked file changed":
                    write(self.fixture.repo, INPUT_FILE, "// uncommitted\n")
                elif what == "a file added":
                    write(self.fixture.repo, "darwin/new_file.cpp", "// new\n")
                else:
                    (self.fixture.repo / INPUT_FILE).unlink()
                result = self.fixture.check()
                self.assert_stale(result, "1 runtime input files have uncommitted changes")
                git(self.fixture.repo, "reset", "-q", "--hard")
                git(self.fixture.repo, "clean", "-q", "-fd")
                self.assertEqual(self.fixture.check().returncode, 0)

    def test_uncommitted_files_that_are_no_input_pass(self) -> None:
        write(self.fixture.repo, "docs/draft.md", "# draft\n")
        write(self.fixture.repo, "Andarium/Andarium/App.swift", "// edited\n")
        write(self.fixture.repo, "darwin/README.md", "# edited\n")
        self.assertEqual(self.fixture.check().returncode, 0)

    def test_a_package_made_with_uncommitted_inputs_fails_whatever_the_tree_is_now(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// not committed\n")
        self.assertEqual(self.fixture.package().returncode, 0)
        self.fixture.embed()
        git(
            self.fixture.repo, "checkout", "-q", "--", INPUT_FILE
        )  # clean again, at the same commit
        result = self.fixture.check()
        self.assert_stale(result, "it was packaged with 1 uncommitted input files", INPUT_FILE)

    def test_a_package_made_without_building_again_fails(self) -> None:
        framework = self.fixture.link()
        past = time.time() - 3600
        os.utime(framework / RUNTIME, (past, past))
        self.assertEqual(self.fixture.stamp(framework).returncode, 0)
        self.fixture.embed()
        result = self.fixture.check()
        self.assert_stale(
            result, "its runtime was linked before", "(packaged without building again)"
        )

    def test_a_framework_without_a_record_fails_and_says_how_to_package_again(self) -> None:
        (self.fixture.app / "Frameworks" / f"{RUNTIME}.framework" / record.STAMP_NAME).unlink()
        result = self.fixture.check()
        self.assert_stale(
            result,
            RUNTIME,
            f"it has no {record.STAMP_NAME}: it was packaged before the record existed",
            f"Build the runtime again and package it again: {record.PACKAGING_SCRIPT} --runtimes x86_64",
        )
        # The frameworks that have one are current: they are a finding of their own, or none.
        self.assertNotIn("MesaEGL", result.stderr)

    def test_the_hint_names_the_runtime_the_frameworks_belong_to(self) -> None:
        for names, command in (
            (("KRuntime_Android_6_18_4K", "MesaEGL"), " --runtimes android"),
            (("KRuntime_6_18_4K",), ""),
        ):
            with self.subTest(names):
                self.fixture.embed_without_a_record(names)
                result = self.fixture.check()
                self.assert_stale(result, f"package it again: {record.PACKAGING_SCRIPT}{command}\n")

    def test_a_record_without_a_commit_or_with_one_this_checkout_lacks_fails(self) -> None:
        stamp = self.fixture.app / "Frameworks" / f"{RUNTIME}.framework" / record.STAMP_NAME
        data = json.loads(stamp.read_text())
        for what, commit_id, reason in (
            ("none", None, "it records no commit"),
            (
                "unknown",
                "1" * 40,
                f"the commit {'1' * 12} it was packaged at is not in this repository",
            ),
            ("not a commit id", "HEAD", "it records no commit"),
        ):
            with self.subTest(what):
                stamp.write_text(json.dumps({**data, "commit": commit_id}))
                self.assert_stale(self.fixture.check(), reason)

    def test_an_unreadable_record_fails(self) -> None:
        stamp = self.fixture.app / "Frameworks" / f"{RUNTIME}.framework" / record.STAMP_NAME
        for text in ("{not json", "[]", json.dumps({"format": 99})):
            with self.subTest(text):
                stamp.write_text(text)
                self.assert_stale(self.fixture.check(), "PackagedFrom.json is")

    def test_a_check_outside_a_git_work_tree_fails(self) -> None:
        shutil.rmtree(self.fixture.repo / ".git")
        self.assert_stale(
            self.fixture.check(), "this is not a Git work tree, so there is no commit to compare"
        )

    def test_an_application_without_a_runtime_fails(self) -> None:
        shutil.rmtree(self.fixture.app / "Frameworks")
        result = self.fixture.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("embeds no packaged runtime framework", result.stderr)
        # A framework that the packaging script does not publish is not one.
        (self.fixture.app / "Frameworks" / "Other.framework").mkdir(parents=True)
        self.assertEqual(self.fixture.check().returncode, 1)

    def test_only_a_stale_framework_is_named(self) -> None:
        self.edit_input()
        self.fixture.package()
        # Embedded again from a package at the new commit, but one framework from the old one.
        old = self.fixture.app / "Frameworks" / "MesaEGL.framework" / record.STAMP_NAME
        data = json.loads(old.read_text())
        self.fixture.embed()
        stamp = self.fixture.app / "Frameworks" / "MesaEGL.framework" / record.STAMP_NAME
        stamp.write_text(json.dumps({**data, "framework": "MesaEGL"}))
        result = self.fixture.check()
        self.assert_stale(result, "MesaEGL: 1 runtime input files changed since")
        self.assertNotIn("MesaGallium", result.stderr)


class OverrideTests(RuntimeCase):
    def setUp(self) -> None:
        super().setUp()
        self.edit_input()

    def test_a_build_goes_on_with_a_reason_and_the_log_carries_the_finding(self) -> None:
        result = self.fixture.check(override="measuring the old runtime")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("error:", result.stderr)
        warnings = [line for line in result.stderr.splitlines() if line.startswith("warning:")]
        self.assertEqual(len(warnings), 1, warnings)
        self.assertIn(
            f"{record.OVERRIDE_ENV}='measuring the old runtime' lets this build embed it: "
            "the packaged runtime in Fixture.app is stale",
            warnings[0],
        )
        self.assertIn(INPUT_FILE, warnings[0])
        self.assertIn(REPACKAGE, warnings[0])

    def test_an_archive_never_takes_it(self) -> None:
        result = self.fixture.check(override="because", action="install")
        self.assert_stale(result, f"{record.OVERRIDE_ENV} does not apply to an archive")
        self.assertNotIn("warning:", result.stderr)

    def test_a_build_without_a_reason_or_with_zero_still_fails(self) -> None:
        for value in (None, "", "  ", "0"):
            with self.subTest(value):
                result = self.fixture.check(override=value)
                self.assert_stale(result, f"sets {record.OVERRIDE_ENV}=<why>")

    def test_the_option_does_what_the_environment_does(self) -> None:
        result = self.fixture.check("--override", "why")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"{record.OVERRIDE_ENV}='why'", result.stderr)

    def test_a_current_runtime_notes_the_override_changes_nothing(self) -> None:
        self.fixture.packaged_and_embedded()
        result = self.fixture.check(override="why")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("is set but nothing is stale", result.stdout)
        self.assertEqual(result.stderr, "")


class InputListTests(unittest.TestCase):
    def tracked(self, spec: str) -> list[str]:
        return subprocess.run(
            ["git", "-C", str(REPOSITORY), "ls-files", "-z", "--", spec],
            check=True,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
        ).stdout.split("\0")[:-1]

    def test_every_input_names_tracked_files_that_count(self) -> None:
        for item in record.INPUTS:
            with self.subTest(item.path):
                self.assertTrue(any(record.counts(name) for name in self.tracked(item.path)))
                self.assertTrue(item.why)

    def test_the_inputs_hold_the_paths_the_runtime_was_stale_in(self) -> None:
        # The runtime of three device builds missed these: the x86-64 engine, the runtime
        # framework's sources, the graphics libraries' patch series.
        names = set()
        for item in record.INPUTS:
            names.update(self.tracked(item.path))
        for relative in (
            "darwin/cpu/x86_64/code_page_registry.cpp",
            "Kernarium/Runtime/CMakeLists.txt",
            "dependencies/patches/mesa/series.tsv",
            "dependencies/patches/virglrenderer/series.tsv",
            "kernel/mainline-6.18/slices/x86_64/artifacts/accepted-4k.env",
            "kernel/mainline-6.18/artifacts/accepted-android-4k.env",
            "dependencies/patches/fex/series.tsv",
            record.PACKAGING_SCRIPT,
        ):
            with self.subTest(relative):
                self.assertIn(relative, names)

    def test_what_the_android_image_or_an_app_is_made_of_is_no_input(self) -> None:
        names = set()
        for item in record.INPUTS:
            names.update(name for name in self.tracked(item.path) if record.counts(name))
        for name in names:
            for prefix in ("android/", "tools/", "Andarium/", "docs/", "tests/", "Deckarium/"):
                self.assertFalse(name.startswith(prefix), name)

    def test_documentation_and_the_macos_application_do_not_count(self) -> None:
        self.assertFalse(record.counts("darwin/README.md"))
        self.assertFalse(record.counts("kernel/common/abi/README.md"))
        self.assertFalse(record.counts("darwin/app/macos/main.mm"))
        self.assertTrue(record.counts("darwin/cpu/x86_64/cpu_state.hpp"))
        self.assertTrue(record.counts("darwin/application/not_the_app.cpp"))

    def test_the_packaged_frameworks_are_recognised_by_name(self) -> None:
        for name in ("KRuntime_6_18_4K", RUNTIME, "KRuntime_Android_6_18_4K", *GRAPHICS):
            self.assertTrue(record.is_packaged_framework(name), name)
        for name in ("Lavapipe", "UmlArm64Aot"):
            self.assertTrue(record.is_packaged_framework(name), name)
        for name in ("GuestHostCore", "AndariumCore", "HostBattery"):
            self.assertFalse(record.is_packaged_framework(name), name)


def phase(project: Path) -> tuple[list, str]:
    """The build phases of the project's app target, and the text of the "Check packaged runtime"
    phase (the project's format is JSON with trailing commas)."""
    data = json.loads(re.sub(r",(\s*[}\]])", r"\1", project.read_text(encoding="utf-8")))
    found = []

    def walk(value) -> None:
        if isinstance(value, dict):
            phases = value.get("build-phases")
            if isinstance(phases, list) and any(
                isinstance(item, dict) and item.get("name") == "Check packaged runtime"
                for item in phases
            ):
                found.append(phases)
            for item in value.values():
                walk(item)
        elif isinstance(value, list):
            for item in value:
                walk(item)

    walk(data)
    if len(found) != 1:
        raise AssertionError(f"expected one target with a Check packaged runtime phase: {found}")
    (phases,) = found
    (check,) = [
        item
        for item in phases
        if isinstance(item, dict) and item.get("name") == "Check packaged runtime"
    ]
    script = check["script"]
    return phases, script if isinstance(script, str) else "\n".join(script)


class BuildPhaseCase:
    """The phase of an application's project, run from its own text."""

    PROJECT: Path

    BUILDS = tuple(
        (configuration, action)
        for configuration in ("Debug", "Release", "AltStore")
        for action in ("build", "install")
    )

    def setUp(self) -> None:  # noqa: N802
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="packaged-runtime.")))
        self.fixture = RuntimeFixture(self.root)
        self.fixture.packaged_and_embedded()
        self.phases, self.script = phase(self.PROJECT)

    def run_phase(
        self,
        configuration: str = "Release",
        action: str = "build",
        platform: str = "iphoneos",
        override: str | None = None,
        checker: bool = True,
    ) -> subprocess.CompletedProcess:
        command = self.script
        if checker:
            # The checker by path, on the fixture's repository, as the project's own work tree is.
            command = command.replace(
                '"$SRCROOT/../scripts/check-packaged-runtime.py"',
                f'"{CHECK}" --repository "{self.fixture.repo}"',
            )
            self.assertIn(str(CHECK), command)
        environment = {
            "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
            "CONFIGURATION": configuration,
            "ACTION": action,
            "PLATFORM_NAME": platform,
            # Where the project's own scripts are not: a start of the checker fails loudly.
            "SRCROOT": str(self.root / "no-such-folder"),
            "TARGET_BUILD_DIR": str(self.fixture.app.parent),
            "WRAPPER_NAME": self.fixture.app.name,
        }
        if override is not None:
            environment[record.OVERRIDE_ENV] = override
        return subprocess.run(
            ["/bin/sh", "-c", command],
            env=environment,
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def make_stale(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// changed after packaging\n")
        commit(self.fixture.repo, "change an input")

    def test_a_current_runtime_passes_every_device_build(self) -> None:
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stderr, "")

    def test_a_stale_runtime_fails_every_device_build_and_every_archive(self) -> None:
        self.make_stale()
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("error: the packaged runtime in Fixture.app is stale", result.stderr)
                self.assertIn(f"package it again: {REPACKAGE}", result.stderr)

    def test_the_override_lets_a_device_build_go_on_and_is_logged_but_never_an_archive(
        self,
    ) -> None:
        self.make_stale()
        for build in self.BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, override="old runtime on purpose")
                if build[1] == "install":
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("does not apply to an archive", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(
                        f"warning: {record.OVERRIDE_ENV}='old runtime on purpose' lets this build "
                        "embed it",
                        result.stderr,
                    )

    def test_a_simulator_build_never_starts_the_check(self) -> None:
        # The checker is not even reachable from this phase: it would fail if it were started.
        for action in ("build", "install"):
            with self.subTest(action):
                result = self.run_phase(action=action, platform="iphonesimulator", checker=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout + result.stderr, "")
        # And a stale runtime does not stop it either.
        self.make_stale()
        result = self.run_phase(platform="iphonesimulator")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout + result.stderr, "")

    def test_a_clean_or_an_index_build_never_starts_the_check(self) -> None:
        for action in ("clean", "indexbuild", "analyze"):
            with self.subTest(action):
                result = self.run_phase(action=action, checker=False)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout + result.stderr, "")

    def test_the_phase_comes_after_every_embed_phase_and_runs_on_every_build(self) -> None:
        names = [item if isinstance(item, str) else item.get("name") for item in self.phases]
        position = names.index("Check packaged runtime")
        for name in names:
            if isinstance(name, str) and name.startswith("Embed"):
                self.assertLess(names.index(name), position, name)
        (item,) = [
            i
            for i in self.phases
            if isinstance(i, dict) and i.get("name") == "Check packaged runtime"
        ]
        self.assertIs(item["run-on-every-build"], True)
        self.assertEqual(item["kind"], "script")

    def test_the_phase_names_the_app_and_the_action(self) -> None:
        self.assertIn('--app "$TARGET_BUILD_DIR/$WRAPPER_NAME"', self.script)
        self.assertIn('--action "$ACTION"', self.script)
        self.assertIn('"$PLATFORM_NAME" = iphoneos', self.script)


class AndariumBuildPhaseTests(BuildPhaseCase, unittest.TestCase):
    PROJECT = REPOSITORY / "Andarium/Andarium.xcodeproj/project.xcproj"


class PackagingRecordTests(packaging.PackagingFixtureCase):
    """Packaging records the commit and the state of the runtime inputs in every slice."""

    RECORD = "PackagedFrom.json"

    def record_in(self, framework: Path) -> dict:
        return json.loads((framework / self.RECORD).read_text())

    def make_a_repository_until_the_test_ends(self) -> str:
        """The fixture's checkout as a Git work tree with its inputs committed (build trees left out)."""
        checkout = self.fixture.checkout
        self.addCleanup(shutil.rmtree, checkout / ".git", True)
        self.addCleanup((checkout / ".gitignore").unlink, True)
        (checkout / ".gitignore").write_text(".build/\n")
        for arguments in (
            ["init", "-q", "."],
            ["add", ".gitignore", "Kernarium", "darwin", "dependencies", "scripts", "Andarium"],
            [
                "-c",
                "user.name=Fixture",
                "-c",
                "user.email=fixture@example.invalid",
                "commit",
                "-q",
                "-m",
                "the fixture",
            ],
        ):
            packaging.run_checked(["git", "-C", checkout, *arguments])
        return packaging.run_checked(["git", "-C", checkout, "rev-parse", "HEAD"]).stdout.strip()

    def test_every_published_slice_carries_the_record_of_the_run(self):
        for framework in self.slices():
            with self.subTest(framework.relative_to(self.output).as_posix()):
                record = self.record_in(framework)
                self.assertEqual(record["format"], 1)
                self.assertEqual(record["framework"], framework.name.removesuffix(".framework"))
                self.assertEqual(
                    record["arguments"], "--runtimes android --sdk device --sdk simulator"
                )

    def test_a_checkout_that_is_not_a_work_tree_records_no_commit_and_still_publishes(self):
        for framework in self.slices():
            self.assertIsNone(self.record_in(framework)["commit"])
        output, result = self.package_again("no-commit", sdks=(packaging.DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("not a Git work tree", result.stderr)
        self.assertIn("a device build of an application refuses this runtime", result.stderr)

    def test_a_work_tree_records_its_commit_and_says_nothing_when_the_inputs_are_committed(self):
        commit = self.make_a_repository_until_the_test_ends()
        output, result = self.package_again("committed", sdks=(packaging.DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("stamp-packaged-runtime", result.stderr)
        for framework in sorted(output.glob("*.xcframework/*/*.framework")):
            with self.subTest(framework.relative_to(output).as_posix()):
                record = self.record_in(framework)
                self.assertEqual(record["commit"], commit)
                self.assertEqual((record["dirty"], record["behind"]), ([], []))
                self.assertEqual(record["arguments"], "--runtimes android --sdk device")

    def test_a_changed_input_is_recorded_and_named_in_a_warning_but_the_run_publishes(self):
        self.make_a_repository_until_the_test_ends()
        header = self.fixture.checkout / "darwin/platform/host_battery.hpp"
        original, times = header.read_text(), header.stat()

        def restore():  # the edit is undone, and so is its time: a later test finds it as it was
            header.write_text(original)
            os.utime(header, ns=(times.st_atime_ns, times.st_mtime_ns))

        self.addCleanup(restore)
        header.write_text(original + "// changed after the commit\n")
        output, result = self.package_again("changed", sdks=(packaging.DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("1 runtime input files have uncommitted changes", result.stderr)
        self.assertIn("darwin/platform/host_battery.hpp", result.stderr)
        # The change is also newer than the runtime the fixture linked: not built again.
        self.assertIn("the runtime was linked before", result.stderr)
        record = self.record_in(
            next(output.glob(f"{packaging.RUNTIME}.xcframework/*/{packaging.RUNTIME}.framework"))
        )
        self.assertEqual(record["dirty"], ["darwin/platform/host_battery.hpp"])
        self.assertEqual(record["behind"], ["darwin/platform/host_battery.hpp"])

    def test_the_record_is_in_the_aot_seal_and_the_binaries_are_untouched(self):
        for framework in self.slices():
            with self.subTest(framework.relative_to(self.output).as_posix()):
                if framework.name == f"{packaging.AOT}.framework":
                    self.assertTrue(packaging.codesign_verifies(framework))
                # Nothing but the record was added: the binary and its plist are the ones the
                # strip and the privacy step left, which the other tests pin.
                names = sorted(path.name for path in framework.iterdir())
                self.assertIn(self.RECORD, names)
                self.assertIn(framework.name.removesuffix(".framework"), names)


class SourceTests(unittest.TestCase):
    def test_packaging_stamps_the_stage_once_the_binaries_are_final(self) -> None:
        script = (REPOSITORY / record.PACKAGING_SCRIPT).read_text()
        self.assertEqual(script.count("stamp-packaged-runtime.py"), 1)
        stamp = script.index("stamp-packaged-runtime.py")
        # After the strip, and before the AOT framework is signed: its seal covers the record.
        self.assertGreater(stamp, script.index("strip_debug_maps $RUNTIME_FRAMEWORKS"))
        self.assertLess(stamp, script.index('"$CODESIGN" --force --sign - "$slice_framework"'))
        # And before the stage is published.
        self.assertLess(stamp, script.index("publish-prefix.py"))

    def test_the_binary_of_a_framework_is_found_by_its_name(self) -> None:
        self.assertEqual(
            record.runtime_binary(Path("/x/KRuntime_6_18_4K.framework")),
            Path("/x/KRuntime_6_18_4K.framework/KRuntime_6_18_4K"),
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
