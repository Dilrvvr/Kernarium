#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that each runtime framework was compiled for the header's API version.

The application's loader refuses a runtime whose API version is not the one it
was built with (KERNARIUM_RUNTIME_API_VERSION in KernariumRuntime.h), so a set
of runtimes with one of another version fails at launch, for the flavour that
is selected, not at packaging. Each runtime compiles that number into its
binary as the text kernarium-runtime-api-version=N, and its Info.plist carries
it as the bundle version. This check reads both, without loading the runtime,
and names the framework that is stale.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import plistlib
import re
import sys
from pathlib import Path


HEADER = Path(__file__).resolve().parent.parent / "Kernarium" / "Runtime" / ("KernariumRuntime.h")
DEFINE = re.compile(rb"^#define KERNARIUM_RUNTIME_API_VERSION ([0-9]+)U$", re.MULTILINE)
STAMP = re.compile(rb"kernarium-runtime-api-version=([0-9]+)U\x00")


def header_version(header: Path) -> int:
    found = DEFINE.findall(header.read_bytes())
    if len(found) != 1:
        raise SystemExit(f"{header}: no single KERNARIUM_RUNTIME_API_VERSION definition")
    return int(found[0])


def problems(framework: Path, expected: int) -> list[str]:
    name = framework.name.removesuffix(".framework")
    # A flat iOS framework, or a versioned one.
    binary = next(
        (
            candidate
            for candidate in (
                framework / name,
                framework / "Versions" / "A" / name,
            )
            if candidate.is_file()
        ),
        None,
    )
    if binary is None:
        return [f"{framework}: has no binary named {name}"]
    stamps = {int(value) for value in STAMP.findall(binary.read_bytes())}
    found = []
    if not stamps:
        found.append(
            f"{framework}: carries no runtime API stamp, so it was built "
            f"before the stamp or is not a runtime; rebuild its tree "
            f"(the header says {expected})"
        )
    elif stamps != {expected}:
        found.append(
            f"{framework}: compiled for runtime API "
            f"{', '.join(str(value) for value in sorted(stamps))}, the "
            f"header says {expected}; rebuild its tree"
        )
    plist = next(
        (
            candidate
            for candidate in (
                framework / "Info.plist",
                framework / "Versions" / "A" / "Resources" / "Info.plist",
            )
            if candidate.is_file()
        ),
        None,
    )
    if plist is None:
        found.append(f"{framework}: has no Info.plist")
    else:
        with plist.open("rb") as handle:
            version = plistlib.load(handle).get("CFBundleVersion")
        if version != str(expected):
            found.append(
                f"{framework}: its bundle version is {version}, the "
                f"header says {expected}; rebuild its tree"
            )
    return found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--header", type=Path, default=HEADER, help="KernariumRuntime.h")
    parser.add_argument("frameworks", nargs="+", type=Path)
    arguments = parser.parse_args()
    expected = header_version(arguments.header)
    failures = []
    for framework in arguments.frameworks:
        if not framework.is_dir():
            failures.append(f"{framework}: does not exist")
        else:
            failures.extend(problems(framework, expected))
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print(f"{len(arguments.frameworks)} runtime frameworks compiled for runtime API {expected}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
