#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the composer colour policy of the Android product in an Android guest.

A launch with androidboot.kernarium.wide_colour=1 switches the composer's
colour policy on (android/lineage-24/README.md). Each boot starts a fresh data
disk, shows the scenes of kernarium_colour_layers and reads, per scene, what
SurfaceFlinger composed each layer as and in which colour mode, the composer's
decision lines, the host's frame descriptions and the scanout of the patch of
sRGB red over the launcher's VNC display. The rows:

- A  without the argument the image is inert: init does not run the wide-colour
     trigger, SurfaceFlinger's wide-colour property is empty, the composer logs
     no colour line, the screen after boot is still in both boots and equals the
     accepted release's pixel for pixel, and so do the boot animation's held
     frames: those of one boot are a subsequence of the other's, since how far
     the animation has run when a boot completes differs. The composition types
     of every scene are the stock baseline;
- B  with the argument on an sRGB screen: the composer lists NATIVE and SRGB
     only and no HDR type; full-screen sRGB and UNKNOWN layers stay on a plane;
     Display P3, PQ, HLG, extended-range and dimmed layers are the client's;
     the P3 patch reaches the scanout converted to sRGB; Night Light flattens
     to the client target as in the baseline;
- C  on a Display P3 screen: DISPLAY_P3 is listed, a P3 layer moves
     SurfaceFlinger to DISPLAY_P3, no frame is described as anything but sRGB or
     DCI-P3 SDR, and in every frame sampled the patch is sRGB red: the
     launcher's VNC display converts a Display P3 frame to sRGB, so the
     composer's own encoding of the patch (234, 51, 35 in Display P3) is not
     seen there, and a frame shown with those codes was not converted;
- D  on HDR screens (PQ, HLG, both): the HDR types listed are the screen's, the
     SYSTEM output type appears with them, PQ and HLG frames carry metadata of
     their transfer, and the sRGB scene after them settles back: its last
     description is sRGB SDR and every frame sampled once it was presented shows
     sRGB red. Which frame was the first is not observed.

The switch itself is a vendor property a shell cannot read: the composer's line
for its display says it read 1. That line is logged once and soon leaves the log
buffer, so the composer's log is followed from the moment adb connects. The
composer logs each write of the connector's colour, so a scene that wrote it
with every frame fails.

The host's log is the only record of the descriptions, and after 32 changes it
drops some without saying so, so a boot that logged that many fails. A frame is
compared with the descriptions in force from one second before its capture to
its end, since the host states a description before the frame that shows it. A
frame for which two descriptions were in force shows nothing by itself about
either, so each layer needs frames that only one description was in force for.

Nothing is changed in a guest before it has shown the serial number of the
instance this boot made. An adb command that reads or changes the guest must
succeed, the boot wait takes its answer only from a query that did, and the
launcher and the log follower must run until they are stopped here. The
disconnect that follows the launcher's stop is not checked: no row reads it.

tests/tooling/android/test_colour_policy_runner.py reads synthetic inputs in
the shape of the guest's output, drives a boot against a stand-in launcher and
adb, and checks every decision made here. Every wait has a deadline and the
launcher is stopped through its own process on any exit; a termination signal
that arrives during a teardown is raised when it is done.
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import json
import os
import pathlib
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

# Standalone runners must not leave source-adjacent bytecode caches.
sys.dont_write_bytecode = True
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run_android_colour_extension as extension  # noqa: E402
import run_android_guest_proc as guest_proc  # noqa: E402
from run_android_guest_proc import Failure  # noqa: E402

sys.path.insert(0, str(guest_proc.REPOSITORY / "tests" / "integration" / "support"))
import slot_ports  # noqa: E402

# Outside a guest slot: ports of their own, beside the other runners' (test_slot_port_defaults.py).
DEFAULT_ADB_PORT = 5595
DEFAULT_VNC_PORT = 5999
VNC_OFFSET = 1

TOOL = "kernarium_colour_layers"
# init's lines in the launcher's log.
INIT_ACTIONS = "init: processing action (early-init)"
WIDE_TRIGGER = "init: processing action (ro.boot.kernarium.wide_colour=1 && early-init)"
# The composer's first line: a log that has it has the line for the display too.
COMPOSER_STARTED = "hwc3-drm starting up"
NIGHT_ACTIVE = re.compile(r"^Night display:\n\s*Activated: true$", re.MULTILINE)
WIDE_PROPERTY = "ro.surface_flinger.has_wide_color_display"
# DRM_MODE_COLORIMETRY_* as the host's description carries them.
COLORIMETRY_DEFAULT = 0
COLORIMETRY_BT2020_RGB = 9
COLORIMETRY_DCI_P3_RGB_D65 = 11
# sRGB red as the VNC display shows it under each description. The display maps a Display P3 frame to
# sRGB, so the patch of a Display P3 frame (whose codes are 234, 51, 35) is red here as well; BT.2020
# frames are tone-mapped and not compared.
SENTINEL = {COLORIMETRY_DEFAULT: (255, 0, 0), COLORIMETRY_DCI_P3_RGB_D65: (255, 0, 0)}
TOLERANCE = 2
EOTF_PQ = 2
EOTF_HLG = 3
# android.view.Display.HdrCapabilities
HDR_TYPE_HDR10 = 2
HDR_TYPE_HLG = 3
HDR_CODE = 115

