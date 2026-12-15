#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Simulator Vulkan runner's verdict on a result bundle.

`xcodebuild test` succeeds when the case it selected was skipped, so the runner
may pass only on a result bundle that holds the case as passed, with what the
case prints as it draws. Stand-ins for xcodebuild and xcresulttool give it each
kind of bundle.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
import unittest

RUNNER: pathlib.Path
CASE = "androidPresentsThroughTheSimulatorsVulkanDriver()"
# What a case that drew leaves in the application's output.
LISTED = 'SIMULATOR_VULKAN: Android\'s Vulkan devices: ["Virtio-GPU Venus (lavapipe (LLVM 22.1.8, 128 bits))"]'
DREW = (
    "Android booted",
    LISTED,
    "SIMULATOR_VULKAN: kernarium_vk_present said:",
    "swapchain 1668x2420 format 37 images 3",
    "presented 300 of 300 frames",
)

XCODEBUILD = """\
#!/bin/sh
# Stands in for xcodebuild: records its launch, leaves a result bundle.
here=$(dirname -- "$0")
env > "$here/environment"
printf '%s\\n' "$@" > "$here/arguments"
if [ -f "$here/sleep" ]; then
    echo $$ > "$here/pid"
    sleep "$(cat "$here/sleep")"
fi
bundle=
while [ "$#" -gt 0 ]; do
    [ "$1" != -resultBundlePath ] || bundle=$2
    shift
done
[ -f "$here/no-bundle" ] || mkdir -p "$bundle"
exit "$(cat "$here/status")"
"""

XCRESULTTOOL = """\
#!/bin/sh
# Stands in for xcresulttool: prints the prepared answer for the query.
here=$(dirname -- "$0")
case " $* " in
*" test-results tests "*) cat "$here/tests.json" ;;
*" log --type action "*) cat "$here/action.json" ;;
*) exit 64 ;;
esac
"""


def case(result: str | None, *children: dict) -> dict:
    node = {"nodeType": "Test Case", "name": CASE, "children": list(children)}
    if result is not None:
        node["result"] = result
    return node


def tests(*cases: dict) -> dict:
    suite = {"nodeType": "Test Suite", "name": "SimulatorVulkanTests", "children": list(cases)}
    bundle = {"nodeType": "Unit test bundle", "name": "AndariumTests", "children": [suite]}
    return {
        "testPlanConfigurations": [],
        "devices": [],
        "testNodes": [{"nodeType": "Test Plan", "name": "Andarium", "children": [bundle]}],
    }


def action(*lines: str) -> dict:
    """A test action's log, with what the application wrote below a test case."""
    ran = {
        "title": f"Run test case {CASE}",
        "subsections": [],
        "testDetails": {"emittedOutput": "".join(line + "\n" for line in lines)},
    }
    return {
        "title": "Test Andarium",
        "messages": [],
        "subsections": [{"title": "Run test suite SimulatorVulkanTests", "subsections": [ran]}],
    }


