# SPDX-License-Identifier: GPL-2.0-or-later
"""What a run's console says about the ahead-of-time component, and whether a
run that asked for it got it.

The emulator writes one line to stderr at each start (docs/architecture.md,
"Ahead-of-time code"):

    Darwin AOT: entered release <ID> (blob <n> bytes, <n> libraries)
    Darwin AOT: not entered: <reason>

and every harness that can ask for the component reads it, so that a
measurement that asked for the component and ran without it fails instead of
measuring the engine. A line counts only whole, from its first character to its
line end (with or without the carriage return a device console adds): the
guest's own console is relayed into the same file, and a guest line that
contains these words, behind a kernel timestamp or another word, is not the
emulator's.

A run asks for the component by an explicit setting: "1" asks, "0" asks for
none, and anything else (nothing stated, or left to the application) asks for
nothing and is recorded only. A run that asked fails when ANY start of it did
not enter the blob, when its console has no line at all, and, once the run has
ended, when a start the console shows has no complete line of its own: every
restart the launcher announces (its "guest restarting" line) and every boot of
the guest's kernel (its banner) is a start that needs its own "entered" line,
and a line that is cut off is no line. The boot the run waited for is the
console as the run read it when the guest had booted (`booted`): a banner after
it is another boot, whatever the first boot's console showed. A restart that the
runtime announced and then held, and that the run ended while it was held (its
"the restarted guest waits" line with no "may boot" after it, and no sign of the
guest: no line about the component, no banner, no word of its console), was
cancelled before the guest entered, and needs no line. The console is the file
the run itself holds open (Capture): a run is judged by the bytes it captured,
and fails, when it asked, if the file was truncated, appended to, replaced or
rewritten under it, in bytes it had already read as well as in the rest.
"""

from __future__ import annotations

# Imported support must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import hashlib
import os
import re
import tempfile
from collections.abc import Mapping
from pathlib import Path

LINE = re.compile(
    r"^Darwin AOT: (?:entered release (?P<release>\S+) "
    r"\(blob (?P<bytes>[0-9]+) bytes, (?P<libraries>[0-9]+) libraries\)"
    r"|not entered: (?P<reason>[^\r\n]+?))\r?$",
    re.MULTILINE,
)
# Whatever begins like a line about the component, complete or not.
PREFIX = re.compile(r"^Darwin AOT:", re.MULTILINE)
# The launchers announce a restart at the start of a line (darwin/app/macos/main.cpp,
# Kernarium/Runtime/KernariumRestartLoop.hpp), and the guest's kernel announces
# each boot with its banner behind a kernel timestamp.
RESTART = re.compile(
    r"^(?:Kernarium: )?guest restarting \(command '[^\r\n]*', restart [0-9]+\)\r?$", re.MULTILINE
)
BANNER = re.compile(r"^\[ *[0-9]+\.[0-9]+\]\[ *T[0-9]+\] Linux version [0-9]", re.MULTILINE)
# What Kernarium's runtime says of a restarted guest (Kernarium/Runtime/KernariumRestartLoop.hpp,
# KernariumRuntime.mm): it waits while the application holds the guest, says when it may boot,
# and says once the new guest's console answers (or has not by the bound), which only a guest
# that has entered does.
HOLD = re.compile(
    r"^Kernarium: the restarted guest waits until the application releases its GPU requests "
    r"or resumes the guest\r?$",
    re.MULTILINE,
)
RELEASE = re.compile(r"^Kernarium: the restarted guest may boot\r?$", re.MULTILINE)
ANSWER = re.compile(
    r"^Kernarium: restart [0-9]+: the new guest's console "
    r"(?:answers|has not answered; sending the event anyway)\r?$",
    re.MULTILINE,
)


def asked(value: str | None) -> bool | None:
    """Whether a setting asks for the component ("1"), for none ("0") or states
    nothing the run is judged by (anything else)."""
    return {"1": True, "0": False}.get(value or "")


def starts(text: str) -> list[Mapping[str, str | None]]:
    """The emulator's lines about the component in `text`, in order, one per
    start."""
    return [match.groupdict() for match in LINE.finditer(text)]


def describe(line: Mapping[str, str | None]) -> str:
    """A start's line without the "Darwin AOT: " that starts it."""
    if line["release"] is None:
        return f"not entered: {line['reason']}"
    return (
        f"entered release {line['release']} "
        f"(blob {line['bytes']} bytes, {line['libraries']} libraries)"
    )


