#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the display edges helper (android/lineage-24/overlay/edges) in a booted Android guest.

The host tells Android the shape of its screen by writing a request into the global setting
kernarium_display_edges; the helper, a privileged platform-signed application with an identity of its own, registers
a fabricated overlay of the framework (the cutout string and the rounded-corner dimensions), verifies that the
display shows it, and answers in the property sys.kernarium.edges.state. This runner plays the host against a booted
release, with the host's adb shell, and judges what the guest shows. It boots the release on a fresh data disk with
the macOS launcher (tools/boot_android.py) at the display the fixture names (--display), and checks:

- the helper: installed as a privileged application under system_ext, signed as the platform, with a uid of its own
  and two permissions of which the privileged one is granted; no shell can start its service; its process runs in the
  domain kernarium_edges; its job is scheduled and not persisted; no policy denial names it; the answer after a fresh
  boot is `n=boot s=off`;
- each shape of the golden file for the display (tests/unit/andarium/fixtures/edges-golden.txt, which the host's
  tests and the helper's JVM test read too), up to --shapes of them: the answer `applied` with the body's digest
  within 15 s, the cutout string that reaches the framework and the bounds, safe insets and corner radii that
  `dumpsys display` shows for the display device against what an independent model of the body gives, and again
  after the display turns (`wm user-rotation lock`): the display device does not turn, so the helper's own check of
  the shape in force, answered `applied` at that rotation, is the judge there;
- the negative cases: every refusal of the golden file answers its exact line and changes nothing; the shell's
  `cmd overlay fabricate` is refused and its `cmd overlay disable` of both slots works;
- the duplicate and the check paths: 100 requests for the shape in force commit nothing, 30 more that change the
  key's value and keep its id write no `pending` and commit nothing (what a notification that changed nothing of the
  request costs), a check never repairs (the overlay disabled behind the helper's back answers `lost` and stays
  disabled), and the next apply repairs;
- the commit budget: shapes alternated every 6 s are committed at least 5 s apart, a trial counts its rollback, and
  the 12th change in a boot answers `refused:busy` (11 verify);
- a kill during a trial (a request written when the commit spacing has passed, the helper killed a moment after
  `pending` shows, with `su` where the build has it and `cmd activity crash` as the shell where it has not; the request
  that was killed is answered `refused:quarantined`, and the previous shape is back; a kill that missed the trial is
  followed by another at least CRASH_SPACING_SECONDS later, up to three, so that the system does not mark the package
  bad);
- battery saver: the helper's package is in the system power-save whitelist (`cmd deviceidle whitelist`; an allow-in-power-save
  entry of the image), and with saver on (`cmd battery unplug`, `settings put global low_power 1`) an apply of another shape and
  a check are answered in the normal time (`pending` within PENDING_SECONDS, the answer within FINAL_SECONDS); saver is turned
  off again whatever the answers were. Two requests, because the job that is scheduled when saver turns on answers the first
  and the job its run schedules answers the second only for an exempt package;