HOLD_SECONDS = 4.0
# A frame is compared with the descriptions in force from this long before its capture began.
DESCRIPTION_LEAD_SECONDS = 1.0
# Frames are sampled from this long after the scene was presented: VNC serves it a moment later.
SCENE_SETTLE_SECONDS = 0.5
MIN_SCENE_FRAMES = 2
TOOL_SECONDS = 30
DESCRIPTION_LIMIT = 32
# A scene changes the connector's colour once; a second write may follow a first frame of another kind.
CONNECTOR_WRITES_LIMIT = 2
# The serial number the emulator makes for an instance, beside its data disk.
IDENTITY_FILE = "identity.json"
# What the launcher exits with when SIGTERM stops it, before or after it has taken the signal over.
LAUNCHER_STOPPED = (128 + signal.SIGTERM, -signal.SIGTERM)

TOOL_LINE = re.compile(
    r"^scene=(\S+) size=(\d+)x(\d+) brightness=(\S+)((?: layer=\S+)+) shown$", re.MULTILINE
)
TOOL_LAYER = re.compile(r"layer=([\w.-]+):0x([0-9a-f]{8}):(\d+),(\d+):(\d+),(\d+),(\d+)(?=\s|$)")
CREATION_LINE = re.compile(
    r"colour: display (\d+): parsed modes (\S+), listed modes (\S+), HDR types (\S+?), "
    r"10-bit client target (yes|no)$"
)
MODE_LINE = re.compile(r"colour: mode (\S+)$")
LAYER_LINE = re.compile(
    r"colour: layer z=(\d+) dataspace 0x([0-9a-f]{8}) brightness ([\d.]+): (client, .+|plane)$"
)
CONNECTOR_LINE = re.compile(
    r"colour: display (\d+): connector Colorspace (\S+), HDR metadata EOTF (\d+)$"
)
CHANGE_COUNT = re.compile(r", change (\d+)$")

# What the policy says of a layer the client composes, by scene and layer number: a decision line for that
# dataspace may give only this reason. A scene where SurfaceFlinger asks for the client itself logs none.
REASONS = {
    "display-p3": "standard",
    "stack-display-p3": "standard",
    "extended-srgb": "extended range",
    "dimmed": "brightness",
    "bt2020-pq": "HDR",
    "bt2020-hlg": "HDR",
    "stack-bt2020-pq": "HDR",
}
# The layers whose patch row B reads at the scanout: those that stay or are converted to sRGB red unchanged.
PATCH_B = {"srgb": (0,), "unknown": (0,), "display-p3": (0,), "stack-display-p3": (0, 1)}
# The layers of each scene that row B requires on a plane, and by the client.
ON_PLANE_B = {"srgb": (0,), "unknown": (0,)}
BY_CLIENT_B = {
    "display-p3": (0,),
    "bt2020-pq": (0,),
    "bt2020-hlg": (0,),
    "extended-srgb": (0,),
    "dimmed": (0,),
    "stack-display-p3": (1,),
    "stack-bt2020-pq": (1,),
}
NIGHT = "night:"

SCENES_B = (
    "srgb",
    "unknown",
    "display-p3",
    "bt2020-pq",
    "bt2020-hlg",
    "extended-srgb",
    "dimmed",
    "stack-display-p3",
    "stack-bt2020-pq",
    NIGHT + "srgb",
)
SCENES_C = ("srgb", "display-p3", "srgb", "stack-display-p3", "srgb")
SCENES_D = ("srgb", "bt2020-pq", "srgb", "bt2020-hlg", "srgb")

WIDE = "--wide-colour-boot-arg"
CONFIGURATIONS = {
    # name: (emulator option, release option, launcher arguments, scenes)
    "baseline": ("emulator", "baseline_release", (), ()),
    "inert": ("emulator", "release", (), SCENES_B),
    "srgb": ("test_emulator", "release", (WIDE,), SCENES_B),
    "p3": ("test_emulator", "release", ("--display-colour=p3", WIDE), SCENES_C),
    "pq": ("test_emulator", "release", (f"--display-colour=p3-hdr:{HDR_CODE}:pq", WIDE), SCENES_D),
    "hlg": (
        "test_emulator",
        "release",
        (f"--display-colour=p3-hdr:{HDR_CODE}:hlg", WIDE),
        SCENES_D,
    ),
    "both": (
        "test_emulator",
        "release",
        (f"--display-colour=p3-hdr:{HDR_CODE}:both", WIDE),
        SCENES_D,
    ),
}
HDR_SCREENS = {
    "pq": {HDR_TYPE_HDR10},
    "hlg": {HDR_TYPE_HLG},
    "both": {HDR_TYPE_HDR10, HDR_TYPE_HLG},
}
ROWS = {"A": ("baseline", "inert"), "B": ("inert", "srgb"), "C": ("p3",), "D": tuple(HDR_SCREENS)}


# ---- What a boot shows.


@dataclasses.dataclass
class Layer:
    name: str
    dataspace: int
    point: tuple[int, int]
    code: tuple[int, int, int]


@dataclasses.dataclass
class Shown:
    scene: str
    size: tuple[int, int]
    brightness: str
    layers: list[Layer]


@dataclasses.dataclass
class Frame:
    start: float
    end: float
    pixels: list[tuple[int, int, int]]  # at each layer's point


@dataclasses.dataclass
class Scene:
    label: str
    shown: Shown
    composition: dict[int, str]  # by layer number
    mode: str
    frames: list[Frame]
    # The descriptions in force when the last frame of the scene was read.
    description: extension.Description | None
    decisions: list[str]  # the composer's colour lines of this scene
    night_light: bool = False  # the colour service said it was active


@dataclasses.dataclass
class Boot:
    name: str
    wide: str = ""
    composer_started: bool = False  # the followed log has the composer's first line
    screen: extension.Screen | None = None
    hdr_types: set[int] = dataclasses.field(default_factory=set)
    frames: extension.Frames = dataclasses.field(default_factory=extension.Frames)
    log: str = ""
    boot_descriptions: list[extension.Description] = dataclasses.field(default_factory=list)
    # (time first read, description), in order.
    timeline: list[tuple[float, extension.Description]] = dataclasses.field(default_factory=list)
    colour_lines: list[str] = dataclasses.field(default_factory=list)
    scenes: list[Scene] = dataclasses.field(default_factory=list)


