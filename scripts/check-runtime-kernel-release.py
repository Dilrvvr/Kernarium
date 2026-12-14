#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that each runtime framework records the release of the kernel it embeds.

The applications name the kernel from the KernariumKernelRelease key of a
runtime's Info.plist. CMake writes that file when it configures and puts the
kernel into the binary when it links, so a tree that was configured for another
kernel bundle and not built again holds the new record beside the old kernel.
This check reads the record and the Linux banner of the embedded image, without
loading the runtime, and names the framework that is stale.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import sys  # noqa: E402
from pathlib import Path  # noqa: E402

import ios_runtime_framework as runtime  # noqa: E402

REBUILD = "build the KernariumRuntime target of its tree"


def problem(framework: Path) -> str | None:
    recorded = runtime.recorded_kernel_release(framework)
    if recorded is None:
        return f"{framework}: records no kernel release; {REBUILD}"
    binary, why = runtime.declared_executable(framework)
    if binary is None:
        return why
    if not binary.is_file():
        return f"{framework}: has no binary named {binary.name}; {REBUILD}"
    image = runtime.macho_section(binary, runtime.ELF_SECTION)
    embedded = [] if image is None else runtime.kernel_banner_releases(image)
    if embedded != [recorded]:
        return (
            f"{framework}: records the kernel release {recorded} but embeds "
            f"{', '.join(embedded) or 'no kernel'}; {REBUILD}"
        )
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frameworks", nargs="+", type=Path)
    arguments = parser.parse_args()
    failures = [found for found in map(problem, arguments.frameworks) if found]
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print(f"{len(arguments.frameworks)} runtime frameworks record the kernel they embed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
