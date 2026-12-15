# SPDX-License-Identifier: GPL-2.0-or-later
"""The JDK a host-side Java tooling test runs on, chosen one way for every runner.

The JDK is the first javac on PATH. A runner states the lowest Java version its
sources need; a host whose first javac is older, or that has none, skips with
status 77 and a line that names the version. A javac that cannot report its
version is no old JDK: it fails the run. The one exception is the stub macOS
leaves at /usr/bin/javac on a host with no JDK installed, which is a host
without a JDK.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import re
import shutil
import subprocess

SKIP = 77


def javac_major(javac: str) -> int | None:
    """The major version of this javac, or None for the macOS stub of a host with no JDK installed.

    Any other javac that cannot say fails the run: only a JDK known to be old, or none at all, skips."""
    try:
        probe = subprocess.run(
            [javac, "-version"],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"{javac} -version could not be run: {error}")
    # JDK 8 prints the version on stderr, later ones on stdout; a JAVA_TOOL_OPTIONS notice may come first.
    text = probe.stdout + probe.stderr
    if probe.returncode == 1 and "Unable to locate a Java Runtime" in text:
        return None
    found = re.search(r"^javac\s+(\d+)(?:\.(\d+))?", text, re.MULTILINE)
    if probe.returncode or not found:
        raise SystemExit(
            f"{javac} -version failed (status {probe.returncode}) or gave no version:\n{text}"
        )
    major, minor = int(found.group(1)), int(found.group(2) or 0)
    # JDK 8 and older number themselves 1.x.
    return minor if major == 1 else major


def find_jdk(
    subject: str, minimum: int, other_tools: tuple[str, ...] = ()
) -> dict[str, str] | None:
    """The paths of javac, java and each of other_tools on PATH, or None after printing why the runner skips.

    The runner returns SKIP when this returns None. minimum is the lowest Java version that the sources it
    compiles need: a javac older than that skips, whatever else is installed."""
    paths = {name: shutil.which(name) for name in ("javac", "java", *other_tools)}
    needs = " and ".join((*other_tools, f"a JDK {minimum} or newer"))
    missing = f"SKIP {subject} checks require {needs}"
    if not all(paths.values()):
        print(missing)
        return None
    major = javac_major(paths["javac"])
    if major is None:
        print(missing)
        return None
    if major < minimum:
        print(f"SKIP {subject} checks require JDK {minimum} or newer")
        return None
    return paths
