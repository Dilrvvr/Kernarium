#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The cold Metal shader cache launch setting reaches no release build.

A launch of an application built for a shader compile measurement empties its
Metal shader cache when `KERNARIUM_COLD_METAL_CACHE` is `1`
(`GuestHost/Sources/MetalShaderCache.swift`). This compiles that file as a
release build does, as a measurement build does and as a Debug build does,
runs each on a small cache of its own with and without the setting, and reads
the release build's binary for the setting's name. It also checks that no
project configuration or script of the applications asks for the measurement
build, and that the macOS test launchers alone are built with their
`--cold-metal-cache`.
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
SOURCE = ROOT / "GuestHost/Sources/MetalShaderCache.swift"
SETTING = "KERNARIUM_COLD_METAL_CACHE"
CONDITION = "COLD_METAL_CACHE"
# The condition however it is passed, and not as the end of the setting's name
# or of the Mac launchers' macro.
ASKED = re.compile(rf"(?<!KERNARIUM_)(?<!UML_APP_){CONDITION}")

PROGRAM = """
import Foundation

MetalShaderCache.prepareBeforeFirstUse(
    at: URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true),
    environment: ProcessInfo.processInfo.environment
)
"""

# The compiler's flags for each kind of build.
BUILDS = {"release": ["-O"], "measurement": ["-O", "-D", CONDITION], "debug": ["-D", "DEBUG"]}

# Where a build of an application is configured or driven from.
CONFIGURED = ("Andarium", "Kernarium", "GuestHost", "sideload", "scripts", "tools", ".github")
CONFIGURATION_SUFFIXES = (".xcconfig", ".pbxproj", ".xcscheme", ".sh", ".py", ".yml", ".example")


@unittest.skipUnless(shutil.which("xcrun"), "the guard needs the Swift toolchain of Xcode")
class Builds(unittest.TestCase):
    binaries: dict[str, Path]

    @classmethod
    def setUpClass(cls) -> None:
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.directory = Path(directory.name)
        program = cls.directory / "main.swift"
        program.write_text(PROGRAM, encoding="utf-8")
        cls.binaries = {}
        for kind, flags in BUILDS.items():
            binary = cls.directory / kind
            built = subprocess.run(
                [
                    "xcrun",
                    "--sdk",
                    "macosx",
                    "swiftc",
                    "-swift-version",
                    "5",
                    "-module-cache-path",
                    str(cls.directory / "modules"),
                    *flags,
                    str(SOURCE),
                    str(program),
                    "-o",
                    str(binary),
                ],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=300,
                check=False,
            )
            if built.returncode != 0:
                raise AssertionError(f"{kind}: swiftc failed:\n{built.stderr}")
            cls.binaries[kind] = binary

    def launch(self, kind: str, setting: str | None) -> tuple[bool, str]:
        """Whether a launch of `kind` keeps a small cache, and what it says."""
        cache = Path(tempfile.mkdtemp(dir=self.directory)) / "com.apple.metal"
        (cache / "32024").mkdir(parents=True)
        (cache / "32024" / "libraries.list").write_bytes(b"x" * 100)
        (cache / "32024" / "libraries.data").write_bytes(b"x" * 100)
        environment = {name: value for name, value in os.environ.items() if name != SETTING}
        if setting is not None:
            environment[SETTING] = setting
        ran = subprocess.run(
            [str(self.binaries[kind]), str(cache)],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
            check=True,
            env=environment,
        )
        return (cache / "32024" / "libraries.list").exists(), ran.stdout

    def test_a_release_build_keeps_its_cache_whatever_the_launch_asks(self) -> None:
        kept, said = self.launch("release", "1")
        self.assertTrue(kept, said)
        self.assertIn("kept the Metal shader cache", said)

    def test_a_release_build_does_not_carry_the_setting(self) -> None:
        self.assertNotIn(SETTING.encode(), self.binaries["release"].read_bytes())
        # The name is found where it is compiled in, so its absence above means something.
        self.assertIn(SETTING.encode(), self.binaries["measurement"].read_bytes())

    def test_a_measurement_or_debug_build_empties_the_cache_on_every_such_launch(self) -> None:
        for kind in ("measurement", "debug"):
            for launch in ("first", "second"):
                with self.subTest(build=kind, launch=launch):
                    kept, said = self.launch(kind, "1")
                    self.assertFalse(kept, said)
                    self.assertIn("cold Metal shader cache: removed", said)

    def test_without_the_setting_or_with_another_value_the_cache_stays(self) -> None:
        for setting in (None, "", "0", "true"):
            with self.subTest(setting=setting):
                kept, said = self.launch("measurement", setting)
                self.assertTrue(kept, said)