def parse_tool_line(output: str) -> Shown:
    match = TOOL_LINE.search(output)
    if not match:
        raise Failure(f"the tool printed no scene line: {output!r}")
    layers = [
        Layer(name, int(space, 16), (int(x), int(y)), (int(r), int(g), int(b)))
        for name, space, x, y, r, g, b in TOOL_LAYER.findall(match.group(5))
    ]
    if len(layers) != len(match.group(5).split()):
        raise Failure(f"a layer of the scene line is unreadable: {match.group(0)!r}")
    return Shown(match.group(1), (int(match.group(2)), int(match.group(3))), match.group(4), layers)


def parse_composition(dump: str, names: list[str]) -> dict[int, str]:
    """The composition type of each named layer among SurfaceFlinger's output layers."""
    found: dict[int, str] = {}
    for block in re.split(r"\n\s*- Output Layer ", dump)[1:]:
        heading = block.split("\n", 1)[0]
        for number, name in enumerate(names):
            if name + "#" in heading:
                composition = re.search(r"hwc: layer=\S+ composition=(\w+)", block)
                if composition:
                    found[number] = composition.group(1)
    missing = [name for number, name in enumerate(names) if number not in found]
    if missing:
        raise Failure(f"SurfaceFlinger composes no layer {', '.join(missing)}")
    return found


def parse_current_mode(dump: str) -> str:
    mode = re.search(r"Current color mode: ColorMode::(\S+) \(", dump)
    if not mode:
        raise Failure("SurfaceFlinger's dump has no current colour mode")
    return mode.group(1)


def parse_hdr_types(dump: str) -> set[int]:
    listings = re.findall(r"supportedHdrTypes=\[([\d, ]*)\]", dump)
    if not listings:
        raise Failure("the display service's dump lists no supportedHdrTypes")
    return {int(value) for listing in listings for value in re.findall(r"\d+", listing)}


def parse_colour_lines(logcat: str) -> list[str]:
    return [line[line.index("colour: ") :] for line in logcat.splitlines() if "colour: " in line]


def read_composer_log(boot: Boot, text: str) -> None:
    boot.composer_started = COMPOSER_STARTED in text
    boot.colour_lines = parse_colour_lines(text)


def colour_of_pixel(frame: bytes, width: int, point: tuple[int, int]) -> tuple[int, int, int]:
    offset = (point[1] * width + point[0]) * 4
    blue, green, red = frame[offset : offset + 3]
    return red, green, blue


def close(left: tuple[int, int, int], right: tuple[int, int, int]) -> bool:
    return all(abs(a - b) <= TOLERANCE for a, b in zip(left, right, strict=True))


def in_force(
    timeline: list[tuple[float, extension.Description]], start: float, end: float
) -> set[int]:
    """The colorimetries of the descriptions in force at any time in [start, end]; sRGB before the first."""
    values = [COLORIMETRY_DEFAULT]
    for when, description in timeline:
        if when <= start:
            values = [description.colorimetry]
        elif when <= end:
            values.append(description.colorimetry)
    return set(values)


def compare_patch(
    boot: Boot, scene: Scene, layer: int
) -> tuple[list[tuple[tuple[int, int, int], list[int]]], int, int]:
    """The frames whose patch of one layer is not the red its description shows over VNC (SENTINEL), and
    how many matched with one description in force and with two (a change was near). A frame under BT.2020
    is not compared and is counted in neither."""
    wrong, single, ambiguous = [], 0, 0
    for frame in scene.frames:
        allowed = in_force(boot.timeline, frame.start - DESCRIPTION_LEAD_SECONDS, frame.end)
        if any(value not in SENTINEL for value in allowed):
            continue
        if not any(close(frame.pixels[layer], SENTINEL[value]) for value in allowed):
            wrong.append((frame.pixels[layer], sorted(allowed)))
        elif len(allowed) == 1:
            single += 1
        else:
            ambiguous += 1
    return wrong, single, ambiguous


def sentinel_problems(boot: Boot, scene: Scene, layer: int) -> list[str]:
    """Frames of a scene whose patch of one layer is not sRGB red as the description in force encodes it,
    or too few that show it does."""
    where = f"{boot.name} {scene.label} layer {layer}"
    wrong, single, ambiguous = compare_patch(boot, scene, layer)
    if wrong:
        pixel, values = wrong[0]
        return [
            f"{where}: {len(wrong)} of {len(scene.frames)} frames mismatch their description, "
            f"the first shows {pixel} under colorimetry {values}"
        ]
    if single < MIN_SCENE_FRAMES:
        return [
            f"{where}: {single} frame(s) matched under one description, not {MIN_SCENE_FRAMES} or more "
            f"({ambiguous} under two, {len(scene.frames) - single - ambiguous} not compared)"
        ]
    return []


def settled_problems(boot: Boot, scene: Scene) -> list[str]:
    """An sRGB scene on an HDR screen: every frame sampled once it was presented shows sRGB red, which a
    frame still shown under an HDR description does not."""
    where = f"{boot.name} {scene.label}"
    if len(scene.frames) < MIN_SCENE_FRAMES:
        return [f"{where}: {len(scene.frames)} frame(s) sampled, not {MIN_SCENE_FRAMES} or more"]
    red = SENTINEL[COLORIMETRY_DEFAULT]
    wrong = [frame.pixels[0] for frame in scene.frames if not close(frame.pixels[0], red)]
    if wrong:
        return [
            f"{where}: {len(wrong)} of {len(scene.frames)} frames are not sRGB red, the first {wrong[0]}"
        ]
    return []


