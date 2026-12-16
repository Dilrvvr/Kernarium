#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The application carries no Bluetooth setting in any configuration.

Andarium.xcconfig defines no `ANDARIUM_BLUETOOTH` compilation condition and
the application target carries no Bluetooth usage text, in Debug, Release and
AltStore alike (the preview too): an archive with the text or with code that
loads CoreBluetooth is refused by `scripts/check-release-archive.py`. The
cases ask `xcodebuild -showBuildSettings` of the tracked project. The project
has no configuration besides those three (`andarium-feedback-receiver-setting`
holds that), so there is none to carry more.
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
USAGE_KEYS = (
    "INFOPLIST_KEY_NSBluetoothAlwaysUsageDescription",
    "INFOPLIST_KEY_NSBluetoothPeripheralUsageDescription",
)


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
    def test_no_target_compiles_bluetooth_in_any_configuration(self) -> None:
        for target in ("Andarium", "AndariumPreview"):
            for configuration in ("Debug", "Release", "AltStore"):
                if target == "AndariumPreview" and configuration == "AltStore":
                    continue
                with self.subTest(target=target, configuration=configuration):
                    found = settings(target, configuration)
                    self.assertNotIn(
                        CONDITION, found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split()
                    )

    def test_no_target_carries_a_usage_text_in_any_configuration(self) -> None:
        for target in ("Andarium", "AndariumPreview"):
            for configuration in ("Debug", "Release", "AltStore"):
                if target == "AndariumPreview" and configuration == "AltStore":
                    continue
                with self.subTest(target=target, configuration=configuration):
                    found = settings(target, configuration)
                    for key in USAGE_KEYS:
                        self.assertNotIn(key, found)


def main() -> int:
    global ROOT
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[3])
    args, rest = parser.parse_known_args()
    ROOT = args.root
    return 0 if unittest.main(argv=[sys.argv[0], *rest], exit=False).result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
