#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the 256-bit VAES forms of an AES-128 kernel on the engine under test.

Cross-builds the freestanding vaes_probe.cpp, boots an x86-64 image on an
emulator built with the macos-x86_64 preset, and runs the probe. The probe
encrypts one buffer with the 128-bit AES-NI form of an ECB kernel, with its
VEX-encoded 128-bit form, and with four 256-bit VAES forms (the round key
broadcast per round, held in registers, and as an aligned and an unaligned
memory operand), requires every ciphertext to agree and the first block to be
the FIPS-197 example, and decrypts it with AESDEC and VAESDEC. The instructions run whatever CPUID reports; the probe's dispatcher
takes the VAES form only when CPUID does, and the kernel must list `vaes` in
/proc/cpuinfo exactly when CPUID reports it. `vaes-probe bench` times the
forms; the guest runner does not.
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


PROBE = pathlib.Path(__file__).with_name("vaes_probe.cpp")
PROBES = {"vaes-probe": ("x86-64", X86_64)}
PROBE_TIMEOUT_SECONDS = 120
EXPECTED = (
    "vaes-probe form aesni fips=ok agree=ok",
    "vaes-probe form aesni-vex128 fips=ok agree=ok",
    "vaes-probe form vaes fips=ok agree=ok",
    "vaes-probe form vaes-regkeys fips=ok agree=ok",
    "vaes-probe form vaes-mem fips=ok agree=ok",
    "vaes-probe form vaes-mem-unaligned fips=ok agree=ok",
    "vaes-probe decrypt aesni ok",
    "vaes-probe decrypt vaes ok",
    "vaes-probe ok",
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
        result = guest.run_command(f"{GUEST_DIRECTORY}/vaes-probe check", PROBE_TIMEOUT_SECONDS)
        cpuinfo = guest.run_command("grep -m1 '^flags' /proc/cpuinfo", 30)
    print(result.output.strip())
    print(cpuinfo.output.strip())
    if result.return_code != 0:
        raise RuntimeError(f"the probe reported {result.return_code} failure(s)")
    lines = [line.strip() for line in result.output.splitlines()]
    for line in EXPECTED:
        if not any(found.endswith(line) for found in lines):
            raise RuntimeError(f"the probe did not print {line!r}")
    reported = any(found.endswith(" vaes=1 avx2=1") for found in lines)
    listed = "vaes" in cpuinfo.output.split(":", 1)[-1].split()
    if reported != listed:
        raise RuntimeError(f"CPUID reports vaes={int(reported)}, /proc/cpuinfo lists it: {listed}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