def connector_writes(scene: Scene) -> list[tuple[str, int]]:
    """The connector colours the composer logged writing over the scene: (Colorspace, EOTF)."""
    return [
        (match.group(2), int(match.group(3)))
        for line in scene.decisions
        if (match := CONNECTOR_LINE.match(line))
    ]


def write_problems(
    boot: Boot, scene: Scene, colorspace: str | None = None, eotf: int | None = None
) -> list[str]:
    """The composer writes the connector's colour at changes only, and writes the one the scene needs."""
    where = f"{boot.name} {scene.label}"
    writes = connector_writes(scene)
    problems = []
    if len(writes) > CONNECTOR_WRITES_LIMIT:
        problems.append(f"{where}: the composer wrote the connector's colour {len(writes)} times")
    if colorspace and not any(
        written == colorspace and (eotf is None or transfer == eotf) for written, transfer in writes
    ):
        problems.append(
            f"{where}: the composer logged no write of Colorspace {colorspace}"
            + ("" if eotf is None else f" with EOTF {eotf}")
        )
    return problems


# ---- The rows: each reads observations and returns what is wrong.


def throttled(boot: Boot) -> list[str]:
    descriptions = extension.parse_descriptions(boot.log)
    counts = [
        int(match.group(1))
        for description in descriptions
        if (match := CHANGE_COUNT.search(description.cause))
    ]
    if counts:
        return [f"{boot.name}: the host thinned its description log (change {max(counts)})"]
    # The first change it drops follows the last it logs plainly, and nothing says so.
    if len(descriptions) >= DESCRIPTION_LIMIT:
        return [
            f"{boot.name}: the host logged {len(descriptions)} descriptions, as many as it logs "
            "before it drops some"
        ]
    return []


def shown_problems(boot: Boot, expected: tuple[str, ...]) -> list[str]:
    shown = tuple(scene.label for scene in boot.scenes)
    if shown != expected:
        return [f"{boot.name}: scenes {list(shown)} were read, not {list(expected)}"]
    return []


def reason_problems(boot: Boot, scene: Scene) -> list[str]:
    """A decision line for a layer the client must compose that says otherwise."""
    name = scene.label.removeprefix(NIGHT)
    reason = REASONS.get(name)
    if reason is None:
        return []
    layer = scene.shown.layers[-1]
    problems = []
    for line in scene.decisions:
        match = LAYER_LINE.match(line)
        if match and int(match.group(2), 16) == layer.dataspace & 0xFFFFFFFF:
            decision = match.group(4)
            if decision != f"client, {reason}":
                problems.append(f"{boot.name} {scene.label}: the composer decided {decision!r}")
    return problems


def night_problems(stock: Scene | None, scene: Scene) -> list[str]:
    """Night Light is SurfaceFlinger's: the policy composes it as the stock composer does."""
    where = f"srgb {scene.label}"
    if not stock or not stock.night_light or not scene.night_light:
        return [f"{where}: Night Light did not engage in both boots"]
    problems = []
    if set(scene.composition.values()) != {"CLIENT"}:
        problems.append(f"{where}: {scene.composition} is not flattened to the client target")
    if scene.composition != stock.composition:
        problems.append(f"{where}: {scene.composition} is not the baseline's {stock.composition}")
    return problems


def inert_problems(inert: Boot) -> list[str]:
    """The boot without the argument has nothing of the policy."""
    problems = []
    if INIT_ACTIONS not in inert.log or not inert.composer_started:
        problems.append("inert: init's actions or the composer's start were not captured")
    if WIDE_TRIGGER in inert.log:
        problems.append("inert: init ran the wide-colour trigger")
    if inert.wide != "":
        problems.append(f"inert: {WIDE_PROPERTY} is {inert.wide!r}, not empty")
    if inert.colour_lines:
        problems.append(f"inert: the composer logged {inert.colour_lines[0]!r}")
    return problems


def row_a(baseline: Boot, inert: Boot) -> list[str]:
    problems = extension.same_frames(baseline, inert)
    for boot in (baseline, inert):
        problems += extension.stability_problems(boot.name, boot.frames)
    return problems + inert_problems(inert) + shown_problems(inert, SCENES_B)


def row_b(inert: Boot, srgb: Boot) -> list[str]:
    problems = inert_problems(inert) + switched_on(srgb) + shown_problems(srgb, SCENES_B)
    problems += throttled(srgb)
    assert srgb.screen
    if set(srgb.screen.modes) != {"NATIVE", "SRGB"}:
        problems.append(f"srgb: SurfaceFlinger lists {srgb.screen.modes}, not NATIVE and SRGB")
    if srgb.hdr_types:
        problems.append(f"srgb: the display lists HDR types {sorted(srgb.hdr_types)}")
    if "SYSTEM" in srgb.screen.hdr_output_types:
        problems.append("srgb: a SYSTEM HDR output type without HDR types")
    problems += [
        f"srgb: the host logged {description.text!r}, not sRGB SDR"
        for description in extension.parse_descriptions(srgb.log)
        if not description.sdr
    ]
    baseline = {scene.label: scene for scene in inert.scenes}
    for scene in srgb.scenes:
        if scene.label.startswith(NIGHT):
            problems += night_problems(baseline.get(scene.label), scene)
            problems += write_problems(srgb, scene)
            continue
        required = [(layer, "DEVICE") for layer in ON_PLANE_B.get(scene.label, ())]
        required += [(layer, "CLIENT") for layer in BY_CLIENT_B.get(scene.label, ())]
        problems += [
            f"srgb {scene.label}: layer {layer} is {scene.composition[layer]}, not {kind}"
            for layer, kind in required
            if scene.composition[layer] != kind
        ]
        if scene.label == "dimmed" and scene.shown.brightness != "0.500":
            problems.append(f"srgb dimmed: the brightness was {scene.shown.brightness}")
        for layer in PATCH_B.get(scene.label, ()):
            problems += sentinel_problems(srgb, scene, layer)
        problems += reason_problems(srgb, scene) + write_problems(srgb, scene)
    return problems


