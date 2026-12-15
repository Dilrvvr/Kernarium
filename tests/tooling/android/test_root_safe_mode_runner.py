#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The safe-start runner without a guest: the release it accepts and the patterns it reads.

run_android_root_safe_mode.py boots a rooted release five times. Here the release layout it needs
(a manifest that lists the safe_mode boot option and exactly one Magisk apk under root/) and the
patterns it matches in the guest's logs are checked against fixed text.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import json
import pathlib
import sys
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "integration" / "android"))
import run_android_root_safe_mode as runner  # noqa: E402


def release(directory: pathlib.Path, options: list[str] | None, apks: int) -> pathlib.Path:
    android: dict = {} if options is None else {"boot_options": options}
    (directory / "release-manifest.json").write_text(json.dumps({"android": android}))
    (directory / "root").mkdir()
    for index in range(apks):
        (directory / "root" / f"Magisk-v{index}.apk").write_bytes(b"PK")
    return directory


class ReleaseTests(unittest.TestCase):
    def check(self, options: list[str] | None, apks: int) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            runner.check_release(release(pathlib.Path(scratch), options, apks))

    def test_a_release_with_the_option_and_one_apk_is_taken(self) -> None:
        self.check(["safe_mode"], 1)

    def test_a_release_without_the_option_is_refused(self) -> None:
        for options in (None, [], ["other"]):
            with self.subTest(options=options), self.assertRaises(runner.Failure):
                self.check(options, 1)

    def test_a_release_needs_exactly_one_apk(self) -> None:
        for apks in (0, 2):
            with self.subTest(apks=apks), self.assertRaises(runner.Failure):
                self.check(["safe_mode"], apks)


class PatternTests(unittest.TestCase):
    def test_a_denial_of_the_property_is_seen_and_another_is_not(self) -> None:
        denied = (
            "avc:  denied  { set } for property=ro.sys.safemode pid=1 uid=0 "
            "scontext=u:r:init:s0 tcontext=u:object_r:system_prop:s0"
        )
        self.assertTrue(runner.SAFE_DENIAL.search(denied))
        self.assertFalse(runner.SAFE_DENIAL.search(denied.replace("ro.sys.safemode", "ro.other")))
        self.assertFalse(runner.SAFE_DENIAL.search("avc: granted { set } for ro.sys.safemode"))

    def test_the_window_managers_line_and_an_illegal_instruction_are_seen(self) -> None:
        self.assertTrue(runner.SAFE_LOG.search("I WindowManager: ***** SAFE MODE ENABLED *****"))
        self.assertFalse(runner.SAFE_LOG.search("I WindowManager: normal"))
        for line in ("signal 4 (SIGILL)", "Illegal instruction"):
            self.assertTrue(runner.ILLEGAL.search(line))
        self.assertFalse(runner.ILLEGAL.search("quiet console=ttyS0"))

    def test_an_app_that_did_not_start_is_told_from_one_that_did(self) -> None:
        for answer in ("Error type 3", "Error: Activity class {x/y} does not exist."):
            self.assertTrue(runner.NOT_STARTED.search(answer))
        self.assertFalse(runner.NOT_STARTED.search("Status: ok\nActivity: x/y\nTotalTime: 300"))


if __name__ == "__main__":
    unittest.main()
