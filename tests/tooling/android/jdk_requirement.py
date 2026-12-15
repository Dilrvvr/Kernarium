# SPDX-License-Identifier: GPL-2.0-or-later
"""The JDK the host-side Java tooling tests run on, chosen one way for all of them.

It is the JDK in JAVA_HOME/bin when JAVA_HOME is set and not empty, else that of
the first javac on PATH, and it is MINIMUM or newer. A test that finds no such
JDK fails: a JAVA_HOME that does not hold one is not replaced by the PATH's, and
nothing skips.

All of its tools come from one directory, the one that holds the compiler after
following its links. That directory also goes first on this process's PATH, so
that code under test which runs keytool or jarsigner by name gets the same JDK.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import os  # noqa: E402
import re
import shutil
import subprocess

MINIMUM = 17
TOOLS = ("javac", "java", "keytool", "jarsigner")


class JdkUnavailable(Exception):
    """There is no JDK the Java tooling tests can run on. The message says what was found."""


def version_of(javac: str) -> str:
    """The version this javac states, such as 17.0.2 or 1.8.0_292."""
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
        raise JdkUnavailable(f"{javac} -version could not be run: {error}") from error
    # JDK 8 prints the version on stderr, later ones on stdout; a JAVA_TOOL_OPTIONS notice may come first.
    text = probe.stdout + probe.stderr
    # The stub macOS leaves at /usr/bin/javac on a host with no JDK installed.
    if probe.returncode == 1 and "Unable to locate a Java Runtime" in text:
        raise JdkUnavailable(f"{javac} finds no installed JDK")
    found = re.search(r"^javac\s+(\d+[\w.]*)", text, re.MULTILINE)
    if probe.returncode or not found:
        raise JdkUnavailable(
            f"{javac} -version failed (status {probe.returncode}) or gave no version:\n{text}"
        )
    return found.group(1)


def major_of(version: str) -> int:
    """17 for 17.0.2; JDK 8 and older number themselves 1.x."""
    numbers = [int(number) for number in re.findall(r"\d+", version)]
    return numbers[1] if numbers[0] == 1 and len(numbers) > 1 else numbers[0]


def locate() -> tuple[dict[str, str], str]:
    """The tools of the chosen JDK and its version, or JdkUnavailable."""
    home = os.environ.get("JAVA_HOME")
    if home:
        directory = os.path.join(os.path.abspath(home), "bin")
        source = f"JAVA_HOME={home}"
        javac = shutil.which("javac", path=directory)
        if javac is None:
            raise JdkUnavailable(f"{source} has no bin/javac")
    else:
        javac = shutil.which("javac")
        if javac is None:
            raise JdkUnavailable("JAVA_HOME is not set and there is no javac on PATH")
        source = "the first javac on PATH"
    version = version_of(javac)
    if major_of(version) < MINIMUM:
        raise JdkUnavailable(f"found JDK {version} at {javac} ({source})")
    # A directory of links may gather tools of several JDKs: the compiler's own siblings are one JDK's.
    directory = os.path.dirname(os.path.realpath(javac))
    tools = {name: shutil.which(name, path=directory) for name in TOOLS}
    missing = [name for name, path in tools.items() if path is None]
    if missing:
        raise JdkUnavailable(f"the JDK at {directory} ({source}) has no {' or '.join(missing)}")
    path = os.environ.get("PATH", os.defpath)
    if path.split(os.pathsep)[0] != directory:
        os.environ["PATH"] = directory + os.pathsep + path
    return tools, version


def find_jdk() -> dict[str, str]:
    """The paths of javac, java, keytool and jarsigner of the chosen JDK.

    Raises JdkUnavailable, which fails a unittest row that calls this."""
    try:
        return locate()[0]
    except JdkUnavailable as error:
        raise JdkUnavailable(
            f"the Java tooling tests need a JDK {MINIMUM} or newer, from JAVA_HOME/bin when "
            f"JAVA_HOME is set and else the first javac on PATH: {error}"
        ) from error


def require_jdk(subject: str) -> dict[str, str]:
    """find_jdk for a script: without a JDK it ends the run with status 1 and one line."""
    try:
        return find_jdk()
    except JdkUnavailable as error:
        raise SystemExit(f"FAIL {subject}: {error}") from None
