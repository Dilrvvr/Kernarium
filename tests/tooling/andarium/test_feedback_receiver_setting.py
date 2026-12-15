#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Send feedback exists exactly when the build names a receiver.

Andarium.xcconfig reads the receiver (`FEEDBACK_RECEIVER`, which the ignored
Feedback.local.xcconfig sets) into `FEEDBACK_ADDRESS` in every configuration,
and a non-empty address adds the `FEEDBACK_MAIL` compilation condition, the
Info.plist key and the Feedback string table. The cases ask
`xcodebuild -showBuildSettings` of the tracked project, stating the receiver on
the command line so the machine's own local file takes no part and no address
but the example one is read or printed: Debug, Release and AltStore alike carry
the feature with a receiver and nothing of it without; the preview takes
neither; the project has no other configuration.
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
EXAMPLE = "feedback@example.com"


def settings(target: str, configuration: str, receiver: str) -> dict[str, str]:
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
            f"FEEDBACK_RECEIVER={receiver}",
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
class FeedbackReceiverSetting(unittest.TestCase):
    def test_a_receiver_carries_send_feedback_in_every_configuration(self) -> None:
        for configuration in ("Debug", "Release", "AltStore"):
            with self.subTest(configuration=configuration):
                found = settings("Andarium", configuration, EXAMPLE)
                self.assertEqual(found["FEEDBACK_ADDRESS"], EXAMPLE)
                self.assertIn("FEEDBACK_MAIL", found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split())
                self.assertNotIn(
                    "NO_FEEDBACK_MAIL", found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split()
                )
                self.assertIn(
                    "FEEDBACK_MAIL=1", found["INFOPLIST_PREPROCESSOR_DEFINITIONS"].split()
                )
                self.assertNotIn("Feedback.xcstrings", found["EXCLUDED_SOURCE_FILE_NAMES"].split())

    def test_no_receiver_leaves_send_feedback_out_of_every_configuration(self) -> None:
        for configuration in ("Debug", "Release", "AltStore"):
            with self.subTest(configuration=configuration):
                found = settings("Andarium", configuration, "")
                self.assertEqual(found.get("FEEDBACK_ADDRESS", ""), "")
                self.assertIn(
                    "NO_FEEDBACK_MAIL", found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split()
                )
                self.assertNotIn(
                    "FEEDBACK_MAIL", found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split()
                )
                self.assertIn(
                    "FEEDBACK_NO_MAIL=1", found["INFOPLIST_PREPROCESSOR_DEFINITIONS"].split()
                )
                self.assertIn("Feedback.xcstrings", found["EXCLUDED_SOURCE_FILE_NAMES"].split())

    def test_the_preview_never_takes_the_receiver(self) -> None:
        for configuration in ("Debug", "Release"):
            with self.subTest(configuration=configuration):
                found = settings("AndariumPreview", configuration, EXAMPLE)
                self.assertEqual(found.get("FEEDBACK_ADDRESS", ""), "")
                self.assertNotIn(
                    "FEEDBACK_MAIL", found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split()
                )

    def test_the_project_has_debug_release_and_altstore_alone(self) -> None:
        done = subprocess.run(
            ["xcodebuild", "-list", "-project", str(ROOT / PROJECT)],
            check=True,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=180,
        )
        listing = done.stdout.split("Build Configurations:", 1)[1].split(
            "If no build configuration", 1
        )[0]
        self.assertEqual(sorted(listing.split()), ["AltStore", "Debug", "Release"])


def main() -> int:
    global ROOT
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[3])
    args, rest = parser.parse_known_args()
    ROOT = args.root
    return 0 if unittest.main(argv=[sys.argv[0], *rest], exit=False).result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
