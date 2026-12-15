#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""AndariumCore's String Catalog is in step with the strings its code extracts.

`localization.py sync --check` merges what the Swift compiler extracted into a
copy of the catalog and fails when the copy differs: a plain `String` where a
`LocalizedStringResource` belongs is one such difference, and the language
tests of the package cannot see it on an English host. The application's own
sources need an Xcode build with the feature switches on (Andarium/README.md),
so this builds the package alone and compares its table only.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import pathlib
import shutil
import subprocess
import sys
import unittest

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
SCRIPT = REPOSITORY / "Andarium/scripts/localization.py"
PACKAGE = REPOSITORY / "Andarium/AndariumCore"
BUILD_SECONDS = 800
# The tables of features the package does not carry: with only its strings the
# script says so, and that is no difference of the package's own table.
OTHER_TABLES = ("Feedback:", "FollowX:")
SCRATCH = pathlib.Path()


def load_script():
    spec = importlib.util.spec_from_file_location("localization", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    sys.modules["localization"] = module
    spec.loader.exec_module(module)
    return module


@unittest.skipUnless(shutil.which("xcrun"), "the extraction needs the Swift toolchain of Xcode")
class CoreSyncTests(unittest.TestCase):
    def test_the_catalog_is_in_step_with_the_extracted_strings(self) -> None:
        strings = SCRATCH / "strings"
        build = subprocess.run(
            [
                "xcrun",
                "swift",
                "build",
                "--package-path",
                str(PACKAGE),
                "--scratch-path",
                str(SCRATCH),
                "--target",
                "AndariumCore",
                "-Xswiftc",
                "-emit-localized-strings",
                "-Xswiftc",
                "-emit-localized-strings-path",
                "-Xswiftc",
                str(strings),
            ],
            check=False,
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=BUILD_SECONDS,
        )
        self.assertEqual(build.returncode, 0, build.stdout[-2000:] + build.stderr[-2000:])
        script = load_script()
        extracted = script.partition(script.stringsdata_files([SCRATCH]), REPOSITORY)[
            "AndariumCore"
        ]
        self.assertTrue(
            extracted,
            "the build extracted no strings of AndariumCore: the comparison would be empty",
        )
        problems = [
            problem
            for problem in script.sync(REPOSITORY, [SCRATCH], True)
            if not problem.startswith(OTHER_TABLES)
        ]
        self.assertEqual(problems, [])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--scratch",
        type=pathlib.Path,
        required=True,
        help="the build folder of the package, kept between runs",
    )
    options, remaining = parser.parse_known_args()
    SCRATCH = options.scratch.resolve()
    SCRATCH.mkdir(parents=True, exist_ok=True)
    unittest.main(argv=[sys.argv[0], *remaining])