def cancelled_before_entry(segment: str) -> bool:
    """Whether a restart's segment (from its announcement) shows the restart was
    held and the run ended while it was: the runtime's hold line with no release
    line after it, and nothing of the guest (a line about the component, whole or
    not, a kernel banner, or the new guest's console answering)."""
    holds = [match.end() for match in HOLD.finditer(segment)]
    if not holds:
        return False
    if any(match.start() >= holds[-1] for match in RELEASE.finditer(segment)):
        return False
    return not (PREFIX.search(segment) or BANNER.search(segment) or ANSWER.search(segment))


def observed_starts(text: str, booted: str = "") -> tuple[int, int, int | None, int]:
    """The starts a console shows, whether or not each has its line: how many
    need a line, how many restarts the launcher announced, the number of the
    first start (1 on) that has no complete decision line of its own, if any,
    and how many restarts were cancelled before the guest entered.

    The console is cut at each announced restart and where the boot the run
    waited for ends (`booted`, the prefix the run judged at the boot check): the
    part before the first cut is the first boot (it needs one line, or as many as
    its banners), a restart's part is the boot it announced (one line, or as many
    as its banners), and a part that begins where the boot ended is the run's
    work, which needs a line for each banner it shows (a boot with no
    announcement) and none otherwise."""
    cut = len(booted) if booted and text.startswith(booted) else None
    markers = [match.start() for match in RESTART.finditer(text)]
    bounds = [0, *sorted(set(markers + ([cut] if cut else []))), len(text) + 1]
    expected = 0
    cancelled = 0
    undecided: int | None = None
    for begin, end in zip(bounds, bounds[1:]):
        segment = text[begin:end]
        announced = begin in markers
        if announced and cancelled_before_entry(segment):
            cancelled += 1
            continue
        floor = 1 if begin == 0 or announced else 0
        need = max(floor, len(BANNER.findall(segment)))
        decided = len(LINE.findall(segment))
        if undecided is None and decided < need:
            undecided = expected + decided + 1
        expected += max(need, decided)
    return expected, len(markers), undecided, cancelled


def record(
    asked_for: bool | None, text: str, final: bool = True, booted: str = ""
) -> dict[str, object]:
    """What a run asked and what its console says it got, for the run's result:
    whether the component was entered at every start, the first start that did
    not enter it and why, and the size and release of the last start that did.
    `final` is for a console that will not grow (the run has ended): then every
    start the console shows needs its own complete line, and a line that is cut
    off is a failure; while the run goes on, a start under way is reported
    (`undecided_start`, `cut_off`) and not judged. `booted` is the console as
    the run read it when the guest had booted: a boot after it is another start."""
    found = starts(text)
    refused = next(
        ((number, line) for number, line in enumerate(found, 1) if line["release"] is None), None
    )
    entered = [line for line in found if line["release"] is not None]
    last = entered[-1] if entered else None
    expected, restarts, undecided, cancelled = observed_starts(text, booted)
    cut_off = len(PREFIX.findall(text)) - len(found)
    return {
        "asked": asked_for,
        "entered": bool(found)
        and refused is None
        and (not final or (not cut_off and undecided is None)),
        "release": last["release"] if last else None,
        "blob_bytes": int(last["bytes"]) if last else None,
        "libraries": int(last["libraries"]) if last else None,
        "not_entered": refused[1]["reason"] if refused else None,
        "not_entered_start": refused[0] if refused else None,
        "starts": len(found),
        "restarts": restarts,
        "expected_starts": expected,
        "undecided_start": undecided,
        "cut_off": cut_off,
        "cancelled_restarts": cancelled,
    }


