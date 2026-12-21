#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Darwin port's dispatch, idle wait and IPI code each kernel ships.

The descriptor dispatch (arch/um/os-Darwin/irq.c), the idle wait (time.c) and
the IPI code (smp.c) are built from the series' own patches, in order, so a
later topic that changes them is tested too. The driver runs them together on
one thread as CPU0. CPU0 asks the dispatch queue what is pending on both sides
of an idle wait, and the question returns at once; the test checks that an
event which was pending, or which arrives between the question and the wait,
or during it, ends the wait and is handled, that a timer which falls due in
between is not slept on, and that console, network and device events of a busy
guest are all handled soon.
"""

import importlib.util
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[3]
_SERIES_SPEC = importlib.util.spec_from_file_location(
    "kernel_series", ROOT / "kernel/common/tooling/kernel_series.py"
)
assert _SERIES_SPEC is not None and _SERIES_SPEC.loader is not None
kernel_series = importlib.util.module_from_spec(_SERIES_SPEC)
sys.modules[_SERIES_SPEC.name] = kernel_series
_SERIES_SPEC.loader.exec_module(kernel_series)

# The sources, and the private headers they include. Several topics change them.
SOURCES = ("irq", "time", "smp")
FILES = tuple(
    f"arch/um/os-Darwin/{name}" for name in ("irq.c", "irq.h", "internal.h", "time.c", "smp.c")
)
# Kernel headers the sources include and the fixture's os.h stands in for.
KERNEL_HEADERS = (
    "as-layout.h",
    "irq_user.h",
    "kern_util.h",
    "longjmp.h",
    "skas.h",
    "smp.h",
    "bridge.h",
    "sysdep/archsetjmp.h",
)
LINES = (
    ROOT / "kernel/mainline-6.18/patches/metadata.env",
    ROOT / "kernel/mainline-6.18/slices/x86_64/patches/metadata.env",
)


def run(*args, cwd=None, timeout=60):
    subprocess.run(args, cwd=cwd, check=True, timeout=timeout)


def materialize(work, line):
    """Write the files as the line's series leave them, as the IRQ test does."""
    include = [f"--include={name}" for name in FILES]
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            if any(name.encode() in patch.read_bytes() for name in FILES):
                run("git", "apply", *include, str(patch), cwd=work)


def build(work, fixtures):
    """Compile the three sources with the fixture's os.h and link the driver."""
    include = work / "include"
    for name in KERNEL_HEADERS:
        (include / name).parent.mkdir(parents=True, exist_ok=True)
        (include / name).write_text("#include <os.h>\n")
    sources = work / "arch/um/os-Darwin"
    objects = []
    for name in SOURCES:
        objects.append(str(work / f"{name}.o"))
        run(
            "cc",
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{fixtures}",
            f"-I{include}",
            f"-I{sources}",
            "-c",
            str(sources / f"{name}.c"),
            "-o",
            objects[-1],
        )
    run(
        "c++",
        "-std=c++20",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{fixtures}",
        f"-I{sources}",
        str(fixtures / "driver.cpp"),
        *objects,
        "-o",
        str(work / "check"),
    )
    return work / "check"


def main():
    if platform.system() != "Darwin":
        print("Darwin idle dispatch regression is only applicable on macOS")
        return
    fixtures = Path(__file__).with_name("idle-dispatch")
    for line in LINES:
        with tempfile.TemporaryDirectory(prefix="uml-idle-dispatch-") as temporary:
            work = Path(temporary)
            materialize(work, line)
            run(str(build(work, fixtures)), timeout=100)


if __name__ == "__main__":
    main()
