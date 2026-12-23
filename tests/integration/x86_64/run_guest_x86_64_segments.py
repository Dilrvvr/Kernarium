#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the FS and GS selectors and bases of the x86_64-userspace slice.

Cross-builds the freestanding segment_base_probe.cpp and
segment_thread_probe.cpp for x86-64 and i386_selector_probe.cpp for i386,
boots an x86-64 image on an emulator built with the macos-x86_64 preset, and
runs all three, so that one failure does not hide the next. As on Linux x86,
arch_prctl() and a thread's CLONE_SETTLS set an FS or GS base with a null
selector, which keeps the base when the program later changes a TLS entry, a
base above the user range is refused, and sigreturn, ptrace and
set_thread_area() keep a selector with its base. A tracer may not write a
selector without RPL 3, and reads and writes the TLS entries through
NT_386_TLS. The thread probe switches two threads between 64-bit and 32-bit
code with FS holding the selector of their 32-bit block, on a guest of ten
vCPUs.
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

# Each probe's source, then its name and ABI.
PROBES = (
    ("segment_base_probe.cpp", "segment-base-probe", ("x86-64", X86_64)),
    ("segment_thread_probe.cpp", "segment-thread-probe", ("x86-64", X86_64)),
    ("i386_selector_probe.cpp", "i386-selector-probe", ("i386", I386)),
)
PROBE_TIMEOUT_SECONDS = 60


def main() -> int:
    arguments = parse_arguments(__doc__)

    payloads = {}
    for source, name, build in PROBES:
        payloads.update(
            build_probes(
                arguments.compiler, pathlib.Path(__file__).with_name(source), {name: build}
            )
        )
    failed = []
    with Guest(
        arguments.emulator,
        arguments.rootfs,
        "512M",
        "tmpfs",
        # The core file is then core.PID, as on a system with systemd.
        kernel_arguments=("ncpus=10", "sysctl.kernel.core_uses_pid=1"),
        init_shell=True,
        engine=arguments.engine,
        payloads=payloads,
    ) as guest:
        guest.boot_to_shell(arguments.timeout)
        for _, name, _ in PROBES:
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