class RunnerVerdict(unittest.TestCase):
    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="simulator-vulkan-runner-")
        self.addCleanup(scratch.cleanup)
        self.directory = pathlib.Path(scratch.name)
        for name, text in (("xcodebuild", XCODEBUILD), ("xcresulttool", XCRESULTTOOL)):
            tool = self.directory / name
            tool.write_text(text, encoding="utf-8")
            tool.chmod(0o755)

    def run_runner(
        self,
        found: dict,
        *,
        status: int = 0,
        said: tuple[str, ...] = DREW,
        extra: tuple[str, ...] = (),
    ) -> subprocess.CompletedProcess:
        (self.directory / "status").write_text(str(status), encoding="utf-8")
        (self.directory / "tests.json").write_text(json.dumps(found), encoding="utf-8")
        (self.directory / "action.json").write_text(json.dumps(action(*said)), encoding="utf-8")
        environment = {
            key: value for key, value in os.environ.items() if not key.startswith("TEST_RUNNER_")
        }
        return subprocess.run(
            [
                sys.executable,
                "-B",
                str(RUNNER),
                "--device",
                "FIXTURE-DEVICE",
                "--xcodebuild",
                str(self.directory / "xcodebuild"),
                "--xcresulttool",
                str(self.directory / "xcresulttool"),
                *extra,
            ],
            env=environment,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=120,
        )

    def test_a_passed_case_passes_and_the_launch_asked_for_it(self) -> None:
        done = self.run_runner(tests(case("Passed")))
        self.assertEqual(done.returncode, 0, done.stderr)
        asked = (self.directory / "environment").read_text(encoding="utf-8").splitlines()
        for setting in (
            "TEST_RUNNER_ANDARIUM_VULKAN_TESTS=1",
            "TEST_RUNNER_ANDARIUM_START=normal",
            "TEST_RUNNER_ANDARIUM_GUEST_INSTANCE=simulator-vulkan",
        ):
            self.assertIn(setting, asked)
        arguments = (self.directory / "arguments").read_text(encoding="utf-8").splitlines()
        self.assertIn("-only-testing:AndariumTests/SimulatorVulkanTests", arguments)
        self.assertEqual(arguments[arguments.index("-parallel-testing-enabled") + 1], "NO")
        self.assertEqual(
            arguments[arguments.index("-destination") + 1],
            "platform=iOS Simulator,id=FIXTURE-DEVICE",
        )
        # The adb key lives in the keychain, which an unsigned application
        # cannot use.
        self.assertNotIn("CODE_SIGNING_ALLOWED=NO", arguments)

    def test_a_skipped_case_fails_though_xcodebuild_succeeded(self) -> None:
        skipped = case("Skipped", {"nodeType": "Skip Message", "name": "runs only when asked"})
        done = self.run_runner(tests(skipped))
        self.assertEqual(done.returncode, 1)
        self.assertIn("is 'Skipped', not 'Passed': runs only when asked", done.stderr)

    def test_a_bundle_without_the_case_fails(self) -> None:
        other = case("Passed")
        other["name"] = "anotherCase()"
        done = self.run_runner(tests(other))
        self.assertEqual(done.returncode, 1)
        self.assertIn(f"holds no case named {CASE}", done.stderr)

    def test_a_case_without_a_result_fails(self) -> None:
        done = self.run_runner(tests(case(None)))
        self.assertEqual(done.returncode, 1)
        self.assertIn("is None, not 'Passed'", done.stderr)

    def test_a_failed_case_fails_with_its_message(self) -> None:
        failed = case(
            "Failed", {"nodeType": "Failure Message", "name": "Android's Vulkan devices: []"}
        )
        done = self.run_runner(tests(failed), status=65)
        self.assertEqual(done.returncode, 1)
        self.assertIn("is 'Failed', not 'Passed': Android's Vulkan devices: []", done.stderr)

    def test_the_case_reported_twice_fails(self) -> None:
        done = self.run_runner(tests(case("Passed"), case("Passed")))
        self.assertEqual(done.returncode, 1)
        self.assertIn("holds 2 cases", done.stderr)

    def test_a_refused_image_bind_fails_a_passed_case(self) -> None:
        refusal = (
            "MESA: error: lavapipe image bind refused: plane end 263168, allocation size 262400"
        )
        done = self.run_runner(tests(case("Passed")), said=(*DREW, refusal))
        self.assertEqual(done.returncode, 1)
        self.assertIn("refused to bind an image to Android's memory: " + refusal, done.stderr)

    def test_a_passed_case_that_did_not_draw_fails(self) -> None:
        no_device = "names no Vulkan device of the Simulator's driver"
        no_frames = "holds no count of frames, all presented, after the device it names"
        for lacks, said in (
            (no_device, ("Android booted",)),
            (
                no_device,
                ('SIMULATOR_VULKAN: Android\'s Vulkan devices: ["SwiftShader Device"]', *DREW[2:]),
            ),
            (no_frames, DREW[:-1]),
            (no_frames, (*DREW[:-1], "presented 299 of 300 frames")),
            (no_frames, (*DREW[:-1], "presented 0 of 0 frames")),
            (no_frames, ("presented 300 of 300 frames", *DREW[:-1])),
        ):
            with self.subTest(said=said):
                done = self.run_runner(tests(case("Passed")), said=said)
                self.assertEqual(done.returncode, 1)
                self.assertIn(f"passed, but the application's output {lacks}", done.stderr)

    def test_a_failed_xcodebuild_fails_a_passed_case(self) -> None:
        done = self.run_runner(tests(case("Passed")), status=70)
        self.assertEqual(done.returncode, 1)
        self.assertIn("xcodebuild failed with 70", done.stderr)

    def test_a_run_that_leaves_no_result_bundle_fails(self) -> None:
        (self.directory / "no-bundle").touch()
        done = self.run_runner(tests(case("Passed")), status=65)
        self.assertEqual(done.returncode, 1)
        self.assertIn("left no result bundle (exit status 65)", done.stderr)

    def test_an_xcodebuild_past_the_time_limit_is_stopped(self) -> None:
        (self.directory / "sleep").write_text("60", encoding="utf-8")
        began = time.monotonic()
        done = self.run_runner(tests(case("Passed")), extra=("--timeout", "2"))
        self.assertEqual(done.returncode, 1)
        self.assertIn("did not end in 2 s", done.stderr)
        self.assertLess(time.monotonic() - began, 30)
        stopped = int((self.directory / "pid").read_text(encoding="utf-8"))
        with self.assertRaises(ProcessLookupError):
            os.kill(stopped, 0)

    def test_a_runner_told_to_end_stops_xcodebuild(self) -> None:
        (self.directory / "sleep").write_text("60", encoding="utf-8")
        (self.directory / "status").write_text("0", encoding="utf-8")
        runner = subprocess.Popen(
            [
                sys.executable,
                "-B",
                str(RUNNER),
                "--device",
                "FIXTURE-DEVICE",
                "--xcodebuild",
                str(self.directory / "xcodebuild"),
                "--xcresulttool",
                str(self.directory / "xcresulttool"),
            ],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self.addCleanup(runner.kill)
        deadline = time.monotonic() + 30
        while not (self.directory / "pid").exists() and time.monotonic() < deadline:
            time.sleep(0.1)
        started = int((self.directory / "pid").read_text(encoding="utf-8"))
        runner.terminate()
        self.assertNotEqual(runner.wait(timeout=60), 0)
        with self.assertRaises(ProcessLookupError):
            os.kill(started, 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=pathlib.Path, required=True)
    arguments, remaining = parser.parse_known_args()
    RUNNER = arguments.runner
    unittest.main(argv=[sys.argv[0], *remaining])
