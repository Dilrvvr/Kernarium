#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the dependency verifiers and the File API audit run as cmake -P.

A script run with cmake -P sets no policy version, so CMP0057 is unset: IN_LIST
is not an operator of if(), and an "Unknown arguments" error stops the script
at the first use, on every CMake before the one whose own default hides it.
The verifiers of dependencies/cmake and the architecture audit are such
scripts, and none of them may use the operator: list(FIND) does the same.
Naming a policy elsewhere in the script proves nothing, since cmake_policy(GET)
only reads it and a later cmake_policy(SET) does not reach an earlier use, so
the operator is refused outright. This is a source contract; a run under a
CMake older than 3.27 proves the same, where a host has one.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import re
import sys
from pathlib import Path


OPERATOR = re.compile(r"\bIN_LIST\b")

# Standalone scripts as the check reads them: what it must refuse and accept.
FIXTURES = (
    ("the operator", "if(a IN_LIST b)\nendif()\n", True),
    (
        "the operator after a policy query",
        "if(a IN_LIST b)\nendif()\ncmake_policy(GET CMP0057 _state)\n",
        True,
    ),
    (
        "the operator after cmake_minimum_required",
        "cmake_minimum_required(VERSION 3.27)\nif(a IN_LIST b)\nendif()\n",
        True,
    ),
    (
        "the operator after a policy set",
        "cmake_policy(SET CMP0057 NEW)\nif(NOT a IN_LIST b)\nendif()\n",
        True,
    ),
    ("a comment naming it", "# not if(a IN_LIST b)\nlist(FIND b a at)\n", False),
    ("list(FIND)", "list(FIND b a at)\nif(at EQUAL -1)\nendif()\n", False),
)


def uses_operator(text: str) -> list[tuple[int, str]]:
    """The lines of TEXT that use IN_LIST outside a comment."""
    return [
        (number, line)
        for number, line in enumerate(text.splitlines(), start=1)
        if not line.lstrip().startswith("#") and OPERATOR.search(line)
    ]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, required=True)
    options = parser.parse_args()
    root = options.source_root

    failures = []
    for label, text, refused in FIXTURES:
        if bool(uses_operator(text)) != refused:
            failures.append(f"the check {'accepted' if refused else 'refused'} {label}")

    scripts = sorted((root / "dependencies" / "cmake").glob("*.cmake"))
    scripts.append(root / "scripts" / "audit-cmake-file-api.cmake")
    for script in scripts:
        if not script.is_file():
            failures.append(f"{script}: does not exist")
            continue
        for number, line in uses_operator(script.read_text(encoding="utf-8")):
            failures.append(
                f"{script.relative_to(root)}:{number}: IN_LIST in a script "
                f"run with cmake -P: {line.strip()}"
            )
    # The contract finds what it is about.
    probe = root / "dependencies" / "cmake" / "VerifyIosX86Prefix.cmake"
    if not probe.is_file():
        failures.append(f"{probe}: does not exist")

    if failures:
        raise SystemExit("\n".join(failures))
    print(f"{len(scripts)} cmake -P scripts use no IN_LIST ({len(FIXTURES)} fixtures)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
