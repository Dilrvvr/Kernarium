#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the packaging check finds the AOT diagnostics build and the JIT
measurement build."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path


TIMEOUT_SECONDS = 60
MACHO = bytes.fromhex("cffaedfe") + bytes(60)
AR = b"!<arch>\n" + bytes(60)
CLEAN = b"_uml_aot_enter _ZN3uml3cpu5arm643aot5enterE" + bytes(16)
SYMBOL = b"__ZN3uml3cpu5arm643aot11diagnostics5resetEv" + bytes(16)
STRING = b"DARWIN_UML_AOT_REPORT\0" + bytes(16)
# The memory layer's compilation with the executable-mapping count audit
# (darwin/memory/count_audit.hpp): its three entry points, the record reader
# its recount uses, and the string it keeps once the symbols are stripped. The
# production memory layer holds none of them, and the checker reads the audit
# as a diagnostics build whatever else the product linked. The names are what
# `nm` reports for the audited objects, which test_audit_symbols_refused.py
# reads from the build itself.
AUDIT_SYMBOLS = (
    b"__ZN3uml6memory23audit_executable_countsEv",
    b"__ZN3uml6memory15count_anomaliesEv",
    b"__ZN3uml6memory18note_count_anomalyEv",
    b"__ZN3uml6memory13MappedBacking19executable_mappingsEPKv",
)
AUDIT_STRING = b"UML_MEMORY_COUNT_AUDIT_BUILD\0" + bytes(16)
# The memory layer's own names the audit does not own.
MEMORY = b"__ZN3uml6memory18latch_sharing_offEv" + bytes(16)
# The gadget engine's own diagnostics namespace is not the AOT's.
GADGETS = b"__ZN3uml3cpu5arm647gadgets11diagnostics5resetEv" + bytes(16)
# The JIT executor's measurement build (cpu/arm64/jit/jit_measurement.cpp):
# the reporter's entry points, and the tag of its line once they are stripped.
# The product executor holds neither; test_aot_runtime_product.py's sibling
# rows read the names from the build itself.
MEASURE_SYMBOL = b"__ZN3uml3cpu5arm6422register_jit_measurementEPKNS1_14JitMeasurementEb" + bytes(
    16
)
MEASURE_STRING = b"JITMEAS %s wall=%llu\0" + bytes(16)
# Deckarium's session capture build (Deckarium/Deckarium/Shared/Capture and
# Live/Capture): the marker string its session start line writes, the switch's
# keys, the opening of the command it types into the guest and its type names. The stock app
# holds none, and the check refuses each of them alone, with no option.
CAPTURE_STRING = b"DECKARIUM_SESSION_CAPTURE_BUILD\0" + bytes(16)
CAPTURE_PIECES = (
    b"DECKARIUM_CAPTURE_SCREEN",
    b"deckarium.capture.screen",
    b": deckarium capture reader; bash -c 'x'",
    b"$s16DeckariumCore17CaptureGuestRouteO",
    b"$s16DeckariumCapture0A8RecorderC",
    b"CaptureRecorder",
    b"13CaptureConsoleTap",
    b"15DeckariumCapture",
)
# The executor's own names, which the measurement build adds to and the
# product holds as they are.
EXECUTOR = b"__ZN3uml3cpu5arm6410JitExecutor9run_blockEv" + bytes(16)