- the users formats the host's eligibility check relies on (`am get-current-user`, `pm list users`);
- persistence: the host states the shape at every boot (the launcher's --android-display-edges), so a restart that is told
  nothing (the files written back first) answers `n=boot s=off` with both slots disabled, one told the shape answers `n=boot s=applied`
  with its digest and the cutout in force from boot (also after a run that committed another shape: the value wins), a
  notification of the key that keeps the previous boot's id (which the persisted setting still holds) writes no `pending` and
  commits nothing, and the host's first request, which asks for the shape in force, only verifies and changes no slot;
- a hard stop of the machine HARD_STOP_SECONDS after the answer `applied` was seen (the signal goes first, within
  HARD_STOP_TOLERANCE_SECONDS, and the delay of each stop is reported), --hard-stops times: the files of the overlay may
  be empty at the next start while the overlay manager lists it enabled, so every boot answer of the start (the helper
  answers at both boot broadcasts) and the display as it was when that answer appeared must agree (`applied` with the
  whole shape, its cutout, corners, centres and padding, or `lost` without it; an answer whose display was not read as it
  appeared is unverified and fails the run, and no later dump stands in for it), a check after a `lost` answers `lost`,
  and the request that follows puts the shape in force; a display with one body in the golden file starts from off. On an
  image whose overlay writer syncs the files of a fabricated overlay (--shape-survives-hard-stop) the shape must survive:
  every boot answer of the start is `applied`, and the request that follows changes no slot;
- the first request: a request written the moment `sys.boot_completed` shows, with no wait for the helper, is
  answered;
- the shape at boot (edges_boot.py states the criteria): in each navigation mode, three starts on the same data (told nothing,
  told the shape, told nothing again), read from the first moment adb exists. The start told the shape has `wm size` at the display's
  size, `sys.kernarium.edges.boot` at `applied:<digest>`, the cutout, strip and corners at a read of the display that ends before the
  launcher's first frame (and before the boot animation is done), the framework's boot line before it, the same
  `configuration_changed` values as the start told nothing and none after it with a display or screen-layout bit, no crash and no
  illegal instruction; the start told nothing after it shows nothing of the shape and lays the taskbar out as the control does (the
  taskbar's window height and the navigationBars frame); a start in Android's safe mode is told the shape as well; and a start
  into recovery carries none (no androidboot.kernarium.edges on its command line);
- the launcher swipe region follows the bottom safe inset through two live band depths and back to off, then, with
  a band in force, a live density change, its reset, and a live switch to the gestural mode of a Quickstep that
  started in the 3-button one; SystemUI's back gesture ends where that region starts each time: its dumped bottom
  exclusion starts at the region's top before and after two taps in each side edge, one just above the region and one
  on its top, and its back handler counts the first above that exclusion and the second in it;
- the framework's parser (edges_probe_dex.py, run as the shell through app_process): every cutout string of the
  golden file parses to the bounds the model gives, a string the path parser rejects reads as no cutout at all (a
  patched framework; an unpatched one throws IllegalArgumentException, which the run reports), a command letter
  with no numbers is read as an empty command, and a piece of fewer than five characters is skipped before the path
  parser sees it, so each of those strings reads as it does without the letter or the piece.

What it does not do: the update case needs two releases (an instance made on the accepted release, updated to the
proof image), which this runner, run on one release, cannot show: it restarts the same release over its own data, so
a helper that fails to take over the state of an older image goes unseen; the host's eligibility command is the
host's own, and the application-level reading of WindowInsets is the CTS runs'. The runner is opt-in: it needs the macos-android17 executable, an installed release that carries the
helper, and an adb client. Every wait has a deadline, the guest is stopped through its own process on any exit, and it
is reached through the shared adb server, always named with `-s`.
usage: run_android_edges.py --emulator uml-darwin-android17 [--release DIR] [--display phone]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import dataclasses
import hashlib
import importlib.util
import math
import os
import pathlib
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from typing import Callable

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(HERE))

SPEC = importlib.util.spec_from_file_location(
    "run_android_video_suspend", HERE / "run_android_video_suspend.py"
)
assert SPEC is not None and SPEC.loader is not None
base = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = base
SPEC.loader.exec_module(base)
boot_android = base.boot_android
Failure = base.Failure

import edges_boot  # noqa: E402
import edges_probe_dex  # noqa: E402
from launcher_sample import sample_launcher  # noqa: E402

GOLDEN = REPOSITORY / "tests" / "unit" / "andarium" / "fixtures" / "edges-golden.txt"
KEY = "kernarium_display_edges"
ANSWER = "sys.kernarium.edges.state"
PACKAGE = "android.kernarium.edges"
SLOTS = ("edges_a", "edges_b")
DOMAIN = "kernarium_edges"
GUEST_DIRECTORY = "/data/local/tmp"
PROBE_CLASS = edges_probe_dex.CLASS_NAME
# What the display may show beyond the required bounds (the helper's own tolerance), and the waits.
TOLERANCE = 2
PENDING_SECONDS = 3.0
FINAL_SECONDS = 15.0
# How long after an `applied` answer the hard-stop check stops the machine: inside the writeback window of the overlay's files.
HARD_STOP_SECONDS = 1.0
# How late the stop signal may come: the runner sleeps until the instant, so only a loaded host makes it later.
HARD_STOP_TOLERANCE_SECONDS = 0.5
# How often the boot's answer is read while a guest starts, and how long a start waits for the reading to end.
BOOT_WATCH_INTERVAL = 0.25
BOOT_WATCH_JOIN_SECONDS = 90.0
COMMIT_SPACING_SECONDS = 5.0
CHURN_LIMIT = 12
# A trial counts its enable and the rollback it may need, so the limit holds one change fewer that verifies.
CHURN_CHANGES = CHURN_LIMIT - 1
UNCHANGED_NOTIFICATIONS = 30
# The strings the framework's parser must read as no cutout at all: the path parser rejects them (a number that is none,
# a command it does not know; the p0007 topic then reads the whole string as no cutout, the part before the rejection
# included) or they enclose no area. A piece reaches the path parser only from MINIMAL_PIECE_LENGTH characters on.
MINIMAL_PIECE_LENGTH = len("H1V1Z")  # CutoutSpecification.MINIMAL_ACCEPTABLE_PATH_LENGTH
NO_CUTOUT_SPECS = (
    "M 0,0 H 10 V",
    "M 0,0 H abc Z",
    "X 5",
    "Q",
    "M -10,0 H 10 V 30 H -10 Z @bottom X 5 6",
)
# A command letter with no numbers is an empty command to the path parser, so these are well formed: each reads as it
# does without its last letter, and the first piece, which is complete, stays.
BARE_COMMAND_SPECS = (
    "M -10,0 H 10 V 30 H -10 Z @bottom M 1,1 H",
    "M -10,0 H 10 V 30 H -10 Z @left @bottom M 4,4 V",
)
# A piece of fewer than MINIMAL_PIECE_LENGTH characters is logged and skipped before the path parser sees it (here " X 5"
# after `@bottom`), so the string reads as it does without that piece, and the first piece, which is complete, stays.
SHORT_PIECE_SPECS = ("M -10,0 H 10 V 30 H -10 Z @bottom X 5",)


# ---- the golden file


@dataclasses.dataclass(frozen=True)
class Display:
    name: str
    width: int
    height: int
    dpi: int


@dataclasses.dataclass(frozen=True)
class Shape:
    name: str
    display: str
    body: str
    canonical: str
    digest: str
    cutout: str
    radii: tuple[int, int, int] | None


@dataclasses.dataclass
class Fixture:
    displays: dict[str, Display]
    shapes: list[Shape]
    ranges: list[tuple[str, str, str, str, str]]
    syntax: list[tuple[str, str, str]]

    @staticmethod
    def parse(text: str) -> "Fixture":
        fixture = Fixture({}, [], [], [])
        for number, raw in enumerate(text.splitlines(), 1):
            if not raw or raw.startswith("#"):
                continue
            fields = [None if field == "-" else field for field in raw.split("\t")]
            kind, rest = fields[0], fields[1:]
            try:
                if kind == "display":
                    fixture.displays[rest[0]] = Display(
                        rest[0], int(rest[1]), int(rest[2]), int(rest[3])
                    )
                elif kind == "shape":
                    radii = (
                        None if rest[6] is None else tuple(int(item) for item in rest[6].split(","))
                    )
                    fixture.shapes.append(
                        Shape(rest[0], rest[1], rest[2], rest[3], rest[4], rest[5] or "", radii)
                    )
                elif kind == "range":
                    fixture.ranges.append((rest[0], rest[1], rest[2], rest[4], rest[5]))
                elif kind == "syntax":
                    fixture.syntax.append((rest[0], rest[1], rest[2]))
            except (IndexError, ValueError) as problem:
                raise Failure(
                    f"edges-golden.txt line {number} is malformed: {problem}"
                ) from problem
        if not fixture.displays or not fixture.shapes:
            raise Failure("edges-golden.txt holds no displays or no shapes")
        return fixture

    @staticmethod
    def load(path: pathlib.Path = GOLDEN) -> "Fixture":
        return Fixture.parse(path.read_text(encoding="utf-8"))


def request_line(request_id: str, generation: int, mode: str, body: str) -> str:
    return f"v=1 n={request_id} g={generation} m={mode} {body}"


def digest_of(canonical: str) -> str:
    """The first eight lower case hex digits of the SHA-256 of a canonical body: the answer's `d` (`off` is answered
    as the literal `off`, not as the digest of its body)."""
    return hashlib.sha256(canonical.encode("ascii")).hexdigest()[:8]


def judge_churn(states: list[str], real_changes: int) -> str | None:
    """What went wrong with the churn run, or None: the alternating requests must each have applied as a real change
    until CHURN_CHANGES of them had, and the next must have been refused as busy."""
    if real_changes != CHURN_CHANGES:
        return f"{real_changes} of the requests changed the enabled shape, not {CHURN_CHANGES}"
    if states[:CHURN_CHANGES] != ["applied"] * CHURN_CHANGES or states[
        CHURN_CHANGES : CHURN_CHANGES + 1
    ] != ["refused:busy"]:
        return f"the states were {states}"
    return None


def malformed_problems(specs: tuple[str, ...], rows: list[dict[str, str | None]]) -> str | None:
    """What went wrong with the parser probe's answers to the strings that must read as no cutout, or None: one row for
    each, and each reads as no cutout at all."""
    if len(rows) != len(specs):
        return f"the parser probe answered {len(rows)} lines for {len(specs)} strings that read as no cutout"
    for spec, row in zip(specs, rows):
        if any(row[letter] is not None for letter in "LTRB") or row["S"] != "Rect(0, 0 - 0, 0)":
            return f"the string {spec!r} did not read as no cutout: {row}"
    return None


def bare_command_problems(
    specs: tuple[str, ...],
    rows: list[dict[str, str | None]],
    trimmed: list[dict[str, str | None]],
    what: str = "bare command letter",
) -> str | None:
    """What went wrong with the probe's answers to the strings that end in something the framework reads as nothing (a
    command letter with no numbers, a piece too short to be parsed), or None: each reads exactly as the same string
    without it, and keeps the piece that is complete."""
    if len(rows) != len(specs) or len(trimmed) != len(specs):
        return f"the parser probe answered {len(rows)} and {len(trimmed)} lines for {len(specs)} strings"
    for spec, row, without in zip(specs, rows, trimmed):
        if row != without:
            return f"the string {spec!r} reads {row}, not as it does without its {what}: {without}"
        if all(row[letter] is None for letter in "LTRB"):
            return f"the string {spec!r} lost the piece before its {what}: {row}"
    return None


def without_bare_command(spec: str) -> str:
    """The string without its last command letter and the space before it."""
    return spec[:-1].rstrip()


def without_last_piece(spec: str) -> str:
    """The string without its last marker and the piece after it."""
    return spec[: spec.rindex("@")].rstrip()


def boot_agreement_problem(answer: dict[str, str], digest: str, shows: bool) -> str | None:
    """Whether the boot answer and the display agree after a hard stop: `applied` with the shape's digest while the
    display shows the shape, or `lost` while it does not. The files of an overlay written just before the stop may be
    empty at the next start while the overlay manager still lists the overlay enabled, so the shape may be gone; the
    helper must say so, and never say `applied` for a display that shows nothing of it."""
    state = answer["state"]
    if state == "applied":
        if answer["digest"] != digest:
            return f"the boot answer is applied with digest {answer['digest']}, not {digest}"
        if not shows:
            return "the boot answer is applied but the display shows nothing of the shape"
        return None
    if state == "lost":
        return "the boot answer is lost but the display shows the shape" if shows else None
    return f"the boot answer is {state!r}, neither applied nor lost"


ANSWER_LINE = re.compile(r"^v=1 n=(\S+) g=(\S+) d=(\S+) s=(\S+)$")


def parse_answer(text: str) -> dict[str, str] | None:
    match = ANSWER_LINE.match(text.strip())
    if match is None:
        return None
    return {
        "id": match.group(1),
        "generation": match.group(2),
        "digest": match.group(3),
        "state": match.group(4),
    }


# ---- an independent model of what a body requires

Rect = tuple[int, int, int, int]


@dataclasses.dataclass
class Expected:
    """What a display shows for a body, at rotation 0: the bounds of the four edges (left, top, right, bottom; None
    where the edge has no piece), the safe insets, the radii by corner (top left, top right, bottom right, bottom
    left), the padding and the panel's size (which fixes where each corner's centre is)."""

    bounds: list[Rect | None]
    insets: list[int]
    radii: list[int]
    padding: int
    width: int = 0
    height: int = 0


def expected_for(body: str, display: Display) -> Expected:
    if body == "off":
        return Expected([None] * 4, [0] * 4, [0] * 4, 0, display.width, display.height)
    fields = dict(item.split("=", 1) for item in body.split())
    width, height = display.width, display.height
    top: Rect | None = None
    if fields["top"] != "-":
        anchor, numbers = "c", fields["top"]
        if ":" in numbers:
            anchor, numbers = numbers.split(":", 1)
        x, y, w, h = (int(item) for item in numbers.split(","))
        widened = w + 1 if anchor == "c" and (width - w) % 2 else w
        if anchor == "c":
            left = (width - widened) // 2 + x
        elif anchor == "l":
            left = x
        else:
            left = width - x - widened
        top = (left, y, left + widened, y + h)
    bottom: Rect | None = None
    if fields["bottom"] != "-":
        w, h = (int(item) for item in fields["bottom"].split(","))
        widened = w + 1 if (width - w) % 2 else w
        left = (width - widened) // 2
        bottom = (left, height - h, left + widened, height)
    rt, rb = int(fields["rt"]), int(fields["rb"])
    insets = [0, top[3] if top else 0, 0, height - bottom[1] if bottom else 0]
    return Expected(
        [None, top, None, bottom], insets, [rt, rt, rb, rb], int(fields["pad"]), width, height
    )


def corner_center(corner: int, radius: int, width: int, height: int) -> tuple[int, int]:
    """Where the framework puts the centre of a corner's circle: the radius in from each of the corner's two edges
    (corners are numbered top left, top right, bottom right, bottom left)."""
    return (
        (radius, width - radius, width - radius, radius)[corner],
        (radius, radius, height - radius, height - radius)[corner],
    )


def mismatch(expected: Expected, observed: "Observed") -> str | None:
    """The first difference, or None: an observed bound must contain the required one and reach at most TOLERANCE
    pixels beyond it; an inset, a radius and the padding may exceed theirs by the same."""
    names = ("left", "top", "right", "bottom")
    for edge in range(4):
        need, have = expected.bounds[edge], observed.bounds[edge]
        if need is None:
            if have is not None:
                return f"{names[edge]} bounds {have} where none is required"
        elif have is None:
            return f"{names[edge]} bounds are empty, required {need}"
        elif have[0] > need[0] or have[1] > need[1] or have[2] < need[2] or have[3] < need[3]:
            return f"{names[edge]} bounds {have} do not contain {need}"
        elif (
            need[0] - have[0] > TOLERANCE
            or need[1] - have[1] > TOLERANCE
            or have[2] - need[2] > TOLERANCE
            or have[3] - need[3] > TOLERANCE
        ):
            return f"{names[edge]} bounds {have} reach beyond {need}"
        # An edge with no bounding rectangle has its inset compared too: a waterfall inset sits on such an edge.
        inset = max(observed.insets[edge], observed.waterfall[edge])
        if not expected.insets[edge] <= inset <= expected.insets[edge] + TOLERANCE:
            return f"{names[edge]} inset {inset} is not {expected.insets[edge]}"
    for corner in range(4):
        if (
            not expected.radii[corner]
            <= observed.radii[corner]
            <= expected.radii[corner] + TOLERANCE
        ):
            return (
                f"corner {corner} radius {observed.radii[corner]} is not {expected.radii[corner]}"
            )
        if expected.radii[corner] > 0:
            # The centre follows from the radius the display shows and the panel's size: a corner whose circle is
            # elsewhere is another shape, whatever its radius.
            centre = corner_center(corner, observed.radii[corner], expected.width, expected.height)
            if observed.centers[corner] != centre:
                return f"corner {corner} centre {observed.centers[corner]} is not {centre}"
    if observed.padding is None:
        return "padding was not read (the value the framework resolves for the corners): unverified"
    if not expected.padding <= observed.padding <= expected.padding + TOLERANCE:
        return f"padding {observed.padding} is not {expected.padding}"
    return None


# ---- what `dumpsys display` shows


@dataclasses.dataclass
class Observed:
    """What `dumpsys display` shows for the display device, in the panel's own orientation, and the padding of the corners that
    the framework resolves (`cmd overlay lookup` of the framework's `rounded_corner_content_padding`: the display prints no
    padding, and it is the helper's overlay of the dimension the status bar's content keeps from the corners that the lookup
    resolves; None where it was not read, which is unverified, not zero)."""

    bounds: list[Rect | None]
    insets: list[int]
    radii: list[int]
    spec: str
    centers: list[tuple[int, int] | None] = dataclasses.field(default_factory=lambda: [None] * 4)
    padding: int | None = None
    # The cutout's waterfall insets (left, top, right, bottom): no shape of the golden file has one.
    waterfall: list[int] = dataclasses.field(default_factory=lambda: [0] * 4)


RECT = re.compile(r"Rect\((-?\d+), (-?\d+) - (-?\d+), (-?\d+)\)")
CUTOUT = re.compile(
    r"DisplayCutout\{insets=(Rect\([^)]*\)) waterfall=Insets\{([^}]*)\} boundingRect=\{Bounds=\[([^\]]*)\]\}"
    r"(?: cutoutPathParserInfo=\{.*?cutoutSpec=\{(.*?)\} rotation=)?"
)
CORNER = re.compile(
    r"RoundedCorner\{position=(\w+), radius=(\d+), center=Point\((-?\d+), (-?\d+)\)\}"
)
POSITIONS = {"TopLeft": 0, "TopRight": 1, "BottomRight": 2, "BottomLeft": 3}


def rect_of(text: str) -> Rect | None:
    match = RECT.search(text)
    if match is None:
        return None
    rect = tuple(int(group) for group in match.groups())
    return None if rect[2] <= rect[0] or rect[3] <= rect[1] else rect  # type: ignore[return-value]


def parse_display_dump(text: str) -> Observed:
    """The cutout and rounded corners of the built-in display in the output of `dumpsys display`: its `DisplayDeviceInfo`
    line (Android 17's `DisplayInfo` lines of the logical display carry neither). That line is the panel's own: its
    `rotation` stayed 0 with the window manager at 1, so it is read for the shape and not for the rotation. A device
    with no cutout prints no `cutout` field, and one with no rounded corners no `roundedCorners` field; `touch`, which
    follows the cutout, shows that the line is whole."""
    lines = [line for line in text.splitlines() if line.lstrip().startswith("DisplayDeviceInfo{")]
    if not lines:
        raise Failure(
            "`dumpsys display` lists no DisplayDeviceInfo: the format differs from the one this runner reads"
        )
    line = next((item for item in lines if '"Built-in Screen"' in item), lines[0])
    radii = [0, 0, 0, 0]
    centers: list[tuple[int, int] | None] = [None] * 4
    for corner in CORNER.finditer(line):
        radii[POSITIONS[corner.group(1)]] = int(corner.group(2))
        centers[POSITIONS[corner.group(1)]] = (int(corner.group(3)), int(corner.group(4)))
    if ", cutout " not in line and ", touch " in line:
        return Observed([None] * 4, [0] * 4, radii, "", centers)
    match = CUTOUT.search(line)
    if match is None:
        raise Failure(
            f"the cutout of the DisplayDeviceInfo in `dumpsys display` is not in the expected form: {line[:400]}"
        )
    inset_rect = RECT.search(match.group(1))
    insets = (
        [
            int(inset_rect.group(1)),
            int(inset_rect.group(2)),
            int(inset_rect.group(3)),
            int(inset_rect.group(4)),
        ]
        if inset_rect
        else [0, 0, 0, 0]
    )
    pieces = [piece for piece in re.findall(r"Rect\([^)]*\)", match.group(3))]
    if len(pieces) != 4:
        raise Failure(f"the bounds of the DisplayCutout are not four rectangles: {match.group(3)}")
    waterfall = dict(re.findall(r"(left|top|right|bottom)=(-?\d+)", match.group(2)))
    if sorted(waterfall) != ["bottom", "left", "right", "top"]:
        raise Failure(
            f"the waterfall insets of the DisplayCutout are not in the expected form: {match.group(2)}"
        )
    return Observed(
        [rect_of(piece) for piece in pieces],
        insets,
        radii,
        match.group(4) or "",
        centers,
        waterfall=[int(waterfall[name]) for name in ("left", "top", "right", "bottom")],
    )


PADDING_RESOURCE = "android:dimen/rounded_corner_content_padding"
PADDING_LOOKUP = f"cmd overlay lookup --user 0 android {PADDING_RESOURCE}"
RESOLVED_DIMENSION = re.compile(r"(-?\d+(?:\.\d+)?)(px|dip)")


def parse_resolved_padding(text: str) -> int | None:
    """The padding of the corners the framework resolves, from `cmd overlay lookup`: it loads the package as the system does,
    with the overlays in force, and prints the value (`37.0px`, after `<reference> -> ` where the resource is a reference).
    The framework's own value is 0dp, and the helper's overlays give pixels, so a dimension in pixels, or a zero in dp, is
    a reading; anything else (an error, another unit, several lines) is None."""
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    if len(lines) != 1:
        return None
    found = RESOLVED_DIMENSION.fullmatch(lines[0].rsplit("->", 1)[-1].strip())
    if found is None or (found.group(2) == "dip" and float(found.group(1)) != 0):
        return None
    return round(float(found.group(1)))


WINDOW_ROTATION = re.compile(r"^\s+mRotation=(\d) mDeferredRotationPauseCount=", re.M)


def parse_window_rotation(text: str) -> int:
    """The rotation of the default display in the output of `dumpsys window displays`, in quarter turns."""
    match = WINDOW_ROTATION.search(text)
    if match is None:
        raise Failure(
            "`dumpsys window displays` shows no mRotation: the format differs from the one this runner reads"
        )
    return int(match.group(1))


FRAME = re.compile(r"InsetsSource.*?type=(\w+).*?frame=\[(-?\d+),(-?\d+)\]\[(-?\d+),(-?\d+)\]")


MODE = re.compile(r"\{id=\d+,[^{}]*?\bwidth=(\d+), height=(\d+),")


def parse_mode_sizes(text: str) -> set[tuple[int, int]]:
    """The sizes of the supported modes in the first `supportedModes [...]` of `dumpsys display`."""
    for line in text.splitlines():
        if "supportedModes" in line:
            return {
                (int(width), int(height))
                for width, height in MODE.findall(line.split("supportedModes", 1)[1])
            }
    raise Failure(
        "`dumpsys display` lists no supportedModes: the format differs from the one this runner reads"
    )


def parse_insets_frames(text: str) -> dict[str, Rect]:
    """The frames of the InsetsSources of `dumpsys window displays` by type name."""
    frames: dict[str, Rect] = {}
    for match in FRAME.finditer(text):
        frames.setdefault(match.group(1), tuple(int(match.group(n)) for n in range(2, 6)))  # type: ignore[arg-type]
    return frames


# ---- other readers

OVERLAY_LINE = re.compile(r"^\[(.| )\] (\S+)", re.M)


def parse_overlay_list(text: str) -> dict[str, bool]:
    """`cmd overlay list --user 0 android`: each overlay's name and whether it is enabled."""
    return {match.group(2): match.group(1) == "x" for match in OVERLAY_LINE.finditer(text)}


def helper_slots(overlays: dict[str, bool]) -> dict[str, bool]:
    return {
        name.split(":", 1)[1]: enabled
        for name, enabled in overlays.items()
        if name.startswith(PACKAGE + ":")
    }


def parse_users(text: str) -> list[tuple[int, bool]]:
    """`pm list users`: each user's id and whether the line says it is running."""
    users = []
    for match in re.finditer(r"UserInfo\{(\d+):[^}]*\}(.*)", text):
        users.append((int(match.group(1)), "running" in match.group(2)))
    return users


def parse_probe_output(text: str) -> list[dict[str, str | None]]:
    """The lines the parser probe wrote: its five Rects (or null) by name."""
    rows = []
    for line in text.splitlines():
        match = re.fullmatch(r"L=(.*) T=(.*) R=(.*) B=(.*) S=(.*)", line)
        if match is None:
            raise Failure(f"a line of the parser probe's output is malformed: {line!r}")
        rows.append(
            {
                name: (None if group == "null" else group)
                for name, group in zip("LTRBS", match.groups())
            }
        )
    return rows


# ---- the guest


@dataclasses.dataclass
class Answered:
    request_id: str
    generation: int
    pending_seconds: float | None
    final_seconds: float
    line: str
    # time.monotonic() when the final answer was first seen: what a stop that is timed from the answer counts from.
    seen_at: float | None = None

    @property
    def state(self) -> str:
        parsed = parse_answer(self.line)
        return parsed["state"] if parsed else self.line

    @property
    def digest(self) -> str:
        parsed = parse_answer(self.line)
        return parsed["digest"] if parsed else ""


class Edges:
    """The host's side of the protocol: ids, generations, the setting and the property."""

    def __init__(self, guest: "base.Guest", display: Display) -> None:
        self.guest = guest
        self.display = display
        self.counter = 0
        self.generation = 0
        # The times of the changes of the enabled slot (an apply that repairs, a new shape, off), which are what the
        # helper's budget counts: a duplicate, a check and a refusal change nothing.
        self.commit_times: list[float] = []
        self.last: tuple[str, int, str] | None = None

    def next_id(self) -> str:
        self.counter += 1
        return f"{os.getpid() % 0x1000:03x}{self.counter:05x}"

    def property(self) -> str:
        return self.guest.shell(f"getprop {ANSWER}").strip()

    def write(self, line: str) -> None:
        self.guest.shell(f"settings put global {KEY} {shlex.quote(line)}")

    def enabled_slots(self) -> tuple[str, ...]:
        return tuple(sorted(name for name, on in overlays(self.guest).items() if on))

    def send(
        self, mode: str, body: str, seconds: float = FINAL_SECONDS, count: bool = True
    ) -> Answered:
        """Writes a request and waits for its final answer (anything but `pending`), recording when `pending` and the
        final answer were first seen, and the time of the change when it changed which slot is enabled."""
        request_id = self.next_id()
        self.generation += 1
        generation = self.generation
        before = self.enabled_slots() if count else None
        started = time.monotonic()
        self.write(request_line(request_id, generation, mode, body))
        self.last = (request_id, generation, body)
        answered = self.wait(request_id, generation, started, seconds)
        if count and answered.state in ("applied", "off") and self.enabled_slots() != before:
            self.commit_times.append(time.monotonic())
        return answered

    def notify_unchanged(self, count: int) -> None:
        """Writes the last request again with the generation changed: the setting's value changes, so its observers are
        told, and the id is the one the helper has already answered."""
        assert self.last is not None
        request_id, generation, body = self.last
        for number in range(count):
            self.write(request_line(request_id, (generation + number) % 99998 + 1, "a", body))
            time.sleep(0.4)
        time.sleep(3.0)

    def send_line(
        self,
        line: str,
        request_id: str | None,
        generation: int | None,
        seconds: float = FINAL_SECONDS,
    ) -> Answered:
        """Writes a raw line; waits for an answer that names its id (or, for a line with none, any answer that differs
        from the property before it)."""
        before = self.property()
        started = time.monotonic()
        self.write(line)
        deadline = started + seconds
        while time.monotonic() < deadline:
            self.guest.alive()
            current = self.property()
            parsed = parse_answer(current)
            if (
                parsed is not None
                and parsed["state"] != "pending"
                and current != before
                and (request_id is None or parsed["id"] == request_id)
            ):
                seen = time.monotonic()
                return Answered(
                    request_id or "-", generation or 0, None, seen - started, current, seen
                )
            time.sleep(0.15)
        raise Failure(
            f"no answer to {line!r} in {seconds:.0f} s; the property holds {self.property()!r}"
        )

    def wait(self, request_id: str, generation: int, started: float, seconds: float) -> Answered:
        pending: float | None = None
        deadline = started + seconds
        last = ""
        while time.monotonic() < deadline:
            self.guest.alive()
            last = self.property()
            parsed = parse_answer(last)
            if (
                parsed is not None
                and parsed["id"] == request_id
                and parsed["generation"] == str(generation)
            ):
                if parsed["state"] == "pending":
                    pending = pending if pending is not None else time.monotonic() - started
                else:
                    seen = time.monotonic()
                    return Answered(request_id, generation, pending, seen - started, last, seen)
            time.sleep(0.12)
        raise Failure(
            f"no final answer to request {request_id} in {seconds:.0f} s; the property holds {last!r}"
        )

    def apply(self, body: str) -> Answered:
        return self.send("a", body)

    def check(self, body: str) -> Answered:
        return self.send("c", body)


def overlays(guest: "base.Guest") -> dict[str, bool]:
    return helper_slots(parse_overlay_list(guest.shell("cmd overlay list --user 0 android")))


def pending_lines(guest: "base.Guest") -> int:
    """How many `pending` answers the helper has logged since the guest booted (it logs every answer it writes)."""
    return guest.shell("logcat -d -s KernariumEdges", timeout=60).count("s=pending")


def display_state(guest: "base.Guest") -> Observed:
    """The shape the display shows: its cutout and corners from `dumpsys display`, the padding of the corners as the framework
    resolves it (`cmd overlay lookup`; the overlay's own mapping is not the resolved value), so that a display which shows the
    shape's cutout and radii with another padding, or none read, is not taken for the shape."""
    observed = parse_display_dump(guest.shell("dumpsys display", timeout=60))
    observed.padding = parse_resolved_padding(guest.shell(PADDING_LOOKUP, timeout=60))
    return observed


def window_rotation(guest: "base.Guest") -> int:
    return parse_window_rotation(guest.shell("dumpsys window displays", timeout=60))


def settles_to(guest: "base.Guest", expected: Expected, seconds: float = 10.0) -> Observed:
    """Waits until `dumpsys display` shows the expectation for the display device, or fails with the difference."""
    deadline = time.monotonic() + seconds
    while True:
        observed = display_state(guest)
        problem = mismatch(expected, observed)
        if problem is None:
            return observed
        if time.monotonic() >= deadline:
            raise Failure(f"the display does not show the shape: {problem}")
        time.sleep(0.5)


def settle_rotation(guest: "base.Guest", rotation: int, seconds: float = 10.0) -> bool:
    """Waits until the window manager has the display at `rotation`; false when it does not within `seconds`."""
    deadline = time.monotonic() + seconds
    while True:
        if window_rotation(guest) == rotation:
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.5)


