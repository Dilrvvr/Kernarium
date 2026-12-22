#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A device build refuses a packaged runtime that is not what the commit it builds makes.

scripts/stamp-packaged-runtime.py writes PackagedFrom.json into the device slice
of every framework a package holds, from the content of the runtime inputs, the
identity of the executable and the digests of what was read beside the commit,
and scripts/check-packaged-runtime.py reads it back from the frameworks of a
built application. Each case builds a synthetic Git repository that holds one
file of each kind of input and synthetic Mach-O build outputs, packages them
with the real stamping script, embeds them in a synthetic application, then
changes one thing and runs the real check. The packaging script itself, with the
clone it builds a device's runtimes from, runs in PackagingRecordTests over its
own fixture. The "Check packaged runtime" build phase of Andarium is run from its
own text: a device build runs the check, an archive refuses what an override
would let a build carry, and a Simulator build does not start it. BuildPhaseCase
and NestedPathCase are the same tests for Deckarium's project, which Deckarium's
own tooling tests run.
"""

from __future__ import annotations

import ast
import hashlib
import importlib.util
import json
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
CHECK = REPOSITORY / "scripts/check-packaged-runtime.py"
STAMP = REPOSITORY / "scripts/stamp-packaged-runtime.py"
FRONT = REPOSITORY / "scripts/package-from-commit.py"
OUTPUT_HELPER = REPOSITORY / "scripts/package-output.py"
sys.path.insert(0, str(REPOSITORY / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import automation_shards  # noqa: E402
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
HINT = "Package the runtime again (the script builds it from the commit)"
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
    "kernel/CMakeLists.txt",
    "kernel/common/gpu/virtio_gpu_uml.h",
    "tools/arm64-tests/sme_encoding_table.py",
)
# The inputs of one family: the accepted kernel a runtime embeds, and what only FEXCore needs.
FAMILY_INPUTS = {
    record.LINUX: (
        "kernel/mainline-6.18/artifacts/accepted-4k.env",
        "tools/rootfs/boot-ramdisk/accepted-aarch64.env",
    ),
    record.ANDROID: (
        "kernel/mainline-6.18/artifacts/accepted-android-4k.env",
        "kernel/common/config/darwin-uml.fragment",
        "android/lineage-24/metadata/accepted-aot.env",
        "android/lineage-24/metadata/accepted-release.env",
    ),
    record.X86_64: (
        "kernel/mainline-6.18/slices/x86_64/artifacts/accepted-4k.env",
        "tools/rootfs/boot-ramdisk/accepted-x86_64.env",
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
# The ignored inputs a runtime tree reads, per family: the CMake cache variable
# that names each and the folder the fixture keeps for it.
TREE_INPUTS = {
    record.LINUX: (
        ("UML_MAINLINE_618_KERNEL_ARTIFACT_DIR", "linux-kernel"),
        ("UML_BOOT_BASE_ARCHIVE", "linux-boot-base"),
        ("UML_IOS_NETWORK_DEPENDENCY_PREFIX", "network"),
    ),
    record.ANDROID: (
        ("UML_ANDROID17_KERNEL_ARTIFACT_DIR", "android-kernel"),
        ("UML_IOS_NETWORK_DEPENDENCY_PREFIX", "network"),
    ),
    record.X86_64: (
        ("UML_MAINLINE_618_KERNEL_ARTIFACT_DIR", "x86-kernel"),
        ("UML_BOOT_BASE_ARCHIVE", "x86-boot-base"),
        ("UML_IOS_NETWORK_DEPENDENCY_PREFIX", "network"),
        ("UML_IOS_X86_DEPENDENCY_PREFIX", "x86"),
    ),
}
EXTERNAL_KEYS = {
    record.LINUX: {"gpu-prefix", "kernel", "boot-base", "network-prefix"},
    record.ANDROID: {"gpu-prefix", "kernel", "network-prefix"},
    record.X86_64: {"gpu-prefix", "kernel", "boot-base", "network-prefix", "x86-prefix"},
    record.GPU: {"gpu-prefix"},
}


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
    """A repository that stands for the clone of the commit, the build trees the clone made, a
    package stage and a built application."""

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
        self.built = root / "built"
        self.stage = root / "stage"
        self.app = root / "Fixture.app"
        self.ignored = root / "ignored"
        self.trees = root / "trees"
        self.generation = 0
        folders = ["gpu", "linux-kernel", "android-kernel", "x86-kernel", "network", "x86"]
        for name in (*folders, "linux-boot-base", "x86-boot-base"):
            write(self.ignored, f"{name}/content", f"{name}\n")
        for family in TREE_INPUTS:
            self.configure(family)

    def configure(self, family: str, **changes: object) -> None:
        """The CMake cache of a family's build tree; a value of None leaves the variable out."""
        values = {"UML_APPLE_GPU_DEPENDENCY_PREFIX": self.ignored / "gpu"}
        values.update((variable, self.ignored / folder) for variable, folder in TREE_INPUTS[family])
        values.update(changes)
        text = "".join(f"{k}:PATH={v}\n" for k, v in values.items() if v is not None)
        write(self.trees, f"{family}/CMakeCache.txt", text)

    def build(self, names: tuple[str, ...] = FRAMEWORKS, sdks: tuple[str, ...] = tuple(SLICES)):
        """Build outputs: a new executable, with an identity of its own, of each framework."""
        self.generation += 1
        for sdk in sdks:
            for name in names:
                framework = self.built / sdk / f"{name}.framework"
                framework.mkdir(parents=True, exist_ok=True)
                binary = macho(f"{name} {sdk} {self.generation}", SLICES[sdk][1])
                (framework / name).write_bytes(binary)

    def built_binary(self, name: str, sdk: str = "device") -> Path:
        return self.built / sdk / f"{name}.framework" / name

    def restage(self, names: tuple[str, ...] = FRAMEWORKS) -> None:
        """The stage a package is made of: a copy of each build output in the slice of its SDK."""
        shutil.rmtree(self.stage, ignore_errors=True)
        for sdk, (slice_name, _) in SLICES.items():
            for name in names:
                source = self.built / sdk / f"{name}.framework"
                framework = self.stage / f"{name}.xcframework" / slice_name / f"{name}.framework"
                shutil.copytree(source, framework)
                (framework / "Info.plist").write_bytes(b"<plist/>\n")

    def staged(self, name: str = RUNTIME, sdk: str = "device") -> Path:
        return self.stage / f"{name}.xcframework/{SLICES[sdk][0]}/{name}.framework"

    def staged_stamps(self) -> list[Path]:
        return sorted(self.stage.glob(f"**/{record.STAMP_NAME}"))

    def stamp(
        self,
        repository: Path | None = None,
        arguments: str = ARGUMENTS,
        configure: tuple[str, ...] = (),
        families: tuple[str, ...] = tuple(TREE_INPUTS),
        ignored: bool = False,
    ) -> subprocess.CompletedProcess:
        command = [self.python, "-B", str(STAMP), "--repository", str(repository or self.repo)]
        command += ["--stage", str(self.stage), "--arguments", arguments]
        for family in families:
            command += ["--tree", f"{family}={self.trees / family}"]
        for name in configure:
            command += ["--configure", name]
        if ignored:
            command.append("--ignore-uncommitted")
        return subprocess.run(
            command,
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
        configure: tuple[str, ...] = (),
    ) -> subprocess.CompletedProcess:
        """A packaging run: the outputs built, staged and recorded."""
        self.build(names)
        self.restage(names)
        return self.stamp(repository, arguments, configure)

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

    def packaged_and_embedded(
        self, names: tuple[str, ...] = FRAMEWORKS, configure: tuple[str, ...] = ()
    ) -> None:
        result = self.package(names, configure=configure)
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