def switched_on(boot: Boot) -> list[str]:
    problems = []
    if WIDE_TRIGGER not in boot.log:
        problems.append(f"{boot.name}: init did not run the wide-colour trigger")
    if boot.wide != "true":
        problems.append(f"{boot.name}: {WIDE_PROPERTY} is {boot.wide!r}, not true")
    if not any(CREATION_LINE.match(line) for line in boot.colour_lines):
        problems.append(f"{boot.name}: the composer logged no line for its display")
    if not boot.screen or not boot.screen.wide_colour:
        problems.append(f"{boot.name}: SurfaceFlinger does not report wide colour")
    return problems


def row_c(p3: Boot) -> list[str]:
    problems = switched_on(p3) + shown_problems(p3, SCENES_C) + throttled(p3)
    assert p3.screen
    listed = {"NATIVE", "SRGB", "DISPLAY_P3"}
    if set(p3.screen.modes) != listed:
        problems.append(f"p3: SurfaceFlinger lists {p3.screen.modes}, not {sorted(listed)}")
    problems += [
        f"p3: the cold boot described {description.text!r}, not sRGB SDR"
        for description in p3.boot_descriptions
        if not description.sdr
    ]
    problems += [
        f"p3: the host logged {description.text!r}, which a Display P3 SDR screen does not show"
        for description in extension.parse_descriptions(p3.log)
        if description.colorimetry not in SENTINEL or description.eotf not in (None, 0)
    ]
    for scene in p3.scenes:
        if scene.label == "display-p3":
            if scene.mode != "DISPLAY_P3":
                problems.append(
                    f"p3 {scene.label}: the colour mode is {scene.mode}, not DISPLAY_P3"
                )
            if scene.composition[0] != "DEVICE":
                problems.append(f"p3 {scene.label}: the P3 layer is {scene.composition[0]}")
            if not scene.description or scene.description.colorimetry != COLORIMETRY_DCI_P3_RGB_D65:
                problems.append(f"p3 {scene.label}: the frames are not described as DCI-P3 D65")
            problems += write_problems(p3, scene, "DCI-P3_RGB_D65")
        elif scene.label == "srgb":
            if scene.mode == "DISPLAY_P3":
                problems.append(f"p3 {scene.label}: the colour mode stayed DISPLAY_P3")
            if not scene.description or not scene.description.sdr:
                problems.append(f"p3 {scene.label}: the frames are not described as sRGB SDR")
            problems += write_problems(p3, scene)
        else:
            problems += write_problems(p3, scene, "DCI-P3_RGB_D65")
        for layer in range(len(scene.shown.layers)):
            problems += sentinel_problems(p3, scene, layer)
    return problems


def row_d(boots: list[Boot]) -> list[str]:
    problems: list[str] = []
    for boot in boots:
        types = HDR_SCREENS[boot.name]
        problems += switched_on(boot) + shown_problems(boot, SCENES_D) + throttled(boot)
        assert boot.screen
        if boot.hdr_types != types:
            problems.append(
                f"{boot.name}: the display lists HDR types {sorted(boot.hdr_types)}, not {sorted(types)}"
            )
        if "SYSTEM" not in boot.screen.hdr_output_types:
            problems.append(f"{boot.name}: no SYSTEM HDR output type")
        for flag, kind in (("hdr10", HDR_TYPE_HDR10), ("hlg", HDR_TYPE_HLG)):
            if boot.screen.hdr_support.get(flag) != (kind in types):
                problems.append(f"{boot.name}: SurfaceFlinger's {flag} support is wrong")
        for index, scene in enumerate(boot.scenes):
            eotf = {"bt2020-pq": EOTF_PQ, "bt2020-hlg": EOTF_HLG}.get(scene.label)
            listed = {"bt2020-pq": HDR_TYPE_HDR10, "bt2020-hlg": HDR_TYPE_HLG}.get(scene.label)
            if listed in types:
                description = scene.description
                if (
                    not description
                    or description.eotf != eotf
                    or description.colorimetry != COLORIMETRY_BT2020_RGB
                ):
                    problems.append(
                        f"{boot.name} {scene.label}: not described as BT.2020 with EOTF {eotf}: "
                        f"{description.text if description else None!r}"
                    )
                problems += write_problems(boot, scene, "BT2020_RGB", eotf)
            else:
                problems += write_problems(boot, scene)
            if scene.label == "srgb":
                if index and (not scene.description or not scene.description.sdr):
                    problems.append(
                        f"{boot.name} {scene.label} {index}: the frames are not described as sRGB SDR"
                    )
                problems += settled_problems(boot, scene)
            problems += reason_problems(boot, scene)
    return problems


def evaluate(row: str, boots: dict[str, Boot]) -> list[str]:
    faults = [
        f"{name}: the log shows a guest illegal instruction"
        for name in ROWS[row]
        if extension.SIGILL.search(boots[name].log)
    ]
    chosen = [boots[name] for name in ROWS[row]]
    if row == "A":
        return faults + row_a(*chosen)
    if row == "B":
        return faults + row_b(*chosen)
    if row == "C":
        return faults + row_c(*chosen)
    return faults + row_d(chosen)


# ---- Booting and reading a guest.