def problem(result: Mapping[str, object], setting: str) -> str | None:
    """The message of a run that asked for the component (by `setting`, the
    words that ask) and did not get it at every start; None for a run that did,
    and for one that asked for none or left it to the application."""
    if result["asked"] is not True or result["entered"]:
        return None
    if result["not_entered"] is not None:
        where = (
            "the guest"
            if result["starts"] == 1
            else f"start {result['not_entered_start']} of {result['starts']}"
        )
        return (
            f"{setting} asked for the translated libraries, and {where} ran "
            f"without them: {result['not_entered']}"
        )
    if result.get("cut_off"):
        return (
            f'{setting} asked for the translated libraries, and a "Darwin AOT:" line of the console '
            "is cut off: the console was truncated or the run ended inside a start, so the run cannot "
            "show it entered the blob"
        )
    if not result["starts"]:
        return (
            f"{setting} asked for the translated libraries, and the console has no "
            '"Darwin AOT:" line: the installed build carries no ahead-of-time component '
            "or predates the line, so the run cannot show it entered the blob"
        )
    if result.get("undecided_start") is not None:
        return (
            f"{setting} asked for the translated libraries, and start {result['undecided_start']} of "
            f"{result['expected_starts']} (a restart or a boot the console shows) has no complete "
            '"Darwin AOT:" line: the run cannot show it entered the blob'
        )
    return None


class Capture:
    """The console of a run, held by the run that wrote it: the file the launcher's
    output goes to, opened for reading and writing and kept open, so that the run
    judges the bytes it captured and never a path another process can rotate,
    truncate or append to. Without a path the file is private and has none.

    The launcher shares the file's offset, which counts every byte it wrote; `lost`
    says whether the file still holds exactly what was written: what a judgement
    read earlier (`mark`) is still its start, nothing was cut out of it (a hole)
    or appended to it, and the path still names this file. `finish` ends the
    capture and keeps its bytes and its verdict, for a judgement after the
    launcher has ended."""

    def __init__(self, path: Path | None = None) -> None:
        self.path = path
        self.file = open(path, "w+b") if path is not None else tempfile.TemporaryFile("w+b")
        self._mark = b""
        # The longest console this run has read and its digest: whatever was read
        # stays what the file begins with, byte for byte, or the run is lost.
        self._seen = (0, hashlib.sha256(b"").hexdigest())
        self._rewritten: str | None = None
        self._final: tuple[bytes, str | None] | None = None

    def read(self) -> bytes:
        if self._final is not None:
            return self._final[0]
        descriptor = self.file.fileno()
        size = os.fstat(descriptor).st_size
        chunks, offset = [], 0
        while offset < size:
            chunk = os.pread(descriptor, min(1 << 20, size - offset), offset)
            if not chunk:
                break
            chunks.append(chunk)
            offset += len(chunk)
        data = b"".join(chunks)
        self._pin(data)
        return data

    def _pin(self, data: bytes) -> None:
        """Remembers what this read shows, and notes (for good) when it no longer
        begins with what an earlier read showed: bytes already judged were
        rewritten, even to the same length and even if restored since."""
        length, digest = self._seen
        if (
            length
            and self._rewritten is None
            and hashlib.sha256(data[:length]).hexdigest() != digest
        ):
            self._rewritten = (
                "the console file changed under the run: bytes the run had already "
                "read were rewritten"
            )
        if len(data) >= length:
            self._seen = (len(data), hashlib.sha256(data).hexdigest())

    def text(self) -> str:
        return self.read().decode("utf-8", errors="replace")

    def mark(self) -> None:
        """What the run has judged so far: it must still be the file's start."""
        self._mark = self.read()

    def booted(self) -> str:
        """The console as it was when the run marked it: the boot the run waited for."""
        return self._mark.decode("utf-8", errors="replace")

    def lost(self) -> str | None:
        """Why the file no longer holds what the launcher wrote, if it does not."""
        if self._final is not None:
            return self._final[1]
        data = self.read()
        if not data.startswith(self._mark):
            return "the console file changed under the run: what the boot check read is no longer its start"
        if b"\0" in data:
            return "the console file has a hole: it was truncated while the launcher wrote to it"
        written = os.lseek(self.file.fileno(), 0, os.SEEK_CUR)
        if len(data) != written:
            return (
                f"the console file holds {len(data)} bytes where the launcher wrote {written}: "
                "it was truncated or appended to"
            )
        if self.path is not None:
            try:
                named = os.stat(self.path)
            except FileNotFoundError:
                return f"the console file {self.path} was removed"
            held = os.fstat(self.file.fileno())
            if (named.st_dev, named.st_ino) != (held.st_dev, held.st_ino):
                return f"the console file {self.path} was replaced by another file"
        return self._rewritten

    def finish(self) -> tuple[str, str | None]:
        """Ends the capture: its text and why it was lost, if it was."""
        if self._final is None:
            self._final = (self.read(), self.lost())
            self.file.close()
        return self._final[0].decode("utf-8", errors="replace"), self._final[1]
