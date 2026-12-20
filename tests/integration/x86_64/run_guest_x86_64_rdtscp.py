#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the serialising time-stamp reads of the engine under test.

Cross-builds the freestanding rdtscp_probe.cpp, boots an x86-64 image on an
emulator built with the macos-x86_64 preset, and runs the probe. The probe
reads the time-stamp counter with RDTSCP, with LFENCE then RDTSC, with CPUID
then RDTSC and with RDTSC alone, and requires the counter to advance and never
to go back, a read's value to lie between a plain read before and after it,
RDTSCP's auxiliary value to be the same on every read and equal to RDPID's, and
the four reads to come in order. The instructions run whatever CPUID reports;
the probe's dispatcher takes RDTSCP only when CPUID does, and the kernel must
list `rdtscp` in /proc/cpuinfo exactly when CPUID reports it. `rdtscp-probe
bench` times the reads; the guest runner does not.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import pathlib
import sys


REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
# python3 -I leaves the script's own directory off sys.path.
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

from guest import Guest  # noqa: E402
from probe_runner import (  # noqa: E402
    GUEST_DIRECTORY,
    X86_64,
    build_probes,
    parse_arguments,
)


PROBE = pathlib.Path(__file__).with_name("rdtscp_probe.cpp")
PROBES = {"rdtscp-probe": ("x86-64", X86_64)}
PROBE_TIMEOUT_SECONDS = 120
EXPECTED = ("rdtscp-probe ok",)


def main() -> int:
    arguments = parse_arguments(
        __doc__, compiler_help="clang driver with an x86-64 Linux target and ld.lld"
    )

    payloads = build_probes(arguments.compiler, PROBE, PROBES)
    with Guest(
        arguments.emulator,
        arguments.rootfs,
        "512M",
        "tmpfs",
        kernel_arguments=("ncpus=2",),
        init_shell=True,
        engine=arguments.engine,
        payloads=payloads,
    ) as guest:
        guest.boot_to_shell(arguments.timeout)
        result = guest.run_command(f"{GUEST_DIRECTORY}/rdtscp-probe check", PROBE_TIMEOUT_SECONDS)
        cpuinfo = guest.run_command("grep -m1 '^flags' /proc/cpuinfo", 30)
    print(result.output.strip())
    print(cpuinfo.output.strip())
    if result.return_code != 0:
        raise RuntimeError(f"the probe reported {result.return_code} failure(s)")
    lines = [line.strip() for line in result.output.splitlines()]
    for line in EXPECTED:
        if not any(found.endswith(line) for found in lines):
            raise RuntimeError(f"the probe did not print {line!r}")
    reported = any(" rdtscp=1 " in found for found in lines)
    listed = "rdtscp" in cpuinfo.output.split(":", 1)[-1].split()
    if reported != listed:
        raise RuntimeError(
            f"CPUID reports rdtscp={int(reported)}, /proc/cpuinfo lists it: {listed}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
