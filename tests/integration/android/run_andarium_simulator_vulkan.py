#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run Andarium's Simulator Vulkan case in a booted iOS Simulator and judge it.

The case is `AndariumTests/SimulatorVulkanTests`: Android, booted by the
application in the Simulator, lists the guest's Vulkan driver over the
Simulator's software Vulkan driver and presents frames through it. It runs
only when the launch asks, so this runner sets what it asks for, and it needs
the packaged Simulator Android runtime and a staged system image
(Andarium/README.md, Build).

`xcodebuild test` exits with success when the case it selected was skipped, so
its exit status proves nothing here. The runner reads the result bundle and
passes only when it holds that one case and the case passed: a skipped case, a
case that is not there, and a failure each fail. A passed case counts only
with what it printed while it ran, in the application's output: the device
Android listed, on the Simulator's driver, and after it the tool's count of
frames, all presented. The runner also fails when that output holds the Vulkan
driver's refusal to bind an image to memory that ends before the image does,
whatever the case reported: Android's own buffers must cover what the driver
writes.

The application is built signed to run locally, as the Simulator's keychain
needs for the adb key the case authenticates with. xcodebuild runs under a
hard time limit and is stopped with its process group when the limit passes or
the runner is told to end.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import json
import os
import pathlib
import re
import shlex
import signal
import subprocess
import sys
import tempfile

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
SUITE = "AndariumTests/SimulatorVulkanTests"
CASE = "androidPresentsThroughTheSimulatorsVulkanDriver()"
# What the case asks the launch for; xcodebuild hands each to the test host
# without the prefix.
ASKED = {
    "TEST_RUNNER_ANDARIUM_VULKAN_TESTS": "1",
    "TEST_RUNNER_ANDARIUM_START": "normal",
    "TEST_RUNNER_ANDARIUM_GUEST_INSTANCE": "simulator-vulkan",
}
BIND_REFUSAL = "lavapipe image bind refused"
# What the case prints once Android listed the Simulator's driver, and what
# `kernarium_vk_present` prints, through the case, when it ends.
LISTED = "SIMULATOR_VULKAN: Android's Vulkan devices:"
DRIVER = "Virtio-GPU Venus (lavapipe"
PRESENTED = re.compile(r"\bpresented (\d+) of (\d+) frames\b")


class Failure(Exception):
    pass


def cases(nodes: list[dict]) -> list[dict]:
    """Every test case node below `nodes`."""
    found = []
    for node in nodes:
        if node.get("nodeType") == "Test Case":
            found.append(node)
        else:
            found += cases(node.get("children", []))
    return found


def messages(node: dict) -> str:
    """The failure and skip messages below a test case."""
    said = []
    for child in node.get("children", []):
        if child.get("nodeType") in ("Failure Message", "Skip Message"):
            said.append(child.get("name", ""))
        said.append(messages(child))
    return "; ".join(part for part in said if part)


def drew(lines: list[str]) -> str | None:
    """What `lines` lack of a case that listed the driver and presented."""
    listed = [index for index, line in enumerate(lines) if LISTED in line and DRIVER in line]
    if not listed:
        return "names no Vulkan device of the Simulator's driver"
    for line in lines[listed[0] + 1 :]:
        counted = PRESENTED.search(line)
        if counted and int(counted[1]) > 0 and counted[1] == counted[2]:
            return None
    return "holds no count of frames, all presented, after the device it names"


def judge(tests: dict, output: str) -> None:
    """Raise unless the result bundle's tests hold the one case, passed."""
    lines = output.splitlines()
    for line in lines:
        if BIND_REFUSAL in line:
            raise Failure(
                "the Vulkan driver refused to bind an image to Android's memory: " + line.strip()
            )
    selected = [node for node in cases(tests.get("testNodes", [])) if node.get("name") == CASE]
    if not selected:
        raise Failure(f"the result bundle holds no case named {CASE}")
    if len(selected) > 1:
        raise Failure(f"the result bundle holds {len(selected)} cases named {CASE}")
    result = selected[0].get("result")
    if result != "Passed":
        said = messages(selected[0])
        raise Failure(f"{CASE} is {result!r}, not 'Passed'" + (f": {said}" if said else ""))
    # A case that returned before it drew passes too.
    lacks = drew(lines)
    if lacks:
        raise Failure(f"{CASE} passed, but the application's output {lacks}")