@dataclasses.dataclass
class BootLine:
    """One `n=boot` answer of the helper's start: its text, and the display as it was read just after the line was first seen
    (None for a line that was not seen as it appeared or whose display read failed: the line is unverified, and no later
    reading stands in for it)."""

    text: str
    observed: Observed | None


class BootWatch:
    """Reads the helper's answer property from the moment a guest's adb exists until the start is settled, and keeps each
    distinct `n=boot` line with the display as it was right then. The helper may answer at both boot broadcasts, and the
    property keeps only the last, so a run that reads it after the start sees one answer of two."""

    def __init__(self) -> None:
        self.lines: list[BootLine] = []
        self.stopped = threading.Event()
        self.thread: threading.Thread | None = None

    def start(self, guest: "base.Guest") -> None:
        self.thread = threading.Thread(target=self.run, args=(guest,), daemon=True)
        self.thread.start()

    def poll(self, guest: "base.Guest") -> None:
        """One reading: a new boot line is recorded with a read of the display."""
        text = guest.shell(f"getprop {ANSWER}").strip()
        answer = parse_answer(text)
        if (
            answer is None
            or answer["id"] != "boot"
            or any(line.text == text for line in self.lines)
        ):
            return
        try:
            observed: Observed | None = display_state(guest)
        except (Failure, subprocess.TimeoutExpired, OSError):
            observed = None
        self.lines.append(BootLine(text, observed))

    def run(self, guest: "base.Guest") -> None:
        while not self.stopped.is_set():
            try:
                self.poll(guest)
            except (Failure, subprocess.TimeoutExpired, OSError):
                pass  # the guest is not there yet
            self.stopped.wait(BOOT_WATCH_INTERVAL)

    def finish(self) -> None:
        self.stopped.set()
        if self.thread is not None:
            self.thread.join(BOOT_WATCH_JOIN_SECONDS)


@dataclasses.dataclass
class Run:
    options: argparse.Namespace
    adb: str
    private: pathlib.Path
    fixture: Fixture
    display: Display
    instance: pathlib.Path
    guest: "base.Guest"
    edges: Edges
    notes: list[str] = dataclasses.field(default_factory=list)
    shape_in_force: Shape | None = None
    # What was read of the helper's answers while the guest last started (restart sets it).
    boot_watch: "BootWatch | None" = None
    # The value the host states at every boot of the run's present part (the product passes it at every start but recovery's);
    # None for a start that is told nothing, which is what a restart does unless a check sets this.
    boot_value: str | None = None

    def note(self, text: str) -> None:
        self.notes.append(text)
        print(text)


def start_guest(
    options: argparse.Namespace,
    adb: str,
    private: pathlib.Path,
    display: Display,
    instance: pathlib.Path,
    fresh: bool,
    settle: bool = True,
    watch: "BootWatch | None" = None,
    edges_value: str | None = None,
    safe_mode: bool = False,
    boot_mode: str | None = None,
    *,
    replacement_boot: bool = False,
) -> "base.Guest":
    """base.start_guest at the display's size and density, on the given instance (the same one again for a restart).
    With `settle` false the guest is returned the moment `sys.boot_completed` shows, as a host that keys on it sees it. A
    `watch` reads the helper's answers from the moment the guest's adb exists. `edges_value` is the shape the host states at
    this boot (the launcher's --android-display-edges), `safe_mode` starts Android's safe mode, and `boot_mode` "recovery"
    starts recovery, which never reaches `sys.boot_completed` and is returned once its adb answers."""
    boot_options = boot_android.parse_arguments(
        [
            *(["--release", str(options.release)] if options.release else []),
            *(["--emulator", str(options.emulator)] if options.emulator else []),
            "--instance",
            str(instance),
            "--adb-port",
            str(options.adb_port),
            "--cpus",
            str(options.cpus),
            "--memory",
            options.memory,
            "--width",
            str(display.width),
            "--height",
            str(display.height),
            "--dpi",
            str(display.dpi),
            "--display",
            "offscreen",
            "--audio-output",
            "null",
            "--engine",
            "gadgets",
            *(["--display-edges", edges_value] if edges_value else []),
            *(["--safe-mode"] if safe_mode else []),
            *(["--boot-mode", boot_mode] if boot_mode else []),
            f"--launcher-argument={base.console_argument(private)}",
        ]
    )
    emulator = boot_android.resolve_executable(boot_options.emulator)
    release = boot_android.release_path(boot_options.release)
    identity = boot_android.android_instance.read_release(release)
    decision = boot_android.plan_start(boot_options, identity, instance)
    boot_android.android_instance.apply(instance, identity, decision)
    command = boot_android.emulator_command(
        boot_options,
        release,
        instance / boot_android.android_instance.DATA_DISK,
        emulator,
        boot_android.data_capacity(boot_options, identity),
    )
    log = private / f"emulator-{int(time.time())}.log"
    activity = private / "video.log"
    environment = {
        **os.environ,
        "UML_VIDEO_ACTIVITY_LOG": str(activity),
        "TMPDIR": str(private),
        "PYTHONDONTWRITEBYTECODE": "1",
    }
    with log.open("wb") as stream:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=stream,
            start_new_session=True,
            env=environment,
        )
    serial = f"127.0.0.1:{options.adb_port}"
    try:
        console = base.Console(private)
        guest = base.Guest(adb, serial, process, log, activity, console)
        if watch is not None:
            watch.start(guest)
        try:
            boot_android.wait_for_adb(adb, serial, process, options.boot_timeout)
        except boot_android.LauncherError:
            if replacement_boot:
                sample_launcher(process, log.with_suffix(".sample.txt"))
            raise
        if boot_mode == "recovery":
            return guest
        if not boot_android.wait_for_boot_completed(adb, serial, process, options.boot_timeout):
            if replacement_boot:
                sample_launcher(process, log.with_suffix(".sample.txt"))
            raise Failure("Android did not reach sys.boot_completed")
        boot_android.android_instance.booted(instance, identity)
        if fresh:
            boot_android.provision_guest(adb, serial)
        if settle:
            time.sleep(base.SETTLE_SECONDS)
    except BaseException:
        if watch is not None:
            watch.finish()
        boot_android.disconnect_adb(adb, serial)
        boot_android.stop_guest(process)
        raise
    return guest


def stop(guest: "base.Guest", at: float | None = None) -> float | None:
    """Stops the guest. With `at` (a time of time.monotonic()) the emulator is signalled at that time and before anything else,
    the adb client's disconnect included, and the time of the signal is returned; the product stops the machine so, and a
    stop that waited for a disconnect first is later than the one that was asked for."""
    signalled = None
    if at is not None:
        wait = at - time.monotonic()
        if wait > 0:
            time.sleep(wait)
        boot_android.signal_guest(guest.process, signal.SIGINT)
        signalled = time.monotonic()
        boot_android.disconnect_adb(guest.adb, guest.serial)
        try:
            guest.process.wait(timeout=boot_android.GUEST_STOP_STAGES[0][1])
        except subprocess.TimeoutExpired:
            pass
    else:
        boot_android.disconnect_adb(guest.adb, guest.serial)
    boot_android.stop_guest(guest.process)
    return signalled


def restart(run: Run, settle: bool = True, stop_at: float | None = None) -> float | None:
    """A reboot of the guest on the same data disk: what lasts one boot is cleared, what persists is kept. With `stop_at` the
    machine is stopped at that time (see `stop`) and the time of the signal is returned. The helper's answers of the new start
    are read from its first moment (`run.boot_watch`)."""
    signalled = stop(run.guest, stop_at)
    watch = BootWatch()
    try:
        run.guest = start_guest(
            run.options,
            run.adb,
            run.private,
            run.display,
            run.instance,
            fresh=False,
            settle=settle,
            watch=watch,
            edges_value=getattr(run, "boot_value", None),
            replacement_boot=True,
        )
    finally:
        watch.finish()
    run.boot_watch = watch
    run.edges.guest = run.guest
    run.edges.commit_times.clear()
    return signalled


# ---- the checks


def budget(run: Run, count: int) -> None:
    """A boot allows CHURN_CHANGES shape changes that verify in ten minutes: restart the guest (which clears them) when
    the next `count` would come within one of it, so that no check but the churn check meets `refused:busy`."""
    if len(run.edges.commit_times) + count > CHURN_CHANGES - 2:
        run.note("the boot's budget of shape changes is nearly used; restarting the guest")
        restart(run)


def display_shapes(run: Run) -> list[Shape]:
    shapes = [
        shape
        for shape in run.fixture.shapes
        if shape.display == run.display.name and shape.body != "off"
    ]
    if not shapes:
        raise Failure(f"the golden file has no shape for the display {run.display.name}")
    return shapes


def ensure_in_force(run: Run) -> Shape:
    """Puts the shape the later checks start from in force and returns it: the display's first shape, which the shapes
    check leaves in force, or applies when that check failed before it got there or a restart did not bring it back.
    A check that needs a shape in force calls this first, so that one failure does not become the next check's."""
    shape = run.shape_in_force or display_shapes(run)[0]
    budget(run, 1)
    answered = run.edges.apply(shape.body)
    if answered.state != "applied" or answered.digest != shape.digest:
        raise Failure(f"{shape.name} could not be put in force: answered {answered.line!r}")
    run.shape_in_force = shape
    return shape


def check_helper(run: Run) -> None:
    guest = run.guest
    path = guest.shell(f"pm path {PACKAGE}").strip()
    if not re.fullmatch(r"package:/system_ext/priv-app/\S+\.apk", path):
        raise Failure(
            f"the helper is installed at {path!r}, not as a privileged application under system_ext"
        )
    listed = guest.shell(f"cmd package list packages -U {PACKAGE}").strip()
    uid = re.search(r"uid:(\d+)", listed)
    if uid is None or int(uid.group(1)) < 10000:
        raise Failure(f"the helper has no uid of its own: {listed!r}")
    dump = guest.shell(f"dumpsys package {PACKAGE}", timeout=60)
    if "sharedUser" in dump and re.search(r"sharedUser=SharedUserSetting", dump):
        raise Failure("the helper shares a uid")
    if "PRIVILEGED" not in dump:
        raise Failure("the package dump does not mark the helper privileged")
    requested = re.search(r"requested permissions:\n((?:\s+[\w.]+(?:: \S+)?\n)+)", dump)
    names = (
        sorted(line.strip().split(":")[0] for line in requested.group(1).splitlines())
        if requested
        else []
    )
    if names != [
        "android.permission.CHANGE_OVERLAY_PACKAGES",
        "android.permission.RECEIVE_BOOT_COMPLETED",
    ]:
        raise Failure(f"the helper requests {names}, not its two permissions")
    if not re.search(r"android\.permission\.CHANGE_OVERLAY_PACKAGES: granted=true", dump):
        raise Failure("CHANGE_OVERLAY_PACKAGES is not granted to the helper")
    mine = re.search(r"signatures=PackageSignatures\{[^}]*signatures:\[([^\]]*)\]", dump)
    platform = re.search(
        r"signatures=PackageSignatures\{[^}]*signatures:\[([^\]]*)\]",
        guest.shell("dumpsys package android", timeout=60),
    )
    if mine is None or platform is None or mine.group(1) != platform.group(1):
        raise Failure("the helper is not signed with the platform's certificate")
    refused = guest.adb_run("shell", f"am startservice -n {PACKAGE}/.EdgesJobService", timeout=60)
    text = refused.stdout.decode(errors="replace")
    if "not exported" not in text and "Permission Denial" not in text and "Error" not in text:
        raise Failure(f"the shell can start the helper's job service: {text.strip()[-300:]}")
    run.note(
        "helper: privileged under system_ext, own uid, platform signature, two permissions, no shell start"
    )


def check_one_mode(run: Run) -> None:
    """The guest's display lists one mode, its current one, so the framework scales nothing (the helper relies on it;
    a display with more modes is scaled by the ratio of the current mode to the largest, which it handles only when
    they are proportional)."""
    sizes = parse_mode_sizes(run.guest.shell("dumpsys display", timeout=60))
    if sizes != {(run.display.width, run.display.height)}:
        raise Failure(
            f"the display lists the mode sizes {sorted(sizes)}, not the one {run.display.width}x"
            f"{run.display.height}"
        )
    run.note("display: one supported mode, the current one")


def check_boot_answer(run: Run) -> None:
    answer = parse_answer(run.edges.property())
    if answer is None or (answer["id"], answer["state"], answer["digest"]) != (
        "boot",
        "off",
        "off",
    ):
        raise Failure(
            f"after a fresh boot the answer is {run.edges.property()!r}, not 'n=boot s=off'"
        )
    run.note("boot answer: n=boot s=off")


CONTENT_JOBS = ("7301", "7302")
JOB_LINE = re.compile(r"^\s*JOB #u\d+a\d+/(\d+): \S+ " + re.escape(PACKAGE) + "/")


