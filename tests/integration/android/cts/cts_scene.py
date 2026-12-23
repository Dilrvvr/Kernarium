# SPDX-License-Identifier: GPL-2.0-or-later
"""Whether the cameras of a test guest see a lit scene, from numbers alone.

The camera tests judge what the lenses see, and a covered or dark lens fails
them. A Camera API 1 probe (camera_api1_probe_apk.py) previews each camera the
guest offers, and the guest measures the newest frame itself: the mean luma,
the share of black pixels, and the exposure time and sensitivity the camera
reports are all that leave it. The frame is deleted in the guest.
"""

from __future__ import annotations

import os
import re
import sys
import threading
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import camera_api1_probe_apk as probe  # noqa: E402
import cts_guest  # noqa: E402

# A luma below this is a black pixel (limited range puts black at 16).
BLACK_LUMA = 16
# A lens is dark when its frame's mean luma is below the first or more of it is
# black than the second. A lit scene measured a mean of about 125 with no black
# pixel; a covered, dark or blacked-out camera 0 to 4, nearly all of it black.
# The sensitivity is reported and not judged: it differs from lens to lens.
MINIMUM_MEAN_LUMA = 24.0
MAXIMUM_BLACK_SHARE = 0.8
# How long a preview is waited for, and then for its exposure to settle.
FRAME_SECONDS = 30.0
SETTLE_SECONDS = 4.0
POLL_SECONDS = 1.0
# Every this many rows of the frame are measured.
SAMPLE_ROWS = 8

FILES = "files/frame.nv21 files/frame.tmp files/info.txt"
SECTION = re.compile(r"^== Camera HAL device \S+/(\d+) \(v[\d.]+\) static information: ==")
FACING = re.compile(r"^\s+Facing: (\w+)")
FOCAL = re.compile(r"android\.lens\.info\.availableFocalLengths \(")
VALUE = re.compile(r"\[\s*([\d.]+)")
API1_COUNT = re.compile(r"Number of public camera devices visible to API1: (\d+)")
OPEN = re.compile(r"Device (\d+) is open")
SENSITIVITY = re.compile(r"android\.sensor\.sensitivity \(\w+\): int32\[1\]\s*\[\s*(\d+)")
EXPOSURE = re.compile(r"android\.sensor\.exposureTime \(\w+\): int64\[1\]\s*\[\s*(\d+)")
PREVIEW = re.compile(r"preview=(\d+)x(\d+)")
MEASURED = re.compile(r"pixels=(\d+) mean=([\d.]+) black=([\d.]+)")

Lens = dict[str, Any]


def build_probe(directory: Path, java_home: Path) -> Path:
    """The camera probe, signed with a throwaway key by the JDK at `java_home`."""
    directory.mkdir(parents=True, exist_ok=True)
    path = os.environ.get("PATH", os.defpath)
    os.environ["PATH"] = f"{java_home / 'bin'}{os.pathsep}{path}"
    try:
        return probe.build_probe_apk(directory / "camera-probe.apk")
    finally:
        os.environ["PATH"] = path


def parse_cameras(dump: str) -> tuple[int, dict[str, tuple[str, float]]]:
    """From `dumpsys media.camera`: how many cameras Camera API 1 has, and the
    facing and focal length of each camera by id."""
    cameras: dict[str, tuple[str, float]] = {}
    current, facing, focal_next = None, "", False
    for line in dump.splitlines():
        if found := SECTION.match(line):
            current, facing = found[1], ""
        elif line.startswith("== "):
            current = None
        elif current is None:
            continue
        elif found := FACING.match(line):
            facing = found[1].lower()
        elif focal_next and (found := VALUE.search(line)):
            cameras[current] = (facing, float(found[1]))
        focal_next = bool(FOCAL.search(line))
    count = API1_COUNT.search(dump)
    return (int(count[1]) if count else len(cameras)), cameras


def lens_names(cameras: dict[str, tuple[str, float]]) -> dict[str, str]:
    """What a person calls each camera: the first of a side by the side, the
    others by how their focal length compares with its."""
    names: dict[str, str] = {}
    first: dict[str, float] = {}
    for identifier in sorted(cameras, key=int):
        side, focal = cameras[identifier]
        if side not in first:
            first[side], names[identifier] = focal, side
        elif focal < 0.9 * first[side]:
            names[identifier] = f"{side} ultra wide"
        elif focal > 1.1 * first[side]:
            names[identifier] = f"{side} tele"
        else:
            names[identifier] = f"{side} camera {identifier}"
    return names


def parse_live(dump: str) -> tuple[str, int, int]:
    """The open camera's id, and the sensitivity and exposure time of its latest
    frame; "" and zeros for what the dump does not say."""
    opened = OPEN.search(dump)
    frame = dump.partition("Latest received frame:")[2]
    iso, exposure = SENSITIVITY.search(frame), EXPOSURE.search(frame)
    return (
        opened[1] if opened else "",
        int(iso[1]) if iso else 0,
        int(exposure[1]) if exposure else 0,
    )


def reading(name: str, mean: float | None, black: float | None, iso: int, exposure: int) -> Lens:
    dark = mean is not None and black is not None
    dark = dark and (mean < MINIMUM_MEAN_LUMA or black > MAXIMUM_BLACK_SHARE)
    return {
        "lens": name,
        "mean": mean,
        "black": black,
        "iso": iso,
        "exposure_ns": exposure,
        "dark": dark,
    }


