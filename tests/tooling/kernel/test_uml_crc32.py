#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the UML CRC32 routines each kernel ships, without booting a guest.

um/crc32.h is built from the series' own patches, in order, so a later topic
that changes it is tested too, and compiled for a CPU without the extension,
which its inline assembly names itself.
"""

import importlib
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "kernel/common/tooling"))
kernel_series = importlib.import_module("kernel_series")

HEADER = "lib/crc/um/crc32.h"
LINES = (
    ROOT / "kernel/mainline-6.18/patches/metadata.env",
    ROOT / "kernel/mainline-6.18/slices/x86_64/patches/metadata.env",
)


def run(*args, cwd=None):
    subprocess.run(args, cwd=cwd, check=True, timeout=60)


def materialize(work, line):
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            if HEADER.encode() in patch.read_bytes():
                run("git", "apply", f"--include={HEADER}", str(patch), cwd=work)


def main():
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        print("The UML CRC32 routines are for an arm64 macOS host")
        return
    fixtures = Path(__file__).with_name("uml-crc32")
    for line in LINES:
        with tempfile.TemporaryDirectory(prefix="uml-crc32-") as temporary:
            work = Path(temporary)
            materialize(work, line)
            run(
                "c++",
                "-std=c++20",
                "-O2",
                "-march=armv8-a+nocrc",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{fixtures}",
                f"-I{(work / HEADER).parent}",
                str(fixtures / "driver.cpp"),
                "-o",
                str(work / "check"),
            )
            run(str(work / "check"), cwd=work)


if __name__ == "__main__":
    main()