def run(
    checker: Path, paths: list[Path], flags: tuple[str, ...] = ()
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(checker), *flags, *map(str, paths)],
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=TIMEOUT_SECONDS,
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--checker", type=Path, required=True)
    options = parser.parse_args()

    failures = []
    with tempfile.TemporaryDirectory(prefix="uml-no-aot-diagnostics-") as name:
        root = Path(name)
        clean = root / "clean.o"
        clean.write_bytes(MACHO + CLEAN)
        symbol = root / "symbol.o"
        symbol.write_bytes(MACHO + SYMBOL)
        gadgets = root / "gadgets.o"
        gadgets.write_bytes(MACHO + GADGETS)
        memory = root / "memory.o"
        memory.write_bytes(MACHO + MEMORY)
        audit_archive = root / "libaudit.a"
        audit_archive.write_bytes(AR + CLEAN + AUDIT_SYMBOLS[0] + bytes(16))
        audit_stripped = root / "audit-stripped.o"
        audit_stripped.write_bytes(MACHO + AUDIT_STRING)
        stripped = root / "stripped.o"
        stripped.write_bytes(MACHO + STRING)
        archive = root / "libplanted.a"
        archive.write_bytes(AR + CLEAN + SYMBOL)
        # A framework binary nested in an application bundle, and a text
        # file that names the marker without being a binary.
        bundle = root / "Fixture.app" / "Frameworks" / "Fixture.framework"
        bundle.mkdir(parents=True)
        (bundle / "Fixture").write_bytes(MACHO + STRING)
        (root / "Fixture.app" / "notes.txt").write_bytes(STRING)
        empty = root / "Empty.app"
        empty.mkdir()
        (empty / "notes.txt").write_bytes(STRING)

        measure_symbol = root / "measure-symbol.o"
        measure_symbol.write_bytes(MACHO + EXECUTOR + MEASURE_SYMBOL)
        measure_stripped = root / "measure-stripped.o"
        measure_stripped.write_bytes(MACHO + MEASURE_STRING)
        measure_archive = root / "libmeasure.a"
        measure_archive.write_bytes(AR + CLEAN + MEASURE_SYMBOL)
        executor = root / "executor.o"
        executor.write_bytes(MACHO + EXECUTOR)
        measure_bundle = root / "Measure.app" / "Frameworks" / "Measure.framework"
        measure_bundle.mkdir(parents=True)
        (measure_bundle / "Measure").write_bytes(MACHO + MEASURE_STRING)
        capture = root / "capture.o"
        capture.write_bytes(MACHO + CAPTURE_STRING)
        capture_app = root / "Capture.app" / "Capture"
        capture_app.parent.mkdir()
        capture_app.write_bytes(MACHO + CLEAN + CAPTURE_STRING)
        capture_pieces = []
        for number, piece in enumerate(CAPTURE_PIECES):
            capture_piece = root / f"capture-piece-{number}.o"
            capture_piece.write_bytes(MACHO + CLEAN + piece + bytes(16))
            capture_pieces.append(capture_piece)
        both = root / "both.o"
        both.write_bytes(MACHO + SYMBOL + MEASURE_STRING)
        audit_objects = []
        for number, symbol_text in enumerate(AUDIT_SYMBOLS):
            audit_object = root / f"audit-{number}.o"
            audit_object.write_bytes(MACHO + symbol_text + bytes(16))
            audit_objects.append(audit_object)
        x86_observer = root / "x86-observer.o"
        x86_tag_only = root / "x86-tag.o"
        x86_reference = root / "x86-reference.o"
        observer_tag = b"JITMEAS X86_STORE OBSERVER\0"
        arm_proof = b"JITMEAS X86_STORE ARM mode=%s\0"
        x86_tag_only.write_bytes(MACHO + observer_tag)
        x86_observer.write_bytes(MACHO + observer_tag + arm_proof)
        x86_reference.write_bytes(MACHO + observer_tag + arm_proof + b"JITMEAS X86_STORE REFERENCE")
        require_x86 = ("--require-x86-store-measurement",)
        cases = (
            ("x86 observer blocked in product", [x86_observer], 1, "X86_STORE OBSERVER"),
            ("x86 measurement selection", [x86_observer], 0, "no AOT diagnostics", require_x86),
            (
                "stock runtime cannot measure",
                [clean],
                1,
                "missing the x86 store observer",
                require_x86,
            ),
            (
                "arm proof required",
                [x86_tag_only],
                1,
                "missing the x86 store observer",
                require_x86,
            ),
            (
                "x86 reference refused even for measurement",
                [x86_reference],
                1,
                "reference compiler",
                require_x86,
            ),
            ("clean object", [clean], 0, "no AOT diagnostics or JIT measurement build in 1"),
            (
                "gadget diagnostics",
                [gadgets],
                0,
                "no AOT diagnostics or JIT measurement build in 1",
            ),
            ("diagnostics symbol", [symbol], 1, "3aot11diagnostics"),
            ("report name", [stripped], 1, "DARWIN_UML_AOT_REPORT"),
            ("archive member", [archive], 1, "3aot11diagnostics"),
            ("nested framework", [root / "Fixture.app"], 1, "DARWIN_UML_AOT_REPORT"),
            (
                "memory layer without the audit",
                [memory],
                0,
                "no AOT diagnostics or JIT measurement build in 1",
            ),
            (
                "executor without the measurement",
                [executor],
                0,
                "no AOT diagnostics or JIT measurement build in 1",
            ),
            (
                "measurement entry point",
                [measure_symbol],
                1,
                "JIT measurement build's register_jit_measurement",
            ),
            (
                "measurement line tag once stripped",
                [measure_stripped],
                1,
                "JIT measurement build's JITMEAS",
            ),
            (
                "measurement in an archive member",
                [measure_archive],
                1,
                "JIT measurement build's register_jit_measurement",
            ),
            (
                "measurement in a nested framework",
                [root / "Measure.app"],
                1,
                "JIT measurement build's JITMEAS",
            ),
            (
                "measurement named by the packaging",
                [measure_symbol],
                0,
                "no AOT diagnostics build in 1",
                ("--allow-jit-measurement",),
            ),
            (
                "stripped measurement named by the packaging",
                [measure_stripped],
                0,
                "no AOT diagnostics build in 1",
                ("--allow-jit-measurement",),
            ),
            (
                "AOT diagnostics beside the measurement",
                [both],
                1,
                "3aot11diagnostics",
                ("--allow-jit-measurement",),
            ),
            (
                "session capture build",
                [capture],
                1,
                "session capture build (DECKARIUM_SESSION_CAPTURE_BUILD)",
            ),
            (
                "session capture in an application",
                [root / "Capture.app"],
                1,
                "session capture build",
            ),
            (
                "session capture is not a measurement build",
                [capture],
                1,
                "session capture build",
                ("--allow-jit-measurement",),
            ),
            *(
                (f"session capture piece {number}", [piece], 1, "session capture build")
                for number, piece in enumerate(capture_pieces)
            ),
            (
                "session capture is refused even in a measurement build",
                [capture, root / "Capture.app"],
                1,
                "session capture build",
                ("--allow-jit-measurement",),
            ),
            (
                "no option names a capture build",
                [capture],
                2,
                "unrecognized arguments: --allow-session-capture",
                ("--allow-session-capture",),
            ),
            ("the AOT diagnostics build has its own failure", [both], 1, "3aot11diagnostics"),
            *(
                (f"audit entry point {number}", [audit_object], 1, "count audit")
                for number, audit_object in enumerate(audit_objects)
            ),
            ("audit in an archive member", [audit_archive], 1, "count audit"),
            ("audit once stripped", [audit_stripped], 1, "count audit"),
            ("bundle without binaries", [empty], 1, "no Mach-O binary"),
            ("missing path", [root / "absent"], 1, "does not exist"),
        )
        for label, paths, expected, message, *flags in cases:
            checked = run(options.checker, paths, *flags)
            if checked.returncode != expected or message not in checked.stdout:
                failures.append(
                    f"{label}: status {checked.returncode}, expected "
                    f"{expected} with {message!r}:\n{checked.stdout}"
                )

    if failures:
        raise SystemExit("\n".join(failures))
    accepted = sum(case[2] == 0 for case in cases)
    print(f"the packaging check accepted {accepted} and rejected {len(cases) - accepted} fixtures")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