def check_module():
    location = importlib.util.spec_from_file_location("check_packaged_runtime", CHECK)
    module = importlib.util.module_from_spec(location)
    location.loader.exec_module(module)
    return module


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
    def test_every_device_slice_records_its_executable_the_inputs_and_what_was_read(self) -> None:
        stamps = self.fixture.staged_stamps()
        self.assertEqual(len(stamps), len(FRAMEWORKS))
        hashes = record.Hashes(self.fixture.repo)
        for path in stamps:
            data = json.loads(path.read_text())
            name = path.parent.name.removesuffix(".framework")
            family = record.family_of(name)
            with self.subTest(name):
                self.assertEqual(path.parent.parent.name, "ios-arm64")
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
                            "inputs",
                            "external",
                            "configure",
                            "ignored_uncommitted",
                            "arguments",
                            "packaged_at",
                        ]
                    ),
                )
                self.assertEqual(data["format"], record.STAMP_FORMAT)
                self.assertEqual(data["framework"], name)
                self.assertEqual(data["family"], family)
                self.assertEqual(data["platform"], "ios")
                self.assertEqual(
                    data["binary"], record.macho_identity(self.fixture.built_binary(name)).uuid
                )
                self.assertEqual(data["commit"], self.fixture.first)
                self.assertEqual(data["inputs"], record.inputs_digest(hashes.family(family)))
                self.assertEqual(set(data["external"]), EXTERNAL_KEYS[family])
                self.assertEqual(data["configure"], [])
                self.assertIs(data["ignored_uncommitted"], False)
                self.assertEqual(data["arguments"], ARGUMENTS)
                self.assertRegex(data["packaged_at"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")

    def test_the_digest_of_an_ignored_input_is_of_what_the_runtime_read(self) -> None:
        def external() -> dict:
            return {name: self.fixture.stamp_of(name)["external"] for name in FRAMEWORKS}

        before = external()
        write(self.fixture.ignored, "android-kernel/content", "another bundle\n")
        self.fixture.packaged_and_embedded()
        after = external()
        for name in FRAMEWORKS:
            with self.subTest(name):
                changed = {key for key in before[name] if before[name][key] != after[name][key]}
                expected = {"kernel"} if record.family_of(name) == record.ANDROID else set()
                self.assertEqual(changed, expected)

    def test_a_tree_that_does_not_name_what_it_read_records_nothing(self) -> None:
        for family in (record.LINUX, record.ANDROID, record.X86_64):
            variable = TREE_INPUTS[family][0][0]
            with self.subTest(family):
                self.fixture.configure(family, **{variable: None})
                self.fixture.restage()
                result = self.fixture.stamp()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(f"the {family} runtime tree sets no {variable}", result.stderr)
                self.assertEqual(self.fixture.staged_stamps(), [])
                self.fixture.configure(family)
        for family in TREE_INPUTS:
            self.fixture.configure(family, UML_APPLE_GPU_DEPENDENCY_PREFIX=None)
        self.fixture.restage()
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(
            "no runtime tree of this package sets UML_APPLE_GPU_DEPENDENCY_PREFIX", result.stderr
        )

    def test_a_framework_whose_family_has_no_tree_records_nothing(self) -> None:
        self.fixture.restage()
        result = self.fixture.stamp(families=(record.LINUX, record.ANDROID))
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("the x86_64 runtime has no build tree", result.stderr)
        self.assertEqual(self.fixture.staged_stamps(), [])

    def test_an_ignored_input_that_is_not_there_records_nothing(self) -> None:
        shutil.rmtree(self.fixture.ignored / "x86")
        self.fixture.restage()
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("is not an input the record can name", result.stderr)
        self.assertEqual(self.fixture.staged_stamps(), [])

    def test_the_aot_component_records_the_artifact_it_was_made_from(self) -> None:
        names = (FAMILY_RUNTIME[record.ANDROID], "UmlArm64Aot")
        write(self.fixture.ignored, "aot/artifact.json", "{}\n")
        self.fixture.configure(record.ANDROID, UML_AOT_ARTIFACT=self.fixture.ignored / "aot")
        self.fixture.packaged_and_embedded(names)
        expected = record.path_digest(self.fixture.ignored / "aot")
        for name in names:
            self.assertEqual(self.fixture.stamp_of(name)["external"]["aot"], expected, name)
        # A tree that names none took the accepted release's installed artifact.
        self.fixture.configure(record.ANDROID)
        release = "android/lineage-24/metadata/accepted-release.env"
        write(self.fixture.repo, release, "LINEAGE24_ACCEPTED_DIRECTORY_NAME='release'\n")
        commit(self.fixture.repo, "name the release")
        write(self.fixture.repo, ".build/android/aot/release/artifact.json", "{}\n")
        self.fixture.packaged_and_embedded(names)
        installed = record.path_digest(self.fixture.repo / ".build/android/aot/release")
        self.assertEqual(self.fixture.stamp_of("UmlArm64Aot")["external"]["aot"], installed)
        write(self.fixture.repo, release, "# names none\n")
        commit(self.fixture.repo, "name none")
        result = self.fixture.package(names)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("names no release directory", result.stderr)

    def test_the_names_of_the_values_the_run_was_given_are_recorded(self) -> None:
        self.fixture.packaged_and_embedded(configure=("UML_ONE", "UML_TWO"))
        for name in FRAMEWORKS:
            self.assertEqual(self.fixture.stamp_of(name)["configure"], ["UML_ONE", "UML_TWO"])

    def test_a_run_that_prints_nothing_else_names_what_it_recorded(self) -> None:
        result = self.fixture.package()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertEqual(
            result.stdout.strip(),
            f"stamp-packaged-runtime: {len(FRAMEWORKS)} frameworks record "
            f"{self.fixture.first[:12]}",
        )

    def test_the_binaries_and_the_plists_are_left_as_they_were(self) -> None:
        for name in FRAMEWORKS:
            framework = self.fixture.staged(name)
            self.assertEqual(
                (framework / name).read_bytes(), self.fixture.built_binary(name).read_bytes()
            )
            self.assertEqual((framework / "Info.plist").read_bytes(), b"<plist/>\n")
            self.assertEqual(
                sorted(path.name for path in framework.iterdir()),
                sorted([name, "Info.plist", record.STAMP_NAME]),
            )
            self.assertFalse((self.fixture.staged(name, "simulator") / record.STAMP_NAME).exists())

    def test_a_package_outside_a_git_work_tree_fails_and_records_nothing(self) -> None:
        loose = self.root / "loose"
        loose.mkdir()
        self.fixture.restage()
        result = self.fixture.stamp(loose)
        self.assertEqual(result.returncode, 1)
        self.assertIn("is not the top level of a Git work tree with a commit", result.stderr)
        self.assertEqual(self.fixture.staged_stamps(), [])

    def test_a_checkout_inside_another_work_tree_is_not_a_work_tree_of_its_own(self) -> None:
        # A source export unpacked below a checkout that ignores it: Git there answers with the
        # parent's commit, which is not the commit of what is packaged.
        parent = self.root / "parent"
        make_repository(parent, ("darwin/parent.cpp",))
        write(parent, ".gitignore", "export/\n")
        commit(parent, "ignore the export")
        inner = parent / "export"
        shutil.copytree(self.fixture.repo, inner, ignore=shutil.ignore_patterns(".git"))
        self.fixture.restage()
        result = self.fixture.stamp(inner)
        self.assertEqual(result.returncode, 1)
        self.assertIn("is not the top level of a Git work tree", result.stderr)

    def test_a_repository_with_no_commit_fails(self) -> None:
        empty = self.root / "empty"
        empty.mkdir()
        git(empty, "init", "-q", "--template=", ".")
        self.fixture.restage()
        result = self.fixture.stamp(empty)
        self.assertEqual(result.returncode, 1)
        self.assertIn("with a commit", result.stderr)

    def test_a_file_of_the_commit_changed_while_building_records_nothing(self) -> None:
        for what in ("edited", "added", "deleted", "moved"):
            with self.subTest(what):
                self.fixture.restage()
                name = INPUT_FILE
                if what == "edited":
                    write(self.fixture.repo, INPUT_FILE, "// edited by a build\n")
                elif what == "added":
                    name = "darwin/generated.cpp"
                    write(self.fixture.repo, name, "// by a build\n")
                elif what == "deleted":
                    (self.fixture.repo / INPUT_FILE).unlink()
                else:
                    git(self.fixture.repo, "mv", INPUT_FILE, "darwin/cpu/x86_64/moved.md")
                result = self.fixture.stamp()
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(
                    "1 files of the commit changed while the runtimes were built", result.stderr
                )
                self.assertIn(name, result.stderr)
                self.assertEqual(self.fixture.staged_stamps(), [])
                git(self.fixture.repo, "reset", "-q", "--hard")
                git(self.fixture.repo, "clean", "-q", "-fd")

    def test_a_change_that_is_not_an_input_or_has_no_effect_is_no_change(self) -> None:
        self.fixture.restage()
        write(self.fixture.repo, "darwin/README.md", "# a note\n")
        write(self.fixture.repo, "darwin/app/macos/main.mm", "// the macOS app\n")
        original = (self.fixture.repo / INPUT_FILE).read_text()
        write(self.fixture.repo, INPUT_FILE, "// a detour\n")
        write(self.fixture.repo, INPUT_FILE, original)
        os.utime(self.fixture.repo / "CMakeLists.txt", (1, 1))
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_change_to_the_inputs_of_another_family_fails_only_that_family(self) -> None:
        names = (FAMILY_RUNTIME[record.X86_64], "MesaEGL")
        self.fixture.restage(names)
        write(self.fixture.repo, FAMILY_INPUTS[record.ANDROID][0], "// another kernel\n")
        self.assertEqual(self.fixture.stamp().returncode, 0)
        write(self.fixture.repo, FAMILY_INPUTS[record.X86_64][0], "// the kernel it embeds\n")
        self.fixture.restage(names)
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 1)
        self.assertIn("files of the commit changed while the runtimes were built", result.stderr)

    def test_a_stage_with_no_device_framework_or_an_unknown_one_is_an_error(self) -> None:
        shutil.rmtree(self.fixture.stage)
        self.fixture.stage.mkdir()
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 1)
        self.assertIn("no device framework below", result.stderr)
        simulator = self.fixture.staged(RUNTIME, "simulator")
        simulator.mkdir(parents=True)
        (simulator / RUNTIME).write_bytes(macho("simulator", 7))
        self.assertIn("no device framework below", self.fixture.stamp().stderr)
        framework = self.fixture.stage / "Other.xcframework/ios-arm64/Other.framework"
        framework.mkdir(parents=True)
        (framework / "Other").write_bytes(macho("other", 2))
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Other.framework is not a framework the record knows", result.stderr)

    def test_a_framework_with_no_arm64_executable_is_an_error(self) -> None:
        self.fixture.restage()
        (self.fixture.staged() / RUNTIME).write_bytes(b"not a Mach-O\n")
        result = self.fixture.stamp()
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"{RUNTIME} has no arm64 executable", result.stderr)


