#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A runtime's build records the GPU prefix it linked (Kernarium/Runtime/GpuPrefixRecord.cmake).

A small project with the module's steps on a shared library is configured and built with the
real CMake and Ninja. What packaging needs of the record is that it names the prefix of the link
that made the library: a configure for another prefix leaves it alone, a link that fails leaves
none, and a spelling of the prefix through a symbolic link is recorded as the real directory.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
MODULE = ROOT / "Kernarium/Runtime/GpuPrefixRecord.cmake"
RUNTIME_PROJECT = ROOT / "Kernarium/Runtime/CMakeLists.txt"
PACKAGING = ROOT / "Kernarium/scripts/package-ios-frameworks.sh"
LIBRARY = "KRuntime_Fixture"
WORKS = "int runtime(void) { return 0; }\n"
BROKEN = "extern int missing_symbol(void);\nint runtime(void) { return missing_symbol(); }\n"


def run(command, **kwargs):
    return subprocess.run(
        [str(part) for part in command],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        check=False,
        timeout=120,
        **kwargs,
    )


class RecordFixture(unittest.TestCase):
    """The project: a library whose link line names the prefix, as the real runtime's imported
    libraries do, and the module's record steps."""

    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="gpu-prefix-record.")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.source = self.root / "project"
        self.source.mkdir()
        self.build_directory = self.root / "build"
        (self.source / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.27)\n"
            "project(RecordFixture C)\n"
            'set(UML_APPLE_GPU_DEPENDENCY_PREFIX "" CACHE PATH "")\n'
            "add_library(KernariumRuntime SHARED runtime.c)\n"
            "set_target_properties(KernariumRuntime PROPERTIES\n"
            f"    OUTPUT_NAME {LIBRARY} FRAMEWORK TRUE FRAMEWORK_VERSION A)\n"
            "target_link_options(KernariumRuntime PRIVATE\n"
            '    "-L${UML_APPLE_GPU_DEPENDENCY_PREFIX}")\n'
            f'include("{MODULE}")\n'
            "kernarium_record_gpu_prefix(KernariumRuntime\n"
            '    "${UML_APPLE_GPU_DEPENDENCY_PREFIX}"\n'
            f'    "${{CMAKE_CURRENT_BINARY_DIR}}/{LIBRARY}.framework.gpu-prefix")\n'
        )
        self.write_source(WORKS)
        self.record = self.build_directory / f"{LIBRARY}.framework.gpu-prefix"
        self.framework = self.build_directory / f"{LIBRARY}.framework"

    def write_source(self, text: str):
        (self.source / "runtime.c").write_text(text)

    def prefix(self, name: str) -> Path:
        path = self.root / "prefixes" / name
        path.mkdir(parents=True, exist_ok=True)
        return path

    def configure(self, prefix: Path):
        result = run(
            [
                shutil.which("cmake"),
                "-S",
                self.source,
                "-B",
                self.build_directory,
                "-G",
                "Ninja",
                f"-DUML_APPLE_GPU_DEPENDENCY_PREFIX={prefix}",
            ]
        )
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)

    def build(self):
        return run([shutil.which("cmake"), "--build", self.build_directory])

    def linked(self, prefix: Path):
        self.configure(prefix)
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)


class GpuPrefixRecordTests(RecordFixture):
    def test_a_link_records_the_real_prefix_beside_the_framework_and_outside_it(self):
        # The prefix is spelled through a symbolic link, as a prefix under /tmp or a volume alias is.
        real = self.prefix("real-a")
        alias = self.root / "alias"
        alias.symlink_to(real.parent)
        self.linked(alias / real.name)
        self.assertEqual(self.record.read_text(), f"{os.path.realpath(real)}\n")
        self.assertTrue(self.framework.is_dir())
        self.assertEqual(self.record.parent, self.framework.parent)
        self.assertEqual(list(self.framework.rglob("*gpu-prefix*")), [])
        self.assertEqual(list(self.build_directory.glob("*.partial")), [])

    def test_a_configure_for_another_prefix_leaves_the_record_of_the_last_link(self):
        first, second = self.prefix("a"), self.prefix("b")
        self.linked(first)
        self.configure(second)
        self.assertEqual(self.record.read_text(), f"{os.path.realpath(first)}\n")
        # The next build links with the prefix the tree names and records it.
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(self.record.read_text(), f"{os.path.realpath(second)}\n")

    def test_a_link_that_fails_leaves_no_record_of_the_runtime_it_replaced(self):
        first, second = self.prefix("a"), self.prefix("b")
        self.linked(first)
        self.assertTrue(self.record.is_file())
        self.write_source(BROKEN)
        self.configure(second)
        result = self.build()
        self.assertNotEqual(result.returncode, 0, "the library with a missing symbol linked")
        self.assertFalse(self.record.exists(), "a record outlived the link that failed")

    def test_a_build_with_nothing_to_link_keeps_the_record(self):
        prefix = self.prefix("a")
        self.linked(prefix)
        before = self.record.stat().st_mtime_ns
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertEqual(self.record.read_text(), f"{os.path.realpath(prefix)}\n")
        self.assertEqual(self.record.stat().st_mtime_ns, before)

    def test_the_script_needs_both_values(self):
        for arguments in ([f"-DPREFIX={self.root}"], [f"-DRECORD={self.root / 'record'}"]):
            with self.subTest(arguments):
                result = run([shutil.which("cmake"), *arguments, "-P", MODULE])
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("PREFIX and RECORD are required", result.stderr)
        self.assertFalse((self.root / "record").exists())


class WiringTests(unittest.TestCase):
    """The runtime project and the packaging script name the same file."""

    def test_the_runtime_project_records_the_prefix_it_is_configured_with_beside_its_framework(
        self,
    ):
        text = RUNTIME_PROJECT.read_text()
        call = re.search(r"kernarium_record_gpu_prefix\(([^)]*)\)", text)
        self.assertIsNotNone(call, "the runtime project does not record the GPU prefix it links")
        self.assertEqual(
            call.group(1).split(),
            [
                "KernariumRuntime",
                '"${UML_APPLE_GPU_DEPENDENCY_PREFIX}"',
                '"${CMAKE_CURRENT_BINARY_DIR}/${KERNARIUM_RUNTIME_FRAMEWORK_NAME}.framework.gpu-prefix"',
            ],
        )
        self.assertIn('include("${CMAKE_CURRENT_SOURCE_DIR}/GpuPrefixRecord.cmake")', text)

    def test_the_packaging_script_reads_that_file_of_a_runtime_tree(self):
        script = PACKAGING.read_text()
        self.assertIn(
            'gpu_record="$(tree_directory "$2")/Kernarium/Runtime/$3.framework.gpu-prefix"', script
        )


if __name__ == "__main__":
    unittest.main()