def helper_jobs(dump: str) -> dict[str, str]:
    """The blocks of the helper's jobs in the output of `dumpsys jobscheduler`, by job id. A block starts at a `JOB` line,
    whether or not the job has a namespace, so that the settings and the quota tables above them are no job's."""
    blocks = re.split(r"\n(?=\s*JOB )", dump)
    jobs = {}
    for block in blocks:
        match = JOB_LINE.match(block)
        if match is not None:
            jobs[match.group(1)] = block
    return jobs


def check_job(run: Run) -> None:
    jobs = helper_jobs(run.guest.shell("dumpsys jobscheduler", timeout=60))
    if not jobs:
        raise Failure("`dumpsys jobscheduler` shows no job of the helper")
    watching = [job for job in CONTENT_JOBS if job in jobs]
    if len(watching) != 1:
        raise Failure(
            f"the helper has the content jobs {watching}: exactly one of {CONTENT_JOBS} watches the key"
        )
    block = jobs[watching[0]]
    if KEY not in block or "CONTENT_TRIGGER" not in block:
        raise Failure(
            f"the helper's job {watching[0]} has no content trigger on {KEY}: {block[:600]}"
        )
    if re.search(r"[Pp]ersisted:\s*true|PERSISTED", block):
        raise Failure(
            "the helper's job is persisted: the system refuses a persisted job with a content trigger"
        )
    run.note(f"job: {watching[0]} scheduled with a content trigger, not persisted")


def check_process(run: Run) -> None:
    listing = run.guest.shell("ps -AZ", timeout=60)
    mine = [line for line in listing.splitlines() if PACKAGE in line]
    if not mine:
        raise Failure("the helper's process is not running after an apply")
    if not any(f"u:r:{DOMAIN}:" in line for line in mine):
        raise Failure(f"the helper's process is not in the domain {DOMAIN}: {mine[0]}")
    log = run.guest.shell(
        "logcat -d -b all | grep 'avc: *denied' | grep " + DOMAIN + " || true", timeout=60
    )
    if log.strip():
        raise Failure("a policy denial names the helper:\n" + log.strip()[-1500:])
    run.note(f"process: runs in {DOMAIN}, no denial names it")


def check_shapes(run: Run) -> None:
    shapes = [shape for shape in run.fixture.shapes if shape.display == run.display.name][
        : run.options.shapes
    ]
    if not shapes:
        raise Failure(f"the golden file has no shape for the display {run.display.name}")
    first = True
    for shape in shapes:
        budget(run, 1)
        answered = run.edges.apply(shape.body)
        # An off request is answered `off` and names `off`, not the digest of its body.
        wanted_state, wanted_digest = (
            ("off", "off") if shape.body == "off" else ("applied", shape.digest)
        )
        if answered.state != wanted_state or answered.digest != wanted_digest:
            raise Failure(
                f"{shape.name}: answered {answered.line!r}, not {wanted_state} with digest {wanted_digest}"
            )
        if answered.pending_seconds is not None and answered.pending_seconds > PENDING_SECONDS:
            raise Failure(f"{shape.name}: `pending` after {answered.pending_seconds:.1f} s")
        expected = expected_for(shape.body, run.display)
        observed = settles_to(run.guest, expected)
        if shape.cutout and shape.cutout not in observed.spec.replace("  ", " "):
            run.note(
                f"{shape.name}: the framework's cutoutSpec differs from the fixture's string: {observed.spec[:200]}"
            )
        run.note(
            f"shape {shape.name}: applied in {answered.final_seconds:.1f} s"
            + (
                f" (pending after {answered.pending_seconds:.1f} s)"
                if answered.pending_seconds
                else ""
            )
        )
        if first:
            first = False
            check_rotations(run, shape)
    run.shape_in_force = shapes[0]
    answered = run.edges.apply(shapes[0].body)
    if answered.state != "applied":
        raise Failure(f"the first shape again: {answered.line}")
    # An explicit off: answered off with the literal digest, and the display shows no cutout and no corners.
    off = run.edges.apply("off")
    if (off.state, off.digest) != ("off", "off") or any(overlays(run.guest).values()):
        raise Failure(f"off: answered {off.line!r} with overlays {overlays(run.guest)}")
    settles_to(run.guest, expected_for("off", run.display))
    again = run.edges.apply(shapes[0].body)
    if again.state != "applied":
        raise Failure(f"the first shape after off: {again.line}")


def check_rotations(run: Run, shape: Shape) -> None:
    """The display turns with a rotatable activity in front (the home screen of a phone may not), and the check fails
    when it does not turn: a skipped rotation is a rotation the helper was never tested at. The display device's line of
    `dumpsys display` does not follow the rotation, so what the display shows at the rotation is judged by the helper:
    a check of the shape in force is answered `applied` only when the display shows it as it is turned."""
    run.guest.shell("am start -W -a android.settings.SETTINGS", timeout=60)
    time.sleep(2)
    try:
        for rotation in (1, 3):
            run.guest.shell(f"wm user-rotation lock {rotation}")
            if not settle_rotation(run.guest, rotation):
                raise Failure(
                    f"rotation {rotation} did not take: the window manager has the display at "
                    f"{window_rotation(run.guest)}"
                )
            checked = run.edges.check(shape.body)
            if checked.state != "applied":
                raise Failure(
                    f"at rotation {rotation} a check of the shape in force answered {checked.line!r}"
                )
            run.note(
                f"rotation {rotation}: the display turned and the helper's check of the shape in force answered applied"
            )
    finally:
        run.guest.shell("wm user-rotation lock 0")
        settle_rotation(run.guest, 0)
        run.guest.shell("wm user-rotation free")
        run.guest.shell("input keyevent KEYCODE_HOME")
        time.sleep(2)


def check_negative(run: Run) -> None:
    shape = ensure_in_force(run)
    before_overlays, before_display = overlays(run.guest), display_state(run.guest)
    for name, line, answer in run.fixture.syntax:
        # The helper writes an answer only when it differs from the property, so a valid check between the vectors
        # moves the property off the last refusal and makes the next one a visible change.
        run.edges.check(shape.body)
        request_id = (parse_answer(answer) or {}).get("id")
        generation = (parse_answer(answer) or {}).get("generation")
        answered = run.edges.send_line(
            line,
            None if request_id in (None, "-") else request_id,
            None if generation in (None, "-") else int(generation),
        )
        if answered.line != answer:
            raise Failure(f"syntax vector {name}: answered {answered.line!r}, not {answer!r}")
    ranges = [item for item in run.fixture.ranges if item[1] == run.display.name]
    for name, _display, body, digest, state in ranges[:12]:
        answered = run.edges.apply(body)
        if (answered.state, answered.digest) != (state, digest):
            raise Failure(
                f"range vector {name}: answered {answered.line!r}, not {state} with digest {digest}"
            )
    if overlays(run.guest) != before_overlays or display_state(run.guest) != before_display:
        raise Failure("a refused request changed the overlays or the display")
    fabricate = run.guest.adb_run(
        "shell",
        "cmd overlay fabricate --target android --name shellprobe "
        "android:string/config_mainBuiltInDisplayCutout 0x03 'M 0,0 H 5 V 5 H 0 Z'",
        timeout=60,
    )
    text = fabricate.stdout.decode(errors="replace")
    if (
        fabricate.returncode == 0
        and "annot fabricate" not in text
        and "Non-root" not in text
        and "rror" not in text
    ):
        raise Failure(f"the shell can fabricate an overlay: {text.strip()[-300:]}")
    run.note(
        f"negative: {len(run.fixture.syntax)} syntax and {min(len(ranges), 12)} range refusals change nothing; "
        "the shell cannot fabricate"
    )


def check_disable_by_shell(run: Run) -> None:
    budget(run, 2)
    shape = ensure_in_force(run)
    for slot in overlays(run.guest):
        run.guest.shell(f"cmd overlay disable --user 0 {PACKAGE}:{slot}")
    if any(overlays(run.guest).values()):
        raise Failure("the shell's `cmd overlay disable` left a slot of the helper enabled")
    run.note("the shell's `cmd overlay disable` turns both slots off")
    repaired = run.edges.apply(shape.body)
    if repaired.state != "applied":
        raise Failure(f"the apply after the shell's disable answered {repaired.line!r}")


def check_duplicates_and_check(run: Run) -> None:
    # The shape is put in force here, after any restart the budget needs (the repair at the end is the second change):
    # what a restart brings back is the persistence check's to judge, and the duplicates are duplicates of what is
    # in force now.
    budget(run, 2)
    shape = ensure_in_force(run)
    before = overlays(run.guest)
    # 100 duplicate requests with fresh ids: each is answered `applied` without a commit.
    for _ in range(100):
        answered = run.edges.send("a", shape.body, count=False)
        if answered.state != "applied":
            raise Failure(f"a duplicate request answered {answered.line!r}")
    if overlays(run.guest) != before:
        raise Failure("100 duplicate requests changed which overlay of the helper is enabled")
    if answered.final_seconds > COMMIT_SPACING_SECONDS:
        raise Failure(f"a duplicate waited {answered.final_seconds:.1f} s: it committed")
    run.note("duplicates: 100 requests for the shape in force commit nothing")
    # The same id again, with the value of the key changed so that its observers are told: the helper has answered
    # that id, so it writes no `pending` and commits nothing, and its final answer stands.
    pendings = pending_lines(run.guest)
    final = run.edges.property()
    run.edges.notify_unchanged(UNCHANGED_NOTIFICATIONS)
    if pending_lines(run.guest) != pendings:
        raise Failure(
            "a notification that kept the answered id made the helper answer `pending` again"
        )
    if run.edges.property() != final or overlays(run.guest) != before:
        raise Failure(
            f"a notification that kept the answered id changed the answer ({run.edges.property()!r}) or the overlays"
        )
    run.note(
        f"duplicates: {UNCHANGED_NOTIFICATIONS} notifications that keep the answered id write nothing and commit nothing"
    )
    checked = run.edges.check(shape.body)
    if checked.state != "applied":
        raise Failure(f"a check of the shape in force answered {checked.line!r}")
    good = [slot for slot, enabled in overlays(run.guest).items() if enabled]
    if len(good) != 1:
        raise Failure(f"expected one enabled slot, found {good}")
    run.guest.shell(f"cmd overlay disable --user 0 {PACKAGE}:{good[0]}")
    lost = run.edges.check(shape.body)
    if lost.state != "lost":
        raise Failure(
            f"a check of a shape whose overlay was disabled answered {lost.line!r}, not lost"
        )
    if overlays(run.guest).get(good[0]):
        raise Failure("a check repaired the overlay: it must never commit")
    repaired = run.edges.apply(shape.body)
    if repaired.state != "applied" or not any(overlays(run.guest).values()):
        raise Failure(f"the next apply did not repair the overlay: {repaired.line}")
    run.note(
        "check: `lost` for a disabled overlay, no repair by a check, repaired by the next apply"
    )


def check_verification(run: Run) -> None:
    """A shape the same size as the previous one but shifted sideways is answered only once the display shows it."""
    if run.display.name != "phone":
        return
    budget(run, 2)
    left, right = (
        "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
        "top=3,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
    )
    run.edges.apply(left)
    answered = run.edges.apply(right)
    if answered.state != "applied":
        raise Failure(f"the shifted shape answered {answered.line!r}")
    observed = display_state(run.guest)
    problem = mismatch(expected_for(right, run.display), observed)
    if problem is not None:
        raise Failure(f"`applied` was answered while the display shows another shape: {problem}")
    run.note("verification: the shifted shape is answered after the display shows it")


def boot_without_changes(run: Run) -> None:
    """Starts the guest until a boot in which the helper has answered no request: the boot's budget of changes is then
    CHURN_CHANGES whatever ran before. A request an earlier check left unanswered is applied at the next boot, in the helper's
    budget and not in the runner's count; the boot after that one holds no such request."""
    for _ in range(2):
        restart(run)
        answer = parse_answer(run.edges.property())
        if pending_lines(run.guest) == 0 and answer is not None and answer["id"] == "boot":
            return
    raise Failure(
        f"the helper answered a request before the check began, in two boots in a row: {run.edges.property()!r}"
    )


def check_churn(run: Run) -> None:
    """Two shapes alternated every 6 s: commits at least 5 s apart, CHURN_CHANGES real changes verify (a trial counts its
    rollback, so the 12th is refused), and what is in force stays. The first shape is the one that is not in force. The
    check starts from a boot in which the helper has changed nothing, so that its count is the helper's."""
    if run.display.name != "phone":
        return
    boot_without_changes(run)
    shapes = [
        "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
        "top=3,28,189,73 bottom=322,68 rt=124 rb=124 pad=37",
    ]
    boot = parse_answer(run.edges.property())
    if boot is not None and boot["digest"] == digest_of(shapes[0]):
        shapes.reverse()
    states = []
    for number in range(CHURN_CHANGES + 2):
        started = time.monotonic()
        answered = run.edges.apply(shapes[number % 2])
        states.append(answered.state)
        if answered.state == "refused:busy":
            break
        time.sleep(max(0.0, 6.0 - (time.monotonic() - started)))
    problem = judge_churn(states, len(run.edges.commit_times))
    if problem is not None:
        raise Failure(f"the churn limit: {problem}")
    last = shapes[(CHURN_CHANGES - 1) % 2]
    settles_to(run.guest, expected_for(last, run.display))
    gaps = [b - a for a, b in zip(run.edges.commit_times, run.edges.commit_times[1:])]
    if any(gap < COMMIT_SPACING_SECONDS - 0.5 for gap in gaps):
        raise Failure(
            f"two commits were {min(gaps):.1f} s apart, under {COMMIT_SPACING_SECONDS:.0f} s"
        )
    run.note(
        f"churn: {CHURN_CHANGES} changes applied, the {CHURN_CHANGES + 1}th refused:busy and the last shape stays; "
        f"commits at least {min(gaps):.1f} s apart"
    )


# Seconds after `pending` that the helper is killed, one for each kill the check may make: a trial runs from about 0.8 s
# after the request to its answer, 1.7 s and more after it, so a kill 0.25 to 0.6 s after `pending` is inside it.
KILL_HOLDS = (0.25, 0.4, 0.6)
# The system marks a package whose process crashes twice within a minute as bad and starts it no more (`crashed quickly`),
# so crashes are this far apart; a request is written when the commit spacing has passed, with a second to spare, so that
# the helper starts its trial at once and the kill lands in it, not in the wait for the spacing.
CRASH_SPACING_SECONDS = 65.0
TRIAL_WINDOW_MARGIN_SECONDS = 1.0
# The stated bound of a death: the helper asks for a wake RECOVERY_MILLIS (8 s, EdgesEngine) after a run begins and takes it back when
# the run ends, so a request whose process died is answered by the process that wake starts, with no help from the job scheduler's
# restart of the job. The wake runs within a second of its time and the next process starts and settles the trial in seconds: a
# request that a kill landed in the trial of has its final answer within this long of the kill.
RECOVERY_ANSWER_SECONDS = 20.0


def has_su(guest: "base.Guest") -> bool:
    """Whether the build has a `su` that the shell can use: a debug build does, a user build does not."""
    result = guest.adb_run("shell", "su 0 id -u", timeout=30)
    return result.returncode == 0 and result.stdout.decode(errors="replace").strip() == "0"


def killer_command(root: bool, hold: float) -> str:
    """What runs in the guest: waits for `pending`, then the hold, then kills the helper's process: with `kill -9` as root,
    and as the shell with the activity manager's crash of the package, which ends the process the same way (its jobs
    stay, which `kill -9` also leaves, unlike a force stop)."""
    kill = f"kill -9 $(pidof {PACKAGE})" if root else f"cmd activity crash {PACKAGE}"
    script = f"while ! getprop {ANSWER} | grep -q pending; do :; done; sleep {hold}; {kill}"
    command = f"timeout 30 sh -c {shlex.quote(script)}"
    return f"su 0 {command}" if root else command


