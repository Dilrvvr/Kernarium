#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the 256-bit VPCLMULQDQ forms of two carry-less multiplication
kernels on the engine under test.

Cross-builds the freestanding vpclmulqdq_probe.cpp, boots an x86-64 image on
an emulator built with the macos-x86_64 preset, and runs the probe. The probe
checks every selector of PCLMULQDQ and VPCLMULQDQ against a bitwise reference,
then runs a CRC folding kernel and a GHASH step in a VEX-encoded 128-bit form
and in four 256-bit forms (the constant in a register with the data loaded
per step or held in registers, and as an aligned and an unaligned memory
operand), and requires each lane of a 256-bit accumulator to equal the 128-bit
form over that lane's blocks. The instructions run
whatever CPUID reports; the probe's dispatcher takes the 256-bit form only
when CPUID does, and the kernel must list `vpclmulqdq` in /proc/cpuinfo
exactly when CPUID reports it. `vpclmulqdq-probe bench` times the forms; the
guest runner does not.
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


PROBE = pathlib.Path(__file__).with_name("vpclmulqdq_probe.cpp")
PROBES = {"vpclmulqdq-probe": ("x86-64", X86_64)}
PROBE_TIMEOUT_SECONDS = 120
EXPECTED = (
    "vpclmulqdq-probe selector 0x0 ok",
    "vpclmulqdq-probe selector 0x1 ok",
    "vpclmulqdq-probe selector 0x10 ok",
    "vpclmulqdq-probe selector 0x11 ok",
    "vpclmulqdq-probe fold-16k form pclmul-vex128 ok",
    "vpclmulqdq-probe fold-16k form vpclmul ok",
    "vpclmulqdq-probe fold-16k form vpclmul-regdata ok",
    "vpclmulqdq-probe fold-16k form vpclmul-mem ok",
    "vpclmulqdq-probe fold-16k form vpclmul-mem-unaligned ok",
    "vpclmulqdq-probe ghash-16k form pclmul-vex128 ok",
    "vpclmulqdq-probe ghash-16k form vpclmul ok",
    "vpclmulqdq-probe ghash-16k form vpclmul-regdata ok",
    "vpclmulqdq-probe ghash-16k form vpclmul-mem ok",
    "vpclmulqdq-probe ghash-16k form vpclmul-mem-unaligned ok",
    "vpclmulqdq-probe ok",
)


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
        result = guest.run_command(
            f"{GUEST_DIRECTORY}/vpclmulqdq-probe check", PROBE_TIMEOUT_SECONDS
        )
        cpuinfo = guest.run_command("grep -m1 '^flags' /proc/cpuinfo", 30)
    print(result.output.strip())
    print(cpuinfo.output.strip())
    if result.return_code != 0:
        raise RuntimeError(f"the probe reported {result.return_code} failure(s)")
    lines = [line.strip() for line in result.output.splitlines()]
    for line in EXPECTED:
        if not any(found.endswith(line) for found in lines):
            raise RuntimeError(f"the probe did not print {line!r}")
    reported = any(found.endswith(" vpclmulqdq=1 avx2=1") for found in lines)
    listed = "vpclmulqdq" in cpuinfo.output.split(":", 1)[-1].split()
    if reported != listed:
        raise RuntimeError(
            f"CPUID reports vpclmulqdq={int(reported)}, /proc/cpuinfo lists it: {listed}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
