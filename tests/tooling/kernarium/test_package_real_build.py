#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A device package holds what the commit makes, whatever the build trees of the checkout hold.

The fixture is the checkout of test_package_framework_signatures.py with a small
real CMake and Ninja project in its commit: the preset of the Android device
runtime builds a framework whose bytes name what a header says and what the
preset sets. The checkout also has its own incremental tree of that preset, as
a developer's does. Each case leaves that tree with bytes that a fresh build of
the commit would not make, shows that they are there, packages, and reads the
published framework: it must name what the commit makes.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import automation_shards  # noqa: E402
import packaged_runtime as record  # noqa: E402
import test_package_framework_signatures as packaging  # noqa: E402

PRESET = "kernarium-ios-device-android"
HEADER = "darwin/platform/probe.h"
RUNTIME = packaging.RUNTIME
# The build step of the fixture's runtime: the template tree's other files and a runtime that
# carries the header's word and the preset's. PROBE_STALL names a folder to wait in while the
# test edits the checkout.
MAKE_RUNTIME = """import os, pathlib, shutil, sys, time
sys.path.insert(0, %(tests)r)
import test_package_framework_signatures as packaging

source, binary, flavour = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3]
word = (source / %(header)r).read_text().split('"')[1]
stall = os.environ.get("PROBE_STALL")
if stall:
    folder = pathlib.Path(stall)
    (folder / "read").touch()
    deadline = time.monotonic() + 60
    while not (folder / "go").exists():
        if time.monotonic() > deadline:
            sys.exit("the test did not let the build go on")
        time.sleep(0.05)
template = pathlib.Path(%(template)r)
shutil.copytree(template / "lib", binary / "lib", dirs_exist_ok=True, symlinks=True)
shutil.copytree(template / "darwin", binary / "darwin", dirs_exist_ok=True)
fixture = packaging.Fixture.__new__(packaging.Fixture)
fixture.root = pathlib.Path(%(root)r)
fixture.checkout = source
fixture.scratch = binary / "probe-objects"
fixture.scratch.mkdir(exist_ok=True)
fixture.build_runtime(
    packaging.DEVICE,
    packaging.DEVICE.vulkan_driver,
    source=f'__attribute__((used)) const char probe[] = "probe:{word}:{flavour}";\\n',
)
"""
CMAKE_LISTS = """cmake_minimum_required(VERSION 3.27)
project(probe NONE)
if(DEFINED ENV{PROBE_FAIL_CONFIGURE})
    message(FATAL_ERROR "the configuration was stopped")
endif()
set(runtime
    ${CMAKE_BINARY_DIR}/Kernarium/Runtime/@RUNTIME@.framework/@RUNTIME@)
add_custom_command(
    OUTPUT ${runtime}
    COMMAND "@PYTHON@" -B "@MAKE@" ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR} ${PROBE_FLAVOUR}
    DEPENDS ${CMAKE_SOURCE_DIR}/@HEADER@
    VERBATIM
)
add_custom_target(runtime ALL DEPENDS ${runtime})
add_custom_target(uml_video_encoder)
add_dependencies(uml_video_encoder runtime)
"""


def presets(flavour: str) -> str:
    build = "${sourceDir}/.build"
    cache = {
        "CMAKE_BUILD_TYPE": "Release",
        "UML_APPLE_GPU_DEPENDENCY_PREFIX": {
            "type": "PATH",
            "value": f"{build}/dependencies/apple-gpu-vulkan-experiment/ios-device-arm64",
        },
        "UML_ANDROID17_KERNEL_ARTIFACT_DIR": f"{build}/kernel/artifacts/android",
        "UML_IOS_NETWORK_DEPENDENCY_PREFIX": f"{build}/dependencies/ios-device-arm64/network",
        "PROBE_FLAVOUR": flavour,
    }
    return json.dumps(
        {
            "version": 6,
            "configurePresets": [
                {
                    "name": PRESET,
                    "generator": "Ninja",
                    "binaryDir": f"{build}/{packaging.DEVICE.tree}",
                    "cacheVariables": cache,
                }
            ],
            "buildPresets": [{"name": PRESET, "configurePreset": PRESET}],
        },
        indent=2,
    )


