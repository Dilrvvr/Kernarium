#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Bluetooth for the guest is compiled into every configuration of the application.

Andarium.xcconfig sets the `ANDARIUM_BLUETOOTH` compilation condition
(`BLUETOOTH_CONDITION`) for every configuration, and the application target
carries the usage text iOS shows when the person turns Bluetooth LE on, in
Debug, Release and AltStore alike: a Release or AltStore archive without
either is refused by `scripts/check-release-archive.py`, and so is one with the
text but no code. The cases ask `xcodebuild -showBuildSettings` of the tracked
project; the preview inherits the condition (its screens show the row) but has
no `Live/` code and no usage text. The project has no configuration besides
those three (`andarium-feedback-receiver-setting` holds that), so there is none
to carry less.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import shutil
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(".")
PROJECT = "Andarium/Andarium.xcodeproj"
CONDITION = "ANDARIUM_BLUETOOTH"
USAGE_KEY = "INFOPLIST_KEY_NSBluetoothAlwaysUsageDescription"
# The key of the peripheral role, which the feature does not use.
PERIPHERAL_KEY = "INFOPLIST_KEY_NSBluetoothPeripheralUsageDescription"


def settings(target: str, configuration: str) -> dict[str, str]:
    done = subprocess.run(
        [
            "xcodebuild",
            "-project",
            str(ROOT / PROJECT),
            "-target",
            target,
            "-configuration",
            configuration,
            "-showBuildSettings",
        ],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=180,
    )
    found: dict[str, str] = {}
    for line in done.stdout.splitlines():
        name, separator, value = line.strip().partition(" = ")
        if separator or name.endswith(" ="):
            found[name.removesuffix(" =")] = value
    return found


@unittest.skipUnless(shutil.which("xcodebuild"), "needs Xcode")
class BluetoothSetting(unittest.TestCase):
    def test_the_application_compiles_bluetooth_in_every_configuration(self) -> None:
        for configuration in ("Debug", "Release", "AltStore"):
            with self.subTest(configuration=configuration):
                found = settings("Andarium", configuration)
                self.assertIn(CONDITION, found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split())

    def test_the_application_carries_the_usage_text_in_every_configuration(self) -> None:
        texts = {}
        for configuration in ("Debug", "Release", "AltStore"):
            with self.subTest(configuration=configuration):
                found = settings("Andarium", configuration)
                texts[configuration] = found.get(USAGE_KEY, "")
                self.assertTrue(texts[configuration].strip(), f"{configuration} has no {USAGE_KEY}")
                self.assertNotIn(PERIPHERAL_KEY, found)
        self.assertEqual(texts["Debug"], texts["Release"])
        self.assertEqual(texts["AltStore"], texts["Release"])

    def test_the_preview_has_the_condition_and_no_usage_text(self) -> None:
        for configuration in ("Debug", "Release"):
            with self.subTest(configuration=configuration):
                found = settings("AndariumPreview", configuration)
                self.assertIn(CONDITION, found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split())
                self.assertEqual(found.get(USAGE_KEY, ""), "")


def main() -> int:
    global ROOT
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[3])
    args, rest = parser.parse_known_args()
    ROOT = args.root
    return 0 if unittest.main(argv=[sys.argv[0], *rest], exit=False).result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
