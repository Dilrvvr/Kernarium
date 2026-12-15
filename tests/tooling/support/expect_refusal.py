#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run a command that has to refuse its input: it exits with the given status
and says what it refused.

A CTest row that states only PASS_REGULAR_EXPRESSION judges the output and
ignores the exit status, so a checker that prints its diagnostic and then
succeeds would pass it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import subprocess
import sys


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--status", type=int, required=True)
    parser.add_argument("--diagnostic", required=True)
    parser.add_argument("command", nargs="+", help="after --")
    options = parser.parse_args()

    refused = subprocess.run(
        options.command,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
    )
    sys.stdout.write(refused.stdout)
    problems = []
    if refused.returncode != options.status:
        problems.append(f"exit status {refused.returncode}, expected {options.status}")
    if options.diagnostic not in refused.stdout:
        problems.append(f"no diagnostic {options.diagnostic!r}")
    if problems:
        print("expect_refusal.py: " + "; ".join(problems))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
