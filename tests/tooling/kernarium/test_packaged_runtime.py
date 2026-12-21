#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A device build refuses a packaged runtime that is not what the commit it builds makes.

scripts/stamp-packaged-runtime.py writes PackagedFrom.json into every framework
slice a package holds, from the content of the runtime inputs and the identity
of the executable of each slice, and scripts/check-packaged-runtime.py reads it
back from the frameworks of a built application. Each case builds a synthetic
Git repository that holds one file of each kind of input and synthetic Mach-O
build outputs, packages them with the real stamping script, embeds them in a
synthetic application, then changes one thing and runs the real check. The
packaging script itself runs in PackagingRecordTests, over its own fixture. The
"Check packaged runtime" build phase of Andarium is run from its own text: a
device build runs the check, an archive refuses what an override would let a
build carry, and a Simulator build does not start it. BuildPhaseCase and
NestedPathCase are the same tests for Deckarium's project, which Deckarium's own
tooling tests run.
"""

from __future__ import annotations

import ast
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
CHECK = REPOSITORY / "scripts/check-packaged-runtime.py"
STAMP = REPOSITORY / "scripts/stamp-packaged-runtime.py"
sys.path.insert(0, str(REPOSITORY / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import packaged_runtime as record  # noqa: E402
import test_package_framework_signatures as packaging  # noqa: E402

FAMILY_RUNTIME = {
    record.LINUX: "KRuntime_6_18_4K",
    record.ANDROID: "KRuntime_Android_6_18_4K",
    record.X86_64: "KRuntime_X86_64_6_18_4K",
}
RUNTIME = FAMILY_RUNTIME[record.X86_64]
GRAPHICS = ("MesaEGL", "MesaGallium", "KosmicKrisp")
FRAMEWORKS = (*FAMILY_RUNTIME.values(), *GRAPHICS)
ARGUMENTS = "--runtimes x86_64 --sdk device"
REPACKAGE = f"{record.PACKAGING_SCRIPT} {ARGUMENTS}"
HINT = "Package the runtime again (the script builds the runtime trees first)"
# The slices of a package, by SDK: the folder of the XCFramework and the Mach-O platform.
SLICES = {"device": ("ios-arm64", 2), "simulator": ("ios-arm64-simulator", 7)}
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
# The inputs of one family: the accepted kernel a runtime embeds, and what only FEXCore needs.
FAMILY_INPUTS = {
    record.LINUX: ("kernel/mainline-6.18/artifacts/accepted-4k.env",),
    record.ANDROID: ("kernel/mainline-6.18/artifacts/accepted-android-4k.env",),
    record.X86_64: (
        "kernel/mainline-6.18/slices/x86_64/artifacts/accepted-4k.env",
        "dependencies/patches/fex/series.tsv",
        "dependencies/softfloat/softfloat.c",
    ),
}
NOT_INPUTS = (
    "darwin/README.md",
    "darwin/cpu/x86_64/README.md",
    "darwin/app/macos/main.mm",
    "Andarium/Andarium/App.swift",
    "docs/guide.md",
    "tools/rootfs/producer.sh",
)
# What a device slice of the x86-64 runtime must define: the gadget engine, FEXCore's context
# factory and the first-party engine's constructor (scripts/check-no-fexcore.py).
X86_64_JIT = (
    "int uml_x86_64_gadget_enter(void) { return 3; }\n"
    'int fex_context(void) __asm__("__ZN7FEXCore7Context7Context16CreateNewContextEv");\n'
    "int fex_context(void) { return 1; }\n"
    'int fex_engine(void) __asm__("__ZN3uml3cpu6x86_643jit9FexEngineC2Ev");\n'
    "int fex_engine(void) { return 2; }\n"
)
# A name that must never reach a package: the account a developer builds as.
PRIVATE = "someone-private-name"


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
    git(repo, "-c", "commit.gpgsign=false", "commit", "-q", "-m", message)
    return git(repo, "rev-parse", "HEAD").strip()


def make_repository(repo: Path, files: tuple[str, ...]) -> str:
    repo.mkdir(parents=True, exist_ok=True)
    git(repo, "init", "-q", "--template=", ".")
    for relative in files:
        write(repo, relative, f"// {relative}\n")
    return commit(repo, "the inputs")


def uuid_of(seed: str) -> str:
    return hashlib.sha256(seed.encode()).digest()[:16].hex().upper()


def macho(seed: str, platform: int) -> bytes:
    """An arm64 dylib header with the two load commands the record reads."""
    commands = struct.pack("<II", 0x1B, 24) + bytes.fromhex(uuid_of(seed))
    commands += struct.pack("<IIIIII", 0x32, 24, platform, 0, 0, 0)
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 6, 2, len(commands), 0, 0)
    return header + commands


def clean_environment() -> dict[str, str]:
    return {k: v for k, v in os.environ.items() if k != record.OVERRIDE_ENV}


def stale_names(result: subprocess.CompletedProcess) -> set[str]:
    """The frameworks the findings of a check name."""
    names: set[str] = set()
    for match in re.finditer(r"is stale: (.*?): ", result.stderr):
        names.update(match.group(1).split(", "))
    return names


def override_id(result: subprocess.CompletedProcess) -> str:
    """The id a failing check tells a build to carry in its override."""
    found = re.search(
        rf"(?:sets {record.OVERRIDE_ENV}='|does not carry )([0-9a-f]{{12}})", result.stderr
    )
    assert found, result.stderr
    return found.group(1)


class RuntimeFixture:
    """A repository, live build outputs, a package stage and a built application."""

    def __init__(self, root: Path, python: str = sys.executable) -> None:
        self.python = python
        self.root = root
        self.repo = root / "repo"
        files = (
            *LINKED_FILES,
            *OTHER_INPUTS,
            *NOT_INPUTS,
            *(name for names in FAMILY_INPUTS.values() for name in names),
        )
        self.first = make_repository(self.repo, files)
        self.live = root / "live"
        self.stage = root / "stage"
        self.snapshot = root / "begin.json"
        self.app = root / "Fixture.app"
        self.generation = 0

    def build(self, names: tuple[str, ...] = FRAMEWORKS, sdks: tuple[str, ...] = tuple(SLICES)):
        """Build outputs: a new executable, with an identity of its own, of each framework."""
        self.generation += 1
        for sdk in sdks:
            for name in names:
                framework = self.live / sdk / f"{name}.framework"
                framework.mkdir(parents=True, exist_ok=True)
                binary = macho(f"{name} {sdk} {self.generation}", SLICES[sdk][1])
                (framework / name).write_bytes(binary)

    def live_binary(self, name: str, sdk: str = "device") -> Path:
        return self.live / sdk / f"{name}.framework" / name

    def sources(self) -> str:
        return "\n".join(str(path) for path in sorted(self.live.glob("*/*.framework"))) + "\n"

    def restage(self, names: tuple[str, ...] = FRAMEWORKS) -> None:
        """The stage a package is made of: a copy of each live output in the slice of its SDK."""
        shutil.rmtree(self.stage, ignore_errors=True)
        for sdk, (slice_name, _) in SLICES.items():
            for name in names:
                source = self.live / sdk / f"{name}.framework"
                framework = self.stage / f"{name}.xcframework" / slice_name / f"{name}.framework"
                shutil.copytree(source, framework)
                (framework / "Info.plist").write_bytes(b"<plist/>\n")

    def step(
        self,
        step: str,
        repository: Path | None = None,
        arguments: str = ARGUMENTS,
        extra: tuple[str, ...] = (),
        python: str | None = None,
    ) -> subprocess.CompletedProcess:
        command = [
            python or self.python,
            "-B",
            str(STAMP),
            step,
            "--repository",
            str(repository or self.repo),
            "--snapshot",
            str(self.snapshot),
        ]
        if step != "begin":
            command += ["--stage", str(self.stage), "--sources", self.sources()]
            command += ["--arguments", arguments]
        return subprocess.run(
            [*command, *extra],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            env=clean_environment(),
            timeout=120,
        )

    def package(
        self,
        names: tuple[str, ...] = FRAMEWORKS,
        arguments: str = ARGUMENTS,
        repository: Path | None = None,
    ) -> subprocess.CompletedProcess:
        """A packaging run: the inputs taken, the outputs built, staged and recorded."""
        begin = self.step("begin", repository)
        assert begin.returncode == 0, begin.stderr
        self.build(names)
        self.restage(names)
        return self.step("stamp", repository, arguments)

    def embed(self, names: tuple[str, ...] = FRAMEWORKS, slice_name: str = "ios-arm64") -> None:
        """What Xcode embeds: the device slice of each packaged framework."""
        shutil.rmtree(self.app, ignore_errors=True)
        (self.app / "Frameworks").mkdir(parents=True)
        for name in names:
            source = self.stage / f"{name}.xcframework/{slice_name}/{name}.framework"
            shutil.copytree(source, self.app / "Frameworks" / f"{name}.framework")

    def embed_without_a_record(self, names: tuple[str, ...]) -> None:
        shutil.rmtree(self.app, ignore_errors=True)
        for name in names:
            framework = self.app / "Frameworks" / f"{name}.framework"
            framework.mkdir(parents=True)
            (framework / name).write_bytes(macho(name, 2))

    def packaged_and_embedded(self, names: tuple[str, ...] = FRAMEWORKS) -> None:
        result = self.package(names)
        assert result.returncode == 0, result.stderr
        self.embed(names)

    def stamp_path(self, name: str = RUNTIME) -> Path:
        return self.app / "Frameworks" / f"{name}.framework" / record.STAMP_NAME

    def stamp_of(self, name: str = RUNTIME) -> dict:
        return json.loads(self.stamp_path(name).read_text())

    def check(
        self,
        *arguments: str,
        override: str | None = None,
        action: str | None = None,
        repository: Path | None = None,
    ) -> subprocess.CompletedProcess:
        environment = clean_environment()
        if override is not None:
            environment[record.OVERRIDE_ENV] = override
        options = ["--action", action] if action else []
        return subprocess.run(
            [
                self.python,
                "-B",
                str(CHECK),
                "--repository",
                str(repository or self.repo),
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
    PYTHON = sys.executable

    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="packaged-runtime.")))
        self.fixture = RuntimeFixture(self.root, self.PYTHON)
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
    def test_every_slice_of_every_framework_records_its_executable_and_the_inputs(self) -> None:
        stamps = sorted(self.fixture.stage.glob(f"*.xcframework/*/*.framework/{record.STAMP_NAME}"))
        self.assertEqual(len(stamps), 2 * len(FRAMEWORKS))
        hashes = record.Hashes(self.fixture.repo)
        for path in stamps:
            data = json.loads(path.read_text())
            name = path.parent.name.removesuffix(".framework")
            slice_name = path.parent.parent.name
            platform = "ios" if slice_name == "ios-arm64" else "ios-simulator"
            sdk = "device" if slice_name == "ios-arm64" else "simulator"
            family = record.family_of(name)
            with self.subTest(path.relative_to(self.fixture.stage).as_posix()):
                self.assertEqual(
                    sorted(data),
                    sorted(
                        [
                            "format",
                            "framework",
                            "family",
                            "platform",
                            "binary",
                            "commit",
                            "dirty_count",
                            "inputs",
                            "arguments",
                            "packaged_at",
                        ]
                    ),
                )
                self.assertEqual(data["format"], record.STAMP_FORMAT)
                self.assertEqual(data["framework"], name)
                self.assertEqual(data["family"], family)
                self.assertEqual(data["platform"], platform)
                self.assertEqual(
                    data["binary"], record.macho_identity(self.fixture.live_binary(name, sdk)).uuid
                )
                self.assertEqual(data["commit"], self.fixture.first)
                self.assertEqual(data["dirty_count"], 0)
                self.assertEqual(data["inputs"], record.inputs_digest(hashes.family(family)))
                self.assertEqual(data["arguments"], ARGUMENTS)
                self.assertRegex(data["packaged_at"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")

    def test_the_slices_of_one_framework_record_executables_of_their_own(self) -> None:
        for name in FRAMEWORKS:
            device = json.loads(
                (
                    self.fixture.stage
                    / f"{name}.xcframework/ios-arm64/{name}.framework"
                    / record.STAMP_NAME
                ).read_text()
            )
            simulator = json.loads(
                (
                    self.fixture.stage
                    / f"{name}.xcframework/ios-arm64-simulator/{name}.framework"
                    / record.STAMP_NAME
                ).read_text()
            )
            with self.subTest(name):
                self.assertNotEqual(device["binary"], simulator["binary"])
                self.assertEqual(
                    (device["platform"], simulator["platform"]), ("ios", "ios-simulator")
                )
                self.assertEqual(device["inputs"], simulator["inputs"])

    def test_a_run_that_prints_nothing_else_names_what_it_recorded(self) -> None:
        result = self.fixture.package()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertEqual(
            result.stdout.strip(),
            f"stamp-packaged-runtime: {2 * len(FRAMEWORKS)} frameworks record "
            f"{self.fixture.first[:12]}",
        )

    def test_the_binaries_and_the_plists_are_left_as_they_were(self) -> None:
        for name in FRAMEWORKS:
            framework = self.fixture.stage / f"{name}.xcframework/ios-arm64/{name}.framework"
            self.assertEqual(
                (framework / name).read_bytes(), self.fixture.live_binary(name).read_bytes()
            )
            self.assertEqual((framework / "Info.plist").read_bytes(), b"<plist/>\n")
            self.assertEqual(
                sorted(path.name for path in framework.iterdir()),
                sorted([name, "Info.plist", record.STAMP_NAME]),
            )

    def test_a_record_holds_no_file_name_even_when_inputs_have_uncommitted_changes(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// not committed\n")
        write(self.fixture.repo, f"darwin/{PRIVATE}.cpp", "// not added\n")
        result = self.fixture.package()
        self.assertEqual(result.returncode, 0, result.stderr)
        # The local diagnostic names them: the package that goes into a bundle does not.
        self.assertIn("2 runtime input files have uncommitted changes", result.stderr)
        self.assertIn(PRIVATE, result.stderr)
        self.assertIn("a device build of an application refuses this runtime", result.stderr)
        for path in self.fixture.stage.glob(f"*.xcframework/*/*.framework/{record.STAMP_NAME}"):
            text = path.read_text()
            for part in (PRIVATE, "cpu_state", "darwin", "uncommitted", ".hpp", ".cpp"):
                self.assertNotIn(part, text)
            self.assertEqual(json.loads(text)["dirty_count"], 2)

    def test_a_package_outside_a_git_work_tree_fails_and_records_nothing(self) -> None:
        loose = self.root / "loose"
        loose.mkdir()
        begin = self.fixture.step("begin", loose)
        self.assertEqual(begin.returncode, 1)
        self.assertIn("is not the top level of a Git work tree with a commit", begin.stderr)
        self.fixture.build()
        self.fixture.restage()
        result = self.fixture.step("stamp", loose)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(list(self.fixture.stage.glob(f"**/{record.STAMP_NAME}")), [])

    def test_a_checkout_inside_another_work_tree_is_not_a_work_tree_of_its_own(self) -> None:
        # A source export unpacked below a checkout that ignores it: Git there answers with the
        # parent's commit, which is not the commit of what is packaged.
        parent = self.root / "parent"
        make_repository(parent, ("darwin/parent.cpp",))
        write(parent, ".gitignore", "export/\n")
        commit(parent, "ignore the export")
        inner = parent / "export"
        shutil.copytree(self.fixture.repo, inner, ignore=shutil.ignore_patterns(".git"))
        result = self.fixture.step("begin", inner)
        self.assertEqual(result.returncode, 1)
        self.assertIn("is not the top level of a Git work tree", result.stderr)

    def test_a_repository_with_no_commit_fails(self) -> None:
        empty = self.root / "empty"
        empty.mkdir()
        git(empty, "init", "-q", "--template=", ".")
        result = self.fixture.step("begin", empty)
        self.assertEqual(result.returncode, 1)
        self.assertIn("with a commit", result.stderr)

    def test_begin_says_nothing_and_keeps_the_inputs_of_every_family(self) -> None:
        result = self.fixture.step("begin")
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, "", ""))
        data = json.loads(self.fixture.snapshot.read_text())
        self.assertEqual(sorted(data["families"]), sorted(record.FAMILIES))
        self.assertIn(INPUT_FILE, data["families"][record.X86_64])
        self.assertNotIn("darwin/README.md", data["families"][record.X86_64])

    def test_an_input_changed_while_packaging_fails_and_nothing_is_recorded(self) -> None:
        for what in ("edited", "added", "deleted", "moved"):
            with self.subTest(what):
                self.assertEqual(self.fixture.step("begin").returncode, 0)
                self.fixture.build()
                self.fixture.restage()
                if what == "edited":
                    write(self.fixture.repo, INPUT_FILE, "// edited by a build\n")
                elif what == "added":
                    write(self.fixture.repo, "darwin/generated.cpp", "// by a build\n")
                elif what == "deleted":
                    (self.fixture.repo / INPUT_FILE).unlink()
                else:
                    git(self.fixture.repo, "mv", INPUT_FILE, "darwin/cpu/x86_64/moved.md")
                result = self.fixture.step("stamp")
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("1 runtime input files changed while packaging", result.stderr)
                self.assertIn("; package again", result.stderr)
                self.assertEqual(list(self.fixture.stage.glob(f"**/{record.STAMP_NAME}")), [])
                git(self.fixture.repo, "reset", "-q", "--hard")
                git(self.fixture.repo, "clean", "-q", "-fd")

    def test_a_change_that_is_not_an_input_or_has_no_effect_is_no_change(self) -> None:
        self.assertEqual(self.fixture.step("begin").returncode, 0)
        self.fixture.build()
        self.fixture.restage()
        write(self.fixture.repo, "darwin/README.md", "# a note\n")
        write(self.fixture.repo, "darwin/app/macos/main.mm", "// the macOS app\n")
        original = (self.fixture.repo / INPUT_FILE).read_text()
        write(self.fixture.repo, INPUT_FILE, "// a detour\n")
        write(self.fixture.repo, INPUT_FILE, original)
        os.utime(self.fixture.repo / "CMakeLists.txt", (1, 1))
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_change_to_the_inputs_of_another_family_fails_only_that_family(self) -> None:
        names = (FAMILY_RUNTIME[record.X86_64], "MesaEGL")
        self.assertEqual(self.fixture.step("begin").returncode, 0)
        self.fixture.build(names)
        self.fixture.restage(names)
        write(self.fixture.repo, FAMILY_INPUTS[record.ANDROID][0], "// another kernel\n")
        self.assertEqual(self.fixture.step("stamp").returncode, 0)
        write(self.fixture.repo, FAMILY_INPUTS[record.X86_64][0], "// the kernel it embeds\n")
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 1)
        self.assertIn("1 runtime input files changed while packaging", result.stderr)

    def test_a_staged_executable_that_is_not_the_one_the_build_holds_fails(self) -> None:
        # The live output was built again after the stage was made from it: the record would
        # describe bytes the package does not hold.
        for sdk in SLICES:
            with self.subTest(sdk):
                self.assertEqual(self.fixture.step("begin").returncode, 0)
                self.fixture.build()
                self.fixture.restage()
                self.fixture.live_binary(RUNTIME, sdk).write_bytes(
                    macho("built again", SLICES[sdk][1])
                )
                result = self.fixture.step("stamp")
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(
                    f"the staged {RUNTIME} ({'ios' if sdk == 'device' else 'ios-simulator'}) "
                    "is not the executable its build holds now",
                    result.stderr,
                )
                self.assertEqual(list(self.fixture.stage.glob(f"**/{record.STAMP_NAME}")), [])

    def test_a_staged_executable_with_no_build_output_to_hold_it_to_fails(self) -> None:
        self.assertEqual(self.fixture.step("begin").returncode, 0)
        self.fixture.build()
        self.fixture.restage()
        self.fixture.live_binary(RUNTIME).unlink()
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"{RUNTIME} (ios) has no build output", result.stderr)
        # And a build output of the other SDK alone is not one for this slice.
        self.fixture.build((RUNTIME,), ("simulator",))
        self.assertEqual(self.fixture.step("stamp").returncode, 1)

    def test_each_slice_is_held_to_the_build_of_its_own_sdk(self) -> None:
        # Only the device runtime was built again: the simulator slice keeps the identity of the
        # simulator build, and neither is held to the other's.
        self.assertEqual(self.fixture.step("begin").returncode, 0)
        self.fixture.build()
        before = record.macho_identity(self.fixture.live_binary(RUNTIME, "simulator"))
        self.fixture.build((RUNTIME,), ("device",))
        self.fixture.restage()
        self.assertEqual(self.fixture.step("stamp").returncode, 0)
        slices = {
            sdk: json.loads(
                (
                    self.fixture.stage
                    / f"{RUNTIME}.xcframework/{SLICES[sdk][0]}/{RUNTIME}.framework"
                    / record.STAMP_NAME
                ).read_text()
            )
            for sdk in SLICES
        }
        self.assertEqual(
            slices["device"]["binary"],
            record.macho_identity(self.fixture.live_binary(RUNTIME, "device")).uuid,
        )
        self.assertEqual(slices["simulator"]["binary"], before.uuid)
        self.assertNotEqual(slices["device"]["binary"], slices["simulator"]["binary"])

    def test_verify_holds_the_stage_to_the_record_it_was_stamped_with(self) -> None:
        self.assertEqual(self.fixture.step("verify").returncode, 0)
        # An input changed after the record.
        write(self.fixture.repo, INPUT_FILE, "// after the record\n")
        result = self.fixture.step("verify")
        self.assertEqual(result.returncode, 1)
        self.assertIn("1 runtime input files changed while packaging", result.stderr)
        git(self.fixture.repo, "checkout", "-q", "--", INPUT_FILE)
        self.assertEqual(self.fixture.step("verify").returncode, 0)
        # A build output that was built again.
        self.fixture.live_binary(RUNTIME).write_bytes(macho("again", 2))
        self.assertEqual(self.fixture.step("verify").returncode, 1)

    def test_verify_fails_for_a_framework_whose_record_is_not_the_stamped_one(self) -> None:
        path = (
            self.fixture.stage
            / f"{RUNTIME}.xcframework/ios-arm64/{RUNTIME}.framework"
            / record.STAMP_NAME
        )
        data = json.loads(path.read_text())
        path.write_text(json.dumps({**data, "binary": uuid_of("another")}))
        result = self.fixture.step("verify")
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"the record of {RUNTIME} is not that of the package", result.stderr)
        path.unlink()
        self.assertEqual(self.fixture.step("verify").returncode, 1)

    def test_a_stage_with_no_framework_or_an_unknown_one_is_an_error(self) -> None:
        shutil.rmtree(self.fixture.stage)
        self.fixture.stage.mkdir()
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no framework below", result.stderr)
        framework = self.fixture.stage / "Other.xcframework/ios-arm64/Other.framework"
        framework.mkdir(parents=True)
        (framework / "Other").write_bytes(macho("other", 2))
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 1)
        self.assertIn("Other.framework is not a framework the record knows", result.stderr)

    def test_a_snapshot_that_is_not_the_one_of_begin_is_an_error(self) -> None:
        self.fixture.snapshot.write_text("not json")
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 1)
        self.assertIn("is not the record of begin", result.stderr)

    def test_a_framework_with_no_arm64_executable_is_an_error(self) -> None:
        binary = (
            self.fixture.stage / f"{RUNTIME}.xcframework/ios-arm64/{RUNTIME}.framework/{RUNTIME}"
        )
        binary.write_bytes(b"not a Mach-O\n")
        result = self.fixture.step("stamp")
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"{RUNTIME} has no arm64 executable", result.stderr)


class MachOTests(unittest.TestCase):
    def test_the_identity_of_an_executable_is_its_uuid_and_its_platform(self) -> None:
        with tempfile.TemporaryDirectory(prefix="packaged-runtime.") as folder:
            path = Path(folder) / "binary"
            path.write_bytes(macho("one", 2))
            self.assertEqual(record.macho_identity(path), record.Identity(uuid_of("one"), "ios"))
            path.write_bytes(macho("one", 7))
            self.assertEqual(
                record.macho_identity(path), record.Identity(uuid_of("one"), "ios-simulator")
            )

    def test_a_fat_file_is_read_at_its_arm64_member(self) -> None:
        with tempfile.TemporaryDirectory(prefix="packaged-runtime.") as folder:
            path = Path(folder) / "binary"
            thin = macho("member", 2)
            other = struct.pack(">5I", 0x01000007, 3, 4096 + len(thin), 4, 12)
            member = struct.pack(">5I", 0x0100000C, 0, 4096, len(thin), 14)
            body = struct.pack(">II", 0xCAFEBABE, 2) + other + member
            body = body.ljust(4096, b"\0") + thin
            path.write_bytes(body)
            self.assertEqual(record.macho_identity(path), record.Identity(uuid_of("member"), "ios"))

    def test_a_file_that_is_not_an_arm64_executable_has_no_identity(self) -> None:
        with tempfile.TemporaryDirectory(prefix="packaged-runtime.") as folder:
            path = Path(folder) / "binary"
            for body in (b"", b"text\n", macho("x", 2)[:20], b"\xcf\xfa\xed\xfe" + b"\0" * 40):
                path.write_bytes(body)
                self.assertIsNone(record.macho_identity(path), body)
            self.assertIsNone(record.macho_identity(Path(folder) / "missing"))


class CheckTests(RuntimeCase):
    def test_a_runtime_packaged_at_this_commit_passes(self) -> None:
        result = self.fixture.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertIn(
            f"{len(FRAMEWORKS)} frameworks in Fixture.app were packaged at {self.fixture.first[:12]}",
            result.stdout,
        )

    def test_an_input_changed_since_packaging_fails_and_says_how_to_package_again(self) -> None:
        for relative in (*LINKED_FILES, *OTHER_INPUTS):
            with self.subTest(relative):
                self.fixture.packaged_and_embedded()
                self.edit_input("edited", relative)
                result = self.fixture.check()
                self.assert_stale(
                    result,
                    ", ".join(sorted(FRAMEWORKS)),
                    "1 runtime input files differ from those it was built from",
                    relative,
                    f"{HINT}: {REPACKAGE}",
                )
                # One finding for the frameworks that share the reason, and how to go on anyway.
                errors = [line for line in result.stderr.splitlines() if line.startswith("error:")]
                self.assertEqual(len(errors), 2, errors)

    def test_what_is_not_an_input_changes_nothing(self) -> None:
        for relative in NOT_INPUTS:
            self.edit_input("not an input", relative)
        write(self.fixture.repo, "docs/draft.md", "# draft\n")
        write(self.fixture.repo, "Andarium/Andarium/App.swift", "// edited\n")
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

    def test_a_file_that_is_only_touched_is_no_change(self) -> None:
        for relative in (INPUT_FILE, "CMakeLists.txt"):
            os.utime(self.fixture.repo / relative)
        write(self.fixture.repo, INPUT_FILE, (self.fixture.repo / INPUT_FILE).read_text())
        result = self.fixture.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")

    def test_uncommitted_inputs_fail(self) -> None:
        for what in ("a tracked file changed", "a file added", "a tracked file deleted"):
            with self.subTest(what):
                if what == "a tracked file changed":
                    write(self.fixture.repo, INPUT_FILE, "// uncommitted\n")
                    name = INPUT_FILE
                elif what == "a file added":
                    write(self.fixture.repo, "darwin/new_file.cpp", "// new\n")
                    name = "darwin/new_file.cpp"
                else:
                    (self.fixture.repo / INPUT_FILE).unlink()
                    name = INPUT_FILE
                result = self.fixture.check()
                self.assert_stale(
                    result, "1 runtime input files differ from those it was built from", name
                )
                git(self.fixture.repo, "reset", "-q", "--hard")
                git(self.fixture.repo, "clean", "-q", "-fd")
                self.assertEqual(self.fixture.check().returncode, 0)

    def test_a_rename_or_move_of_an_input_is_a_change_of_the_input(self) -> None:
        # Git reports a rename as one path, and a rename to a place that is no input as a path
        # that is no input: it is a removal of the input all the same.
        for target in (
            "darwin/cpu/x86_64/cpu_state.md",
            "darwin/app/macos/cpu_state.hpp",
            "darwin/cpu/x86_64/cpu_state_moved.hpp",
            "docs/cpu_state.hpp",
        ):
            for committed in (False, True):
                with self.subTest(target=target, committed=committed):
                    git(self.fixture.repo, "mv", INPUT_FILE, target)
                    if committed:
                        commit(self.fixture.repo, "move an input")
                    result = self.fixture.check()
                    self.assert_stale(result, INPUT_FILE)
                    git(self.fixture.repo, "mv", target, INPUT_FILE)
                    if committed:
                        commit(self.fixture.repo, "move it back")
                    self.assertEqual(self.fixture.check().returncode, 0)

    def test_inputs_that_match_the_package_but_are_not_committed_fail(self) -> None:
        # The package is of the content the tree holds again, but a build of the tree is of what
        # no commit holds.
        original = (self.fixture.repo / INPUT_FILE).read_text()
        self.edit_input("detour")
        write(self.fixture.repo, INPUT_FILE, original)
        result = self.fixture.check()
        self.assert_stale(result, "1 runtime input files have uncommitted changes", INPUT_FILE)
        self.assertNotIn("differ from those it was built from", result.stderr)

    def test_a_removal_that_is_committed_fails_until_the_file_is_back(self) -> None:
        git(self.fixture.repo, "rm", "-q", INPUT_FILE)
        commit(self.fixture.repo, "remove an input")
        self.assert_stale(self.fixture.check(), INPUT_FILE)

    def test_a_package_made_with_uncommitted_inputs_fails_whatever_the_tree_is_now(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// not committed\n")
        self.fixture.packaged_and_embedded()
        # Packaged from a dirty tree: the record says so, and the inputs it describes are gone.
        self.assert_stale(self.fixture.check(), "it was packaged with 1 uncommitted input files")
        git(self.fixture.repo, "checkout", "-q", "--", INPUT_FILE)
        result = self.fixture.check()
        self.assert_stale(result, "it was packaged with 1 uncommitted input files")
        self.assertIn("no commit holds", result.stderr)
        # Committing what was packaged makes the same bytes current at the new commit.
        self.edit_input("not committed")
        self.assert_stale(self.fixture.check(), "it was packaged with 1 uncommitted input files")

    def test_a_framework_without_a_record_fails_and_says_how_to_package_again(self) -> None:
        self.fixture.stamp_path().unlink()
        result = self.fixture.check()
        self.assert_stale(
            result,
            RUNTIME,
            f"it has no {record.STAMP_NAME}: it was packaged before the record existed",
            f"{HINT}: {record.PACKAGING_SCRIPT} --runtimes x86_64",
        )
        # The frameworks that have one are current: they are a finding of their own, or none.
        self.assertEqual(stale_names(result), {RUNTIME})

    def test_a_graphics_framework_without_a_record_fails(self) -> None:
        for name in GRAPHICS:
            with self.subTest(name):
                self.fixture.packaged_and_embedded()
                self.fixture.stamp_path(name).unlink()
                result = self.fixture.check()
                self.assert_stale(result, name)
                self.assertEqual(stale_names(result), {name})

    def test_the_hint_names_the_runtime_the_frameworks_belong_to(self) -> None:
        for names, command in (
            ((FAMILY_RUNTIME[record.ANDROID], "MesaEGL"), " --runtimes android"),
            ((FAMILY_RUNTIME[record.LINUX],), ""),
        ):
            with self.subTest(names):
                self.fixture.embed_without_a_record(names)
                result = self.fixture.check()
                self.assert_stale(result, f"{HINT}: {record.PACKAGING_SCRIPT}{command}\n")

    def test_the_kernel_a_runtime_embeds_is_an_input_of_that_runtime_alone(self) -> None:
        for family, relatives in FAMILY_INPUTS.items():
            for relative in relatives:
                with self.subTest(relative):
                    self.fixture.packaged_and_embedded()
                    self.edit_input("accepted again", relative)
                    result = self.fixture.check()
                    self.assert_stale(result, relative)
                    expected = {FAMILY_RUNTIME[family]}
                    self.assertEqual(stale_names(result), expected, result.stderr)

    def test_a_record_that_is_not_the_framework_s_fails(self) -> None:
        stamp = self.fixture.stamp_path()
        data = json.loads(stamp.read_text())
        for what, changed in (
            ("another framework", {"framework": "MesaEGL"}),
            ("another family", {"family": "gpu"}),
            ("no commit", {"commit": None}),
            ("not a commit id", {"commit": "HEAD"}),
            ("no digest", {"inputs": 5}),
            ("no count", {"dirty_count": "0"}),
        ):
            with self.subTest(what):
                stamp.write_text(json.dumps({**data, **changed}))
                self.assert_stale(self.fixture.check(), f"is not the record of {RUNTIME}")

    def test_a_commit_this_checkout_lacks_is_named_when_the_inputs_differ(self) -> None:
        stamp = self.fixture.stamp_path()
        data = json.loads(stamp.read_text())
        stamp.write_text(json.dumps({**data, "commit": "1" * 40}))
        # The same inputs: nothing says the package is stale, whichever commit it was made at.
        self.assertEqual(self.fixture.check().returncode, 0)
        self.edit_input()
        self.assert_stale(
            self.fixture.check(),
            f"the commit {'1' * 12} it was packaged at is not in this repository",
        )

    def test_an_unreadable_record_fails(self) -> None:
        stamp = self.fixture.stamp_path()
        for text in ("{not json", "[]", json.dumps({"format": 99}), json.dumps({"format": 1})):
            with self.subTest(text):
                stamp.write_text(text)
                self.assert_stale(self.fixture.check(), "PackagedFrom.json is")

    def test_a_record_of_another_format_fails_even_when_it_holds_every_field(self) -> None:
        stamp = self.fixture.stamp_path()
        data = json.loads(stamp.read_text())
        for number in (record.STAMP_FORMAT - 1, record.STAMP_FORMAT + 1):
            with self.subTest(number):
                stamp.write_text(json.dumps({**data, "format": number}))
                self.assert_stale(
                    self.fixture.check(), f"is not a format {record.STAMP_FORMAT} record"
                )

    def test_an_executable_that_is_not_the_packaged_one_fails(self) -> None:
        framework = self.fixture.app / "Frameworks" / f"{RUNTIME}.framework" / RUNTIME
        for what, body in (
            ("another build", macho("another build", 2)),
            ("the simulator's", macho(f"{RUNTIME} simulator 1", 7)),
            ("the same build for another platform", macho(f"{RUNTIME} device 1", 7)),
            ("not a Mach-O", b"replaced\n"),
        ):
            with self.subTest(what):
                original = framework.read_bytes()
                framework.write_bytes(body)
                self.assert_stale(self.fixture.check())
                framework.write_bytes(original)
                self.assertEqual(self.fixture.check().returncode, 0)

    def test_the_record_of_the_other_slice_is_not_the_one_of_this_slice(self) -> None:
        simulator = (
            self.fixture.stage
            / f"{RUNTIME}.xcframework/ios-arm64-simulator/{RUNTIME}.framework"
            / record.STAMP_NAME
        )
        self.fixture.stamp_path().write_text(simulator.read_text())
        self.assert_stale(self.fixture.check(), "its executable is not the one that was packaged")

    def test_a_check_outside_a_git_work_tree_fails(self) -> None:
        shutil.rmtree(self.fixture.repo / ".git")
        self.assert_stale(
            self.fixture.check(),
            "this is not the top level of a Git work tree, so there is no commit to compare",
        )

    def test_a_checkout_below_another_work_tree_fails(self) -> None:
        parent = self.root / "parent"
        make_repository(parent, ("darwin/parent.cpp",))
        write(parent, ".gitignore", "export/\n")
        commit(parent, "ignore the export")
        inner = parent / "export"
        shutil.copytree(self.fixture.repo, inner, ignore=shutil.ignore_patterns(".git"))
        self.assert_stale(
            self.fixture.check(repository=inner),
            "this is not the top level of a Git work tree",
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
        # Packaged again at a new commit, with one framework left from the old package.
        old = self.fixture.stamp_of("MesaEGL")
        old_binary = (self.fixture.app / "Frameworks/MesaEGL.framework/MesaEGL").read_bytes()
        self.edit_input()
        self.fixture.packaged_and_embedded()
        stamp = self.fixture.stamp_path("MesaEGL")
        stamp.write_text(json.dumps({**old}))
        (stamp.parent / "MesaEGL").write_bytes(old_binary)
        result = self.fixture.check()
        self.assert_stale(result, "MesaEGL: ")
        self.assertEqual(stale_names(result), {"MesaEGL"}, result.stderr)


class OverrideTests(RuntimeCase):
    def setUp(self) -> None:
        super().setUp()
        self.edit_input()
        self.id = override_id(self.fixture.check())

    def test_a_build_goes_on_with_the_id_and_a_reason_and_the_log_carries_the_finding(self) -> None:
        result = self.fixture.check(override=f"{self.id} measuring the old runtime")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("error:", result.stderr)
        warnings = [line for line in result.stderr.splitlines() if line.startswith("warning:")]
        self.assertEqual(len(warnings), 1, warnings)
        self.assertIn(
            f"{record.OVERRIDE_ENV} carries {self.id} (measuring the old runtime) and lets this "
            "build embed it: the packaged runtime in Fixture.app is stale",
            warnings[0],
        )
        self.assertIn(INPUT_FILE, warnings[0])
        self.assertIn(REPACKAGE, warnings[0])

    def test_the_id_alone_is_enough(self) -> None:
        result = self.fixture.check(override=self.id)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"{record.OVERRIDE_ENV} carries {self.id} and lets this build", result.stderr)

    def test_an_archive_never_takes_it(self) -> None:
        result = self.fixture.check(override=f"{self.id} because", action="install")
        self.assert_stale(result, f"{record.OVERRIDE_ENV} does not apply to an archive")
        self.assertNotIn("warning:", result.stderr)

    def test_a_setting_that_does_not_carry_the_id_still_fails(self) -> None:
        # The usual ways to write "off", a reason alone, and the id of another runtime.
        for value in (
            None,
            "",
            "  ",
            "0",
            "NO",
            "no",
            "false",
            "off",
            "YES",
            "1",
            "because",
            "0" * 12,
            self.id[:-1],
        ):
            with self.subTest(value):
                result = self.fixture.check(override=value)
                self.assert_stale(result)
                self.assertEqual(result.stderr.count("warning:"), 0)
                if value is None:
                    self.assertIn(f"sets {record.OVERRIDE_ENV}='{self.id} <why>'", result.stderr)
                elif value.strip():
                    self.assertIn(
                        f"does not carry {self.id}, the id of this runtime", result.stderr
                    )

    def test_the_id_is_the_one_of_these_frameworks_and_not_of_the_next_package(self) -> None:
        self.fixture.packaged_and_embedded()
        self.assertEqual(self.fixture.check(override=self.id).returncode, 0)  # nothing is stale now
        self.edit_input("again")
        result = self.fixture.check(override=f"{self.id} left over from before")
        self.assert_stale(result, "does not carry")
        self.assertNotEqual(override_id(result), self.id)

    def test_the_id_follows_the_stale_frameworks_and_their_executables(self) -> None:
        names = {FRAMEWORKS[0]: uuid_of("a"), FRAMEWORKS[1]: uuid_of("b")}
        first = record.stale_id(list(names.items()))
        self.assertEqual(first, record.stale_id(list(reversed(names.items()))))
        self.assertNotEqual(first, record.stale_id([(FRAMEWORKS[0], uuid_of("a"))]))
        self.assertNotEqual(
            first, record.stale_id([(FRAMEWORKS[0], uuid_of("a")), (FRAMEWORKS[1], uuid_of("c"))])
        )
        self.assertRegex(first, r"^[0-9a-f]{12}$")

    def test_the_option_does_what_the_environment_does(self) -> None:
        result = self.fixture.check("--override", f"{self.id} why")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"{record.OVERRIDE_ENV} carries {self.id} (why)", result.stderr)

    def test_a_current_runtime_notes_the_override_changes_nothing(self) -> None:
        self.fixture.packaged_and_embedded()
        result = self.fixture.check(override="why")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("is set but nothing is stale", result.stdout)
        self.assertEqual(result.stderr, "")

    def test_the_reason_parser_takes_the_id_in_any_case_and_any_place(self) -> None:
        self.assertEqual(record.override_reason(f"why {self.id.upper()} not", self.id), "why not")
        self.assertIsNone(record.override_reason(None, self.id))
        self.assertIsNone(record.override_reason(f"{self.id}x why", self.id))
        self.assertEqual(record.override_reason(self.id, self.id), "")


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
            "kernel/mainline-6.18/artifacts/accepted-4k.env",
            "dependencies/patches/fex/series.tsv",
            record.PACKAGING_SCRIPT,
        ):
            with self.subTest(relative):
                self.assertIn(relative, names)

    def test_a_kernel_descriptor_belongs_to_the_runtime_that_embeds_it(self) -> None:
        for family, relatives in FAMILY_INPUTS.items():
            for other in record.FAMILIES:
                specs = record.specs(other)
                for relative in relatives:
                    covered = any(
                        relative == spec or relative.startswith(spec + "/") for spec in specs
                    )
                    self.assertEqual(covered, other == family, (relative, other))

    def test_every_family_has_inputs_and_the_graphics_frameworks_have_the_common_ones(self) -> None:
        for family in record.FAMILIES:
            self.assertIn("darwin", record.specs(family))
            self.assertIn(record.PACKAGING_SCRIPT, record.specs(family))
        for item in record.INPUTS:
            self.assertTrue(item.families is None or item.families <= set(record.FAMILIES))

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

    def test_the_packaged_frameworks_are_recognised_by_name_and_family(self) -> None:
        for name, family in (
            ("KRuntime_6_18_4K", record.LINUX),
            (RUNTIME, record.X86_64),
            ("KRuntime_Android_6_18_4K", record.ANDROID),
            ("UmlArm64Aot", record.ANDROID),
            ("MesaEGL", record.GPU),
            ("MesaGallium", record.GPU),
            ("KosmicKrisp", record.GPU),
            ("Lavapipe", record.GPU),
        ):
            self.assertTrue(record.is_packaged_framework(name), name)
            self.assertEqual(record.family_of(name), family, name)
        for name in ("GuestHostCore", "AndariumCore", "HostBattery"):
            self.assertFalse(record.is_packaged_framework(name), name)


class SystemPythonTests(RuntimeCase):
    """The build phase runs the scripts under whatever python3 the machine has first."""

    PYTHON = "/usr/bin/python3"

    def setUp(self) -> None:
        if not Path(self.PYTHON).exists():
            self.skipTest("no system Python")
        super().setUp()

    def test_the_writer_and_the_checker_run_under_the_system_python(self) -> None:
        self.assertEqual(self.fixture.check().returncode, 0)
        self.assertEqual(self.fixture.step("verify").returncode, 0)
        self.edit_input()
        result = self.fixture.check()
        self.assert_stale(result, INPUT_FILE)
        self.assertEqual(self.fixture.check(override=override_id(result)).returncode, 0)

    def test_the_scripts_read_under_the_oldest_python_a_phase_runs(self) -> None:
        for path in (CHECK, STAMP, REPOSITORY / "scripts/packaged_runtime.py"):
            text = path.read_text()
            ast.parse(text, filename=str(path), feature_version=(3, 9))
            self.assertNotRegex(text, r"(?m)^\s*(import datetime|from datetime import)")
            self.assertNotRegex(text, r"\bdatetime\.UTC\b")
            self.assertIn("from __future__ import annotations", text)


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


BUILDS = tuple(
    (configuration, action)
    for configuration in ("Debug", "Release", "AltStore")
    for action in ("build", "install")
)


def run_phase(
    script: str,
    app: Path,
    srcroot: Path,
    configuration: str = "Release",
    action: str = "build",
    platform: str = "iphoneos",
    override: str | None = None,
) -> subprocess.CompletedProcess:
    """The text of a phase as Xcode runs it: a shell, and the build settings in its environment."""
    environment = {
        "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
        "CONFIGURATION": configuration,
        "ACTION": action,
        "PLATFORM_NAME": platform,
        "SRCROOT": str(srcroot),
        "TARGET_BUILD_DIR": str(app.parent),
        "WRAPPER_NAME": app.name,
    }
    if override is not None:
        environment[record.OVERRIDE_ENV] = override
    return subprocess.run(
        ["/bin/sh", "-c", script],
        env=environment,
        check=False,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=120,
    )


class BuildPhaseCase:
    """The phase of an application's project, run from its own text."""

    PROJECT: Path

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
        # Where the project's own scripts are not: a start of the checker fails loudly.
        return run_phase(
            command,
            self.fixture.app,
            self.root / "no-such-folder",
            configuration,
            action,
            platform,
            override,
        )

    def make_stale(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// changed after packaging\n")
        commit(self.fixture.repo, "change an input")

    def test_a_current_runtime_passes_every_device_build(self) -> None:
        for build in BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stderr, "")

    def test_a_stale_runtime_fails_every_device_build_and_every_archive(self) -> None:
        self.make_stale()
        for build in BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("error: the packaged runtime in Fixture.app is stale", result.stderr)
                self.assertIn(f"{HINT}: {REPACKAGE}", result.stderr)

    def test_the_override_lets_a_device_build_go_on_and_is_logged_but_never_an_archive(
        self,
    ) -> None:
        self.make_stale()
        found = override_id(self.run_phase())
        for build in BUILDS:
            with self.subTest(build):
                result = self.run_phase(*build, override=f"{found} old runtime on purpose")
                if build[1] == "install":
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("does not apply to an archive", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(
                        f"warning: {record.OVERRIDE_ENV} carries {found} (old runtime on purpose) "
                        "and lets this build embed it",
                        result.stderr,
                    )

    def test_an_off_value_does_not_let_a_device_build_go_on(self) -> None:
        self.make_stale()
        for value in ("NO", "0", "false", "", "YES"):
            with self.subTest(value):
                result = self.run_phase(override=value)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertNotIn("warning:", result.stderr)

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

    def test_the_phase_takes_the_override_from_the_environment_alone(self) -> None:
        # No build setting of the phase's own: a setting of an earlier build is not inherited.
        self.assertNotIn(record.OVERRIDE_ENV, self.script)


class AndariumBuildPhaseTests(BuildPhaseCase, unittest.TestCase):
    PROJECT = REPOSITORY / "Andarium/Andarium.xcodeproj/project.xcproj"


class PackagingRecordTests(packaging.PackagingFixtureCase):
    """The packaging script builds the runtime trees, records the bytes it publishes in every
    slice and fails when it cannot show them to be current."""

    ANDROID_ARGUMENTS = "--runtimes android --sdk device --sdk simulator"

    def record_in(self, framework: Path) -> dict:
        return json.loads((framework / record.STAMP_NAME).read_text())

    @property
    def checkout(self) -> Path:
        return self.fixture.checkout

    def head(self) -> str:
        return git(self.checkout, "rev-parse", "HEAD").strip()

    def restore_until_the_test_ends(self, relative: str) -> Path:
        """An input the test edits goes back to its committed state with the test."""
        self.addCleanup(git, self.checkout, "checkout", "-q", "--", relative)
        return self.checkout / relative

    def hook(self, name: str, text: str) -> Path:
        script = self.fixture.root / "hooks" / name
        script.parent.mkdir(exist_ok=True)
        script.write_text(f"#!/bin/sh\n{text}\n")
        script.chmod(0o755)
        return script

    def builds(self) -> list[str]:
        log = self.fixture.builds
        return log.read_text().splitlines() if log.exists() else []

    def test_every_published_slice_carries_the_record_of_its_own_executable(self):
        hashes = record.Hashes(self.checkout)
        for framework in self.slices():
            name = framework.name.removesuffix(".framework")
            platform = "ios" if framework.parent.name == packaging.SLICE_DEVICE else "ios-simulator"
            with self.subTest(framework.relative_to(self.output).as_posix()):
                data = self.record_in(framework)
                self.assertEqual(data["format"], record.STAMP_FORMAT)
                self.assertEqual(data["framework"], name)
                self.assertEqual(data["family"], record.family_of(name))
                self.assertEqual(data["platform"], platform)
                self.assertEqual(data["binary"], record.macho_identity(framework / name).uuid)
                self.assertEqual(data["commit"], self.head())
                self.assertEqual(data["dirty_count"], 0)
                self.assertEqual(
                    data["inputs"], record.inputs_digest(hashes.family(data["family"]))
                )
                self.assertEqual(data["arguments"], self.ANDROID_ARGUMENTS)
                self.assertNotIn("darwin/", json.dumps(data))

    def test_the_record_of_the_runtime_names_the_executable_its_build_holds(self):
        # A package of its own: the builds the shared package was made from may be built again.
        output, result = self.package_again("live")
        self.assertEqual(result.returncode, 0, result.stderr)
        for sdk in (packaging.DEVICE, packaging.SIMULATOR):
            slice_name = (
                packaging.SLICE_DEVICE if sdk is packaging.DEVICE else packaging.SLICE_SIMULATOR
            )
            published = output / f"{packaging.RUNTIME}.xcframework" / slice_name
            with self.subTest(sdk.name):
                live = record.macho_identity(self.runtime_tree_framework(sdk) / packaging.RUNTIME)
                data = self.record_in(published / f"{packaging.RUNTIME}.framework")
                self.assertEqual(data["binary"], live.uuid)
                self.assertEqual(data["platform"], live.platform)

    def test_each_runtime_tree_is_built_before_its_frameworks_are_published(self):
        created = self.fixture.root / "built-before-the-xcframeworks"
        self.addCleanup(created.unlink, True)
        script = self.hook(
            "created", f'[ -e "{created}" ] || cat "{self.fixture.builds}" > "{created}"'
        )
        before = len(self.builds())
        output, result = self.package_again("builds", hooks={packaging.CREATE_HOOK: script})
        self.assertEqual(result.returncode, 0, result.stderr)
        # The trees are named as the script names them: by their folder, in the checkout.
        for logged in (self.builds()[before:], created.read_text().splitlines()):
            for sdk in (packaging.DEVICE, packaging.SIMULATOR):
                self.assertTrue(
                    any(
                        line.startswith("--build ") and line.endswith(f"/.build/{sdk.tree}")
                        for line in logged
                    ),
                    (sdk.tree, logged),
                )

    def test_an_input_that_a_build_changes_fails_packaging_and_publishes_nothing(self):
        header = self.restore_until_the_test_ends("darwin/platform/host_battery.hpp")
        script = self.hook("edit", f'echo "// edited by a build" >> "{header}"')
        output, result = self.package_again("edited", hooks={packaging.BUILD_HOOK: script})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("runtime input files changed while packaging", result.stderr)
        self.assertIn("darwin/platform/host_battery.hpp", result.stderr)
        # It stops where the record is made: the check before publishing is not the one that fails.
        self.assertIn("the frameworks cannot be recorded as packaged", result.stderr)
        self.assertNotIn("the inputs or a build changed while packaging", result.stderr)
        self.assertFalse(output.exists())

    def test_a_runtime_tree_that_fails_to_build_fails_packaging(self):
        script = self.hook("fail", "exit 3")
        output, result = self.package_again("failed", hooks={packaging.BUILD_HOOK: script})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("could not build the runtime tree .build/", result.stderr)
        self.assertFalse(output.exists())

    def test_a_runtime_built_again_after_it_was_staged_fails_packaging(self):
        live = self.runtime_tree_framework(packaging.DEVICE) / packaging.RUNTIME
        original = live.read_bytes()
        self.addCleanup(live.write_bytes, original)
        other = (
            self.checkout
            / ".build"
            / packaging.DEVICE.tree
            / "lib"
            / f"{packaging.AOT}.framework"
            / packaging.AOT
        )
        script = self.hook("again", f'cp "{other}" "{live}"')
        output, result = self.package_again("again", hooks={packaging.CREATE_HOOK: script})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(f"the staged {packaging.RUNTIME} (ios) is not the executable", result.stderr)
        self.assertFalse(output.exists())

    def test_a_runtime_that_has_no_build_output_after_it_was_staged_fails_packaging(self):
        live = self.runtime_tree_framework(packaging.DEVICE) / packaging.RUNTIME
        original = live.read_bytes()
        self.addCleanup(live.write_bytes, original)
        script = self.hook("remove", f'rm -f "{live}"')
        output, result = self.package_again("removed", hooks={packaging.CREATE_HOOK: script})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(f"{packaging.RUNTIME} (ios) has no build output", result.stderr)
        self.assertFalse(output.exists())

    def test_an_input_changed_after_the_record_fails_packaging_before_it_publishes(self):
        header = self.restore_until_the_test_ends("darwin/platform/host_battery.hpp")
        script = self.hook("late", f'echo "// edited late" >> "{header}"')
        output, result = self.package_again("late", hooks={packaging.SIGN_HOOK: script})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("runtime input files changed while packaging", result.stderr)
        self.assertIn("the inputs or a build changed while packaging", result.stderr)
        self.assertFalse(output.exists())

    def test_inputs_with_uncommitted_changes_are_recorded_by_count_and_named_in_a_warning(self):
        header = self.restore_until_the_test_ends("darwin/platform/host_battery.hpp")
        header.write_text(header.read_text() + "// changed after the commit\n")
        output, result = self.package_again("changed", sdks=(packaging.DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("1 runtime input files have uncommitted changes", result.stderr)
        self.assertIn("darwin/platform/host_battery.hpp", result.stderr)
        for framework in sorted(output.glob("*.xcframework/*/*.framework")):
            text = (framework / record.STAMP_NAME).read_text()
            self.assertEqual(json.loads(text)["dirty_count"], 1)
            self.assertNotIn("host_battery", text)

    def test_a_checkout_that_is_not_a_work_tree_fails_packaging(self):
        away = self.checkout / ".git-away"
        (self.checkout / ".git").rename(away)
        self.addCleanup(away.rename, self.checkout / ".git")
        output, result = self.package_again("no-git", sdks=(packaging.DEVICE,))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("is not the top level of a Git work tree", result.stderr)
        self.assertFalse(output.exists())

    def test_a_run_for_one_sdk_records_the_slices_of_that_sdk_and_its_own_commit(self):
        output, result = self.package_again("device", sdks=(packaging.DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("stamp-packaged-runtime", result.stderr)
        for framework in sorted(output.glob("*.xcframework/*/*.framework")):
            data = self.record_in(framework)
            self.assertEqual(data["platform"], "ios")
            self.assertEqual(data["commit"], self.head())
            self.assertEqual(data["arguments"], "--runtimes android --sdk device")

    def rebuilt(self, sdk: packaging.Sdk) -> None:
        """The runtime of one SDK built again, with another executable than the one it had."""
        live = self.runtime_tree_framework(sdk) / packaging.RUNTIME
        before = record.macho_identity(live).uuid
        self.addCleanup(self.fixture.build_runtime, sdk, sdk.vulkan_driver)
        self.fixture.build_runtime(sdk, sdk.vulkan_driver, "MesaEGL")
        self.assertNotEqual(record.macho_identity(live).uuid, before)

    def test_a_run_after_only_one_sdk_was_built_again_records_each_slice_as_it_is(self):
        for rebuilt, other in (
            (packaging.DEVICE, packaging.SIMULATOR),
            (packaging.SIMULATOR, packaging.DEVICE),
        ):
            with self.subTest(rebuilt.name):
                other_before = record.macho_identity(
                    self.runtime_tree_framework(other) / packaging.RUNTIME
                ).uuid
                self.rebuilt(rebuilt)
                output, result = self.package_again(f"rebuilt-{rebuilt.name}")
                self.assertEqual(result.returncode, 0, result.stderr)
                slices = {
                    sdk: self.record_in(
                        output
                        / f"{packaging.RUNTIME}.xcframework"
                        / (
                            packaging.SLICE_DEVICE
                            if sdk is packaging.DEVICE
                            else packaging.SLICE_SIMULATOR
                        )
                        / f"{packaging.RUNTIME}.framework"
                    )
                    for sdk in (packaging.DEVICE, packaging.SIMULATOR)
                }
                self.assertEqual(
                    slices[rebuilt]["binary"],
                    record.macho_identity(
                        self.runtime_tree_framework(rebuilt) / packaging.RUNTIME
                    ).uuid,
                )
                self.assertEqual(slices[other]["binary"], other_before)
                self.assertNotEqual(slices[rebuilt]["binary"], slices[other]["binary"])
                # And each slice, embedded as its own application would, is current.
                for sdk in (rebuilt, other):
                    slice_name = (
                        packaging.SLICE_DEVICE
                        if sdk is packaging.DEVICE
                        else packaging.SLICE_SIMULATOR
                    )
                    app = self.fixture.root / f"{rebuilt.name}-{sdk.name}.app"
                    self.addCleanup(shutil.rmtree, app, True)
                    (app / "Frameworks").mkdir(parents=True)
                    for framework in output.glob(f"*.xcframework/{slice_name}/*.framework"):
                        shutil.copytree(framework, app / "Frameworks" / framework.name)
                    done = subprocess.run(
                        [
                            sys.executable,
                            "-B",
                            str(CHECK),
                            "--repository",
                            str(self.checkout),
                            "--app",
                            str(app),
                        ],
                        check=False,
                        stdin=subprocess.DEVNULL,
                        capture_output=True,
                        text=True,
                        env=clean_environment(),
                        timeout=120,
                    )
                    self.assertEqual(done.returncode, 0, done.stderr)

    def test_the_record_is_in_the_aot_seal_and_the_binaries_are_untouched(self):
        for framework in self.slices():
            with self.subTest(framework.relative_to(self.output).as_posix()):
                if framework.name == f"{packaging.AOT}.framework":
                    self.assertTrue(packaging.codesign_verifies(framework))
                names = sorted(path.name for path in framework.iterdir())
                self.assertIn(record.STAMP_NAME, names)
                self.assertIn(framework.name.removesuffix(".framework"), names)


class NestedPathCase:
    """An application that is a clone of its own below the checkout, as Deckarium's is.

    The phase runs `$SRCROOT/../scripts/check-packaged-runtime.py`, which resolves
    to the checkout's script: the commit it compares with is the checkout's, not
    the clone's, and a commit in the clone changes nothing.
    """

    PROJECT: Path
    # Whether the application's folder is a repository of its own, as Deckarium's is.
    OWN_REPOSITORY = True
    X86_64_TREE = "kernarium-runtime-ios-device-x86_64-4k"

    @classmethod
    def setUpClass(cls) -> None:
        super().setUpClass()
        checkout = cls.fixture.checkout
        cls.addClassCleanup(shutil.rmtree, checkout / ".build" / cls.X86_64_TREE, True)
        cls.fixture.configure(cls.X86_64_TREE, cls.fixture.root / packaging.DEVICE.gpu_directory)
        cls.fixture.build_runtime(
            packaging.DEVICE,
            packaging.DEVICE.vulkan_driver,
            name=packaging.X86_64_RUNTIME,
            tree_name=cls.X86_64_TREE,
            source=X86_64_JIT,
        )
        cls.x86_64_output = cls.fixture.root / "published-x86_64"
        result = cls.fixture.package(cls.x86_64_output, sdks=(packaging.DEVICE,), runtimes="x86_64")
        if result.returncode != 0:
            raise AssertionError(f"packaging failed ({result.returncode}): {result.stderr}")

    def setUp(self) -> None:
        self.script = phase(self.PROJECT)[1]
        self.nested = self.fixture.checkout / self.PROJECT.parents[1].name
        if self.OWN_REPOSITORY:
            self.addCleanup(shutil.rmtree, self.nested, True)
            self.nested_head = make_repository(self.nested, ("README.md",))
        else:
            self.nested.mkdir(exist_ok=True)
            self.nested_head = None
        self.apps = {}
        for family, output in (("android", self.output), ("x86_64", self.x86_64_output)):
            app = self.fixture.root / f"{family}.app"
            self.addCleanup(shutil.rmtree, app, True)
            (app / "Frameworks").mkdir(parents=True)
            for framework in output.glob(f"*.xcframework/{packaging.SLICE_DEVICE}/*.framework"):
                shutil.copytree(framework, app / "Frameworks" / framework.name)
            self.apps[family] = app

    def run_nested(self, family: str, **options) -> subprocess.CompletedProcess:
        # The phase text as it is, from the application's own folder in the checkout.
        return run_phase(self.script, self.apps[family], self.nested, **options)

    def test_a_current_runtime_of_either_family_passes_a_device_build_from_the_nested_folder(self):
        outer = git(self.fixture.checkout, "rev-parse", "HEAD").strip()
        self.assertNotEqual(self.nested_head, outer)  # the commit compared with is the checkout's
        for family in self.apps:
            for build in BUILDS:
                with self.subTest(family=family, build=build):
                    result = self.run_nested(family, configuration=build[0], action=build[1])
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr, "")
                    self.assertIn(f"were packaged at {outer[:12]}", result.stdout)

    def test_an_input_of_the_checkout_that_changed_makes_either_family_stale(self):
        header = self.fixture.checkout / "darwin/platform/host_battery.hpp"
        self.addCleanup(git, self.fixture.checkout, "checkout", "-q", "--", "darwin")
        header.write_text(header.read_text() + "// changed after packaging\n")
        for family in self.apps:
            with self.subTest(family):
                result = self.run_nested(family)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("error: the packaged runtime in", result.stderr)
                self.assertIn("darwin/platform/host_battery.hpp", result.stderr)
                found = override_id(result)
                self.assertEqual(self.run_nested(family, action="install").returncode, 1)
                taken = self.run_nested(family, override=f"{found} measuring")
                self.assertEqual(taken.returncode, 0, taken.stderr)
                self.assertIn(f"carries {found} (measuring)", taken.stderr)

    def test_a_commit_in_the_nested_clone_changes_nothing(self):
        if not self.OWN_REPOSITORY:
            self.skipTest("the application's folder is part of the checkout")
        write(self.nested, "App.swift", "// a change of the application\n")
        commit(self.nested, "change the application")
        for family in self.apps:
            with self.subTest(family):
                result = self.run_nested(family)
                self.assertEqual(result.returncode, 0, result.stderr)


class AndariumNestedPathTests(NestedPathCase, packaging.PackagingFixtureCase):
    PROJECT = REPOSITORY / "Andarium/Andarium.xcodeproj/project.xcproj"
    OWN_REPOSITORY = False


class SourceTests(unittest.TestCase):
    def test_packaging_records_the_inputs_before_it_builds_and_the_bytes_before_it_publishes(
        self,
    ) -> None:
        script = (REPOSITORY / record.PACKAGING_SCRIPT).read_text()
        for step in ("begin", "stamp", "verify"):
            self.assertEqual(script.count(f'stamp-packaged-runtime.py" {step}'), 1, step)
        begin = script.index('stamp-packaged-runtime.py" begin')
        build = script.index('"$CMAKE" --build "$ROOT_DIR/.build/$runtime_tree"')
        stamp = script.index('stamp-packaged-runtime.py" stamp')
        verify = script.index('stamp-packaged-runtime.py" verify')
        # The inputs are taken, then the trees are built, then the frameworks are staged ...
        self.assertLess(begin, build)
        self.assertLess(build, script.index('"$XCODEBUILD" -create-xcframework'))
        # ... then the record is made with the binaries final: after the strip, before the AOT
        # framework is signed so that its seal covers the record ...
        self.assertGreater(stamp, script.index("strip_debug_maps $RUNTIME_FRAMEWORKS"))
        self.assertLess(stamp, script.index('"$CODESIGN" --force --sign - "$slice_framework"'))
        # ... and the package is held to it again once nothing else changes it, before it is
        # published.
        self.assertGreater(verify, script.index('"$CODESIGN" --force --sign - "$slice_framework"'))
        self.assertLess(verify, script.index("publish-prefix.py"))

    def test_the_binary_of_a_framework_is_found_by_its_name(self) -> None:
        self.assertEqual(
            record.runtime_binary(Path("/x/KRuntime_6_18_4K.framework")),
            Path("/x/KRuntime_6_18_4K.framework/KRuntime_6_18_4K"),
        )

    def test_the_scripts_say_what_the_check_does_not_prove(self) -> None:
        text = CHECK.read_text()
        self.assertIn("does not prove", text)


if __name__ == "__main__":
    unittest.main(verbosity=2)
