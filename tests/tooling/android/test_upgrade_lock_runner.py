#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the lock upgrade row's CLI against a synthetic guest."""

import contextlib
import importlib.util
import io
import os
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch


SCRIPT = Path(__file__).resolve().parents[2] / "integration/android/run_android_upgrade_lock.py"
SPEC = importlib.util.spec_from_file_location("run_android_upgrade_lock", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(runner)

CONFIRM = "input tap 499 1095"
VERIFY = "locksettings verify --old 1234"


class FakeGuest:
    def __init__(self):
        self.commands = []
        self.replies = {
            "locksettings get-disabled": "false",
            "wm size": "Physical size: 720x1280",
            "dumpsys window policy": "    KeyguardServiceDelegate\n      showing=false\n",
            VERIFY: "Lock credential verified successfully",
            "getprop ro.build.version.incremental": "100",
            "settings get global device_provisioned": "1",
            "settings get secure user_setup_complete": "1",
            "cmd package resolve-activity --brief -a android.intent.action.MAIN -c android.intent.category.HOME": "com.android.launcher3/.Main",
            "dumpsys activity activities": "  topResumedActivity=ActivityRecord{u0 com.android.launcher3/.Main}",
            "dumpsys window": "  mCurrentFocus=Window{u0 com.android.launcher3/.Main}",
            "ps -A": "system_server",
            "cat -- /sdcard/retained.txt": "retained sample",
            "settings get system screen_off_timeout": "123456",
            "pm list packages org.example.fixture": "package:org.example.fixture",
            "logcat -d -b crash": "",
            "logcat -d -b all": "",
        }

    def run(self, command, **_):
        prefix, shell = command[:-1], command[-1]
        if prefix != ["adb", "-s", "guest-test", "shell"]:
            raise AssertionError(f"unexpected adb invocation: {prefix}")
        self.commands.append(shell)
        if shell == "am get-started-user-state 0":
            response = "RUNNING_UNLOCKED" if CONFIRM in self.commands else "RUNNING_LOCKED"
        elif shell.startswith("input "):
            response = ""
        else:
            response = self.replies[shell]
        return subprocess.CompletedProcess(command, 0, response + "\n", "")


class UpgradeLockTests(unittest.TestCase):
    def run_row(self, guest, clock=lambda: 0):
        output = io.StringIO()
        error = io.StringIO()
        with (
            patch.dict(os.environ, {"ANDROID_UPGRADE_PIN": "1234"}),
            patch.object(runner.subprocess, "run", guest.run),
            patch.object(runner.time, "sleep"),
            patch.object(runner.time, "monotonic", clock),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(error),
        ):
            rc = runner.main(
                [
                    "--adb",
                    "adb",
                    "--serial",
                    "guest-test",
                    "--build",
                    "100",
                    "--retained-file",
                    "/sdcard/retained.txt",
                    "--retained-text",
                    "retained sample",
                    "--screen-timeout",
                    "123456",
                    "--package",
                    "org.example.fixture",
                ]
            )
        return rc, output.getvalue(), error.getvalue()

    def test_visible_pin_pad_precedes_credential_check_and_retained_checks(self):
        guest = FakeGuest()
        rc, output, error = self.run_row(guest)
        self.assertEqual((rc, error), (0, ""))
        self.assertEqual(
            [cmd for cmd in guest.commands if cmd.startswith("input ")],
            [
                "input keyevent KEYCODE_WAKEUP",
                "input swipe 360 1024 360 320 280",
                "input tap 220 710",
                "input tap 360 710",
                "input tap 500 710",
                "input tap 220 838",
                CONFIRM,
            ],
        )
        self.assertLess(guest.commands.index(CONFIRM), guest.commands.index(VERIFY))
        self.assertLess(
            guest.commands.index(VERIFY), guest.commands.index("cat -- /sdcard/retained.txt")
        )
        self.assertIn("PASS up33-lock:", output)

    def test_successful_pin_cannot_mask_a_failed_retained_file_check(self):
        guest = FakeGuest()
        guest.replies["cat -- /sdcard/retained.txt"] = "different text"
        rc, output, error = self.run_row(guest)
        self.assertEqual(rc, 1)
        self.assertIn("PASS retained PIN verifies", output)
        self.assertIn("FAIL up33-lock: retained file", error)
        self.assertNotIn("PASS up33-lock:", output)

    def test_unlocked_user_with_keyguard_still_showing_fails(self):
        guest = FakeGuest()
        guest.replies["dumpsys window policy"] = "    KeyguardServiceDelegate\n      showing=true\n"
        rc, _, error = self.run_row(guest, iter((0, 0, 46)).__next__)
        self.assertEqual(rc, 1)
        self.assertIn("dismiss keyguard", error)
        self.assertNotIn(VERIFY, guest.commands)


if __name__ == "__main__":
    unittest.main(verbosity=2)
