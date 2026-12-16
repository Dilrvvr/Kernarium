#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The colour lab switches reach no application a user can start.

The guest's wide-colour argument (androidboot.kernarium.wide_colour) and the
display's colour test options (--display-colour, --offer-scanout-10bit) belong
to the colour test launcher, which nothing installs or packages: 8-bit Display
P3 is never shipped alone. This checks the sources of the three applications'
product builds from the repository: Andarium and Kernarium here, and the
runtime and GuestHost sources that Deckarium, a separate repository, builds
from the same way.

  - the application runtime reserves the argument, so that no release's
    kernel command line turns wide colour on for a user's boot;
  - no product source, project file, scheme or plist names a lab switch, the
    colour test options or the symbols that carry them;
  - only a TEST_ONLY launcher target is built with COLOUR_TEST, and no
    install rule names the colour test launcher.

The product launchers' own refusal of each option is checked by the built
executables (desktop-launcher-colour-options, android17-launcher-arguments).
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib
import re
import sys
import unittest

ROOT = pathlib.Path()

PRODUCT_TREES = ("Andarium", "Kernarium", "GuestHost")
SOURCE_SUFFIXES = {
    ".swift",
    ".m",
    ".mm",
    ".h",
    ".hpp",
    ".cpp",
    ".c",
    ".plist",
    ".xcconfig",
    ".pbxproj",
    ".xcscheme",
    ".json",
    ".entitlements",
    ".txt",
    ".cmake",
}
# Directories of tests, build output and vendored trees are not the product.
SKIPPED_PARTS = {"DerivedData", "build", "node_modules", ".build", "Pods"}

LAB_SWITCHES = re.compile(
    r"wide_colour"
    r"|wide-colour-boot-arg"
    r"|UML_APP_COLOUR_TEST"
    r"|display-colour"
    r"|offer-scanout-10bit"
    r"|offerScanout10Bit"
    r"|DisplayColourOptions"
    r"|setColourOptions"
    r"|colour_test_options"
    r"|GpuColourTestOptions"
)


def product_files() -> list[pathlib.Path]:
    files = []
    for tree in PRODUCT_TREES:
        for path in sorted((ROOT / tree).rglob("*")):
            relative = path.relative_to(ROOT).parts
            if not path.is_file() or path.suffix not in SOURCE_SUFFIXES:
                continue
            if SKIPPED_PARTS.intersection(relative):
                continue
            # A test target's own folder (AndariumTests, KernariumTests, ...) is
            # not what a user starts.
            if any(part.endswith(("Tests", "UITests")) for part in relative):
                continue
            files.append(path)
    return files


class ProductColourLabTests(unittest.TestCase):
    def test_the_product_trees_are_found(self) -> None:
        names = {path.relative_to(ROOT).parts[0] for path in product_files()}
        self.assertEqual(names, set(PRODUCT_TREES))

    def test_the_runtime_reserves_the_wide_colour_argument(self) -> None:
        runtime = (ROOT / "Kernarium/Runtime/KernariumRuntime.mm").read_text()
        match = re.search(r"launcherPrefixes\s*\{(.*?)\};", runtime, re.S)
        self.assertIsNotNone(match, "the runtime's launcher prefix list is gone")
        self.assertIn("uml::android::wideColourPrefix", match.group(1))
        header = (ROOT / "darwin/device/block/android_boot.hpp").read_text()
        self.assertIn(
            'wideColourPrefix{\n\t"androidboot.kernarium.wide_colour="}', header
        )

    def test_no_feature_row_makes_the_argument(self) -> None:
        features = (ROOT / "Kernarium/Runtime/KernariumHostFeatures.hpp").read_text()
        self.assertNotRegex(features, r"wide[_-]?[Cc]olour")

    def test_no_product_file_names_a_lab_switch(self) -> None:
        files = product_files()
        self.assertGreater(len(files), 100)
        for path in files:
            text = path.read_text(errors="replace")
            found = LAB_SWITCHES.search(text)
            self.assertIsNone(
                found,
                f"{path.relative_to(ROOT)} names the colour lab switch {found and found.group(0)!r}",
            )

    def test_only_a_test_only_launcher_is_built_for_colour_testing(self) -> None:
        for cmake in sorted((ROOT / "darwin").rglob("CMakeLists.txt")):
            text = cmake.read_text()
            for call in re.finditer(
                r"uml_add_macos_embedded_kernel_app\((.*?)\n\s*\)", text, re.S
            ):
                arguments = call.group(1).split()
                if "COLOUR_TEST" in arguments:
                    self.assertIn(
                        "TEST_ONLY",
                        arguments,
                        f"{cmake.relative_to(ROOT)}: a COLOUR_TEST launcher is not TEST_ONLY",
                    )

    def test_nothing_installs_the_colour_test_launcher(self) -> None:
        for cmake in sorted(ROOT.rglob("CMakeLists.txt")):
            relative = cmake.relative_to(ROOT).parts
            if SKIPPED_PARTS.intersection(relative) or relative[0] in {"linux", "dependencies"}:
                continue
            for line in cmake.read_text().splitlines():
                if "colour-test" in line:
                    self.assertNotRegex(
                        line,
                        r"install\(|CPACK|PACKAGE",
                        f"{cmake.relative_to(ROOT)}: {line.strip()}",
                    )


if __name__ == "__main__":
    ROOT = pathlib.Path(sys.argv.pop(1))
    unittest.main()
