#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the parts of the i386 Linux ABI that a 32-bit program relies on.

Cross-builds the freestanding i386_abi_probe.cpp, boots an x86-64 image with
two vCPUs on an emulator built with the macos-x86_64 preset, and runs it: the
auxiliary vector and the clocks over int 0x80, both signal frames with the
floating-point state in them, faults, threads with TLS, robust lists and
CLEARTID, the calls with compat argument layouts, seccomp's architecture,
addresses above 2 GiB, the address space of a task and the calls that must
not be ENOSYS.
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
    build_probes,
    parse_arguments,
)


PROBE = pathlib.Path(__file__).with_name("i386_abi_probe.cpp")
PROBES = {"i386-abi-probe": ("i386", I386)}
RESULT = re.compile(r"i386-abi: checks=(\d+) failed=(\d+) verdict=(\S+)")
CPUS = 2
PROBE_TIMEOUT_SECONDS = 240


def main() -> int:
    arguments = parse_arguments(__doc__, timeout_help="boot timeout")

    payloads = build_probes(arguments.compiler, PROBE, PROBES)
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
        result = guest.run_command(f"{GUEST_DIRECTORY}/i386-abi-probe", PROBE_TIMEOUT_SECONDS)
        output = result.output.strip()
        print(output, flush=True)
        match = RESULT.search(output)
        if result.return_code != 0 or match is None or match.group(3) != "ok":
            raise RuntimeError(f"the i386 ABI probe failed, exit status {result.return_code}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