class PathDigestTests(unittest.TestCase):
    def test_a_folder_is_named_by_its_files_and_links_and_their_names(self) -> None:
        with tempfile.TemporaryDirectory(prefix="packaged-runtime.") as scratch:
            folder = Path(scratch) / "prefix"
            write(folder, "lib/one", "1\n")
            seen = [record.path_digest(folder)]
            self.assertEqual(seen[0], record.path_digest(folder))

            def changed(what: str) -> None:
                with self.subTest(what):
                    now = record.path_digest(folder)
                    self.assertNotIn(now, seen)
                    seen.append(now)

            write(folder, "lib/one", "2\n")
            changed("the content")
            (folder / "lib/one").rename(folder / "lib/two")
            changed("a name")
            write(folder, "include/three", "3\n")
            changed("a file more")
            (folder / "current").symlink_to("lib")
            changed("a link to a folder")
            (folder / "current").unlink()
            (folder / "current").symlink_to("include")
            changed("a link that leads elsewhere")
            self.assertEqual(
                record.path_digest(folder / "lib/two"), record.path_digest(folder / "lib/two")
            )
            with self.assertRaises(record.RuntimeRecordError):
                record.path_digest(folder / "missing")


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

    def assert_no_build_takes_it(self, *reasons: str) -> None:
        """Refused by a device build and an archive, with or without the override."""
        stale, _, _ = check_module().findings(
            self.fixture.repo, check_module().embedded_frameworks(self.fixture.app), False
        )
        expected = record.override_id([item.member() for item in stale])
        for action in ("build", "install"):
            for override in (None, f"{expected} a reason"):
                with self.subTest(action=action, override=override):
                    result = self.fixture.check(action=action, override=override)
                    self.assert_stale(result, *reasons, HINT)
                    self.assertNotIn(f"{record.OVERRIDE_ENV}='", result.stderr)
                    self.assertNotIn("warning:", result.stderr)
                    if override:
                        self.assertIn(f"{record.OVERRIDE_ENV} does not apply to", result.stderr)

    def test_a_package_made_with_ignore_uncommitted_is_refused_and_never_excused(self) -> None:
        self.fixture.build()
        self.fixture.restage()
        self.assertEqual(self.fixture.stamp(ignored=True).returncode, 0)
        self.fixture.embed()
        self.assertIs(self.fixture.stamp_of()["ignored_uncommitted"], True)
        self.assert_no_build_takes_it("it was packaged with --ignore-uncommitted")

    def test_a_record_of_an_older_format_or_without_the_field_is_never_excused(self) -> None:
        for name, change, reason in (
            ("older", {"format": record.STAMP_FORMAT - 1}, "is not a format"),
            ("no field", {}, "is not the record of"),
        ):
            with self.subTest(name):
                self.fixture.packaged_and_embedded()
                for framework in FRAMEWORKS:
                    data = self.fixture.stamp_of(framework)
                    del data["ignored_uncommitted"]
                    data.update(change)
                    self.fixture.stamp_path(framework).write_text(json.dumps(data))
                self.assert_no_build_takes_it(reason)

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

    def test_inputs_that_the_work_tree_no_longer_holds_are_said_to_differ(self) -> None:
        stamp = self.fixture.stamp_path()
        data = json.loads(stamp.read_text())
        stamp.write_text(json.dumps({**data, "inputs": "0" * 64}))
        self.assert_stale(
            self.fixture.check(), "(the work tree no longer holds the files the change was in)"
        )

    def test_a_runtime_configured_with_values_of_its_own_is_warned_of_and_never_archived(
        self,
    ) -> None:
        self.fixture.packaged_and_embedded(configure=("UML_OWN_VALUE",))
        result = self.fixture.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(
            "warning: the packaged runtime in Fixture.app was configured with values of its own "
            "(UML_OWN_VALUE), which an archive refuses",
            result.stderr,
        )
        archived = self.fixture.check(action="install")
        self.assert_stale(archived, "it was configured with values of its own (UML_OWN_VALUE)")
        excused = self.fixture.check(override="0" * 12 + " a reason", action="install")
        self.assert_stale(excused, f"{record.OVERRIDE_ENV} does not apply to an archive")

    def test_a_framework_without_a_record_fails_and_says_how_to_package_again(self) -> None:
        self.fixture.stamp_path().unlink()
        result = self.fixture.check()
        self.assert_stale(
            result,
            RUNTIME,
            f"it has no {record.STAMP_NAME}: this script did not build it from a commit",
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

    def test_the_findings_of_one_application_name_one_command(self) -> None:
        # Each framework's record is unreadable for a reason of its own, which names it.
        for family, command in ((record.X86_64, "x86_64"), (record.ANDROID, "android")):
            with self.subTest(family):
                self.fixture.embed_without_a_record((FAMILY_RUNTIME[family], *GRAPHICS))
                for name in (FAMILY_RUNTIME[family], *GRAPHICS):
                    older = {"format": record.STAMP_FORMAT - 1, "framework": name}
                    self.fixture.stamp_path(name).write_text(json.dumps(older))
                result = self.fixture.check()
                self.assertEqual(result.returncode, 1, result.stdout)
                hints = {line.partition(HINT)[2] for line in result.stderr.splitlines()} - {""}
                self.assertEqual(hints, {f": {record.PACKAGING_SCRIPT} --runtimes {command}"})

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
            ("no external", {"external": None}),
            ("no configure", {"configure": "UML_X"}),
            ("configure not names", {"configure": [1]}),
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
            f"(the commit {'1' * 12} it was built from is not in this repository)",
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

    def test_a_simulator_slice_in_a_device_application_has_no_record(self) -> None:
        self.fixture.embed(FRAMEWORKS, "ios-arm64-simulator")
        self.assert_stale(self.fixture.check(), f"it has no {record.STAMP_NAME}")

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

    def test_the_id_without_a_reason_is_not_enough(self) -> None:
        for value in (self.id, f"  {self.id}  "):
            with self.subTest(value):
                result = self.fixture.check(override=value)
                self.assert_stale(
                    result, f"{record.OVERRIDE_ENV} carries {self.id} without a reason after it"
                )
                self.assertNotIn("warning:", result.stderr)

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

    def test_the_id_excuses_these_sources_and_not_the_next_ones(self) -> None:
        # The same executables and the same findings by name: other content has another id.
        self.edit_input("further")
        result = self.fixture.check(override=f"{self.id} left over")
        self.assert_stale(result, "does not carry")
        self.assertNotEqual(override_id(result), self.id)
        self.edit_input("changed")
        self.assertEqual(override_id(self.fixture.check()), self.id)

    def test_the_id_follows_uncommitted_content(self) -> None:
        write(self.fixture.repo, INPUT_FILE, "// one\n")
        first = override_id(self.fixture.check())
        write(self.fixture.repo, INPUT_FILE, "// two\n")
        self.assertNotEqual(override_id(self.fixture.check()), first)

    def test_the_id_follows_what_was_found_about_the_same_sources(self) -> None:
        # The work tree holds what it held, and one more file is named: it was changed in a
        # commit and put back without one.
        other = "CMakeLists.txt"
        original = (self.fixture.repo / other).read_text()
        self.edit_input("and back", other)
        write(self.fixture.repo, other, original)
        result = self.fixture.check()
        self.assert_stale(result, other)
        self.assertNotEqual(override_id(result), self.id)

    def test_the_id_follows_the_record_of_the_package(self) -> None:
        # The same sources, executables and findings about a package of a later commit.
        write(self.fixture.repo, INPUT_FILE, f"// {INPUT_FILE}\n")
        commit(self.fixture.repo, "the input back")
        write(self.fixture.repo, NOT_INPUTS[0], "no input\n")
        commit(self.fixture.repo, "no input changed")
        self.fixture.restage()
        self.assertEqual(self.fixture.stamp().returncode, 0)
        self.fixture.embed()
        self.edit_input()
        self.assertNotEqual(override_id(self.fixture.check()), self.id)

    def test_the_id_follows_each_part_of_each_finding(self) -> None:
        base = [
            {"framework": "A", "uuid": "1", "record": ["c"], "current": "x", "reasons": ["r"]},
            {"framework": "B", "uuid": "2", "record": ["c"], "current": "x", "reasons": ["r"]},
        ]
        first = record.override_id(base)
        self.assertRegex(first, r"^[0-9a-f]{12}$")
        self.assertEqual(first, record.override_id(list(reversed(base))))
        self.assertNotEqual(first, record.override_id(base[:1]))
        for key, value in (
            ("uuid", "3"),
            ("record", ["d"]),
            ("current", "y"),
            ("reasons", ["r", "s"]),
        ):
            with self.subTest(key):
                changed = [{**base[0], key: value}, base[1]]
                self.assertNotEqual(first, record.override_id(changed))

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
            "kernel/common/gpu/virtio_gpu_uml.h",
            "kernel/common/video/virtio_video.h",
            "tools/arm64-tests/sme_encoding_table.py",
            "kernel/common/artifacts/KernelArtifact.cmake",
            "tools/rootfs/boot-ramdisk/BootBase.cmake",
            "tools/rootfs/boot-ramdisk/init",
            "tools/rootfs/boot-ramdisk/accepted-x86_64.env",
            "android/lineage-24/metadata/accepted-aot.env",
            "android/lineage-24/metadata/accepted-release.env",
        ):
            with self.subTest(relative):
                self.assertIn(relative, names)

    def test_every_folder_of_ignored_inputs_the_builds_read_is_linked_into_the_run(self) -> None:
        # What a clone of the commit does not hold, it gets by these links.
        location = importlib.util.spec_from_file_location("package_from_commit", FRONT)
        front = importlib.util.module_from_spec(location)
        location.loader.exec_module(front)
        folder = re.compile(r"(?:PROJECT_SOURCE_DIR|source_dir)\}/\.build/([a-z]+)\b")
        read = set()
        # The CMake files a runtime tree includes.
        below = ("Kernarium/Runtime/", "cmake/", "darwin/", "kernel/", "dependencies/cmake/")
        for name in self.tracked(":(glob)**/CMakeLists.txt") + self.tracked(":(glob)**/*.cmake"):
            if name.startswith(below) or name in (
                "CMakeLists.txt",
                "tools/rootfs/boot-ramdisk/BootBase.cmake",
            ):
                read.update(folder.findall((REPOSITORY / name).read_text()))
        self.assertLessEqual({"dependencies", "kernel", "android", "rootfs"}, read)
        self.assertLessEqual(read, set(front.LINKED))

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
        # What the runtimes themselves embed or are generated from.
        embedded = (
            "tools/rootfs/boot-ramdisk/",
            "tools/arm64-tests/sme_encoding_table.py",
            "android/lineage-24/metadata/accepted-",
        )
        for name in names:
            if name.startswith(embedded):
                continue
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


