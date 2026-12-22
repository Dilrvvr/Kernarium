#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that x86-64 and i386 programs that write code while they run it get
the code they wrote, under load.

Cross-builds the freestanding smc_probe.cpp for x86-64 and i386, boots an
x86-64 image with two vCPUs on an emulator built with the macos-x86_64
preset, and runs both probes: data stores beside and on executable pages,
patched constants, new functions on the same page and another, and mprotect
round trips, thousands of times each. Every call must run the bytes that are
there; the times it prints are not checked.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import pathlib
import re
import sys


REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
# python3 -I leaves the script's own directory off sys.path.
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

from guest import Guest  # noqa: E402
from probe_runner import (  # noqa: E402
    GUEST_DIRECTORY,
    I386,
    X86_64,
    build_probes,
    parse_arguments,
)


PROBE = pathlib.Path(__file__).with_name("smc_probe.cpp")
PROBES = {
    "smc-probe": ("x86-64", X86_64),
    "smc-probe32": ("i386", I386),
}
RESULT = re.compile(r"smc: abi=(\S+) checks=(\d+) failed=(\d+) verdict=(\S+)")
CPUS = 2
PROBE_TIMEOUT_SECONDS = 300


def main() -> int:
    arguments = parse_arguments(__doc__, timeout_help="boot timeout")

    payloads = build_probes(arguments.compiler, PROBE, PROBES)
    failures = []
    with Guest(
        arguments.emulator,
        arguments.rootfs,
        "512M",
        "tmpfs",
        (f"ncpus={CPUS}",),
        init_shell=True,
        engine=arguments.engine,
        payloads=payloads,
    ) as guest:
        guest.boot_to_shell(arguments.timeout)
        for name, (abi, _) in PROBES.items():
            result = guest.run_command(f"{GUEST_DIRECTORY}/{name}", PROBE_TIMEOUT_SECONDS)
            output = result.output.strip()
            print(output, flush=True)
            match = RESULT.search(output)
            if (
                result.return_code != 0
                or match is None
                or match.group(1) != abi
                or match.group(4) != "ok"
            ):
                failures.append(f"{abi}: exit status {result.return_code}")
    for failure in failures:
        print(f"FAIL {failure}")
    if failures:
        raise RuntimeError(f"{len(failures)} probe(s) failed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
