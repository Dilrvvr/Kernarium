#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A runner that needs a JDK of a minimum version skips, and CTest counts the skip, on a host without one.

jdk_requirement reads the first javac on PATH, from whichever stream it prints its
version on. A host whose first javac is older than the runner's minimum (or absent)
must end the run with status 77 and a line that names the version, and the
registered test must declare 77 a skip: a test whose registration lacks
SKIP_RETURN_CODE fails its suite on such a host instead. A javac that cannot report
a version is no old JDK: it fails the run, and so does a JDK of the minimum whose
compiler fails. The one exception is the stub macOS leaves at /usr/bin/javac on a
host with no JDK installed, which is a host without a JDK. The runner's first step
after the check is a fake compiler that fails, so a run that went on shows.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def tool(directory: Path, name: str, body: str) -> None:
    path = directory / name
    path.write_text("#!/bin/sh\n" + body + "\n")
    path.chmod(0o755)


def tool_marks_and_fails(directory: Path, name: str) -> None:
    """A fake of a tool the runner calls after the version check: it leaves a mark and fails."""
    tool(directory, name, f': > "{directory}/ran"\nexit 1')


def run_runner(runner: Path, tools: Path) -> subprocess.CompletedProcess:
    # PATH holds only the fake tools, so the host's own JDK cannot reach it.
    return subprocess.run(
        [sys.executable, "-B", str(runner)],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
        env={"PATH": str(tools), "PYTHONDONTWRITEBYTECODE": "1", "TMPDIR": tempfile.gettempdir()},
    )


def expect_skip(runner: Path, tools: Path, reason: str, label: str) -> None:
    result = run_runner(runner, tools)
    if result.returncode != 77 or reason not in result.stdout:
        raise SystemExit(
            f"{label}: want status 77 and {reason!r}, got "
            f"{result.returncode}:\n{result.stdout}{result.stderr}"
        )
    if (tools / "ran").exists():
        raise SystemExit(f"{label}: the runner went on to compile after it skipped")


def expect_goes_on(runner: Path, tools: Path, label: str) -> None:
    """The version check passes: the runner's first step after it, a fake compiler, runs and fails."""
    result = run_runner(runner, tools)
    if result.returncode != 1 or "SKIP" in result.stdout or not (tools / "ran").exists():
        raise SystemExit(
            f"{label}: want the fake compiler to run and fail with status 1, got "
            f"{result.returncode}, compiler ran: {(tools / 'ran').exists()}:\n"
            f"{result.stdout}{result.stderr}"
        )


def expect_probe_failure(runner: Path, tools: Path, label: str) -> None:
    """A javac that cannot report a version is neither a skip nor a pass."""
    result = run_runner(runner, tools)
    if (
        result.returncode != 1
        or "-version" not in result.stderr
        or "SKIP" in result.stdout
        or (tools / "ran").exists()
    ):
        raise SystemExit(
            f"{label}: want a failed version probe with status 1, got "
            f"{result.returncode}:\n{result.stdout}{result.stderr}"
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--ctest", required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--test", required=True)
    parser.add_argument("--subject", required=True, help="the runner's name in its skip line")
    parser.add_argument("--minimum", type=int, required=True)
    parser.add_argument(
        "--also",
        action="append",
        default=[],
        help="a tool besides javac and java that the runner needs and calls first",
    )
    args = parser.parse_args()

    minimum = args.minimum
    old_jdk = f"SKIP {args.subject} checks require JDK {minimum} or newer"
    no_tools = f"SKIP {args.subject} checks require {' and '.join([*args.also, f'a JDK {minimum} or newer'])}"
    with tempfile.TemporaryDirectory(prefix="jdk-skip-") as directory:
        base = Path(directory)

        def tools(name: str, javac: str | None) -> Path:
            path = base / name
            path.mkdir()
            # The runner's compiles: each leaves a mark and fails, so a run that went on past the check shows.
            for other in args.also:
                tool_marks_and_fails(path, other)
            tool(path, "java", "exit 1")
            if javac is not None:
                # Only the version probe succeeds; the runner's own javac calls leave the mark.
                tool(
                    path,
                    "javac",
                    f'if [ "$1" != "-version" ]; then : > "{path}/ran"; exit 1; fi\n{javac}',
                )
            return path

        # A JDK 11 first on PATH, the case that broke other lanes' gates. A
        # notice from JAVA_TOOL_OPTIONS on stderr does not hide its version.
        expect_skip(
            args.runner,
            tools("jdk11", 'echo "Picked up JAVA_TOOL_OPTIONS: -Xmx1g" >&2\necho "javac 11.0.32"'),
            old_jdk,
            "JDK 11",
        )
        # JDK 8 prints its version on stderr and numbers it 1.8.
        expect_skip(args.runner, tools("jdk8", 'echo "javac 1.8.0_292" >&2'), old_jdk, "JDK 8")
        expect_skip(
            args.runner,
            tools("below", f'echo "javac {minimum - 1}.0.2"'),
            old_jdk,
            f"JDK {minimum - 1}",
        )
        expect_skip(args.runner, tools("no-javac", None), no_tools, "no javac")
        # The stub of a macOS host with no JDK: status 1 and this line, on stderr.
        expect_skip(
            args.runner,
            tools(
                "stub",
                'echo "The operation couldn\'t be completed. Unable to locate a Java Runtime." >&2\nexit 1',
            ),
            no_tools,
            "macOS stub",
        )

        # The minimum is not a skip, whichever stream carries its version: the
        # runner goes on to its checks, whose first compiler the fake fails.
        expect_goes_on(
            args.runner, tools("minimum", f'echo "javac {minimum}.0.2"'), f"JDK {minimum}"
        )
        expect_goes_on(
            args.runner,
            tools("minimum-stderr", f'echo "javac {minimum}.0.2" >&2'),
            f"JDK {minimum} on stderr",
        )
        expect_goes_on(args.runner, tools("jdk21", 'echo "javac 21"'), "JDK 21")

        # A probe that fails or says nothing useful is not an old JDK.
        expect_probe_failure(
            args.runner, tools("broken", 'echo "javac: internal error" >&2\nexit 1'), "failed probe"
        )
        expect_probe_failure(args.runner, tools("silent", "exit 0"), "no version")

    # The registration: CTest counts 77 from the runner as a skip.
    listing = subprocess.run(
        [
            args.ctest,
            "--test-dir",
            str(args.build_dir),
            "-N",
            "--show-only=json-v1",
            "-R",
            f"^{args.test}$",
        ],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=30,
        check=True,
    )
    tests = json.loads(listing.stdout)["tests"]
    if [entry["name"] for entry in tests] != [args.test]:
        raise SystemExit(f"{args.test} is not registered exactly once")
    properties = {entry["name"]: entry["value"] for entry in tests[0]["properties"]}
    if str(properties.get("SKIP_RETURN_CODE")) != "77":
        raise SystemExit(
            f"{args.test} does not declare status 77 a skip: "
            f"SKIP_RETURN_CODE={properties.get('SKIP_RETURN_CODE')!r}"
        )
    print(f"{args.subject} runner skips on a missing or old JDK, and CTest counts it")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