class OutputFolderTests(unittest.TestCase):
    """scripts/package-output.py: where a package may go, and what a run removes."""

    def setUp(self) -> None:
        temporary = self.enterContext(tempfile.TemporaryDirectory(prefix="package-output."))
        self.root = Path(temporary).resolve()
        self.home = self.root / "home"
        self.checkout = self.home / "work" / "CheckOut"
        self.run_folder = self.checkout / ".build" / "run"
        self.run_folder.mkdir(parents=True)

    def helper(self, *arguments: object, cwd: Path | None = None) -> subprocess.CompletedProcess:
        environment = clean_environment()
        environment["HOME"] = str(self.home)
        return subprocess.run(
            [sys.executable, "-B", str(OUTPUT_HELPER), *map(str, arguments)],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            env=environment,
            cwd=cwd or self.root,
            timeout=60,
        )

    def check(self, destination: object, cwd: Path | None = None) -> subprocess.CompletedProcess:
        keep = ["--keep", self.checkout, "--keep", self.run_folder]
        return self.helper("check", *keep, destination, cwd=cwd)

    def package(self, folder: Path) -> Path:
        """A folder that holds every kind of output, of this layout and the retired one."""
        frameworks = (RUNTIME, "UmlArm64Aot", "Lavapipe", "GPTFDisk", "LibZstd")
        for name in frameworks:
            for slice_name, _ in SLICES.values():
                write(folder, f"{name}.xcframework/{slice_name}/{name}.framework/{name}", "x")
            write(folder, f"{name}.xcframework/ios-arm64/dSYMs/{name}.framework.dSYM/Info", "x")
            write(folder, f"{name}.xcframework/Info.plist", "x")
        for name in ("HostBattery", "HostVideoEncoder"):
            write(folder, f"{name}.xcframework/ios-arm64/libuml_x.a", "x")
            write(folder, f"{name}.xcframework/ios-arm64/Headers/x.h", "x")
            write(folder, f"{name}.xcframework/Info.plist", "x")
        for folder_of in (folder, folder / f"{RUNTIME}.xcframework/ios-arm64"):
            write(folder_of, ".DS_Store", "finder")
        return folder

    def tree(self, folder: Path) -> list[str]:
        return sorted(path.relative_to(folder).as_posix() for path in folder.rglob("*"))

    def test_an_absent_an_empty_and_a_package_folder_are_taken(self) -> None:
        empty = self.root / "empty"
        empty.mkdir()
        inside = self.checkout / ".build/kernarium-xcframeworks"
        for folder in (self.root / "absent/yet", empty, self.package(self.root / "full"), inside):
            with self.subTest(folder):
                result = self.check(folder)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, f"{folder}\n")

    def test_anything_else_in_the_folder_is_named_and_refused(self) -> None:
        runtime = f"{RUNTIME}.xcframework"
        cases = {
            "other-project.txt": "other-project.txt",
            ".hidden": ".hidden",
            "Other.xcframework/Info.plist": "Other.xcframework",
            "MoltenVK.xcframework/Info.plist": "MoltenVK.xcframework",
            f"{runtime}/notes.txt": f"{runtime}/notes.txt",
            f"{runtime}/ios-arm64_x86_64-simulator/x": f"{runtime}/ios-arm64_x86_64-simulator",
            f"{runtime}/ios-arm64/notes.txt": f"{runtime}/ios-arm64/notes.txt",
            f"{runtime}/ios-arm64/libuml_x.a": f"{runtime}/ios-arm64/libuml_x.a",
            f"{runtime}/ios-arm64/dSYMs/Mine.dSYM/x": f"{runtime}/ios-arm64/dSYMs",
            "HostBattery.xcframework/ios-arm64/mine.a": "HostBattery.xcframework/ios-arm64/mine.a",
            "MesaEGL.xcframework/readme": "MesaEGL.xcframework",
        }
        for number, (added, named) in enumerate(cases.items()):
            with self.subTest(added):
                folder = self.package(self.root / f"case{number}")
                write(folder, added, "mine")
                before = self.tree(folder)
                result = self.check(folder)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn(f"holds {named}, which this script did not write", result.stderr)
                self.assertEqual(self.tree(folder), before)
        folder = self.package(self.root / "linked")
        (folder / "MesaEGL.xcframework").symlink_to(folder / f"{runtime}")
        result = self.check(folder)
        self.assertIn("holds MesaEGL.xcframework", result.stderr)
        for name, make in (
            ("a-file", lambda path: path.write_text("mine")),
            ("a-link-to-it", lambda path: path.symlink_to(self.root / "a-file")),
        ):
            with self.subTest(name):
                make(self.root / name)
                result = self.check(self.root / name)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("is not a folder", result.stderr)

    def test_a_folder_to_keep_is_refused_however_it_is_spelled(self) -> None:
        (self.root / "link").symlink_to(self.checkout)
        (self.root / "above").symlink_to(self.home)
        (self.checkout / "sub").mkdir()
        spellings = [
            (self.checkout, None),
            (f"{self.checkout}/", None),
            (f"{self.checkout}/sub/..", None),
            (".", self.checkout),
            ("..", self.checkout / "sub"),
            ("./", self.checkout),
            (self.root / "link", None),
            (f"{self.root}/link/", None),
            (self.root / "above", None),
            (self.run_folder, None),
            (self.checkout / ".build", None),
            (self.checkout.parent, None),
            (self.home, None),
            (self.root, None),
            ("/", None),
        ]
        cased = self.checkout.parent / self.checkout.name.lower()
        if cased.exists():  # the volume ignores the case of names
            spellings.append((cased, None))
        for destination, cwd in spellings:
            with self.subTest(destination=str(destination), cwd=cwd):
                result = self.check(destination, cwd=cwd)
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertIn("is or holds", result.stderr)

    def identity(self, folder: Path) -> str:
        status = folder.stat()
        return f"{status.st_dev}:{status.st_ino}"

    def test_a_run_removes_its_stage_and_a_package_it_replaced_and_nothing_else(self) -> None:
        stage = self.root / "stage"
        write(stage, "half-made/thing", "x")
        self.assertEqual(
            self.helper("discard", "--made", self.identity(stage), stage).returncode, 0
        )
        self.assertFalse(stage.exists())

        replaced = self.package(self.root / "replaced")
        self.assertEqual(self.helper("discard", "--made", "1:2", replaced).returncode, 0)
        self.assertFalse(replaced.exists())

        replaced = self.package(self.root / "with-mine")
        write(replaced, "mine.txt", "mine")
        before = self.tree(replaced)
        result = self.helper("discard", "--made", "1:2", replaced)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"kept what publishing replaced, at {replaced}", result.stderr)
        self.assertIn("mine.txt", result.stderr)
        self.assertEqual(self.tree(replaced), before)

        link = self.root / "link-stage"
        link.symlink_to(replaced)
        self.assertEqual(self.helper("discard", "--made", "1:2", link).returncode, 0)
        self.assertFalse(link.is_symlink())
        self.assertEqual(self.tree(replaced), before)