def log_text(section: object) -> str:
    """Every string of a result bundle's log, in the order the log holds them."""
    if isinstance(section, str):
        return section + "\n"
    if isinstance(section, list):
        return "".join(log_text(item) for item in section)
    if isinstance(section, dict):
        return "".join(log_text(value) for value in section.values())
    return ""


def run(
    command: list[str],
    *,
    timeout: float,
    environment: dict[str, str] | None = None,
    capture: bool = False,
) -> subprocess.CompletedProcess:
    process = subprocess.Popen(
        command,
        cwd=REPOSITORY,
        env=environment,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE if capture else None,
        text=True,
        start_new_session=True,
    )
    try:
        output, _ = process.communicate(timeout=timeout)
    except BaseException as stopped:
        # The command has a session of its own, so nothing else stops it.
        os.killpg(process.pid, signal.SIGTERM)
        try:
            process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            process.wait()
        if isinstance(stopped, subprocess.TimeoutExpired):
            raise Failure(f"{command[0]} did not end in {timeout:.0f} s") from None
        raise
    return subprocess.CompletedProcess(command, process.returncode, output, None)


def read_bundle(tool: list[str], bundle: pathlib.Path, *arguments: str) -> object:
    read = run(
        [*tool, "get", *arguments, "--path", str(bundle), "--compact"], timeout=300, capture=True
    )
    if read.returncode != 0:
        raise Failure(f"xcresulttool get {' '.join(arguments)} failed with {read.returncode}")
    try:
        return json.loads(read.stdout)
    except json.JSONDecodeError as error:
        raise Failure(f"xcresulttool get {' '.join(arguments)} printed no JSON: {error}") from None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument(
        "--device", required=True, help="identifier of the Simulator device to run in"
    )
    parser.add_argument(
        "--derived-data", type=pathlib.Path, help="xcodebuild's derived data directory"
    )
    parser.add_argument(
        "--result-bundle",
        type=pathlib.Path,
        help="where to leave the result bundle (default: a temporary directory, removed)",
    )
    parser.add_argument("--timeout", type=float, default=40 * 60, help="seconds xcodebuild may run")
    parser.add_argument("--xcodebuild", default="xcodebuild", help="the xcodebuild command")
    parser.add_argument(
        "--xcresulttool", default="xcrun xcresulttool", help="the xcresulttool command"
    )
    arguments = parser.parse_args()
    # A runner told to end takes xcodebuild with it.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))

    with tempfile.TemporaryDirectory(prefix="andarium-simulator-vulkan-") as scratch:
        bundle = arguments.result_bundle or pathlib.Path(scratch) / "result.xcresult"
        if bundle.exists():
            parser.error(f"the result bundle already exists: {bundle}")
        command = [
            *shlex.split(arguments.xcodebuild),
            "test",
            "-project",
            "Andarium/Andarium.xcodeproj",
            "-scheme",
            "Andarium",
            "-destination",
            f"platform=iOS Simulator,id={arguments.device}",
            "-parallel-testing-enabled",
            "NO",
            f"-only-testing:{SUITE}",
            "-resultBundlePath",
            str(bundle),
        ]
        if arguments.derived_data:
            command += ["-derivedDataPath", str(arguments.derived_data)]
        try:
            built = run(command, timeout=arguments.timeout, environment={**os.environ, **ASKED})
            if not bundle.exists():
                raise Failure(f"xcodebuild left no result bundle (exit status {built.returncode})")
            tool = shlex.split(arguments.xcresulttool)
            tests = read_bundle(tool, bundle, "test-results", "tests")
            # The test action's log holds what the application wrote; a test
            # action leaves no console log.
            output = log_text(read_bundle(tool, bundle, "log", "--type", "action"))
            judge(tests, output)
            if built.returncode != 0:
                raise Failure(f"xcodebuild failed with {built.returncode} although {CASE} passed")
        except Failure as failure:
            print(f"run_andarium_simulator_vulkan.py: {failure}", file=sys.stderr)
            return 1
    print(f"{CASE} passed in Simulator device {arguments.device}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