def wait_for_trial_window(run: Run, crashed_at: float | None) -> None:
    """Sleeps until a request starts its trial at once (the commit spacing since the last change has passed) and a crash now
    would not be the second of a minute (CRASH_SPACING_SECONDS after the last)."""
    ready = time.monotonic()
    if run.edges.commit_times:
        ready = max(
            ready, run.edges.commit_times[-1] + COMMIT_SPACING_SECONDS + TRIAL_WINDOW_MARGIN_SECONDS
        )
    if crashed_at is not None:
        ready = max(ready, crashed_at + CRASH_SPACING_SECONDS)
    wait = ready - time.monotonic()
    if wait > 0:
        time.sleep(wait)


def leave_no_request_unanswered(run: Run, base_body: str) -> None:
    """After a request the helper did not answer: the guest starts again, which clears what keeps the helper from running, and
    the base shape is requested, so that the request that is left is answered and the next check does not meet its leftover."""
    try:
        restart(run)
        run.edges.apply(base_body)
    except (Failure, subprocess.TimeoutExpired, OSError):
        pass


def check_kill_in_trial(run: Run) -> None:
    """The helper is killed a moment after `pending` shows, inside the trial of a request that came when the commit spacing had
    passed; the helper that its wake starts (the job scheduler's restart of the killed job is not relied on: it does not always
    come) restores the previous shape and quarantines the body, and answers the request that was killed with
    `refused:quarantined`, within RECOVERY_ANSWER_SECONDS of the kill. One kill proves it; a kill that missed the trial (the
    request was applied) is followed by another, at least CRASH_SPACING_SECONDS later, up to the number of KILL_HOLDS. Every
    request this check writes is answered."""
    if run.display.name != "phone":
        return
    restart(run)
    root = has_su(run.guest)
    method = (
        "`kill -9` as root"
        if root
        else "`cmd activity crash` as the shell, because this build has no su"
    )
    run.note(f"kill in a trial: the helper is killed with {method}")
    base_body = "top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"
    run.edges.apply(base_body)
    crashed_at: float | None = None
    last = ""
    began = time.monotonic()
    for attempt, hold in enumerate(KILL_HOLDS):
        wait_for_trial_window(run, crashed_at)
        body = f"top={attempt + 5},28,189,73 bottom=322,68 rt=124 rb=124 pad=37"
        killed: dict[str, float] = {}

        def kill(hold: float = hold, killed: dict[str, float] = killed) -> None:
            run.guest.adb_run("shell", killer_command(root, hold), timeout=60)
            killed["at"] = time.monotonic()

        killer = threading.Thread(target=kill, daemon=True)
        killer.start()
        request_id = run.edges.next_id()
        run.edges.generation += 1
        generation = run.edges.generation
        started = time.monotonic()
        run.edges.write(request_line(request_id, generation, "a", body))
        killer.join(timeout=40)
        crashed_at = killed.get("at", time.monotonic())
        try:
            # The helper is started again by the wake the dead run left with the job scheduler, finds the request still pending
            # and answers it, within the stated bound of the kill.
            answered = run.edges.wait(
                request_id, generation, started, crashed_at + RECOVERY_ANSWER_SECONDS - started
            )
        except Failure as problem:
            leave_no_request_unanswered(run, base_body)
            raise Failure(
                f"kill {attempt + 1}: the request that was killed was not answered within {RECOVERY_ANSWER_SECONDS:g} s "
                f"of the kill, by the wake the helper left for it (no answer): {problem}"
            ) from problem
        if answered.state == "refused:quarantined":
            settles_to(run.guest, expected_for(base_body, run.display))
            slots = overlays(run.guest)
            kills = attempt + 1
            after = (
                answered.seen_at if answered.seen_at is not None else time.monotonic()
            ) - crashed_at
            run.note(
                f"kill in a trial ({kills} kill{'s' if kills != 1 else ''}): quarantined, the previous shape is back "
                f"(answered {after:.1f} s after the kill, bound {RECOVERY_ANSWER_SECONDS:g} s; "
                f"{sum(slots.values())} slot enabled, {time.monotonic() - began:.0f} s from the base shape)"
            )
            return
        last = answered.line
        if answered.state == "applied":
            run.edges.commit_times.append(time.monotonic())
    raise Failure(
        f"{len(KILL_HOLDS)} kills, at least {CRASH_SPACING_SECONDS:.0f} s apart, did not land inside a trial and end in "
        f"refused:quarantined (the last request was answered {last!r})"
    )


def check_users(run: Run) -> None:
    current = run.guest.shell("am get-current-user").strip()
    if current != "0":
        raise Failure(f"`am get-current-user` prints {current!r}, not 0")
    users = parse_users(run.guest.shell("pm list users"))
    if [number for number, _running in users] != [0] or sum(
        1 for _n, running in users if running
    ) != 1:
        raise Failure(f"`pm list users` shows {users}, not one running system user")
    created = run.guest.shell("pm create-user probe").strip()
    match = re.search(r"id (\d+)", created)
    if match is None:
        run.note(
            f"users: the formats are as the host reads them ({created!r} could not make a second user)"
        )
        return
    try:
        run.guest.shell(f"am start-user -w {match.group(1)}", timeout=120)
        running = [number for number, up in parse_users(run.guest.shell("pm list users")) if up]
        if sorted(running) != [0, int(match.group(1))]:
            raise Failure(f"with a second user started, `pm list users` shows {running} running")
    finally:
        run.guest.shell(f"am stop-user -w -f {match.group(1)}", timeout=120)
        run.guest.shell(f"pm remove-user {match.group(1)}", timeout=120)
    run.note(
        "users: `am get-current-user` and `pm list users` formats pinned, with a second user running"
    )


def check_persistence(run: Run) -> None:
    """What a restart keeps. The host states the shape at every boot (the launcher passes it), and the framework's step at boot
    puts it in force or turns both slots off, so a restart that is told nothing is off, and one told the shape is that shape,
    even after a run that committed another: the value wins. The key still holds the previous boot's request, which a
    notification must not take for a new one, and the host's first request, which asks for the shape in force, only verifies."""
    shape = run.shape_in_force or display_shapes(run)[0]
    # The churn check leaves the boot's budget spent, so this check has its own: a fresh boot, then its request.
    budget(run, 1)
    applied = run.edges.apply(shape.body)
    digest = applied.digest
    # The overlay's files are written back first, so that this check is about the helper's state across a restart and
    # not about the writeback; the hard-stop check below is about that.
    run.guest.shell("sync", timeout=120)
    restart(run)
    answer = boot_answer_at_start(run)
    if answer["state"] != "off" or any(overlays(run.guest).values()):
        raise Failure(
            f"after a restart that was told nothing the answer is {run.edges.property()!r} and the slots are "
            f"{overlays(run.guest)}, not n=boot s=off with both disabled"
        )
    settles_to(run.guest, expected_for("off", run.display))
    run.note(
        "persistence: a restart that is told nothing answers n=boot s=off, both slots disabled, no shape shown"
    )
    run.boot_value = edges_boot.boot_form(shape.body, run.display.width, run.display.height)
    try:
        restart(run)
        answer = boot_answer_at_start(run)
        if answer["state"] != "applied" or answer["digest"] != digest:
            raise Failure(
                f"after a restart that was told the shape the answer is {run.edges.property()!r}, not "
                f"n=boot s=applied d={digest}"
            )
        settles_to(run.guest, expected_for(shape.body, run.display))
        # The key still holds the request of the previous boot. A notification that keeps its id is not a new request: the
        # helper writes no `pending`, commits nothing and leaves the boot answer alone.
        kept = overlays(run.guest)
        before = run.edges.property()
        run.edges.last = (applied.request_id, applied.generation, shape.body)
        run.edges.notify_unchanged(3)
        if (
            pending_lines(run.guest) != 0
            or run.edges.property() != before
            or overlays(run.guest) != kept
        ):
            raise Failure(
                f"a notification after the restart that kept the previous boot's id was taken as a request: "
                f"{run.edges.property()!r}"
            )
        run.note(
            "persistence: a notification that keeps the previous boot's id writes no `pending` and commits nothing"
        )
        # The host's first request asks for the shape that the boot's step put in force: it is verified and nothing changes.
        again = run.edges.send("a", shape.body, count=False)
        if again.state != "applied" or again.digest != digest or overlays(run.guest) != kept:
            raise Failure(
                f"the host's own request after a restart that was told the shape answered {again.line!r} and the "
                f"slots went from {kept} to {overlays(run.guest)}: it must only verify"
            )
        run.note(
            "persistence: after a restart that was told the shape n=boot s=applied with its digest, the cutout in force "
            "from boot, and the host's first request changes no slot"
        )
        # A run that committed another shape and then restarts with the value comes back with the value's shape.
        other = next((item for item in display_shapes(run) if item.body != shape.body), None)
        if other is not None:
            budget(run, 1)
            changed = run.edges.apply(other.body)
            if changed.state != "applied" or changed.digest != other.digest:
                raise Failure(f"{other.name} was answered {changed.line!r} before the restart")
            run.guest.shell("sync", timeout=120)
            restart(run)
            answer = boot_answer_at_start(run)
            if answer["state"] != "applied" or answer["digest"] != digest:
                raise Failure(
                    f"after a restart that was told {shape.name}, following a run that committed {other.name}, the "
                    f"answer is {run.edges.property()!r}, not n=boot s=applied d={digest}"
                )
            settles_to(run.guest, expected_for(shape.body, run.display))
            run.note(
                f"persistence: told {shape.name} after a run that committed {other.name}, the boot has {shape.name}"
            )
    finally:
        run.boot_value = None
    run.shape_in_force = shape


def boot_answer_at_start(run: Run, seconds: float = 30.0) -> dict[str, str]:
    """The `n=boot` answer of this start: the property is empty when the machine starts, and the helper writes its
    boot answer at the boot broadcasts, after it has read the display."""
    deadline = time.monotonic() + seconds
    while True:
        answer = parse_answer(run.edges.property())
        if answer is not None and answer["id"] == "boot":
            return answer
        if time.monotonic() >= deadline:
            raise Failure(
                f"no boot answer within {seconds:.0f} s of the start: {run.edges.property()!r}"
            )
        time.sleep(1.0)


BOOT_LOG_LINE = re.compile(r"v=1 n=boot g=\S+ d=\S+ s=\S+")


def boot_lines_in(log: str) -> list[str]:
    """Every `n=boot` answer the helper logged, in order, from `logcat -d -s KernariumEdges` (it logs each answer it writes)."""
    return BOOT_LOG_LINE.findall(log)


def boot_hints(run: Run) -> list[BootLine]:
    """Every distinct `n=boot` answer of this start: those the watch read as they appeared, then those only the helper's log
    has, then the property's last one if neither had it."""
    lines = list(run.boot_watch.lines) if run.boot_watch is not None else []
    known = {line.text for line in lines}
    for text in boot_lines_in(run.guest.shell("logcat -d -s KernariumEdges", timeout=60)) + [
        run.edges.property()
    ]:
        if text not in known and parse_answer(text) is not None:
            known.add(text)
            lines.append(BootLine(text, None))
    return lines


def judge_boot_lines(lines: list[BootLine], expected: Expected, digest: str) -> list[str]:
    """What is wrong with the boot answers of one start: each is judged against the display as it was when the answer was
    first seen. An answer with no such observation (the watch missed it, or the read of the display failed) is unverified and
    a failure: the display after the start is not what the answer was about. An answer that said `applied` for an empty
    display and was replaced by a truthful `lost` is a failure all the same."""
    problems = []
    for number, line in enumerate(lines, 1):
        answer = parse_answer(line.text)
        if answer is None or answer["id"] != "boot":
            problems.append(f"boot answer {number} is not an n=boot line: {line.text!r}")
            continue
        if line.observed is None:
            problems.append(
                f"boot answer {number} ({line.text!r}): unverified, the display was not read as the answer appeared"
            )
            continue
        problem = boot_agreement_problem(answer, digest, mismatch(expected, line.observed) is None)
        if problem is not None:
            problems.append(
                f"boot answer {number} ({line.text!r}): {problem} (the display as it was when the answer appeared)"
            )
    return problems


def survival_problem(lines: list[BootLine]) -> str | None:
    """On an image whose overlay writer syncs the files of a fabricated overlay (a topic of route p0007, Idmap2Service) the
    shape survives a stop a second after the change: every boot answer of the start is `applied`. A `lost` answer, even one
    that a later `applied` followed, or no answer at all, is a shape that did not."""
    states = [(parse_answer(line.text) or {}).get("state") for line in lines]
    if lines and all(state == "applied" for state in states):
        return None
    return (
        f"the shape did not survive the stop (boot answers {[line.text for line in lines]!r}); an image whose overlay writer "
        "syncs the files of a fabricated overlay keeps it, so the overlay writer did not sync them"
    )


def repair_problem(boot_state: str, before: tuple[str, ...], after: tuple[str, ...]) -> str | None:
    """The request for the shape after a boot that said `applied` commits nothing: the display shows the shape, so the helper
    finds it in force and the enabled slot stays. A request that moved it installed a shape the helper had called applied."""
    if boot_state == "applied" and before != after:
        return (
            f"the boot answered applied and the request for the shape then changed the enabled slots from {before} to "
            f"{after}: the helper installed a shape that was in force"
        )
    return None


def hard_stop_shape(shapes: list[Shape], trial: int, in_force: str | None) -> tuple[Shape, bool]:
    """The shape the `trial`-th stop follows (the display's shapes in turn, each other than the one in force) and whether the
    request must come from off: a display whose golden file has one body only has no other, so the one in force is put out
    first and applied again, which writes its files."""
    turn = trial % len(shapes)
    for shape in shapes[turn:] + shapes[:turn]:
        if shape.body != in_force:
            return shape, False
    return shapes[turn], True