def configurations(root: Path) -> list[Path]:
    found = []
    for top in CONFIGURED:
        for path, directories, files in os.walk(root / top):
            directories[:] = [name for name in directories if name not in (".build", "build")]
            found.extend(
                Path(path) / name for name in files if name.endswith(CONFIGURATION_SUFFIXES)
            )
    return found


def cmake_blocks(text: str, condition: str) -> str:
    """The bodies of every `if(<condition>)` of CMake text, nested blocks included."""
    bodies, depth = [], 0
    for line in text.splitlines():
        stripped = line.strip()
        if depth:
            depth += stripped.startswith("if(") - stripped.startswith("endif(")
            if depth:
                bodies.append(stripped)
        elif stripped == f"if({condition})":
            depth = 1
    return "\n".join(bodies)


class Configuration(unittest.TestCase):
    def test_no_configuration_or_script_of_an_application_asks_for_the_measurement(self) -> None:
        files = configurations(ROOT)
        self.assertIn(ROOT / "Andarium/Config/Release.xcconfig", files)
        self.assertIn(ROOT / "Kernarium/Kernarium.xcodeproj/project.pbxproj", files)
        self.assertEqual(
            [
                str(path.relative_to(ROOT))
                for path in files
                if ASKED.search(path.read_text(encoding="utf-8", errors="replace"))
            ],
            [],
        )

    def test_the_search_finds_each_way_of_asking(self) -> None:
        for line in (
            f"SWIFT_ACTIVE_COMPILATION_CONDITIONS = $(inherited) {CONDITION}",
            f"OTHER_SWIFT_FLAGS = -D{CONDITION}",
        ):
            self.assertRegex(line, ASKED)
        self.assertNotRegex(f"{SETTING}=1", ASKED)

    def test_only_a_macos_test_launcher_is_built_with_the_option(self) -> None:
        cmake = (ROOT / "darwin/app/macos/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("UML::GpuColdMetalShaderCache", cmake_blocks(cmake, "_uml_app_TEST_ONLY"))
        self.assertEqual(cmake.count("UML::GpuColdMetalShaderCache"), 1)
        self.assertIn("UML_APP_COLD_METAL_CACHE=$<BOOL:${_uml_app_TEST_ONLY}>", cmake)

    def test_no_other_target_links_the_library(self) -> None:
        linkers = []
        for top in ("cmake", "darwin", "Kernarium", "Andarium", "GuestHost", "tests"):
            for path, directories, files in os.walk(ROOT / top):
                directories[:] = [name for name in directories if name != ".build"]
                for name in files:
                    if name == "CMakeLists.txt" or name.endswith(".cmake"):
                        text = (Path(path) / name).read_text(encoding="utf-8")
                        if "UML::GpuColdMetalShaderCache" in text:
                            linkers.append(str((Path(path) / name).relative_to(ROOT)))
        self.assertEqual(
            sorted(linkers),
            [
                "darwin/app/macos/CMakeLists.txt",
                "darwin/device/gpu/CMakeLists.txt",
                "tests/unit/gpu/CMakeLists.txt",
            ],
        )


if __name__ == "__main__":
    unittest.main()