class SceneSampler(threading.Thread):
    """Reads the launcher's VNC display and log while a scene is held."""

    def __init__(self, port: int, log_path: pathlib.Path, boot: Boot) -> None:
        super().__init__(daemon=True)
        self.port = port
        self.log_path = log_path
        self.boot = boot
        self.points: list[tuple[int, int]] = []
        self.width = 0
        self.after = 0.0
        self.frames: list[Frame] = []
        self.generation = 0  # of the scene being watched: a grab belongs to the one it began under
        self.lock = threading.Lock()
        self.log_lock = threading.Lock()  # the scene's reader follows the log too
        self.stopping = threading.Event()

    def follow_log(self) -> None:
        with self.log_lock:
            found = extension.parse_descriptions(self.log_path.read_text(errors="replace"))
            for description in found[len(self.boot.timeline) :]:
                self.boot.timeline.append((time.monotonic(), description))

    def watch(self, shown: Shown) -> None:
        with self.lock:
            self.generation += 1
            self.width = shown.size[0]
            self.points = [layer.point for layer in shown.layers]
            self.after = time.monotonic() + SCENE_SETTLE_SECONDS
            self.frames = []

    def release(self) -> list[Frame]:
        with self.lock:
            self.generation += 1
            self.points = []
            return self.frames

    def run(self) -> None:
        import run_android_wide_render_targets as wide  # The one reader of the launcher's VNC display.

        while not self.stopping.is_set():
            self.follow_log()
            start = time.monotonic()
            with self.lock:
                points, width, after = list(self.points), self.width, self.after
                generation = self.generation
            if points and start >= after:
                try:
                    _, _, frame = wide.grab_screen(self.port, extension.GRAB_SECONDS)
                except (OSError, RuntimeError):
                    self.stopping.wait(0.2)
                    continue
                pixels = [colour_of_pixel(frame, width, point) for point in points]
                # A description is stated before the frame that shows it, so the log is read again here.
                self.follow_log()
                end = time.monotonic()
                with self.lock:
                    if self.generation == generation:
                        self.frames.append(Frame(start, end, pixels))
            self.stopping.wait(0.1)

    def stop(self) -> None:
        self.stopping.set()
        self.join(timeout=extension.GRAB_SECONDS + 10)


class Device(guest_proc.Device):
    """A shell command that failed answers nothing: the boot wait reads its answer."""

    def shell(self, command: str, timeout: int = 30) -> str:
        result = self.run("-s", self.serial, "shell", command, timeout=timeout)
        return "" if result.returncode else result.stdout.strip()


def follow_composer_log(
    device: guest_proc.Device,
    adb: str,
    serial: str,
    path: pathlib.Path,
    guest: subprocess.Popen,
    seconds: float,
) -> subprocess.Popen:
    """Write the composer's log to path from the moment adb connects."""
    deadline = time.monotonic() + seconds
    while not device.connect():
        if guest.poll() is not None or time.monotonic() > deadline:
            raise Failure("adb did not connect to the guest")
        time.sleep(1)
    with open(path, "wb") as output:
        return subprocess.Popen(
            [adb, "-s", serial, "logcat", "-v", "brief", "-s", "drmhwc"],
            stdin=subprocess.DEVNULL,
            stdout=output,
            stderr=subprocess.STDOUT,
        )


def stop_process(process: subprocess.Popen) -> None:
    process.terminate()
    try:
        process.wait(timeout=TOOL_SECONDS)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=TOOL_SECONDS)


def read_line(process: subprocess.Popen, seconds: float) -> str:
    """The first line the process writes within the seconds, or nothing. The pipe is read directly: a
    buffered readline after select would wait without a bound for the rest of a partial line."""
    assert process.stdout
    descriptor = process.stdout.fileno()
    deadline = time.monotonic() + seconds
    data = b""
    while b"\n" not in data:
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([descriptor], [], [], left)[0]:
            return ""
        chunk = os.read(descriptor, 4096)
        if not chunk:
            return ""
        data += chunk
    return data[: data.index(b"\n") + 1].decode(errors="replace")


def adb_output(device: guest_proc.Device, *arguments: str, timeout: int = 30) -> str:
    """The output of one adb command on the guest, which must succeed: an empty answer of a failed one
    reads as an unset property or a log without lines."""
    result = device.run("-s", device.serial, *arguments, timeout=timeout)
    if result.returncode:
        raise Failure(
            f"adb {' '.join(arguments)!r} exited {result.returncode}: {result.stderr.strip()[-300:]!r}"
        )
    return result.stdout


def guest_shell(device: guest_proc.Device, command: str, timeout: int = 30) -> str:
    return adb_output(device, "shell", command, timeout=timeout).strip()


def check_launcher(name: str, guest: subprocess.Popen) -> None:
    if guest.poll() is not None:
        raise Failure(
            f"{name}: the guest's launcher exited ({guest.returncode}) while its guest was read"
        )


def check_own_guest(device: guest_proc.Device, instance: pathlib.Path) -> None:
    """The guest adb reaches is the one this boot started: it has the serial number the emulator made
    for the instance. A port another guest answers on would otherwise take this run's changes."""
    try:
        made = json.loads((instance / IDENTITY_FILE).read_text())["serialno"]
    except (OSError, ValueError, KeyError, TypeError) as problem:
        raise Failure(f"the instance's {IDENTITY_FILE} cannot be read: {problem!r}") from problem
    if not made or guest_shell(device, "getprop ro.serialno") != made:
        raise Failure("the guest on the adb port is not the one this boot started")


@contextlib.contextmanager
def termination_held():
    """A termination signal that arrives inside is raised when the block ends."""
    held: list[int] = []
    previous = {
        name: signal.signal(name, lambda signum, _frame: held.append(signum))
        for name in guest_proc.TERMINATION_SIGNALS
    }
    try:
        yield
    finally:
        for name, handler in previous.items():
            signal.signal(name, handler)
        if held:
            raise SystemExit(128 + held[0])