def check_boot_after_hard_stop(run: Run) -> None:
    """The machine is stopped hard HARD_STOP_SECONDS after the answer `applied` was seen (the product stops it so, and the
    time is counted from the answer, not from what the runner did after it), which can leave the overlay's files empty at the
    next start with the overlay manager still listing it enabled. Every boot answer of the start (the helper answers at
    both boot broadcasts, and the property keeps the last) is judged against the display as it was when that answer
    appeared: `applied` for the shape the display shows, `lost` for a display that does not; an answer whose display was not
    read then is unverified and fails the check. A check after a `lost` answers
    `lost`, and the request that follows puts the shape in force again. Whether the files are lost is up to the writeback,
    so each stop is judged by what it left, and the run does not fail for a stop that left everything intact; it fails for a
    stop signal that came more than HARD_STOP_TOLERANCE_SECONDS later than it was timed to, which no longer tests the window."""
    shapes = display_shapes(run)
    losses = 0
    delays: list[float] = []
    for trial in range(run.options.hard_stops):
        shape, from_off = hard_stop_shape(
            shapes, trial, run.shape_in_force.body if run.shape_in_force else None
        )
        if from_off:
            budget(run, 2)
            put_out = run.edges.apply("off")
            if put_out.state != "off":
                raise Failure(f"off was answered {put_out.line!r} before the stop on {shape.name}")
            run.shape_in_force = None
        else:
            budget(run, 1)
        # No query between the answer and the stop: the stop is timed from the moment the answer is seen.
        applied = run.edges.send("a", shape.body, count=False)
        if applied.state != "applied" or applied.digest != shape.digest:
            raise Failure(f"{shape.name} was answered {applied.line!r}, not applied")
        run.shape_in_force = shape
        seen = applied.seen_at if applied.seen_at is not None else time.monotonic()
        # The host states the shape at every boot: the next start is told the shape that was applied, and the framework's step
        # at that boot writes the overlay again, so that files a stop left empty are replaced before anything reads them.
        run.boot_value = edges_boot.boot_form(shape.body, run.display.width, run.display.height)
        signalled = restart(run, stop_at=seen + HARD_STOP_SECONDS)
        delay = (signalled if signalled is not None else time.monotonic()) - seen
        delays.append(delay)
        if not HARD_STOP_SECONDS <= delay <= HARD_STOP_SECONDS + HARD_STOP_TOLERANCE_SECONDS:
            raise Failure(
                f"stop {trial + 1} on {shape.name}: the signal came {delay:.2f} s after the applied answer was seen, "
                f"not {HARD_STOP_SECONDS:g} s to {HARD_STOP_SECONDS + HARD_STOP_TOLERANCE_SECONDS:g} s"
            )
        answer = boot_answer_at_start(run)
        expected = expected_for(shape.body, run.display)
        lines = boot_hints(run)
        problems = judge_boot_lines(lines, expected, shape.digest)
        if problems:
            raise Failure(
                f"after a hard stop {delay:.2f} s after {shape.name}: "
                + "; ".join(problems)
                + f" ({run.edges.property()!r})"
            )
        if run.options.shape_survives_hard_stop:
            lost_shape = survival_problem(lines)
            if lost_shape is not None:
                raise Failure(f"after a hard stop {delay:.2f} s after {shape.name}: {lost_shape}")
        run.note(
            f"hard stop {trial + 1} ({shape.name}): signal {delay:.2f} s after the applied answer; boot answer "
            f"{answer['state']}"
        )
        losses += answer["state"] == "lost"
        if answer["state"] == "lost":
            # A check says the same, reads only, and the request repairs.
            checked = run.edges.check(shape.body)
            if checked.state != "lost":
                raise Failure(f"a check after a boot that said lost answered {checked.line!r}")
        slots_before = run.edges.enabled_slots() if answer["state"] == "applied" else ()
        repaired = run.edges.apply(shape.body)
        if repaired.state != "applied" or repaired.digest != shape.digest:
            raise Failure(
                f"the request after a boot that said {answer['state']} answered {repaired.line!r}"
            )
        if answer["state"] == "applied":
            unneeded = repair_problem("applied", slots_before, run.edges.enabled_slots())
            if unneeded is not None:
                raise Failure(f"after a hard stop {delay:.2f} s after {shape.name}: {unneeded}")
        settles_to(run.guest, expected)
    run.boot_value = None
    survived = "; the shape survived each stop" if run.options.shape_survives_hard_stop else ""
    run.note(
        f"hard stop: {run.options.hard_stops} stops {HARD_STOP_SECONDS:g} s after an applied shape (signals "
        f"{min(delays):.2f} to {max(delays):.2f} s after the answer); every boot answer and the display agreed each "
        f"time ({losses} lost, {run.options.hard_stops - losses} applied){survived}"
    )


# Battery saver as the shell turns it on: no source of power (the system turns saver off while it charges) and the setting.
SAVER_ON_COMMANDS = ("cmd battery unplug", "settings put global low_power 1")
SAVER_OFF_COMMANDS = ("settings put global low_power 0", "cmd battery reset")
SAVER_SETTLE_SECONDS = 20.0
# After `am make-uid-idle` the job scheduler needs a moment to restrict the helper's jobs, as it does when the uid goes idle
# a minute after its last work.
SAVER_IDLE_SECONDS = 3.0


def parse_saver_state(setting: str, battery: str) -> bool:
    """Whether battery saver is on: the setting says so and `dumpsys battery` shows no source of power."""
    powered = re.findall(r"(?:AC|USB|Wireless|Dock) powered:\s*(true|false)", battery)
    return setting.strip() == "1" and bool(powered) and all(value == "false" for value in powered)


def saver_is_on(guest: "base.Guest") -> bool:
    return parse_saver_state(
        guest.shell("settings get global low_power"), guest.shell("dumpsys battery", timeout=60)
    )


def wait_for_saver(guest: "base.Guest", on: bool, seconds: float = SAVER_SETTLE_SECONDS) -> bool:
    """Waits up to `seconds` for battery saver to be on (or off); whether it is."""
    deadline = time.monotonic() + seconds
    while True:
        if saver_is_on(guest) == on:
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(1.0)


def exemption_problem(whitelist: str) -> str | None:
    """The helper is in the system power-save whitelist, as SystemConfig fills it from an allow-in-power-save entry
    (`cmd deviceidle whitelist` prints `system,<package>,<uid>` for it)."""
    if re.search(rf"^system,{re.escape(PACKAGE)},\d+$", whitelist, re.MULTILINE):
        return None
    return (
        f"{PACKAGE} is not in the system power-save whitelist (`cmd deviceidle whitelist`): the image has no allow-in-power-save "
        "entry for it, or SystemConfig did not read it"
    )


def saver_answer_problem(answered: Answered, state: str, digest: str) -> str | None:
    """A request under battery saver is answered as it is without it: `pending` within PENDING_SECONDS and the final answer
    within FINAL_SECONDS, which is the answer the request asked for."""
    if answered.state != state or (state == "applied" and answered.digest != digest):
        return f"answered {answered.line!r}, not {state}" + (
            f" with digest {digest}" if state == "applied" else ""
        )
    if answered.pending_seconds is not None and answered.pending_seconds > PENDING_SECONDS:
        return f"`pending` after {answered.pending_seconds:.1f} s, not within {PENDING_SECONDS:g} s"
    if answered.final_seconds > FINAL_SECONDS:
        return f"answered after {answered.final_seconds:.1f} s, not within {FINAL_SECONDS:g} s"
    return None


def check_battery_saver(run: Run) -> None:
    """Battery saver defers a background application's jobs, and the job that takes a request of the host is one: without an
    exemption a request would wait until saver ends (no answer in 45 s on an image that lacked it). The helper's package is
    exempt (an allow-in-power-save entry of its own in the system_ext sysconfig, which puts the package in the system power-save
    whitelist), so with saver on a request is answered in the normal time: an apply of another shape (a display with one body
    asks for the one in force again) and then a check, the helper's uid made idle before each. Two requests, because the job
    that is scheduled when saver turns on is not yet restricted and answers the first; the job that its run schedules under
    saver answers the second only when the package is exempt (on an image without the exemption the second gets no answer).
    Saver is turned off again, and the power source put back, whatever the answers were."""
    guest = run.guest

    def idle() -> None:
        """The helper's uid is idle, as it is a minute after its last work: saver restricts the jobs of an idle app alone."""
        guest.shell(f"am make-uid-idle {PACKAGE}")
        time.sleep(SAVER_IDLE_SECONDS)

    problem = exemption_problem(guest.shell("cmd deviceidle whitelist", timeout=60))
    if problem is not None:
        raise Failure(problem)
    ensure_in_force(run)
    others = (
        [item for item in display_shapes(run) if item.body != run.shape_in_force.body]
        if run.shape_in_force
        else []
    )
    for command in SAVER_ON_COMMANDS:
        guest.shell(command)
    steps = []
    try:
        if not wait_for_saver(guest, True):
            raise Failure(
                "battery saver did not turn on: the setting and the power source never agreed within "
                f"{SAVER_SETTLE_SECONDS:g} s"
            )
        try:
            if others:
                budget(run, 1)
                target = others[0]
                idle()
                answered = run.edges.apply(target.body)
                problem = saver_answer_problem(answered, "applied", target.digest)
                if problem is not None:
                    raise Failure(f"the apply of {target.name} with battery saver on: {problem}")
                run.shape_in_force = target
                steps.append(
                    f"apply {target.name} answered in {answered.final_seconds:.1f} s (pending "
                    f"{'-' if answered.pending_seconds is None else f'{answered.pending_seconds:.1f} s'})"
                )
            held = run.shape_in_force
            assert held is not None
            idle()
            answered = run.edges.check(held.body)
            problem = saver_answer_problem(answered, "applied", held.digest)
            if problem is not None:
                raise Failure(f"the check of {held.name} with battery saver on: {problem}")
            steps.append(f"check answered in {answered.final_seconds:.1f} s")
        except Failure as failure:
            if "no final answer" in str(failure):
                raise Failure(
                    f"with battery saver on a request got no answer: {failure}; the helper's jobs are deferred despite "
                    "its allow-in-power-save entry"
                ) from failure
            raise
    finally:
        for command in SAVER_OFF_COMMANDS:
            try:
                guest.shell(command)
            except (Failure, subprocess.TimeoutExpired, OSError):
                pass
    if not wait_for_saver(guest, False):
        raise Failure("battery saver did not turn off again")
    if run.shape_in_force is not None:
        settles_to(run.guest, expected_for(run.shape_in_force.body, run.display))
    run.note("battery saver: on, " + "; ".join(steps) + "; saver off again")


def boot_request_shape(fixture: Fixture, display: Display, in_force: str | None) -> Shape:
    """The shape the request written at boot completion carries: one of the display's own rows of the golden file, so
    that it is legal on any display the runner boots, and preferably not the one in force, so that it commits."""
    shapes = [
        shape for shape in fixture.shapes if shape.display == display.name and shape.body != "off"
    ]
    if not shapes:
        raise Failure(f"the golden file has no shape to apply for the display {display.name}")
    return next((shape for shape in shapes if shape.body != in_force), shapes[0])


def check_first_request_at_boot(run: Run) -> None:
    """The first request is written the moment `sys.boot_completed` shows, as a host that keys on it writes it: the
    helper is a cold process behind every other boot receiver, and the request must be answered all the same."""
    restart(run, settle=False)
    shape = boot_request_shape(
        run.fixture, run.display, run.shape_in_force.body if run.shape_in_force else None
    )
    started = time.monotonic()
    answered = run.edges.send("a", shape.body, seconds=60)
    if answered.state != "applied" or answered.digest != shape.digest:
        raise Failure(
            f"a request written at boot completion answered {answered.line!r}, not applied with digest {shape.digest}"
        )
    settles_to(run.guest, expected_for(shape.body, run.display))
    run.note(
        f"first request ({shape.name}): written at sys.boot_completed, answered {answered.state} after "
        f"{time.monotonic() - started:.1f} s (pending after "
        f"{'-' if answered.pending_seconds is None else f'{answered.pending_seconds:.1f} s'})"
    )


def probe_run(run: Run, specs: list[tuple[str, int, int]]) -> list[dict[str, str | None]]:
    dex = run.private / "edgesprobe.dex"
    dex.write_bytes(edges_probe_dex.build_dex())
    pushed = run.guest.adb_run("push", str(dex), f"{GUEST_DIRECTORY}/edgesprobe.dex", timeout=60)
    if pushed.returncode != 0:
        raise Failure(f"push of the probe failed: {pushed.stdout.decode(errors='replace')[-300:]}")
    arguments = " ".join(
        shlex.quote(item)
        for spec, width, height in specs
        for item in (spec, str(width), str(height))
    )
    out = f"{GUEST_DIRECTORY}/edgesprobe.out"
    run.guest.shell(f"rm -f {out}")
    result = run.guest.adb_run(
        "shell",
        f"CLASSPATH={GUEST_DIRECTORY}/edgesprobe.dex app_process /system/bin {PROBE_CLASS} {out} {arguments}; "
        "echo rc=$?",
        timeout=120,
    )
    text = result.stdout.decode(errors="replace")
    if "rc=0" not in text:
        raise Failure(f"the parser probe failed: {text.strip()[-600:]}")
    return parse_probe_output(run.guest.shell(f"cat {out}"))


def check_parser(run: Run) -> None:
    """Every cutout string of the golden file reads to the bounds the model gives; malformed ones read as no cutout."""
    cases = [
        (shape, run.fixture.displays[shape.display]) for shape in run.fixture.shapes if shape.cutout
    ]
    rows = probe_run(
        run, [(shape.cutout, display.width, display.height) for shape, display in cases]
    )
    if len(rows) != len(cases):
        raise Failure(f"the parser probe answered {len(rows)} lines for {len(cases)} strings")
    for (shape, display), row in zip(cases, rows):
        expected = expected_for(shape.body, display)
        have = [row[letter] for letter in "LTRB"]
        for edge, text in enumerate(have):
            wanted = expected.bounds[edge]
            rect = rect_of(text) if text else None
            if (wanted is None) != (rect is None):
                raise Failure(f"{shape.name}: the parser read {have} for bounds {expected.bounds}")
            if (
                wanted is not None
                and rect is not None
                and (
                    rect[0] > wanted[0]
                    or rect[1] > wanted[1]
                    or rect[2] < wanted[2]
                    or rect[3] < wanted[3]
                    or wanted[0] - rect[0] > TOLERANCE
                    or wanted[1] - rect[1] > TOLERANCE
                    or rect[2] - wanted[2] > TOLERANCE
                    or rect[3] - wanted[3] > TOLERANCE
                )
            ):
                raise Failure(f"{shape.name}: the parser read {rect} for the required {wanted}")
    run.note(f"parser: {len(cases)} strings of the golden file read to the bounds the model gives")
    # An unpatched framework throws here, which fails the probe; the p0007 topic reads each rejected string as no cutout.
    display = run.display
    trimmed = tuple(without_bare_command(spec) for spec in BARE_COMMAND_SPECS)
    shortened = tuple(without_last_piece(spec) for spec in SHORT_PIECE_SPECS)
    strings = NO_CUTOUT_SPECS + BARE_COMMAND_SPECS + trimmed + SHORT_PIECE_SPECS + shortened
    try:
        rows = probe_run(run, [(spec, display.width, display.height) for spec in strings])
    except Failure as problem:
        raise Failure(
            "a string the path parser rejects stops the framework's parser; an unpatched framework (r29) throws "
            f"IllegalArgumentException here and the p0007 topic reads it as no cutout: {problem}"
        ) from problem
    if len(rows) != len(strings):
        raise Failure(f"the parser probe answered {len(rows)} lines for {len(strings)} strings")
    cut, bare, short = len(NO_CUTOUT_SPECS), len(BARE_COMMAND_SPECS), len(SHORT_PIECE_SPECS)
    after_bare = cut + bare + len(trimmed)
    problem = (
        malformed_problems(NO_CUTOUT_SPECS, rows[:cut])
        or bare_command_problems(
            BARE_COMMAND_SPECS, rows[cut : cut + bare], rows[cut + bare : after_bare]
        )
        or bare_command_problems(
            SHORT_PIECE_SPECS,
            rows[after_bare : after_bare + short],
            rows[after_bare + short :],
            "short piece",
        )
    )
    if problem is not None:
        raise Failure(problem)
    run.note(
        f"parser: {len(NO_CUTOUT_SPECS)} strings read as no cutout; {len(BARE_COMMAND_SPECS)} that end in a bare "
        f"command letter and {len(SHORT_PIECE_SPECS)} that end in a piece under {MINIMAL_PIECE_LENGTH} characters read "
        "as they do without it and keep the complete piece"
    )


# ---- the shape at boot

# How long after the launcher's first resumed activity a boot is watched: the changes that follow it are the point.
SETTLE_AFTER_LAUNCHER = 40.0


def crash_command(source: str) -> str:
    """The shell command that lists the crash lines of `source` (a command that prints a log). The first letter of each word is
    in brackets, so that this command's own line in the log (adbd logs every command it runs) does not match what it looks
    for; the lines adbd echoes of other commands that name the words are dropped BEFORE the list is cut to 40, or enough of
    them would push a real line out of it."""
    return (
        f"{source} | grep -E '[a]m_crash|[a]m_anr|[F]atal signal|[S]IGILL|[I]llegal instruction|[F]ATAL EXCEPTION|[A]NR in ' "
        f"| grep -v -F 'adbd service requested' | head -40"
    )


CRASH_COMMAND = crash_command("logcat -b all -d 2>&1")


def boot_shape(run: Run) -> Shape:
    """The shape the boot rows state: the display's first shape that has a cutout piece and a strip along the bottom edge (the
    case whose leftover padding pushed the taskbar's buttons out of their window), else the first with a cutout, else the first."""
    shapes = display_shapes(run)
    return next(
        (item for item in shapes if "@bottom" in item.cutout),
        next((item for item in shapes if item.cutout), shapes[0]),
    )