class SystemPythonTests(RuntimeCase):
    """The build phase runs the scripts under whatever python3 the machine has first."""

    PYTHON = "/usr/bin/python3"

    def setUp(self) -> None:
        if not Path(self.PYTHON).exists():
            self.skipTest("no system Python")
        super().setUp()

    def test_the_writer_and_the_checker_run_under_the_system_python(self) -> None:
        self.assertEqual(self.fixture.check().returncode, 0)
        self.edit_input()
        result = self.fixture.check()
        self.assert_stale(result, INPUT_FILE)
        excused = self.fixture.check(override=f"{override_id(result)} why")
        self.assertEqual(excused.returncode, 0, excused.stderr)

    def test_the_scripts_read_under_the_oldest_python_a_phase_runs(self) -> None:
        for path in (CHECK, STAMP, FRONT, REPOSITORY / "scripts/packaged_runtime.py"):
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


def alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


class PackagingRecordTests(packaging.PackagingFixtureCase):
    """The packaging script builds a device's runtimes from a clone of the commit, records what it
    built in every device slice and leaves no run folder behind."""

    ANDROID_ARGUMENTS = "--runtimes android --sdk device --sdk simulator"
    PRESET = "kernarium-ios-device-android"
    HEADER = "darwin/platform/host_battery.hpp"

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

    def edited(self, text: str = "// not committed") -> Path:
        header = self.restore_until_the_test_ends(self.HEADER)
        header.write_text(header.read_text() + f"{text}\n")
        return header

    def hook(self, name: str, text: str) -> Path:
        script = self.fixture.root / "hooks" / name
        script.parent.mkdir(exist_ok=True)
        script.write_text(f"#!/bin/sh\n{text}\n")
        script.chmod(0o755)
        return script

    def builds(self) -> list[str]:
        log = self.fixture.builds
        return log.read_text().splitlines() if log.exists() else []

    def run_folders(self) -> list[Path]:
        return sorted((self.checkout / ".build").glob("kernarium-package-run.*"))

    def committed_inputs(self) -> dict[str, str]:
        hashes = record.Hashes(self.checkout)
        return {name: record.inputs_digest(hashes.family(name)) for name in record.FAMILIES}

    def device_package(self, name: str, **options):
        return self.package_again(name, sdks=(packaging.DEVICE,), **options)

    def device_slices(self, output: Path) -> list[Path]:
        found = sorted(output.glob(f"*.xcframework/{packaging.SLICE_DEVICE}/*.framework"))
        self.assertTrue(found, output)
        return found

    def runtime_record(self, output: Path) -> dict:
        folder = output / f"{packaging.RUNTIME}.xcframework" / packaging.SLICE_DEVICE
        return self.record_in(folder / f"{packaging.RUNTIME}.framework")

    def published(self, output: Path) -> dict[str, bytes]:
        return {
            path.relative_to(output).as_posix(): path.read_bytes()
            for path in sorted(output.rglob("*"))
            if path.is_file()
        }

    def checked(self, output: Path, action: str = "build") -> subprocess.CompletedProcess:
        """The check of an application of the checkout that embeds the device slices."""
        app = self.fixture.root / f"{output.name}.app"
        self.addCleanup(shutil.rmtree, app, True)
        shutil.rmtree(app, ignore_errors=True)
        for framework in self.device_slices(output):
            shutil.copytree(framework, app / "Frameworks" / framework.name)
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(CHECK),
                "--repository",
                str(self.checkout),
                "--app",
                app,
                "--action",
                action,
            ],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            env=clean_environment(),
            timeout=120,
        )

    def assert_refused(self, output: Path, result, *parts: str) -> None:
        """Nothing is published and no run folder is left."""
        self.assertNotEqual(result.returncode, 0)
        for part in parts:
            self.assertIn(part, result.stderr)
        self.assertFalse(output.exists())
        self.assertEqual(self.run_folders(), [])

    def test_every_device_slice_carries_the_record_and_no_simulator_slice_does(self):
        inputs = self.committed_inputs()
        for framework in self.slices():
            name = framework.name.removesuffix(".framework")
            with self.subTest(framework.relative_to(self.output).as_posix()):
                if framework.parent.name != packaging.SLICE_DEVICE:
                    self.assertFalse((framework / record.STAMP_NAME).exists())
                    continue
                data = self.record_in(framework)
                family = record.family_of(name)
                self.assertEqual(data["format"], record.STAMP_FORMAT)
                self.assertEqual(data["framework"], name)
                self.assertEqual(data["family"], family)
                self.assertEqual(data["platform"], "ios")
                self.assertEqual(data["binary"], record.macho_identity(framework / name).uuid)
                self.assertEqual(data["commit"], self.head())
                self.assertEqual(data["inputs"], inputs[family])
                self.assertEqual(data["arguments"], self.ANDROID_ARGUMENTS)
                self.assertEqual(data["configure"], [])
                expected = {"gpu-prefix"}
                if family == record.ANDROID:
                    expected |= {"kernel", "network-prefix", "aot"}
                self.assertEqual(set(data["external"]), expected)
                self.assertNotIn("darwin/", json.dumps(data))

    def test_the_record_of_the_runtime_names_the_executable_the_run_built(self):
        built = record.macho_identity(
            self.runtime_tree_framework(packaging.DEVICE) / packaging.RUNTIME
        )
        self.assertEqual(self.runtime_record(self.output)["binary"], built.uuid)

    def test_the_device_trees_are_configured_and_built_in_a_folder_of_the_run(self):
        where = self.fixture.root / "build-folder"
        created = self.fixture.root / "built-before-the-xcframeworks"
        self.addCleanup(where.unlink, True)
        self.addCleanup(created.unlink, True)
        hooks = {
            packaging.BUILD_HOOK: self.hook("where", f'[ "$2" != --preset ] || pwd >"{where}"'),
            packaging.CREATE_HOOK: self.hook(
                "created", f'[ -e "{created}" ] || cat "{self.fixture.builds}" >"{created}"'
            ),
        }
        before = len(self.builds())
        output, result = self.package_again("builds", hooks=hooks)
        self.assertEqual(result.returncode, 0, result.stderr)
        logged = self.builds()[before:]
        configured = logged.index(f"configure --preset {self.PRESET} -DUML_AOT_MODE=ON")
        self.assertLess(configured, logged.index(f"--build --preset {self.PRESET}"))
        self.assertIn(f"--build --preset {self.PRESET}", created.read_text().splitlines())
        folder = Path(where.read_text().strip())
        self.assertEqual(folder.name, "source")
        self.assertEqual(folder.parent.parent, (self.checkout / ".build").resolve())
        self.assertTrue(folder.parent.name.startswith("kernarium-package-run."), folder)
        self.assertFalse(folder.parent.exists())
        self.assertEqual(self.run_folders(), [])
        # No device tree of the checkout is built.
        own = f"{(self.checkout / '.build').resolve()}/{packaging.DEVICE.tree}"
        self.assertEqual([line for line in logged if own in line], [])

    def test_an_edit_of_the_checkout_during_the_run_does_not_reach_the_package(self):
        header = self.restore_until_the_test_ends(self.HEADER)
        inputs = self.committed_inputs()
        script = self.hook("edit", f'echo "// edited while packaging" >>"{header}"')
        output, result = self.device_package(
            "edited", hooks={packaging.BUILD_HOOK: script, packaging.SIGN_HOOK: script}
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("edited while packaging", header.read_text())
        self.assertEqual(self.runtime_record(output)["inputs"], inputs[record.ANDROID])
        done = self.checked(output)
        self.assertEqual(done.returncode, 1, done.stdout)
        self.assertIn(self.HEADER, done.stderr)

    def test_a_build_that_changes_a_file_of_the_commit_publishes_nothing(self):
        # A build step runs in the clone: what it writes there is not the commit's.
        script = self.hook(
            "self-edit", f'[ "$2" != --preset ] || echo "// by a build" >>{self.HEADER}'
        )
        output, result = self.device_package("self-edited", hooks={packaging.BUILD_HOOK: script})
        self.assert_refused(
            output,
            result,
            "files of the commit changed while the runtimes were built",
            self.HEADER,
            "the frameworks cannot be recorded as built from the commit",
        )
        self.assertEqual(git(self.checkout, "status", "--porcelain"), "")

    def test_a_runtime_tree_that_fails_to_build_fails_packaging(self):
        script = self.hook("fail", "exit 3")
        output, result = self.device_package("failed", hooks={packaging.BUILD_HOOK: script})
        self.assert_refused(
            output, result, f"could not build the runtime of the commit: preset {self.PRESET}"
        )

    def test_a_run_that_fails_leaves_the_previous_package(self):
        output, result = self.device_package("kept")
        self.assertEqual(result.returncode, 0, result.stderr)
        before = self.published(output)
        script = self.hook("fail", "exit 3")
        again = self.fixture.package(
            output, sdks=(packaging.DEVICE,), hooks={packaging.BUILD_HOOK: script}
        )
        self.assertNotEqual(again.returncode, 0)
        self.assertEqual(self.published(output), before)
        self.assertEqual(self.run_folders(), [])

    def test_an_interrupted_run_stops_its_builds_and_keeps_the_previous_package(self):
        output, result = self.device_package("interrupted")
        self.assertEqual(result.returncode, 0, result.stderr)
        before = self.published(output)
        for number in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(number.name):
                started = self.fixture.root / f"started-{number.value}"
                self.addCleanup(started.unlink, True)
                script = self.hook(
                    "stall",
                    f'echo $$ >"{started}.new" && mv "{started}.new" "{started}"; exec sleep 90',
                )
                command, environment = self.fixture.invocation(
                    output, sdks=(packaging.DEVICE,), hooks={packaging.BUILD_HOOK: script}
                )
                process = subprocess.Popen(
                    [str(part) for part in command],
                    env=environment,
                    cwd=self.checkout,
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                try:
                    deadline = time.monotonic() + 90
                    while not started.exists() and time.monotonic() < deadline:
                        self.assertIsNone(process.poll())
                        time.sleep(0.1)
                    self.assertTrue(started.exists())
                    self.assertEqual(len(self.run_folders()), 1)
                    process.send_signal(number)
                    stderr = process.communicate(timeout=60)[1]
                finally:
                    if process.poll() is None:
                        process.kill()
                        process.communicate(timeout=30)
                self.assertEqual(process.returncode, 128 + number, stderr)
                self.assertIn("interrupted by signal", stderr)
                self.assertFalse(alive(int(started.read_text())))
                self.assertEqual(self.run_folders(), [])
                self.assertEqual(self.published(output), before)

    def test_a_run_killed_outright_publishes_nothing(self):
        output, result = self.device_package("killed")
        self.assertEqual(result.returncode, 0, result.stderr)
        before = self.published(output)
        started, go = (self.fixture.root / name for name in ("killed-started", "killed-go"))
        for path in (started, go):
            self.addCleanup(path.unlink, True)
        script = self.hook(
            "wait-for-go",
            f'touch "{started}"; tries=0\n'
            f'while [ ! -e "{go}" ]; do\n'
            '\ttries=$((tries + 1)); [ "$tries" -lt 900 ] || exit 9; sleep 0.1\n'
            "done",
        )
        command, environment = self.fixture.invocation(
            output, sdks=(packaging.DEVICE,), hooks={packaging.BUILD_HOOK: script}
        )
        process = subprocess.Popen(
            [str(part) for part in command],
            env=environment,
            cwd=self.checkout,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            deadline = time.monotonic() + 90
            while not started.exists() and time.monotonic() < deadline:
                self.assertIsNone(process.poll())
                time.sleep(0.1)
            self.assertTrue(started.exists())
            (left,) = self.run_folders()
            self.addCleanup(shutil.rmtree, left, True)
            process.kill()
        finally:
            go.touch()
            # The script it started holds the pipe until it ends.
            stderr = process.communicate(timeout=120)[1]
        self.assertEqual(process.returncode, -signal.SIGKILL, stderr)
        self.assertIn("is gone; nothing is published", stderr)
        self.assertEqual(self.published(output), before)

    def test_runs_at_once_do_not_disturb_each_other(self):
        barrier = self.fixture.root / "barrier"
        barrier.mkdir()
        self.addCleanup(shutil.rmtree, barrier)
        # Each build waits for the other run's: both run folders exist at once.
        script = self.hook(
            "barrier",
            f'touch "{barrier}/$$"; tries=0\n'
            f'while [ "$(ls "{barrier}" | wc -l)" -lt 2 ]; do\n'
            '\ttries=$((tries + 1)); [ "$tries" -lt 600 ] || exit 9; sleep 0.1\n'
            "done",
        )
        outputs = [Path(self.scratch.name) / name for name in ("first", "second")]
        processes = []
        try:
            for output in outputs:
                self.addCleanup(shutil.rmtree, output, True)
                command, environment = self.fixture.invocation(
                    output, sdks=(packaging.DEVICE,), hooks={packaging.BUILD_HOOK: script}
                )
                processes.append(
                    subprocess.Popen(
                        [str(part) for part in command],
                        env=environment,
                        cwd=self.checkout,
                        stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL,
                        stderr=subprocess.PIPE,
                        text=True,
                    )
                )
            for process in processes:
                stderr = process.communicate(timeout=180)[1]
                self.assertEqual(process.returncode, 0, stderr)
        finally:
            for process in processes:
                if process.poll() is None:
                    process.terminate()
                    process.communicate(timeout=60)
        first, second = (self.runtime_record(output) for output in outputs)
        del first["packaged_at"], second["packaged_at"]
        self.assertEqual(first, second)
        self.assertEqual(self.run_folders(), [])

    def test_uncommitted_inputs_are_refused_and_named_and_nothing_is_built(self):
        self.edited()
        added = self.checkout / "darwin/platform/added_file.cpp"
        self.addCleanup(added.unlink, True)
        added.write_text("// not added\n")
        before = len(self.builds())
        output, result = self.device_package("refused")
        self.assert_refused(
            output,
            result,
            "2 runtime input files have uncommitted changes",
            self.HEADER,
            "darwin/platform/added_file.cpp",
            "--ignore-uncommitted",
        )
        self.assertEqual(self.builds()[before:], [])

    def test_ignore_uncommitted_packages_the_commit_without_the_changes(self):
        inputs = self.committed_inputs()
        header = self.edited()
        output, result = self.device_package("ignored", extra=("--ignore-uncommitted",))
        self.assertEqual(result.returncode, 0, result.stderr)
        for part in ("without the uncommitted changes of:", self.HEADER, "no device build"):
            self.assertIn(part, result.stderr)
        for framework in self.device_slices(output):
            data = self.record_in(framework)
            self.assertEqual(data["inputs"], inputs[data["family"]])
            self.assertIs(data["ignored_uncommitted"], True)
            self.assertNotIn("host_battery", json.dumps(data))
        self.assertIn("not committed", header.read_text())
        done = self.checked(output)
        self.assertEqual(done.returncode, 1, done.stdout)
        self.assertIn(self.HEADER, done.stderr)
        # The edits put back before the archive: the record still says how it was made.
        git(self.checkout, "checkout", "-q", "--", self.HEADER)
        for action in ("build", "install"):
            done = self.checked(output, action)
            self.assertEqual(done.returncode, 1, done.stdout)
            self.assertIn("it was packaged with --ignore-uncommitted", done.stderr)

    def test_the_flag_given_to_the_front_program_itself_is_recorded(self):
        self.edited()
        output = self.fixture.root / "with a space" / "direct"
        output.parent.mkdir()
        self.addCleanup(shutil.rmtree, output.parent, True)
        command, environment = self.fixture.invocation(output, sdks=(packaging.DEVICE,))
        front = [sys.executable, "-B", self.checkout / FRONT.relative_to(REPOSITORY)]
        front += ["--root", self.checkout, "--runtimes", "android", "--ignore-uncommitted"]
        result = packaging.run(
            [*front, "--", *command[2:]], env=environment, cwd=self.checkout, timeout=240
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        for framework in self.device_slices(output):
            self.assertIs(self.record_in(framework)["ignored_uncommitted"], True)

    def left_beside(self, output: Path) -> list[Path]:
        return sorted(output.parent.glob(".kernarium-xcframeworks.*"))

    def test_a_destination_with_an_unrelated_file_is_refused_and_left_alone(self):
        output, result = self.device_package("shared")
        self.assertEqual(result.returncode, 0, result.stderr)
        (output / "other-project.txt").write_text("should stay\n")
        before = self.published(output)
        built = len(self.builds())
        result = self.fixture.package(output, sdks=(packaging.DEVICE,))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("holds other-project.txt", result.stderr)
        self.assertEqual(self.builds()[built:], [])
        self.assertEqual(self.published(output), before)
        self.assertEqual((self.left_beside(output), self.run_folders()), ([], []))

    def test_the_checkout_as_the_destination_is_refused_and_left_whole(self):
        unsaved = self.checkout / "unfinished-project.txt"
        self.addCleanup(unsaved.unlink, True)
        unsaved.write_text("mine\n")
        head = self.head()
        for sdk in (packaging.DEVICE, packaging.SIMULATOR):
            result = self.fixture.package(Path("."), sdks=(sdk,))
            self.assertNotEqual(result.returncode, 0, sdk.name)
            self.assertIn("is or holds", result.stderr)
            self.assertEqual(unsaved.read_text(), "mine\n")
            self.assertEqual(self.head(), head)
            self.assertTrue((self.checkout / packaging.SCRIPT).is_file())
        self.assertEqual(self.run_folders(), [])

    def test_a_file_that_appears_in_the_destination_during_the_build_is_not_replaced(self):
        output, result = self.device_package("late")
        self.assertEqual(result.returncode, 0, result.stderr)
        script = self.hook("add-a-file", f'echo mine >"{output}/late.txt"')
        before = self.published(output)
        result = self.fixture.package(
            output, sdks=(packaging.DEVICE,), hooks={packaging.BUILD_HOOK: script}
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("holds late.txt", result.stderr)
        self.assertEqual(self.published(output), {**before, "late.txt": b"mine\n"})
        self.assertEqual((self.left_beside(output), self.run_folders()), ([], []))

    def test_documentation_that_is_not_committed_is_no_reason_to_refuse(self):
        note = self.checkout / "darwin/platform/notes.md"
        self.addCleanup(note.unlink, True)
        note.write_text("# a note\n")
        output, result = self.device_package("noted")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_configure_argument_reaches_the_configure_and_its_name_is_recorded(self):
        before = len(self.builds())
        output, result = self.device_package(
            "own",
            extra=(
                "--configure-arg",
                "-DUML_OWN_VALUE=a-value",
                "--configure-arg",
                "-DUML_TYPED:STRING=two words",
            ),
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        (line,) = [line for line in self.builds()[before:] if line.startswith("configure ")]
        self.assertIn("-DUML_OWN_VALUE=a-value -DUML_TYPED:STRING=two words", line)
        for framework in self.device_slices(output):
            data = self.record_in(framework)
            self.assertEqual(data["configure"], ["UML_OWN_VALUE", "UML_TYPED"])
            self.assertEqual(data["arguments"], "--runtimes android --sdk device")
            self.assertNotIn("a-value", json.dumps(data))

    def test_the_measurement_and_the_accepted_aot_reach_the_device_configure(self):
        before = len(self.builds())
        output, result = self.device_package("measured", extra=("--jit-measurement",))
        self.assertEqual(result.returncode, 0, result.stderr)
        (line,) = [line for line in self.builds()[before:] if line.startswith("configure ")]
        self.assertIn("-DUML_AOT_MODE=ON", line)
        self.assertIn("-DUML_JIT_MEASUREMENT=ON", line)
        arguments = self.runtime_record(output)["arguments"]
        self.assertEqual(arguments, "--runtimes android --sdk device --jit-measurement")

    def test_the_package_goes_to_the_checkout_or_where_the_caller_says(self):
        """A relative folder or prefix is the caller's, not the run folder's, which goes away."""
        prefix = self.gpu_prefix(packaging.DEVICE)
        relative = os.path.relpath(prefix, self.checkout)
        outputs = {None: self.checkout / ".build/kernarium-xcframeworks"}
        outputs["named"] = self.checkout / "named"
        for named, output in outputs.items():
            with self.subTest(named):
                self.addCleanup(shutil.rmtree, output, True)
                command, environment = self.fixture.invocation(
                    output,
                    sdks=(packaging.DEVICE,),
                    gpu_prefixes={packaging.DEVICE.gpu_variable: relative},
                )
                del environment["KERNARIUM_XCFRAMEWORK_OUTPUT"]
                if named:
                    environment["KERNARIUM_XCFRAMEWORK_OUTPUT"] = named
                before = len(self.builds())
                result = subprocess.run(
                    command,
                    check=False,
                    stdin=subprocess.DEVNULL,
                    capture_output=True,
                    text=True,
                    cwd=self.checkout,
                    env=environment,
                    timeout=240,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue(self.device_slices(output))
                (line,) = [line for line in self.builds()[before:] if line.startswith("configure ")]
                self.assertIn(f"-DUML_APPLE_GPU_DEPENDENCY_PREFIX={prefix.resolve()}", line)
                self.assertEqual(self.run_folders(), [])

    def test_a_configure_argument_that_is_not_one_is_refused(self):
        for extra in (
            ("--configure-arg", "UML=1"),
            ("--configure-arg", "-DUML"),
            ("--configure-arg", "-D=1"),
            ("--configure-arg", "-DUML X=1"),
            ("--configure-arg",),
        ):
            with self.subTest(extra):
                before = len(self.builds())
                output, result = self.device_package("bad", extra=extra)
                self.assert_refused(output, result, "--configure-arg")
                self.assertEqual(self.builds()[before:], [])

    def test_the_options_of_a_device_package_are_refused_without_the_device(self):
        for extra in (("--configure-arg", "-DUML_X=1"), ("--ignore-uncommitted",)):
            with self.subTest(extra):
                output, result = self.package_again(
                    "no-device", sdks=(packaging.SIMULATOR,), extra=extra
                )
                self.assert_refused(
                    output,
                    result,
                    "--configure-arg and --ignore-uncommitted apply to a device package",
                )

    def test_a_run_for_one_sdk_records_the_slices_of_that_sdk(self):
        output, result = self.device_package("device")
        self.assertEqual(result.returncode, 0, result.stderr)
        for framework in self.device_slices(output):
            data = self.record_in(framework)
            self.assertEqual(data["platform"], "ios")
            self.assertEqual(data["commit"], self.head())
            self.assertEqual(data["arguments"], "--runtimes android --sdk device")
        # The Simulator's package is of its trees as they stand: nothing is configured,
        # built from a commit or recorded, whatever the checkout holds.
        self.edited()
        before = len(self.builds())
        output, result = self.package_again("simulator", sdks=(packaging.SIMULATOR,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(list(output.rglob(record.STAMP_NAME)), [])
        self.assertEqual(
            [line for line in self.builds()[before:] if not line.startswith("--build /")], []
        )
        self.assertNotIn("package-from-commit", result.stderr)

    def test_the_run_folder_is_removed_without_following_its_links(self):
        def linked() -> dict[str, str]:
            return {
                name: record.path_digest(self.checkout / ".build" / name)
                for name in ("dependencies", "kernel", "android")
            }

        before = linked()
        output, result = self.device_package("links")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.run_folders(), [])
        self.assertEqual(linked(), before)

    def test_a_checkout_that_is_not_a_work_tree_fails_packaging(self):
        away = self.checkout / ".git-away"
        (self.checkout / ".git").rename(away)
        self.addCleanup(away.rename, self.checkout / ".git")
        output, result = self.device_package("no-git")
        self.assert_refused(output, result, "is not the top level of a Git work tree with a commit")

    def test_the_record_is_in_the_aot_seal_and_the_binaries_are_untouched(self):
        for framework in self.slices():
            with self.subTest(framework.relative_to(self.output).as_posix()):
                if framework.name == f"{packaging.AOT}.framework":
                    self.assertTrue(packaging.codesign_verifies(framework))
                names = sorted(path.name for path in framework.iterdir())
                self.assertIn(framework.name.removesuffix(".framework"), names)
                self.assertEqual(
                    record.STAMP_NAME in names, framework.parent.name == packaging.SLICE_DEVICE
                )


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
    def test_a_device_package_is_handed_over_before_anything_is_read_or_built(self) -> None:
        script = (REPOSITORY / record.PACKAGING_SCRIPT).read_text()
        handover = script.index('exec "$PYTHON" -B "$ROOT_DIR/scripts/package-from-commit.py"')
        for later in (
            "find_tool CODESIGN",
            '"$ROOT_DIR/dependencies/build-apple-gpu.sh"',
            '"$CMAKE" --build',
        ):
            self.assertLess(handover, script.index(later), later)

    def test_the_record_is_made_once_with_the_binaries_final(self) -> None:
        script = (REPOSITORY / record.PACKAGING_SCRIPT).read_text()
        self.assertEqual(script.count('stamp-packaged-runtime.py" "$@"'), 1)
        stamp = script.index('stamp-packaged-runtime.py" "$@"')
        build = script.index('[ -z "$DEVICE_BUILDS" ] || build_device_trees')
        self.assertLess(build, script.index('"$XCODEBUILD" -create-xcframework'))
        # After the strip, before the AOT framework is signed so that its seal covers the
        # record, and before the package is published.
        self.assertGreater(stamp, script.index("strip_debug_maps $RUNTIME_FRAMEWORKS"))
        self.assertLess(stamp, script.index('"$CODESIGN" --force --sign - "$slice_framework"'))
        self.assertLess(stamp, script.index('publish-prefix.py" "$STAGE"'))

    def test_the_binary_of_a_framework_is_found_by_its_name(self) -> None:
        self.assertEqual(
            record.runtime_binary(Path("/x/KRuntime_6_18_4K.framework")),
            Path("/x/KRuntime_6_18_4K.framework/KRuntime_6_18_4K"),
        )

    def test_the_scripts_say_what_the_check_does_not_prove(self) -> None:
        text = CHECK.read_text()
        self.assertIn("does not prove", text)


if __name__ == "__main__":
    automation_shards.main(verbosity=2)