def stop_guest(guest: subprocess.Popen) -> list[str]:
    """Stop the launcher; what is wrong with how it ended."""
    exited = guest.poll()
    guest_proc.stop_launcher(guest)
    if exited is not None:
        return [f"the guest's launcher exited ({exited}) before it was stopped"]
    if guest.returncode not in LAUNCHER_STOPPED:
        return [f"the guest's launcher exited {guest.returncode} when it was stopped"]
    return []


def clean_up(steps: list) -> list[str]:
    """Run every step, in order, whatever an earlier one raised; what went wrong."""
    problems: list[str] = []
    with termination_held():
        for step in steps:
            try:
                problems += step() or []
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as problem:
                problems.append(f"teardown: {problem!r}")
    return problems


def show_scene(
    device: guest_proc.Device, adb: str, serial: str, label: str, sampler: SceneSampler, boot: Boot
) -> Scene:
    name = label.removeprefix(NIGHT)
    night = name != label
    if night:
        # The colour service serves Night Light only once setup is complete, which a fresh data disk
        # is not.
        guest_shell(device, "settings put secure user_setup_complete 1")
        time.sleep(4)
        guest_shell(device, "settings put secure night_display_activated 1")
        time.sleep(4)
    guest_shell(device, "logcat -c")
    process = subprocess.Popen(
        [adb, "-s", serial, "shell", TOOL, name],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        line = read_line(process, TOOL_SECONDS)
        if not line:
            process.kill()
            _, error = process.communicate(timeout=TOOL_SECONDS)
            raise Failure(f"{boot.name} {label}: the tool showed no scene: {error.strip()!r}")
        shown = parse_tool_line(line)
        sampler.watch(shown)
        time.sleep(HOLD_SECONDS)
        dump = adb_output(device, "shell", "dumpsys SurfaceFlinger", timeout=120)
        composition = parse_composition(dump, [layer.name for layer in shown.layers])
        night_light = night and bool(
            NIGHT_ACTIVE.search(adb_output(device, "shell", "dumpsys color_display", timeout=60))
        )
        frames = sampler.release()
        sampler.follow_log()
        decisions = parse_colour_lines(
            adb_output(device, "shell", "logcat -d -s drmhwc", timeout=60)
        )
        boot.colour_lines += decisions
        description = boot.timeline[-1][1] if boot.timeline else None
        _, error = process.communicate("\n", timeout=TOOL_SECONDS)
        if process.returncode:
            raise Failure(f"{boot.name} {label}: the tool exited {process.returncode}: {error!r}")
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=TOOL_SECONDS)
    if night:
        guest_shell(device, "settings put secure night_display_activated 0")
        time.sleep(2)
    mode = parse_current_mode(dump)
    return Scene(label, shown, composition, mode, frames, description, decisions, night_light)


def observe(name: str, options: argparse.Namespace, adb: str, scratch: pathlib.Path) -> Boot:
    emulator_option, release_option, arguments, scenes = CONFIGURATIONS[name]
    release = getattr(options, release_option)
    directory = scratch / name
    directory.mkdir()
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-clp-"))
    log_path = directory / "launcher.log"
    serial = f"127.0.0.1:{options.adb_port}"
    launch = [
        sys.executable,
        str(guest_proc.LAUNCHER),
        "--instance",
        str(directory / "instance"),
        "--adb",
        adb,
        "--adb-port",
        str(options.adb_port),
        "--display",
        "vnc",
        "--vnc-port",
        str(options.vnc_port),
        "--cpus",
        str(options.cpus),
        "--dpi",
        extension.DPI,
        "--boot-timeout",
        str(options.boot_timeout),
        "--audio-output",
        "null",
        "--emulator",
        str(getattr(options, emulator_option)),
    ]
    if release:
        launch += ["--release", str(release)]
    launch += [f"--launcher-argument={argument}" for argument in arguments]
    boot = Boot(name)
    frames = extension.Sampler(options.vnc_port)
    scene_sampler = SceneSampler(options.vnc_port, log_path, boot)
    guest: subprocess.Popen | None = None
    composer: subprocess.Popen | None = None
    composer_path = directory / "composer.log"
    try:
        with open(log_path, "wb") as log:
            guest = subprocess.Popen(
                launch,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=subprocess.STDOUT,
                env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1", "TMPDIR": str(private)},
            )
        frames.start()
        device = Device(adb, serial)
        composer = follow_composer_log(
            device, adb, serial, composer_path, guest, options.boot_timeout
        )
        guest_proc.wait_booted(device, options.boot_timeout, guest)
        boot_done = time.monotonic()
        check_own_guest(device, directory / "instance")
        boot.wide = guest_shell(device, f"getprop {WIDE_PROPERTY}")
        time.sleep(extension.SETTLE_SECONDS + extension.WINDOW_SECONDS + 2)
        boot.frames = extension.frames_from(frames.samples, boot_done)
        frames.stop()
        boot.screen = extension.parse_screen(
            adb_output(device, "shell", "dumpsys SurfaceFlinger", timeout=120)
        )
        boot.hdr_types = parse_hdr_types(
            adb_output(device, "shell", "dumpsys display", timeout=120)
        )
        if composer.poll() is not None:
            raise Failure(
                f"{name}: the composer's log follower exited ({composer.returncode}) on its own"
            )
        stop_process(composer)
        read_composer_log(boot, composer_path.read_text(errors="replace"))
        boot.boot_descriptions = extension.parse_descriptions(log_path.read_text(errors="replace"))
        check_launcher(name, guest)
        if scenes:
            guest_shell(device, "svc power stayon true")
            guest_shell(device, "input keyevent KEYCODE_WAKEUP")
            scene_sampler.start()
            for label in scenes:
                boot.scenes.append(show_scene(device, adb, serial, label, scene_sampler, boot))
                check_launcher(name, guest)
    finally:
        # The launcher first: a test that is timed out has a short grace, and the samplers may take
        # longer than that to join.
        steps = []
        if guest is not None:
            steps.append(lambda: stop_guest(guest))
        if frames.is_alive():
            steps.append(frames.stop)
        if scene_sampler.is_alive():
            steps.append(scene_sampler.stop)
        if composer is not None:
            steps.append(lambda: stop_process(composer))
        if guest is not None:
            steps.append(lambda: disconnect(adb, serial))
        steps.append(lambda: shutil.rmtree(private, ignore_errors=True))
        if options.evidence:
            for source, kept in (
                (log_path, f"{name}.log"),
                (composer_path, f"{name}-composer.log"),
            ):
                steps.append(lambda source=source, kept=kept: keep(source, options.evidence / kept))
        problems = clean_up(steps)
        for problem in problems:
            print(f"{name}: {problem}", file=sys.stderr)
    if problems:
        raise Failure(f"{name}: {'; '.join(problems)}")
    boot.log = log_path.read_text(errors="replace")
    return boot


