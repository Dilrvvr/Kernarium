#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The interruption runner's reading of a simulator device's processes, and its
dealing of the interruption test's cases over its shards.

A freshly booted device runs processes whose arguments span several lines, and
`ps` prints the later lines as rows of their own text. The runner sums the
device's CPU use over the rows that are processes and ignores the rest.

Each case of ios_interruption_tests.mm, which stands beside the runner, is in
one shard of any count, and in no other.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import subprocess
import sys
from pathlib import Path

UDID = "0F4C0A5B-1111-2222-3333-444455556666"
LISTING = f"""\
  100     1   0.0 /usr/libexec/launchd_sim /sim/{UDID}/data/var/run/launchd_sim_server
  200   100  12.5 /usr/bin/app --flag
  300   100   7.5 /usr/bin/helper first line
of its multi-line argument
  and a second continuation line
  400   300   5.0 /usr/bin/leaf
  900     1  50.0 /usr/bin/unrelated
"""


def fail(message: str) -> None:
    sys.exit(f"test_run_ios_interruption.py: {message}")


def shards(module, source: str) -> None:
    import re

    try:
        names = module.case_names(source)
    except ValueError as error:
        fail(str(error))
    if len(names) < 2:
        fail(f"the table of cases gave {names}")
    for count in range(1, 9):
        dealt = [name for index in range(count) for name in module.shard_names(names, index, count)]
        if sorted(dealt) != sorted(names):
            fail(f"{count} shards do not hold every case once")

    # A case the table does not name is in no shard, and the compiler reports
    # only those of the unnamed namespace. So every void function without
    # parameters is used somewhere besides its definition.
    code = re.sub(r"//[^\n]*", "", source)
    defined = re.findall(r"^(?:static )?void (\w+)\(\)", code, re.MULTILINE)
    for function in defined:
        if len(re.findall(rf"\b{function}\b", code)) < 2:
            fail(f"{function} is never run: a case is an entry of the table of cases")
    unread = sorted(set(names) - set(defined))
    if unread:
        fail(f"the definitions of these cases were not read: {', '.join(unread)}")

    # What the parser cannot read, or reads twice, it refuses.
    table = "    static const Test tests[] = {{\n{}\n    }};\n"
    for entries in (
        '        {"a", a},\n        {"a", a},',
        '        {"a", a},\n        Test {"b", b},',
    ):
        try:
            module.case_names(table.format(entries))
        except ValueError:
            continue
        fail(f"the table of cases was accepted: {entries!r}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, required=True)
    runner = parser.parse_args().runner
    spec = importlib.util.spec_from_file_location("run_ios_interruption_under_test", runner)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    shards(module, (runner.parent / "ios_interruption_tests.mm").read_text(encoding="utf-8"))

    def listing(stdout: str):
        return lambda *args, **kwargs: subprocess.CompletedProcess(args, 0, stdout, "")

    module.subprocess.run = listing(LISTING)
    try:
        total = module.device_cpu(UDID)
    except ValueError as error:
        fail(f"a continuation line of a process's arguments was read as a process: {error}")
    if total != 25.0:
        fail(f"the device's processes use 25.0 percent, not {total!r}")

    module.subprocess.run = listing(LISTING.replace("launchd_sim", "launchd"))
    if module.device_cpu(UDID) is not None:
        fail("a listing without the device's launchd_sim has a device")
    return 0


if __name__ == "__main__":
    sys.exit(main())
