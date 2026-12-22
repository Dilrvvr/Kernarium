#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check INT 0x80 from 64-bit code on the x86_64-userspace slice.

Cross-builds the freestanding int80_probe.cpp for x86-64 and i386, boots an
x86-64 image on an emulator built with the macos-x86_64 preset, and runs both,
so that one failure does not hide the next. As on Linux x86, the call gets the
low halves of the registers, which keep their whole values for the program, its
signal handlers, its tracer, /proc/<pid>/syscall and seccomp, and SYSCALL in
32-bit code raises SIGILL, as on the Intel CPU the guest reports.
"""

from __future__ import annotations

import pathlib
import sys

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True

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

PROBES = {"int80-probe": ("x86-64", X86_64), "int80-probe32": ("i386", I386)}
PROBE_TIMEOUT_SECONDS = 60


def main() -> int:
    arguments = parse_arguments(__doc__)

    payloads = build_probes(
        arguments.compiler, pathlib.Path(__file__).with_name("int80_probe.cpp"), PROBES
    )
    failed = []
    with Guest(
        arguments.emulator,
        arguments.rootfs,
        "512M",
        "tmpfs",
        init_shell=True,
        engine=arguments.engine,
        payloads=payloads,
    ) as guest:
        guest.boot_to_shell(arguments.timeout)
        for name in PROBES:
            result = guest.run_command(f"{GUEST_DIRECTORY}/{name}", PROBE_TIMEOUT_SECONDS)
            print(f"{name}: status {result.return_code}")
            print(result.output.strip())
            if result.return_code != 0:
                failed.append(f"{name} ({result.return_code})")
    if failed:
        raise RuntimeError(f"failed: {', '.join(failed)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