def wait_for_launcher(guest: "base.Guest", seconds: float) -> str:
    """The events log once the launcher has resumed and the observation window after it has passed (or at the deadline)."""
    deadline = time.monotonic() + seconds
    while True:
        events = guest.shell(f"logcat -b events {edges_boot.LOGCAT_TIME} -d 2>&1", timeout=120)
        if "Unknown format" in events[:200]:
            raise Failure(
                f"logcat does not take `{edges_boot.LOGCAT_TIME}`: {events[:200].strip()}"
            )
        resumed = edges_boot.first_launcher_resume(events)
        if resumed is not None:
            uptime = float(guest.shell("cut -d' ' -f1 /proc/uptime", timeout=30).strip())
            if uptime >= resumed + SETTLE_AFTER_LAUNCHER:
                return events
        if time.monotonic() >= deadline:
            return events
        time.sleep(2.0)


def poll_shows(poll: "edges_boot.Poll", expected: Expected) -> bool:
    """Whether one poll's read of the display equals `expected` (the shape of a boot with a value, the geometry of a display that
    was told nothing for none). A padding the poll could not read (the overlay service was not up
    yet) is not a difference of the cutout or the corners, which are what the first reads are about; the display after the
    observation is read with its padding."""
    if not poll.devices:
        return False
    try:
        observed = parse_display_dump("\n".join(poll.devices))
    except Failure:
        return False
    observed.padding = parse_resolved_padding(poll.padding)
    if observed.padding is None:
        observed.padding = expected.padding
    return mismatch(expected, observed) is None


def observe_boot(
    run: Run, value: str | None, label: str, shape: Shape, safe_mode: bool = False
) -> "edges_boot.Facts":
    """Starts the guest on the same data, told `value` (or nothing), reads it from the first moment its adb exists until the
    launcher has been up SETTLE_AFTER_LAUNCHER seconds, and returns what it read. The guest is left running."""
    watch = edges_boot.EarlyWatch()
    stop(run.guest)
    run.guest = start_guest(
        run.options,
        run.adb,
        run.private,
        run.display,
        run.instance,
        fresh=False,
        settle=False,
        watch=watch,
        edges_value=value,
        safe_mode=safe_mode,
        replacement_boot=True,
    )
    run.edges.guest = run.guest
    run.edges.commit_times.clear()
    try:
        events = wait_for_launcher(run.guest, run.options.boot_timeout)
    finally:
        watch.finish()
    guest = run.guest
    # A boot that is told a value is judged against the shape; one that is told nothing against the geometry of a display that
    # was told nothing (not against the shape of the boot before it, which a partial leftover would not equal).
    expected = expected_for(shape.body if value else "off", run.display)
    final: bool | None = None
    note = ""
    try:
        note = mismatch(expected, display_state(guest)) or ""
        final = not note
    except Failure as problem:
        note = str(problem)
    system_log = guest.shell(
        f"logcat -b all {edges_boot.LOGCAT_TIME} -d 2>&1 | grep -E 'KernariumEdges' | head -120",
        timeout=120,
    )
    overlay_list = guest.shell("cmd overlay list --user 0 android", timeout=60)
    touch = guest.shell("dumpsys activity service TouchInteractionService 2>&1", timeout=120)
    windows = guest.shell("dumpsys window displays 2>&1", timeout=120)
    crashes = edges_boot.crash_lines(
        guest.shell(CRASH_COMMAND, timeout=120)
    ) + edges_boot.crash_lines(guest.log.read_text(errors="replace") if guest.log.is_file() else "")
    states = [(poll.after, poll.state) for poll in watch.polls]
    return edges_boot.Facts(
        label=label,
        value=value,
        digest=shape.digest if value else None,
        width=run.display.width,
        height=run.display.height,
        sizes=[poll.size for poll in watch.polls if poll.size],
        states=states,
        reads=[
            (poll.before, poll.after, poll_shows(poll, expected))
            for poll in watch.polls
            if poll.devices
        ],
        final_shows=final,
        final_note=note,
        t_l=edges_boot.first_launcher_resume(events),
        marks={
            name: edges_boot.event_time(events, name)
            for name in (
                "ssm_user_starting",
                "boot_progress_enable_screen",
                "wm_boot_animation_done",
            )
        },
        configuration=edges_boot.configuration_values(events),
        hooks=edges_boot.hook_lines(system_log),
        crashes=crashes,
        cmdline=guest.shell("cat /proc/cmdline", timeout=30),
        mode=edges_boot.navigation_mode(overlay_list),
        frame=edges_boot.first_match(edges_boot.FRAME, windows),
        window_height=edges_boot.first_match(edges_boot.HEIGHT, touch),
        offset=edges_boot.first_match(edges_boot.OFFSET, touch, "(no mWindowOffset line)"),
    )


def set_navigation(guest: "base.Guest", mode: str) -> None:
    """Navigation mode is persisted (the effective one is the last enabled navbar overlay), so the next boot has it."""
    guest.shell(
        f"cmd overlay enable --user 0 com.android.internal.systemui.navbar.{mode}; sync; sleep 3; sync",
        timeout=60,
    )


def check_boot_shape(run: Run) -> None:
    """The shape the host states at boot is in force before the launcher's first frame, in each navigation mode, and a boot that
    is told nothing after it shows nothing of it. Per mode, three starts on the same data: told nothing (the control), told
    the shape, told nothing again. The start with the shape is judged by `edges_boot.judge_boot` against the control (its
    criteria are that module's); the start after it must lay out the taskbar as the control does (window height and the
    navigationBars frame: the gestural bar's frame is 48 px and the taskbar's window 96 px in the control, and a cutout that a
    start before left makes them 68 px or pushes the buttons out of the window), and the host's first request, which asks for the
    shape, only verifies."""
    shape = boot_shape(run)
    value = edges_boot.boot_form(shape.body, run.display.width, run.display.height)
    problems: list[str] = []
    for mode in ("threebutton", "gestural"):
        set_navigation(run.guest, mode)
        control = observe_boot(run, None, f"{mode}: none", shape)
        valued = observe_boot(run, value, f"{mode}: value", shape)
        # The host's first request, at boot completion, asks for what the boot's step put in force.
        kept = overlays(run.guest)
        answered = run.edges.send("a", shape.body, count=False)
        if (
            answered.state != "applied"
            or answered.digest != shape.digest
            or overlays(run.guest) != kept
        ):
            problems.append(
                f"{mode}: the host's first request answered {answered.line!r} and the slots went from {kept} to "
                f"{overlays(run.guest)}: it must only verify"
            )
        after = observe_boot(run, None, f"{mode}: none after the value", shape)
        for facts, against in ((control, None), (valued, control), (after, control)):
            judged, lines = edges_boot.judge_boot(facts, against)
            for line in lines:
                run.note(line)
            problems += [f"{facts.label}: {problem}" for problem in judged]
        if control.mode != mode or valued.mode != mode or after.mode != mode:
            problems.append(
                f"{mode}: the navigation modes of the three starts are {control.mode}, {valued.mode}, {after.mode}"
            )
    run.shape_in_force = None
    if problems:
        raise Failure("; ".join(problems))
    run.note(
        "boot shape: in force before the launcher's first frame with the control's configuration changes, and a start "
        "that is told nothing leaves no padding behind, in the 3-button and the gestural mode"
    )


def measure_taskbar(guest: "base.Guest") -> tuple[str, str, str]:
    """The taskbar's window height, the navigationBars frame, and the touch interaction's window offset (reported, not judged:
    the gestural mode's normal offset is not 0)."""
    touch = guest.shell("dumpsys activity service TouchInteractionService 2>&1", timeout=120)
    windows = guest.shell("dumpsys window displays 2>&1", timeout=120)
    return (
        edges_boot.first_match(edges_boot.HEIGHT, touch),
        edges_boot.first_match(edges_boot.FRAME, windows),
        edges_boot.first_match(edges_boot.OFFSET, touch, "(no mWindowOffset line)"),
    )


# After the helper's answer that the shape was taken away, how long the launcher's taskbar has to lay itself out again; it is
# measured twice, so that a frame that is right at first and wrong later (or the other way) is seen.
LIVE_SETTLE_SECONDS = 10.0


def check_live_off(run: Run) -> None:
    """The shape the host told after boot (Whole screen) taken away while the launcher's taskbar is up (Safe area), in each
    navigation mode: the taskbar's window height and the navigationBars frame come back to those of a start that was told
    nothing and never had a shape, and stay. The shape is put in force first, and the measurement with it is reported."""
    shape = boot_shape(run)
    problems: list[str] = []
    for mode in ("threebutton", "gestural"):
        set_navigation(run.guest, mode)
        control = observe_boot(run, None, f"live off, {mode}: control", shape)
        judged, lines = edges_boot.judge_boot(control, None)
        for line in lines:
            run.note(line)
        problems += [f"{control.label}: {problem}" for problem in judged]
        applied = run.edges.apply(shape.body)
        if applied.state != "applied":
            problems.append(f"{mode}: the shape was answered {applied.line!r}")
            continue
        settles_to(run.guest, expected_for(shape.body, run.display))
        time.sleep(LIVE_SETTLE_SECONDS)
        with_shape = measure_taskbar(run.guest)
        off = run.edges.apply("off")
        if (off.state, off.digest) != ("off", "off") or any(overlays(run.guest).values()):
            problems.append(
                f"{mode}: `off` was answered {off.line!r} with the slots {overlays(run.guest)}"
            )
            continue
        settles_to(run.guest, expected_for("off", run.display))
        measured = []
        for _ in range(2):
            time.sleep(LIVE_SETTLE_SECONDS)
            measured.append(measure_taskbar(run.guest))
        run.note(
            f"live off, {mode}: control {control.window_height}, {control.frame}, {control.offset}; with the shape "
            f"{with_shape[0]}, {with_shape[1]}, {with_shape[2]}; after off {[(m[0], m[1], m[2]) for m in measured]}"
        )
        problems += edges_boot.live_off_problems(
            f"live off, {mode}",
            (control.window_height, control.frame),
            [(m[0], m[1]) for m in measured],
        )
    run.shape_in_force = None
    if problems:
        raise Failure("; ".join(problems))
    run.note(
        "live off: the taskbar's window height and the navigationBars frame come back to the control's after a shape is taken "
        "away, in the 3-button and the gestural mode"
    )


def parse_swipe_region(dump: str) -> tuple[int, Rect]:
    """Read the Quickstep process and its current rotation-0 swipe region."""
    service = re.search(
        r"^SERVICE com\.android\.launcher3/\S*TouchInteractionService .* pid=(\d+) user=0$",
        dump,
        re.MULTILINE,
    )
    lines = re.findall(r"^ *currentTouchableRotations=(.*)$", dump, re.MULTILINE)
    regions = re.findall(
        r"RectF\((\d+)\.0, (\d+)\.0, (\d+)\.0, (\d+)\.0\) rotation: 0(?:\s|$)", " ".join(lines)
    )
    if service is None or len(regions) != 1:
        raise Failure(f"no unique rotation-0 swipe region in the launcher dump: {lines!r}")
    left, top, right, bottom = map(int, regions[0])
    return int(service[1]), (left, top, right, bottom)


def swipe_region(guest: "base.Guest") -> tuple[int, Rect]:
    return parse_swipe_region(
        guest.shell("dumpsys activity service TouchInteractionService", timeout=10)
    )


# A column of the left back edge, whatever its width; the right edge's is as far from the other side.
BACK_EDGE_X = 2


def parse_back_downs(dump: str) -> tuple[set[int], set[int]]:
    """The times of the downs SystemUI's back handler logged: those above its bottom exclusion, and the others."""
    logs = re.findall(
        r"^ *mGestureLogInsideInsets=(.*?)^ *mGestureLogOutsideInsets=(.*?)^ *mTrackpadsConnected=",
        dump,
        re.MULTILINE | re.DOTALL,
    )
    if len(logs) != 1:
        raise Failure(f"SystemUI's dump holds {len(logs)} pairs of back gesture logs")
    above, others = (set(map(int, re.findall(r"Gesture \[(\d+) ", log))) for log in logs[0])
    return above, others


def parse_back_line(dump: str) -> float:
    """Where the back handler's bottom exclusion starts on the default display: the display height it dumps, less the
    bottom safe inset and the bottom gesture height."""
    values = []
    for what, pattern in (
        (
            "display height",
            r"^\s*DisplayBackGestureHandler \(displayId=0\)\s+displaySize=Point\(\d+, (\d+)\)$",
        ),
        ("bottom safe inset", r"^ *mBottomSafeInset=(\d+)$"),
        ("bottom gesture height", r"^ *mBottomGestureHeight=([0-9.]+)$"),
    ):
        found = re.findall(pattern, dump, re.MULTILINE)
        if len(found) != 1:
            raise Failure(f"SystemUI's dump holds {len(found)} values of the back handler's {what}")
        values.append(float(found[0]))
    height, inset, gesture = values
    return height - inset - gesture


def systemui_dump(guest: "base.Guest") -> str:
    return guest.shell("dumpsys activity service com.android.systemui/.SystemUIService", timeout=30)


def back_exclusion_problem(guest: "base.Guest", top: int, x: int = BACK_EDGE_X) -> str | None:
    """Taps column ``x`` of a back edge just above ``top`` and on it. None when the back handler's dumped bottom
    exclusion starts at ``top`` before and after the taps, and it counts the first tap above that exclusion and the
    second in it; otherwise what it showed."""
    before = systemui_dump(guest)
    for y in (top - 1, top):
        guest.shell(f"input tap {x} {y}", timeout=10)
    after = systemui_dump(guest)
    # Two taps alone also pass while the exclusion moves between them.
    lines = (parse_back_line(before), parse_back_line(after))
    if any(math.ceil(line) != top for line in lines):
        return (
            f"its bottom exclusion starts at y={lines[0]:g} before the taps and at y={lines[1]:g} after them, "
            f"not at y={top}"
        )
    known = set().union(*parse_back_downs(before))
    above, others = (log - known for log in parse_back_downs(after))
    if len(above) == 1 and len(others) == 1 and max(above) <= min(others):
        return None
    return (
        f"of the taps at y={top - 1} and y={top} it counted {len(above)} above its bottom exclusion and "
        f"{len(others)} in it"
    )


def await_gesture_lines(run: Run, launcher_pid: int, expected: Rect, what: str) -> None:
    """Waits until Quickstep's swipe region is ``expected`` and SystemUI's back gesture ends at its top in both side
    edges, with the same Quickstep process."""
    guest = run.guest
    top = expected[1]

    def region_problem() -> str | None:
        try:
            pid, region = swipe_region(guest)
        except (
            Failure
        ) as failure:  # the dump has no region for a moment while the navigation mode changes
            return str(failure)
        if pid != launcher_pid:
            raise Failure(f"{what}: Launcher3 restarted during the live swipe-region check")
        return (
            None if region == expected else f"Launcher3 swipe region {region}, expected {expected}"
        )

    def back_problem() -> str | None:
        found = [
            f"x={x}: {problem}"
            for x in (BACK_EDGE_X, run.display.width - 1 - BACK_EDGE_X)
            if (problem := back_exclusion_problem(guest, top, x))
        ]
        if not found:
            return None
        return f"SystemUI's back gesture does not end where the swipe region starts, y={top}: {'; '.join(found)}"

    for check in (region_problem, back_problem):
        deadline = time.monotonic() + LIVE_SETTLE_SECONDS
        while (problem := check()) is not None:
            if time.monotonic() >= deadline:
                raise Failure(f"{what}: {problem}")
            time.sleep(0.5)


def gesture_height(guest: "base.Guest") -> int:
    """The gesture height Quickstep holds, which its dump shows in every navigation mode."""
    found = re.findall(
        r"^ *mNavBarGesturalHeight=(\d+)$",
        guest.shell("dumpsys activity service TouchInteractionService", timeout=10),
        re.MULTILINE,
    )
    if len(found) != 1:
        raise Failure(f"the launcher dump holds {len(found)} gesture heights")
    return int(found[0])