def describe(lenses: Sequence[Lens]) -> str:
    """The numbers of every lens, in one line."""
    words = []
    for lens in lenses:
        if lens["mean"] is None:
            words.append(f"{lens['lens']}: no picture")
            continue
        exposure = (
            f"ISO {lens['iso']}, {lens['exposure_ns'] / 1e6:.1f} ms"
            if lens["iso"] or lens["exposure_ns"]
            else "no exposure reported"
        )
        words.append(
            f"{lens['lens']}: mean {lens['mean']:.0f}, {100 * lens['black']:.0f}% black, {exposure}"
            + (" DARK" if lens["dark"] else "")
        )
    return "; ".join(words) if words else "no camera was looked at"


def dark_lenses(lenses: Sequence[Lens]) -> list[str]:
    return [lens["lens"] for lens in lenses if lens["dark"]]


def _lenses(names: Sequence[str]) -> str:
    """ "the back lens", "the back, front and back tele lenses"."""
    listed = f"{', '.join(names[:-1])} and {names[-1]}" if len(names) > 1 else names[0]
    return f"the {listed} lens{'es' if len(names) > 1 else ''}"


def refusal(lenses: Sequence[Lens]) -> str:
    """Why the camera tests must not start on this scene, in one sentence; ""
    when they may. A lens that gives no picture stops them only when it is the
    first of its side: without it the scene is not known."""
    again = "and run the same command again (--allow-dark-scene starts anyway)"
    if dark := dark_lenses(lenses):
        sides = {name.split()[0] for name in dark}
        where = {"back": "its back sees", "front": "its front (the screen side) sees"}
        turn = where.get(next(iter(sides))) if len(sides) == 1 else None
        see = "see" if len(dark) > 1 else "sees"
        return (
            f"no camera test ran because {_lenses(dark)} {see} a dark or covered scene: turn the "
            f"device so that {turn or 'both its sides see'} a lit room, take off what covers it, "
            f"{again}"
        )
    blind = [lens["lens"] for lens in lenses if lens["mean"] is None]
    if not lenses or {"back", "front"} & set(blind):
        which = _lenses(blind) if blind else "the guest's camera list"
        return (
            f"no camera test ran because {which} gave no picture, so the scene is not known: "
            f"look at the device's camera access {again}"
        )
    return ""


def _wait(stop: threading.Event, seconds: float) -> None:
    if stop.wait(seconds):
        raise cts_guest.GuestError("interrupted")


def _checked(result: tuple[int, str], what: str) -> str:
    code, output = result
    if code != 0:
        raise cts_guest.GuestError(f"cannot {what}: {output.strip()[-200:]}")
    return output


def measure_command(width: int, height: int) -> str:
    """The guest's own shell reduces the newest frame's luma to three numbers."""
    return (
        f"run-as {probe.PACKAGE} head -c {width * height} files/frame.nv21 "
        f"| od -An -v -tu1 -w{width} "
        f"| awk 'NR%{SAMPLE_ROWS}==1{{for(i=1;i<=NF;i++){{s+=$i;if($i<{BLACK_LUMA})b++;c++}}}}"
        'END{if(c)printf "pixels=%d mean=%.2f black=%.4f\\n",c,s/c,b/c}\''
    )


def _look(guest: cts_guest.Guest, stop: threading.Event, index: int, names: dict[str, str]) -> Lens:
    """One frame of Camera API 1's camera `index`, measured."""
    ids = sorted(names, key=int)
    fallback = names[ids[index]] if index < len(ids) else f"camera {index}"
    package = probe.PACKAGE
    guest.shell(f"am force-stop {package}; run-as {package} rm -f {FILES}")
    start = f"am start -n {probe.COMPONENT} --ei camera {index}"
    _checked(guest.shell(start), "start the camera probe")
    try:
        deadline = time.monotonic() + FRAME_SECONDS
        while "frame.nv21" not in guest.shell(f"run-as {package} ls files")[1].split():
            if time.monotonic() >= deadline:
                return reading(fallback, None, None, 0, 0)
            _wait(stop, POLL_SECONDS)
        _wait(stop, SETTLE_SECONDS)
        opened, iso, exposure = parse_live(
            _checked(guest.shell("dumpsys media.camera"), "read the cameras")
        )
        name = names.get(opened, fallback)
        info = _checked(guest.shell(f"run-as {package} cat files/info.txt"), "read the preview")
        size = PREVIEW.search(info)
        if size is None:
            raise cts_guest.GuestError("the camera probe did not state its preview size")
        command = measure_command(int(size[1]), int(size[2]))
        found = MEASURED.search(_checked(guest.shell(command), "measure the frame"))
        if found is None:
            return reading(name, None, None, iso, exposure)
        return reading(name, float(found[2]), float(found[3]), iso, exposure)
    finally:
        guest.shell(f"am force-stop {package}; run-as {package} rm -f {FILES}")


def measure(guest: cts_guest.Guest, apk: Path, stop: threading.Event) -> list[Lens]:
    """One reading of every camera of a guest whose camera access is on."""
    _checked(
        guest.adb("install", "-g", "-t", "-r", str(apk), timeout=180), "install the camera probe"
    )
    try:
        # The preview needs the probe in front.
        guest.shell("input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard")
        dump = _checked(guest.shell("dumpsys media.camera"), "read the cameras")
        count, cameras = parse_cameras(dump)
        names = lens_names(cameras)
        return [_look(guest, stop, index, names) for index in range(count)]
    finally:
        guest.adb("uninstall", probe.PACKAGE)
