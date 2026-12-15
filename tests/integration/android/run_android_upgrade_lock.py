#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check a PIN-protected Android upgrade on a booted, disposable seeded disk."""

import argparse
import os
import re
import shlex
import subprocess
import sys
import time


class Failure(RuntimeError):
    pass


# Centers on the release proof's portrait display, including 0 in the bottom row.
PIN_DIGITS = (
    (360, 1093),
    (220, 710),
    (360, 710),
    (500, 710),
    (220, 838),
    (360, 838),
    (500, 838),
    (220, 966),
    (360, 966),
    (500, 966),
)
PIN_CONFIRM = (499, 1095)
LAUNCHER = "com.android.launcher3/"
KEYGUARD_HIDDEN = re.compile(r"^[ \t]+KeyguardServiceDelegate\s*\n[ \t]+showing=false\s*$", re.M)
CRASH = re.compile(r"\bFATAL\b|ANR in|am_crash|am_anr")


def require(condition, description):
    if not condition:
        raise Failure(description)
    print(f"PASS {description}", flush=True)


def unlock(shell, pin):
    require(shell("locksettings", "get-disabled") == "false", "screen lock is enabled")
    require(
        shell("am", "get-started-user-state", "0") == "RUNNING_LOCKED",
        "retained user starts locked",
    )
    sizes = re.findall(r"size:\s*(\d+x\d+)", shell("wm", "size"))
    require(sizes and sizes[-1] == "720x1280", "PIN pad uses the 720x1280 proof viewport")

    shell("input", "keyevent", "KEYCODE_WAKEUP")
    time.sleep(1)
    shell("input", "swipe", "360", "1024", "360", "320", "280")
    time.sleep(2)
    for digit in pin:
        shell("input", "tap", *map(str, PIN_DIGITS[int(digit)]))
        time.sleep(0.2)
    shell("input", "tap", *map(str, PIN_CONFIRM))

    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        if shell("am", "get-started-user-state", "0") == "RUNNING_UNLOCKED":
            if KEYGUARD_HIDDEN.search(shell("dumpsys", "window", "policy")):
                print("PASS retained user unlocked and keyguard gone", flush=True)
                break
        time.sleep(2)
    else:
        raise Failure("PIN-pad confirmation did not unlock the retained user and dismiss keyguard")

    # Check the retained credential only after the visible pad unlock has completed.
    require(
        "Lock credential verified successfully"
        in shell("locksettings", "verify", "--old", pin).splitlines(),
        "retained PIN verifies after the visible unlock",
    )


def check_retained(shell, options):
    require(
        shell("getprop", "ro.build.version.incremental") == options.build,
        "target build booted the old disk",
    )
    require(
        shell("settings", "get", "global", "device_provisioned") == "1",
        "device provisioning survived",
    )
    require(shell("settings", "get", "secure", "user_setup_complete") == "1", "user setup survived")
    resolved = shell(
        "cmd",
        "package",
        "resolve-activity",
        "--brief",
        "-a",
        "android.intent.action.MAIN",
        "-c",
        "android.intent.category.HOME",
    )
    require(
        any(line.startswith(LAUNCHER) for line in resolved.splitlines()),
        "Home resolves to the launcher",
    )
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        activity = shell("dumpsys", "activity", "activities")
        window = shell("dumpsys", "window")
        resumed = re.search(r"^\s*topResumedActivity=.*" + re.escape(LAUNCHER), activity, re.M)
        focused = re.search(r"^\s*mCurrentFocus=.*" + re.escape(LAUNCHER), window, re.M)
        if resumed and focused:
            print("PASS Home resumed and has focus", flush=True)
            break
        time.sleep(1)
    else:
        raise Failure("Home did not resume and take focus after the unlock")

    require("setupwizard" not in shell("ps", "-A").lower(), "Setup Wizard is not running")
    require(
        shell("cat", "--", options.retained_file) == options.retained_text,
        "retained file is readable with its original contents",
    )
    require(
        shell("settings", "get", "system", "screen_off_timeout") == options.screen_timeout,
        "retained screen timeout survived",
    )
    require(
        f"package:{options.package}"
        in shell("pm", "list", "packages", options.package).splitlines(),
        "retained application is installed",
    )
    require(
        "FATAL EXCEPTION" not in shell("logcat", "-d", "-b", "crash"),
        "no fatal exception since boot",
    )
    logs = shell("logcat", "-d", "-b", "all")
    require(
        not any(
            CRASH.search(line)
            for line in logs.splitlines()
            if "setupwizard" in line.lower() and "adbd service requested" not in line
        ),
        "no Setup Wizard crash or ANR since boot",
    )


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", required=True)
    parser.add_argument("--serial", required=True, help="ADB serial of the seeded disposable guest")
    parser.add_argument("--build", required=True, help="expected Android incremental build")
    parser.add_argument("--retained-file", required=True)
    parser.add_argument("--retained-text", required=True)
    parser.add_argument("--screen-timeout", required=True)
    parser.add_argument(
        "--package", required=True, help="package installed when seeding the old disk"
    )
    options = parser.parse_args(argv)
    pin = os.environ.get("ANDROID_UPGRADE_PIN", "")
    if not re.fullmatch("[0-9]+", pin):
        parser.error("ANDROID_UPGRADE_PIN must contain the numeric PIN of the test disk")

    def shell(*args):
        result = subprocess.run(
            [options.adb, "-s", options.serial, "shell", shlex.join(args)],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        if result.returncode:
            raise Failure(f"guest command {args[0]} exited {result.returncode}")
        return result.stdout.rstrip("\r\n")

    try:
        unlock(shell, pin)
        check_retained(shell, options)
    except (Failure, OSError, subprocess.TimeoutExpired) as error:
        # A TimeoutExpired embeds the full ADB command, which may contain the PIN.
        if isinstance(error, subprocess.TimeoutExpired):
            error = "guest command exceeded its 30-second bound"
        print(f"FAIL up33-lock: {error}", file=sys.stderr, flush=True)
        return 1
    print("PASS up33-lock: visible PIN unlock, Home and retained data", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