def disconnect(adb: str, serial: str) -> None:
    subprocess.run(
        [adb, "disconnect", serial],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        timeout=30,
        check=False,
    )


def keep(source: pathlib.Path, destination: pathlib.Path) -> None:
    if source.is_file():
        shutil.copyfile(source, destination)


def summary(boot: Boot) -> str:
    lines = [
        f"{boot.name}: wide-colour trigger {'ran' if WIDE_TRIGGER in boot.log else 'not run'}; "
        f"{WIDE_PROPERTY}={boot.wide!r}; HDR types {sorted(boot.hdr_types)}",
    ]
    if boot.screen:
        lines.append(
            f"  modes {boot.screen.modes}, output types {sorted(boot.screen.hdr_output_types)}"
        )
    lines.append(
        f"  boot animation held {list(boot.frames.held)}, screen {boot.frames.screen}; "
        f"{len(extension.parse_descriptions(boot.log))} host description(s)"
    )
    lines += [f"  composer: {line}" for line in boot.colour_lines if "layer z=" not in line]
    for scene in boot.scenes:
        pixels = scene.frames[-1].pixels if scene.frames else []
        ambiguous = compare_patch(boot, scene, 0)[2]
        lines.append(
            f"  scene {scene.label}: composition {scene.composition} mode {scene.mode} "
            f"brightness {scene.shown.brightness} patch {pixels} frames {len(scene.frames)} "
            f"({ambiguous} under two descriptions) "
            f"description {scene.description.text if scene.description else None!r}"
            + (f" night light {scene.night_light}" if scene.label.startswith(NIGHT) else "")
        )
    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--release", type=pathlib.Path, help="release directory of the image with the policy"
    )
    parser.add_argument(
        "--baseline-release",
        type=pathlib.Path,
        help="release directory row A compares with (default: the accepted release)",
    )
    parser.add_argument("--adb", default="adb")
    parser.add_argument(
        "--emulator", type=pathlib.Path, help="the Android macOS executable (rows A and B)"
    )
    parser.add_argument(
        "--test-emulator", type=pathlib.Path, help="the colour test launcher (rows B, C, D)"
    )
    parser.add_argument(
        "--rows", default=",".join(ROWS), help="rows to run, comma separated (default: all)"
    )
    parser.add_argument(
        "--evidence", type=pathlib.Path, help="a directory for each boot's launcher log"
    )
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port)",
    )
    parser.add_argument(
        "--vnc-port",
        type=int,
        default=slot_ports.slot_port(VNC_OFFSET, DEFAULT_VNC_PORT),
        help="loopback port of the launcher's VNC display (default: the guest slot's second port)",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--boot-timeout", type=int, default=900)
    return parser


def main() -> int:
    parser = build_parser()
    options = parser.parse_args()
    options.rows = [row.strip() for row in options.rows.split(",") if row.strip()]
    unknown = [row for row in options.rows if row not in ROWS]
    if unknown:
        parser.error(f"unknown rows {unknown}; the rows are {list(ROWS)}")
    boots = [name for name in CONFIGURATIONS if any(name in ROWS[row] for row in options.rows)]
    needed = {CONFIGURATIONS[name][0] for name in boots} | {"release"}
    missing = [name for name in sorted(needed) if getattr(options, name) is None]
    if missing:
        parser.error(
            "these rows need " + ", ".join("--" + name.replace("_", "-") for name in missing)
        )
    if options.evidence:
        options.evidence.mkdir(parents=True, exist_ok=True)
    adb = shutil.which(options.adb) or options.adb
    for name in guest_proc.TERMINATION_SIGNALS:
        signal.signal(name, guest_proc.terminate_on_signal)
    observations: dict[str, Boot] = {}
    with tempfile.TemporaryDirectory(prefix="android-colour-policy-") as scratch_name:
        try:
            for name in boots:
                print(f"== boot {name}")
                observations[name] = observe(name, options, adb, pathlib.Path(scratch_name))
                print(summary(observations[name]), flush=True)
        except (Failure, subprocess.TimeoutExpired, OSError) as problem:
            print(f"FAIL: {problem!r}", file=sys.stderr)
            return 1
    verdicts: dict[str, list[str]] = {}
    for row in options.rows:
        verdicts[row] = evaluate(row, observations)
        print(
            f"{'PASS' if not verdicts[row] else 'FAIL'} {row}"
            + "".join(f"\n  {problem}" for problem in verdicts[row])
        )
    failed = [row for row, problems in verdicts.items() if problems]
    print(f"{len(options.rows) - len(failed)} of {len(options.rows)} rows passed")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