def git(repo: Path, *arguments: str) -> str:
    return subprocess.run(
        ["git", "-C", str(repo), *arguments],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
    ).stdout


def commit(repo: Path, message: str) -> str:
    git(repo, "add", "-A")
    git(repo, "-c", "commit.gpgsign=false", "commit", "-q", "-m", message)
    return git(repo, "rev-parse", "HEAD").strip()


class RealBuildTests(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="real-build.")))
        self.root = self.root.resolve()
        self.fixture = packaging.Fixture(self.root)
        self.checkout = self.fixture.checkout
        # The fixture's own trees become the template of the build step; the checkout's trees are
        # the ones CMake makes.
        self.template = self.root / "template"
        (self.checkout / ".build" / packaging.DEVICE.tree).rename(self.template)
        (self.fixture.bin / "cmake").unlink()
        make = self.root / "make_runtime.py"
        make.write_text(
            MAKE_RUNTIME
            % {
                "tests": str(Path(__file__).resolve().parent),
                "header": HEADER,
                "template": str(self.template),
                "root": str(self.root),
            }
        )
        text = CMAKE_LISTS
        for name, value in (
            ("@RUNTIME@", RUNTIME),
            ("@PYTHON@", sys.executable),
            ("@MAKE@", str(make)),
            ("@HEADER@", HEADER),
        ):
            text = text.replace(name, value)
        (self.checkout / "CMakeLists.txt").write_text(text)
        (self.checkout / "CMakePresets.json").write_text(presets("one"))
        self.live = self.checkout / ".build" / packaging.DEVICE.tree
        self.header("alpha")

    def header(self, word: str) -> None:
        path = self.checkout / HEADER
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'#define PROBE "{word}"\n')
        commit(self.checkout, word)

    def environment(self) -> dict[str, str]:
        return {**os.environ, "PATH": f"{self.fixture.bin}:{os.environ['PATH']}"}

    def cmake(self, *arguments: str) -> None:
        """A step of the developer's own in the checkout."""
        done = subprocess.run(
            ["cmake", *arguments],
            cwd=self.checkout,
            env=self.environment(),
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def build_live(self, configure: bool = True) -> None:
        if configure:
            self.cmake("--preset", PRESET)
        self.cmake("--build", "--preset", PRESET)

    def probe(self, framework: Path) -> str:
        data = (framework / RUNTIME).read_bytes()
        start = data.index(b"probe:")
        return data[start : data.index(b"\0", start)].decode()

    def live_probe(self) -> str:
        return self.probe(self.live / "Kernarium/Runtime" / f"{RUNTIME}.framework")

    def package(self, name: str = "published", **hooks: str):
        output = self.root / name
        result = self.fixture.package(output, sdks=(packaging.DEVICE,), hooks=hooks)
        return output, result

    def assert_commits_bytes(self, output: Path, result, expected: str) -> None:
        self.assertEqual(result.returncode, 0, result.stderr)
        framework = output / f"{RUNTIME}.xcframework" / packaging.SLICE_DEVICE
        framework /= f"{RUNTIME}.framework"
        self.assertEqual(self.probe(framework), expected)
        stamp = json.loads((framework / record.STAMP_NAME).read_text())
        self.assertEqual(stamp["commit"], git(self.checkout, "rev-parse", "HEAD").strip())
        self.assertEqual(stamp["binary"], record.macho_identity(framework / RUNTIME).uuid)
        self.assertEqual(list((self.checkout / ".build").glob("kernarium-package-run.*")), [])

    def test_a_header_put_back_with_an_old_date(self) -> None:
        self.header("beta")
        self.build_live()
        self.header("alpha")
        long_ago = time.time() - 86400
        os.utime(self.checkout / HEADER, (long_ago, long_ago))
        self.build_live(configure=False)
        # Ninja takes the object for newer than its source and keeps it.
        self.assertEqual(self.live_probe(), "probe:beta:one")
        self.assert_commits_bytes(*self.package(), "probe:alpha:one")

    def test_a_preset_that_changed_since_the_tree_was_configured(self) -> None:
        self.build_live()
        (self.checkout / "CMakePresets.json").write_text(presets("two"))
        commit(self.checkout, "another preset")
        self.build_live(configure=False)
        self.assertEqual(self.live_probe(), "probe:alpha:one")
        self.assert_commits_bytes(*self.package(), "probe:alpha:two")

    def test_an_edit_that_was_taken_back_while_the_run_built(self) -> None:
        self.build_live()
        stall = self.root / "stall"
        stall.mkdir()
        command, environment = self.fixture.invocation(
            self.root / "published", sdks=(packaging.DEVICE,), hooks={"PROBE_STALL": str(stall)}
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
        original = (self.checkout / HEADER).read_bytes()
        try:
            deadline = time.monotonic() + 90
            while not (stall / "read").exists() and time.monotonic() < deadline:
                self.assertIsNone(process.poll())
                time.sleep(0.05)
            self.assertTrue((stall / "read").exists())
            # The checkout holds other bytes while the run builds, and the commit's again after.
            (self.checkout / HEADER).write_text('#define PROBE "midbuild"\n')
            self.build_live(configure=False)
            self.assertEqual(self.live_probe(), "probe:midbuild:one")
            (stall / "go").touch()
            stderr = process.communicate(timeout=120)[1]
            (self.checkout / HEADER).write_bytes(original)
        finally:
            if process.poll() is None:
                process.terminate()
                process.communicate(timeout=60)
        result = subprocess.CompletedProcess(command, process.returncode, "", stderr)
        self.assert_commits_bytes(self.root / "published", result, "probe:alpha:one")

    def test_a_configuration_that_was_interrupted(self) -> None:
        self.header("delta")
        self.build_live()
        # What an interrupted `cmake --fresh` leaves: no cache, and the runtime built before.
        (self.live / "CMakeCache.txt").unlink()
        self.header("epsilon")
        self.assertEqual(self.live_probe(), "probe:delta:one")
        self.assert_commits_bytes(*self.package(), "probe:epsilon:one")

    def test_a_configuration_that_fails_in_the_run_publishes_nothing(self) -> None:
        def held(output: Path) -> dict[Path, bytes]:
            return {path: path.read_bytes() for path in output.rglob("*") if path.is_file()}

        output, result = self.package()
        self.assert_commits_bytes(output, result, "probe:alpha:one")
        before = held(output)
        self.header("beta")
        output, result = self.package(PROBE_FAIL_CONFIGURE="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(
            f"could not configure the runtime of the commit: preset {PRESET}", result.stderr
        )
        self.assertEqual(held(output), before)
        self.assertEqual(list((self.checkout / ".build").glob("kernarium-package-run.*")), [])
        self.assert_commits_bytes(*self.package(), "probe:beta:one")

    def test_a_framework_put_into_the_tree_by_hand(self) -> None:
        self.build_live()
        saved = self.root / "saved"
        shutil.copytree(self.live / "Kernarium/Runtime", saved, symlinks=True)
        self.header("zeta")
        self.build_live(configure=False)
        shutil.copytree(saved, self.live / "Kernarium/Runtime", dirs_exist_ok=True, symlinks=True)
        self.assertEqual(self.live_probe(), "probe:alpha:one")
        self.assert_commits_bytes(*self.package(), "probe:zeta:one")

    def test_a_tree_that_another_checkout_builds_in(self) -> None:
        self.build_live()
        other = self.root / "other"
        shutil.copytree(
            self.checkout, other, symlinks=True, ignore=shutil.ignore_patterns(".build")
        )
        (other / HEADER).write_text('#define PROBE "other"\n')
        (other / ".build").mkdir()
        for name in ("dependencies", "kernel", "android"):
            (other / ".build" / name).symlink_to(self.checkout / ".build" / name)
        shutil.rmtree(self.live)
        self.live.mkdir()
        (other / ".build" / packaging.DEVICE.tree).symlink_to(self.live)
        for arguments in (["--preset", PRESET], ["--build", "--preset", PRESET]):
            done = subprocess.run(
                ["cmake", *arguments],
                check=False,
                cwd=other,
                env=self.environment(),
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertEqual(self.live_probe(), "probe:other:one")
        self.assert_commits_bytes(*self.package(), "probe:alpha:one")


if __name__ == "__main__":
    automation_shards.main(verbosity=2)
