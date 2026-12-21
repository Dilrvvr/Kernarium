#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Fail if a packaged product carries a diagnostics build.

UML_AOT_DIAGNOSTICS composes a second compilation of the AOT runtime with
counters, a report writer and the test switches, and a second compilation of
the memory layer with the executable-mapping count audit the runtime reports.
The unit rows `arm64-aot-runtime-product` and `memory-product-carries-no-
count-audit` check the products' own objects; this check reads what a package
or a built product linked. Every Mach-O binary and static archive below each
path must hold neither the diagnostics namespace, nor the audit's entry
points, nor the report environment name and the audit's own string, which
outlive a stripped symbol table.

UML_JIT_MEASUREMENT compiles the JIT executor's measurement counters and the
reporter that writes them (a phone measurement build). A path that holds the
reporter fails the same way, unless the packaging names a measurement build
with --allow-jit-measurement; the reporter's line tag and entry points are the
markers.

Deckarium's session capture (`DECKARIUM_CAPTURE`) is a build for a hands-on
device test that records one session's diagnostics. It is installed from a
development build and never archived, so a path that holds its build marker,
its switch keys, its guest route or its types fails always: no option allows
it.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import sys
from pathlib import Path


# Mach-O magics of both byte orders, thin and universal, and the ar magic.
MAGICS = (
    bytes.fromhex("feedfacf"),
    bytes.fromhex("cffaedfe"),
    bytes.fromhex("feedface"),
    bytes.fromhex("cefaedfe"),
    bytes.fromhex("cafebabe"),
    bytes.fromhex("bebafeca"),
    b"!<arch>\n",
)
# The AOT diagnostics namespace in a mangled name (the gadget engine has a
# namespace of the same last name, so the match includes `aot`), and the
# variable only the diagnostics compilation reads. The memory layer's count
# audit (darwin/memory/count_audit.hpp) is named by its three entry points and
# the record reader the recount uses, all in namespace uml::memory, and by the
# string the audited compilation keeps. The lengths are the Itanium name
# lengths, so tests/tooling/cmake/test_audit_symbols_refused.py checks them
# against the names `nm` reports for the audited objects.
AUDIT_MARKERS = (
    b"6memory23audit_executable_counts",
    b"6memory15count_anomalies",
    b"6memory18note_count_anomaly",
    b"13MappedBacking19executable_mappings",
    b"UML_MEMORY_COUNT_AUDIT_BUILD",
)
X86_REFERENCE_MARKERS = (
    b"FEXTranslatedCodeReferenceResult",
    b"JITMEAS X86_STORE REFERENCE",
)
X86_MEASUREMENT_MARKERS = (
    b"JITMEAS X86_STORE OBSERVER",
    b"JITMEAS X86_STORE ARM mode=",
)
MARKERS = (b"3aot11diagnostics", b"DARWIN_UML_AOT_REPORT") + AUDIT_MARKERS
# The measurement reporter (cpu/arm64/jit/jit_measurement.cpp): the tag of the
# line it writes, which outlives a stripped symbol table, and its entry points.
MEASUREMENT_MARKERS = (
    b"JITMEAS ",
    b"register_jit_measurement",
    b"format_jit_measurement",
)
# Deckarium's session capture (Deckarium/Deckarium/Shared/Capture and
# Live/Capture): the build's marker string, the switch's two keys, the opening
# of the one command the capture types into the guest and the capture's own type
# names. Each outlives a stripped symbol table and an optimized build (a literal
# of 15 bytes or fewer would not: the compiler folds it into code), and no stock
# binary holds any of them.
CAPTURE_MARKERS = (
    b"DECKARIUM_SESSION_CAPTURE_BUILD",
    b"DECKARIUM_CAPTURE",
    b"deckarium.capture",
    b": deckarium capture reader; bash -c '",
    b"CaptureGuestRoute",
    b"CaptureRecorder",
    b"CaptureConsoleTap",
    b"DeckariumCapture",
)


def binaries(root: Path) -> list[Path]:
    candidates = [root] if root.is_file() else sorted(root.rglob("*"))
    found = []
    for path in candidates:
        if path.is_symlink() or not path.is_file():
            continue
        with path.open("rb") as handle:
            head = handle.read(8)
        if any(head.startswith(magic) for magic in MAGICS):
            found.append(path)
    return found


def problems(path: Path, allow_measurement: bool = False) -> list[str]:
    data = path.read_bytes()
    found = [
        f"{path}: holds the AOT diagnostics build's {marker.decode()}"
        + (" (the memory layer's count audit)" if marker in AUDIT_MARKERS else "")
        for marker in MARKERS
        if marker in data
    ]
    found.extend(
        f"{path}: holds the x86 translated-code reference compiler"
        for marker in X86_REFERENCE_MARKERS
        if marker in data
    )
    if not allow_measurement:
        found.extend(
            f"{path}: holds the JIT measurement build's {marker.decode().strip()}"
            for marker in MEASUREMENT_MARKERS + X86_MEASUREMENT_MARKERS
            if marker in data
        )
    found.extend(
        f"{path}: holds Deckarium's session capture build ({marker.decode()})"
        for marker in CAPTURE_MARKERS
        if marker in data
    )
    return found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="+", type=Path)
    parser.add_argument(
        "--allow-jit-measurement",
        action="store_true",
        help="the paths are a phone measurement build: its reporter is not a failure",
    )
    parser.add_argument(
        "--require-x86-store-measurement",
        action="store_true",
        help="require the observer and arm proof in the selected measurement runtime",
    )
    arguments = parser.parse_args()
    allow_measurement = arguments.allow_jit_measurement or arguments.require_x86_store_measurement

    checked = 0
    failures = []
    for root in arguments.paths:
        if not root.exists():
            failures.append(f"{root}: does not exist")
            continue
        found = binaries(root)
        if not found:
            failures.append(f"{root}: holds no Mach-O binary or archive")
        saw_observer = False
        for path in found:
            checked += 1
            failures.extend(problems(path, allow_measurement))
            if arguments.require_x86_store_measurement:
                data = path.read_bytes()
                saw_observer |= all(marker in data for marker in X86_MEASUREMENT_MARKERS)
        if arguments.require_x86_store_measurement and not saw_observer:
            failures.append(f"{root}: missing the x86 store observer and arm proof")
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print(
        f"no AOT diagnostics build in {checked} binaries"
        if allow_measurement
        else f"no AOT diagnostics or JIT measurement build in {checked} binaries"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
