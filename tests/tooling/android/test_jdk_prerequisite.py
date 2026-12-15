#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The prerequisite of the Java tooling tests: the host has a JDK they can run on.

jdk_requirement says which JDK that is. This fails, in every workflow that runs
the tooling tests, where there is none, and states the one that was chosen.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import jdk_requirement  # noqa: E402


def main() -> int:
    tools = jdk_requirement.require_jdk("JDK prerequisite")
    print(f"JDK {jdk_requirement.version_of(tools['javac'])}: {tools['javac']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