def switch_navigation_live(guest: "base.Guest", mode: str) -> None:
    """Makes ``mode`` the one navigation bar overlay in force, as Settings does, and waits for it. Enabling alone, as
    `set_navigation` does, leaves the gestural overlay's gesture height under the 3-button mode."""
    guest.shell(
        f"cmd overlay enable-exclusive --user 0 --category com.android.internal.systemui.navbar.{mode}",
        timeout=60,
    )
    wanted = {"threebutton": "0", "gestural": "2"}[mode]
    deadline = time.monotonic() + LIVE_SETTLE_SECONDS
    while (
        seen := guest.shell("settings get secure navigation_mode", timeout=10).strip()
    ) != wanted:
        if time.monotonic() >= deadline:
            raise Failure(
                f"the navigation mode did not change to {mode}: navigation_mode is {seen}"
            )
        time.sleep(0.5)


def swipe_band_shape(fixture: Fixture, display: Display) -> Shape | None:
    return next(
        (
            shape
            for shape in fixture.shapes
            if shape.display == display.name and "@bottom" in shape.cutout
        ),
        None,
    )


def put_swipe_shape(run: Run, body: str) -> int:
    """Puts ``body`` in force (``off`` for none) and returns the bottom safe inset the display then shows."""
    expected_state, expected_digest = (
        ("off", "off") if body == "off" else ("applied", digest_of(body))
    )
    answered = run.edges.apply(body)
    if (answered.state, answered.digest) != (expected_state, expected_digest):
        raise Failure(f"swipe region: {body!r} answered {answered.line!r}")
    return settles_to(run.guest, expected_for(body, run.display)).insets[3]


def check_swipe_region(run: Run) -> None:
    """Quickstep and SystemUI's back gesture follow a bottom band when it appears, changes depth, and is withdrawn."""
    shape = swipe_band_shape(run.fixture, run.display)
    if shape is None:
        raise Failure("a bottom-band fixture is required")
    shallower = re.sub(
        r"(\bbottom=\d+,)(\d+)", lambda match: match[1] + str(int(match[2]) // 2), shape.body
    )
    set_navigation(run.guest, "gestural")
    # Establish the default gestural height with a fresh process before testing live shapes.
    restart(run)
    guest = run.guest
    mode = edges_boot.navigation_mode(guest.shell("cmd overlay list --user 0 android", timeout=10))
    if mode != "gestural" or window_rotation(guest) != 0:
        raise Failure(f"swipe region requires gestural navigation at rotation 0 (mode {mode})")

    width, height = run.display.width, run.display.height
    control: Rect | None = None
    launcher_pid = None
    systemui_pid = guest.shell("pidof com.android.systemui", timeout=10).strip()
    guest.shell("input keyevent KEYCODE_HOME", timeout=10)
    for body in ("off", shape.body, shallower, "off"):
        band = put_swipe_shape(run, body)
        if control is None:
            launcher_pid, control = swipe_region(guest)
            if (
                band
                or control[0] != 0
                or control[2:] != (width, height)
                or not 0 < control[1] < height
            ):
                raise Failure(f"invalid swipe region off control: {control}, bottom inset {band}")

        expected = (0, control[1] - band, width, height)
        await_gesture_lines(run, launcher_pid, expected, f"swipe region, bottom inset {band}")
        if guest.shell("pidof com.android.systemui", timeout=10).strip() != systemui_pid:
            raise Failure("SystemUI restarted during the live swipe-region check")
        run.note(
            f"swipe region: bottom inset {band}, region {expected}, the back gesture ends at its top"
        )
    check_live_gesture_height(run, shape.body, height - control[1], systemui_pid)
    run.shape_in_force = None


def check_live_gesture_height(run: Run, body: str, gesture: int, systemui_pid: str) -> None:
    """With the band of ``body`` in force, changes of the default gesture height (``gesture`` at the boot's density)
    under a running Quickstep and SystemUI: a live density change, its reset, and the switch to the gestural mode of a
    Quickstep that started in the 3-button one."""
    guest = run.guest
    width, height, dpi = run.display.width, run.display.height, run.display.dpi
    band = put_swipe_shape(run, body)
    launcher_pid, _ = swipe_region(guest)
    banded = (0, height - band - gesture, width, height)
    await_gesture_lines(run, launcher_pid, banded, "swipe region, before the live changes")

    dense = dpi * 5 // 4
    changed = (0, height - band - round(gesture * dense / dpi), width, height)
    try:
        guest.shell(f"wm density {dense}", timeout=30)
        await_gesture_lines(run, launcher_pid, changed, f"swipe region, live density {dense}")
    finally:
        guest.shell("wm density reset", timeout=30)
    await_gesture_lines(run, launcher_pid, banded, f"swipe region, live density back at {dpi}")
    run.note(f"swipe region: live density {dense} and back, regions {changed} and {banded}")

    try:
        switch_navigation_live(guest, "threebutton")
        guest.shell(
            "am force-stop com.android.launcher3; sleep 5; input keyevent KEYCODE_HOME; sleep 4",
            timeout=60,
        )
        launcher_pid = int(guest.shell("pidof com.android.launcher3", timeout=10))
        if gesture_height(guest) == gesture:
            raise Failure(
                f"swipe region: Quickstep started in the 3-button mode with the gestural height {gesture}, "
                "so the switch back would show nothing"
            )
    finally:
        switch_navigation_live(guest, "gestural")
    await_gesture_lines(
        run, launcher_pid, banded, "swipe region, live switch from the 3-button mode"
    )
    run.note(f"swipe region: live switch to the gestural mode, region {banded}")
    if guest.shell("pidof com.android.systemui", timeout=10).strip() != systemui_pid:
        raise Failure("SystemUI restarted during the live swipe-region check")
    put_swipe_shape(run, "off")


def check_boot_upgrade(run: Run) -> None:
    """Data that an older image's helper left: its slot A (one shape) or slot B (two shapes) enabled, in the overlay manager's
    persisted state, then a start of this image. Told nothing, the start turns both slots off before the first hand-over (no
    shape shown, the taskbar as the control's) and the helper answers `n=boot s=off`; told a shape (whatever the data has), the
    start has that shape in slot A with B off and the helper answers `n=boot s=applied` with its digest. The older helper's
    commits are made here by this image's helper, which commits and persists the same way."""
    shapes = [shape for shape in display_shapes(run) if shape.body != "off"]
    first = boot_shape(run)
    second = next((shape for shape in shapes if shape.digest != first.digest), None)
    if second is None:
        raise Failure("the display has no second shape to leave in slot B")
    told = edges_boot.boot_form(first.body, run.display.width, run.display.height)
    control = observe_boot(run, None, "upgrade: control", first)
    problems: list[str] = []
    judged, lines = edges_boot.judge_boot(control, None)
    for line in lines:
        run.note(line)
    problems += [f"{control.label}: {problem}" for problem in judged]
    cases = (
        ("A enabled, told nothing", [first], {"edges_a": True, "edges_b": False}, None),
        ("B enabled, told nothing", [first, second], {"edges_a": False, "edges_b": True}, None),
        (
            "B enabled, told the first shape",
            [first, second],
            {"edges_a": False, "edges_b": True},
            told,
        ),
        ("A enabled with the shape it is told", [first], {"edges_a": True, "edges_b": False}, told),
    )
    for label, bodies, slots, value in cases:
        for body in bodies:
            answered = run.edges.apply(body.body)
            if answered.state != "applied":
                problems.append(f"{label}: the older helper's shape was answered {answered.line!r}")
        left = edges_boot.slot_states(overlays(run.guest))
        if left != slots:
            problems.append(f"{label}: the data holds the slots {left}, not {slots}")
        run.guest.shell("sync; sleep 3; sync", timeout=60)
        facts = observe_boot(run, value, f"upgrade: {label}", first)
        judged, lines = edges_boot.judge_boot(facts, control)
        for line in lines:
            run.note(line)
        problems += [f"{facts.label}: {problem}" for problem in judged]
        answer = parse_answer(run.edges.property())
        want = ("boot", "applied", first.digest) if value else ("boot", "off", "off")
        if answer is None or (answer["id"], answer["state"], answer["digest"]) != want:
            problems.append(
                f"{label}: the helper's answer after the start is {run.edges.property()!r}, not n=boot s={want[1]} d={want[2]}"
            )
        left = edges_boot.slot_states(overlays(run.guest))
        want_slots = {"edges_a": bool(value), "edges_b": False}
        if left != want_slots:
            problems.append(f"{label}: the slots after the start are {left}, not {want_slots}")
        run.note(f"upgrade: {label}: slots {left}, answer {run.edges.property()!r}")
    run.shape_in_force = None
    if problems:
        raise Failure("; ".join(problems))
    run.note(
        "upgrade: data with slot A or B enabled is turned off by a start that is told nothing, and replaced by the shape it is told"
    )


def check_boot_safe_mode(run: Run) -> None:
    """A start in Android's safe mode is told the shape like any other: the framework's step is the overlay manager's and
    does not depend on what the safe mode turns off."""
    shape = boot_shape(run)
    value = edges_boot.boot_form(shape.body, run.display.width, run.display.height)
    facts = observe_boot(run, value, "safe mode: value", shape, safe_mode=True)
    judged, lines = edges_boot.judge_boot(facts, None)
    for line in lines:
        run.note(line)
    problems = list(judged)
    # The window manager's own state: the shell may not read ro.sys.safemode, which init sets from the host's argument.
    problem = edges_boot.safe_mode_problem(
        run.guest.shell(edges_boot.SAFE_MODE_COMMAND, timeout=60)
    )
    if problem:
        problems.append(problem)
    run.shape_in_force = None
    if problems:
        raise Failure("; ".join(f"safe mode: {problem}" for problem in problems))
    run.note("boot shape: told the shape in safe mode, in force before the launcher's first frame")


def check_boot_recovery(run: Run) -> None:
    """Recovery carries no shape: the launcher passes the value at every boot but recovery's, so the kernel command line of a
    start into recovery has no androidboot.kernarium.edges and the property is empty."""
    shape = boot_shape(run)
    value = edges_boot.boot_form(shape.body, run.display.width, run.display.height)
    stop(run.guest)
    run.guest = start_guest(
        run.options,
        run.adb,
        run.private,
        run.display,
        run.instance,
        fresh=False,
        settle=False,
        edges_value=value,
        boot_mode="recovery",
        replacement_boot=True,
    )
    try:
        state = run.guest.adb_run("get-state", timeout=30).stdout.decode(errors="replace").strip()
        cmdline = run.guest.shell("cat /proc/cmdline", timeout=30)
        prop = run.guest.shell(f"getprop {edges_boot.VALUE_PROPERTY}", timeout=30).strip()
    finally:
        # The checks after this one need the normal system on the same data.
        restart(run)
    if state != "recovery":
        raise Failure(f"the start was not into recovery (adb state {state!r})")
    if not cmdline.strip():
        raise Failure(
            "recovery's command line was read empty: a command line that was not read does not show that the value is absent"
        )
    # Recovery's shell may not read the property at all (libc says "Access denied finding property" for a name its context has no
    # access to), which says nothing about the value: the command line is what init imports it from.
    unreadable = prop.startswith("libc: Access denied")
    problem = edges_boot.cmdline_problem(cmdline, None)
    if problem or (prop and not unreadable):
        raise Failure(f"recovery carries the shape: {problem or ''} property {prop!r}")
    run.shape_in_force = None
    run.note("boot shape: recovery's command line has no androidboot.kernarium.edges")


CHECKS: list[tuple[str, Callable[[Run], None]]] = [
    ("boot answer", check_boot_answer),
    ("one mode", check_one_mode),
    ("parser", check_parser),
    ("shapes", check_shapes),
    ("helper", check_helper),
    ("process", check_process),
    ("job", check_job),
    ("negative", check_negative),
    ("shell disable", check_disable_by_shell),
    ("duplicates and checks", check_duplicates_and_check),
    ("verification", check_verification),
    ("battery saver", check_battery_saver),
    ("users", check_users),
    ("kill in a trial", check_kill_in_trial),
    ("churn", check_churn),
    ("persistence", check_persistence),
    ("hard stop", check_boot_after_hard_stop),
    ("first request", check_first_request_at_boot),
    ("boot shape", check_boot_shape),
    ("live off", check_live_off),
    ("swipe region", check_swipe_region),
    ("boot upgrade", check_boot_upgrade),
    ("boot shape in safe mode", check_boot_safe_mode),
    ("boot shape in recovery", check_boot_recovery),
]


def build_parser() -> argparse.ArgumentParser:
    parser = base.build_parser()
    parser.description = __doc__
    parser.add_argument(
        "--display", default="phone", help="the golden file's display to boot (default: phone)"
    )
    parser.add_argument(
        "--hard-stops",
        type=int,
        default=4,
        help="how many times to stop the machine hard just after a shape was applied (default: 4)",
    )
    parser.add_argument(
        "--shape-survives-hard-stop",
        action="store_true",
        help="the image's overlay writer syncs the files of a fabricated overlay (route p0007, Idmap2Service): "
        "a stop a second after a change must leave the shape, with every boot answer applied",
    )
    parser.add_argument(
        "--only",
        default="",
        help="run only these checks, a comma list of the names in CHECKS (default: all of them, in order)",
    )
    parser.add_argument(
        "--shapes",
        type=int,
        default=10,
        help="how many of the display's shapes to apply, in the golden file's order (default: 10)",
    )
    return parser


def main() -> int:
    options = build_parser().parse_args()
    if (
        options.cpus <= 0
        or options.boot_timeout <= 0
        or options.shapes <= 0
        or options.hard_stops <= 0
    ):
        print("counts and timeouts must be positive", file=sys.stderr)
        return 2
    chosen = [name.strip() for name in options.only.split(",") if name.strip()]
    unknown = [name for name in chosen if name not in dict(CHECKS)]
    if unknown:
        print(
            f"--only names no check: {unknown}; the checks are {[name for name, _ in CHECKS]}",
            file=sys.stderr,
        )
        return 2
    fixture = Fixture.load()
    if options.display not in fixture.displays:
        print(f"--display is one of {sorted(fixture.displays)}", file=sys.stderr)
        return 2
    display = fixture.displays[options.display]
    checks = [(name, check) for name, check in CHECKS if not chosen or name in chosen]
    if (
        any(name == "swipe region" for name, _ in checks)
        and swipe_band_shape(fixture, display) is None
    ):
        print("SKIP swipe region: this display has no bottom-band fixture")
        checks = [(name, check) for name, check in checks if name != "swipe region"]
        if not checks:
            return 77
    adb = str(boot_android.resolve_executable(options.adb, sdk_fallback=True))
    # Short, so the management console's socket path stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-avd-"))
    instance = options.instance or private / "instance"
    run: Run | None = None
    try:
        guest = start_guest(options, adb, private, display, instance, fresh=not options.instance)
        run = Run(options, adb, private, fixture, display, instance, guest, Edges(guest, display))
        failures = []
        for name, check in checks:
            try:
                check(run)
            except (Failure, subprocess.TimeoutExpired) as problem:
                print(f"FAIL {name}: {problem}", file=sys.stderr)
                failures.append(name)
            finally:
                run.boot_value = None
            run.guest.alive()
        if failures:
            print(f"FAIL: {', '.join(failures)}", file=sys.stderr)
            return 1
        print("PASS")
        return 0
    except (Failure, boot_android.LauncherError, subprocess.TimeoutExpired, OSError) as problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        guest = run.guest if run else None
        log = guest.log if guest else None
        if log is not None and log.is_file():
            print(
                "launcher log tail:\n"
                + "\n".join(log.read_text(errors="replace").splitlines()[-30:]),
                file=sys.stderr,
            )
        return 1
    finally:
        if run is not None:
            stop(run.guest)
        shutil.rmtree(private, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
