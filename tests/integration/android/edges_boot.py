# SPDX-License-Identifier: GPL-2.0-or-later
"""What the display edges runner's boot rows read of a boot and how they judge it (run_android_edges.py: "boot shape").

The host that starts the guest may state the shape of its screen at boot (androidboot.kernarium.edges), and Android
then holds it before the launcher's first frame. These rows prove that from the guest's own record of one boot, which
is why this part is pure: it reads text (one poll of the guest, the events log, the framework's log lines, the dumps of
the window manager) and judges facts that the runner has already reduced to numbers and words, so that the tooling test
runs it on captured text and scripted facts without a guest.

The criteria of a boot with a value (design: the screen's shape at boot, section 5; t_L is the first
`wm_set_resumed_activity` of com.android.launcher3 in `logcat -b events`):

- `wm size` is the display's own size at every answer;
- `sys.kernarium.edges.boot` is `applied:<digest of the body>` at every reading, from the first;
- the display shows the cutout, the strip and the corners at a read that ends before t_L (and before the boot animation
  is done), and shows them at every read after it; the framework's boot line is before t_L;
- the list of `configuration_changed` values equals that of the boot with no value that the row ran just before it, and
  none after t_L carries a display or screen-layout bit (the launcher's own window configuration, -2147483648, may
  straddle t_L and is left out of the comparison);
- no crash, no ANR, no fatal signal and no illegal instruction in the logs.

For a boot with no value the state is `none` from the framework's boot line on (the line says `none` and is before t_L),
every read of the display and the one after the observation equal the geometry of a display that was told nothing (no
cutout, no strip, no corners, no padding: not "the shape that a boot before it showed"), the kernel command line has no
argument of the name at all, there is at least one read before t_L, and what the boot before it left (a cutout that the value
persisted) shows nothing of itself: the taskbar's window height and the navigationBars frame equal those of the control
boot's, in each navigation mode, and were measured (a measurement that is missing on both sides compares nothing).
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import dataclasses
import re
import subprocess
import threading
import time

STATE_PROPERTY = "sys.kernarium.edges.boot"
VALUE_PROPERTY = "ro.boot.kernarium.edges"
ARGUMENT = "androidboot.kernarium.edges"
# The state property is set by the framework's step, which logs its line first: a reading this many seconds after the line
# is empty only when the property was not set.
HOOK_SLACK = 2.0
NOT_MEASURED = "(none)"
PAD_COMMAND = "cmd overlay lookup --user 0 android android:dimen/rounded_corner_content_padding"
POLL_INTERVAL = 0.2
# One shell per poll: the uptime, `wm size`, the property, the padding, the layers of the system's own windows, the display
# device's line, the uptime again. A shape that is in force by the first read of the display ends before the second uptime.
POLL_COMMAND = (
    'echo U0=$(cut -d" " -f1 /proc/uptime); echo SIZE=$(wm size 2>&1 | tr "\\n" "|"); '
    f"echo STATE=$(getprop {STATE_PROPERTY}); echo BC=$(getprop sys.boot_completed); "
    f'echo PAD=$({PAD_COMMAND} 2>&1 | tr "\\n" "|"); '
    'echo SF=$(dumpsys SurfaceFlinger --list 2>&1 | grep -E "StatusBar|NavigationBar|Taskbar|BootAnimation" | tr "\\n" "|"); '
    'dumpsys display 2>&1 | grep "DisplayDeviceInfo{"; echo U1=$(cut -d" " -f1 /proc/uptime)'
)
# `logcat -v monotonic` counts the guest's uptime without its suspended time, as the events log of the design does.
LOGCAT_TIME = "-v monotonic"

TIME = r"^\s*\[?\s*(\d+\.\d+)\]?\s"
RESUMED = re.compile(TIME + r".*?\bwm_set_resumed_activity\b[^\[]*\[(\d+),([^,\]]+)")
CONFIGURATION = re.compile(TIME + r".*?\bconfiguration_changed:\s*(-?\d+)\s*$")
HOOK = re.compile(
    TIME
    + r".*?\bKernariumEdges\s*:\s+Andarium: (?:Android is told the screen's shape at boot \((\w+)\)|the screen's shape at boot: (\S+))"
)
CRASH_EVENTS = re.compile(
    r"\b(?:am_crash|am_anr)\b|Fatal signal|SIGILL|Illegal instruction|FATAL EXCEPTION|ANR in "
)
# ActivityInfo.CONFIG_*: the orientation, the screen layout, the screen size, the smallest screen size and the density.
DISPLAY_BITS = 0x80 | 0x100 | 0x400 | 0x800 | 0x1000
# CONFIG_ASSETS_PATHS (the sign bit): the launcher's own window, which may straddle t_L.
ASSETS_PATHS = -2147483648


# The window manager's safe-mode flag (dumpsys window prints `mSafeMode=true` for a start in Android's safe mode).
# (dumpsys's complaint about the pipe that grep closes after the match goes to stderr, which the shell reading joins to the output.)
SAFE_MODE_COMMAND = "dumpsys window 2>/dev/null | grep -o -m1 'mSafeMode=[a-z]*'"


def safe_mode_problem(reading: str) -> str | None:
    """None when the window manager says the start is a safe start; else what it said."""
    if reading.strip() == "mSafeMode=true":
        return None
    return f"the start was not in safe mode (the window manager reads {reading.strip()!r})"


SLOTS = ("edges_a", "edges_b")


def slot_states(listed: dict[str, bool]) -> dict[str, bool]:
    """The two slots as enabled or not: a slot the overlay manager does not list (the helper registers one the first time it
    commits to it, so data that never used B has none) shows nothing, like a slot that is listed and disabled."""
    return {name: bool(listed.get(name, False)) for name in SLOTS}


def boot_form(body: str, width: int, height: int) -> str:
    """The golden body `top=.. bottom=.. rt=.. rb=.. pad=..` as the value of the kernel argument."""
    fields = [item.split("=", 1)[1] for item in body.split()]
    return "/".join(["1", f"{width}x{height}", *fields])


# ---- the events log


def first_launcher_resume(events: str) -> float | None:
    for line in events.splitlines():
        found = RESUMED.match(line)
        if found and found.group(3).startswith("com.android.launcher3/"):
            return float(found.group(1))
    return None


def event_time(events: str, name: str) -> float | None:
    pattern = re.compile(TIME + r".*?\b" + name + r"\b")
    for line in events.splitlines():
        found = pattern.match(line)
        if found:
            return float(found.group(1))
    return None


def configuration_values(events: str) -> list[tuple[float, int]]:
    """Every `configuration_changed` of the events log, as (time, mask)."""
    return [
        (float(found.group(1)), int(found.group(2)))
        for found in map(CONFIGURATION.match, events.splitlines())
        if found
    ]


def has_display_bit(mask: int) -> bool:
    return bool(mask & DISPLAY_BITS)


def configuration_problems(
    valued: list[tuple[float, int]], control: list[tuple[float, int]] | None, t_l: float | None
) -> list[str]:
    """The boot with the value changes its configuration as the boot with none does, and none of it after t_L is the display's."""
    problems = []
    if control is not None:
        have = [mask for _, mask in valued if mask != ASSETS_PATHS]
        want = [mask for _, mask in control if mask != ASSETS_PATHS]
        if have != want:
            problems.append(
                f"the configuration_changed values are {have}, not {want} as in the boot with no value"
            )
    if t_l is not None:
        late = [(moment, mask) for moment, mask in valued if moment > t_l and has_display_bit(mask)]
        if late:
            problems.append(
                f"{len(late)} configuration_changed after t_L carry a display or screen-layout bit: {late[:6]}"
            )
    return problems


def hook_lines(log: str) -> list[tuple[float, str]]:
    """The framework's line of the boot: (time, the digest of the shape it applied, or the state it did not)."""
    found = map(HOOK.match, log.splitlines())
    return [(float(match.group(1)), match.group(2) or match.group(3)) for match in found if match]


# adbd logs the command of every shell it runs, and the command that reads the log for crashes names the words it looks for: its own line is
# not a crash.
OWN_COMMAND = re.compile(r"\badbd\s*:\s*adbd service requested\b")


def crash_lines(text: str) -> list[str]:
    """The lines of a log that are a crash, an ANR, a fatal signal or an illegal instruction."""
    return [
        line.strip()[:200]
        for line in text.splitlines()
        if CRASH_EVENTS.search(line) and not OWN_COMMAND.search(line)
    ]


# ---- the dumps

OFFSET = re.compile(r"mWindowOffset=\[[^\]]*\]")
HEIGHT = re.compile(r"windowHeight=\d+")
FRAME = re.compile(r"type=navigationBars frame=\[[^\]]*\]\[[^\]]*\]")


def first_match(pattern: re.Pattern[str], text: str, none: str = NOT_MEASURED) -> str:
    found = pattern.search(text)
    return found.group(0) if found else none


def navigation_mode(overlays: str) -> str:
    """The effective navigation mode: the last enabled navbar overlay of `cmd overlay list` (the list is in priority order), or
    threebutton, the framework's default, when none is enabled."""
    mode = "threebutton"
    for line in overlays.splitlines():
        found = re.match(
            r"\s*\[x\]\s+com\.android\.internal\.systemui\.navbar\.(gestural|threebutton|twobutton)\b",
            line,
        )
        if found:
            mode = found.group(1)
    return mode


def live_off_problems(
    label: str, control: tuple[str, str], after: list[tuple[str, str]]
) -> list[str]:
    """A shape taken away while the taskbar is up (Whole screen to Safe area): the taskbar's window height and the navigationBars
    frame, each as (height, frame), equal the control's (the boot that was told nothing) at every measurement after it, and
    were measured at all."""
    problems = []
    if NOT_MEASURED in control:
        problems.append(
            f"{label}: the control's taskbar window height or navigationBars frame was not measured: {control}"
        )
    if not after:
        problems.append(f"{label}: nothing was measured after the shape was taken away")
    for index, measured in enumerate(after):
        if NOT_MEASURED in measured:
            problems.append(
                f"{label}: the taskbar window height or navigationBars frame was not measured after it (measurement {index + 1}): {measured}"
            )
        elif measured != control:
            problems.append(
                f"{label}: after the shape was taken away (measurement {index + 1}) the taskbar window height and navigationBars frame "
                f"are {measured}, not the control's {control}"
            )
    return problems


# ---- one poll of the guest


@dataclasses.dataclass
class Poll:
    at: float  # the host's monotonic clock when the answer arrived
    before: float  # the guest's uptime before the display was read
    after: float  # and after: the shape was in force by then
    size: str
    state: str
    completed: str
    padding: str  # `cmd overlay lookup` of the padding, as the poll read it
    devices: list[str]  # the DisplayDeviceInfo lines
    layers: str = ""  # SurfaceFlinger's layers of SystemUI and the boot animation, '|' separated


def parse_poll(text: str, at: float) -> Poll | None:
    fields: dict[str, str] = {}
    devices = []
    for line in text.splitlines():
        if line.lstrip().startswith("DisplayDeviceInfo{"):
            devices.append(line.strip())
            continue
        key, separator, value = line.partition("=")
        if separator and key in ("U0", "U1", "SIZE", "STATE", "BC", "PAD", "SF"):
            fields[key] = value.strip()

    def number(key: str) -> float | None:
        try:
            return float(fields[key])
        except (KeyError, ValueError):
            return None

    # A poll whose uptimes were not measured (a missing or unreadable number) says nothing about when it read: it is not taken for
    # a read at the start of the boot.
    before, after = number("U0"), number("U1")
    if before is None or after is None:
        return None
    return Poll(
        at,
        before,
        after,
        fields.get("SIZE", ""),
        fields.get("STATE", ""),
        fields.get("BC", ""),
        fields.get("PAD", "").replace("|", "\n"),
        devices,
        fields.get("SF", ""),
    )


class EarlyWatch:
    """Reads the guest from the moment its adb exists until stopped, and keeps every answer. It has the start/finish of the
    runner's own boot watch, so that `start_guest` takes either."""

    def __init__(self) -> None:
        self.polls: list[Poll] = []
        self.stopped = threading.Event()
        self.thread: threading.Thread | None = None

    def start(self, guest) -> None:
        self.thread = threading.Thread(target=self.run, args=(guest,), daemon=True)
        self.thread.start()

    def run(self, guest) -> None:
        while not self.stopped.is_set():
            try:
                result = guest.adb_run("shell", POLL_COMMAND, timeout=60)
                poll = parse_poll(result.stdout.decode(errors="replace"), time.monotonic())
                if poll is not None:
                    self.polls.append(poll)
            except (subprocess.TimeoutExpired, OSError):
                pass  # the guest is not there yet
            self.stopped.wait(POLL_INTERVAL)

    def finish(self) -> None:
        self.stopped.set()
        if self.thread is not None:
            self.thread.join(90)


# ---- the facts of one boot, and their judgement


@dataclasses.dataclass
class Facts:
    """What the runner read of one boot, reduced to what is judged. `reads` is each poll's read of the display as
    (guest uptime before, after, whether it equals the geometry the boot is to show: the shape for a value, the geometry of
    a display that was told nothing for none)."""

    label: str
    value: str | None
    digest: str | None  # of the shape the value states
    width: int
    height: int
    sizes: list[str]  # the `wm size` answers
    states: list[
        tuple[float | None, str]
    ]  # (uptime after the poll's display read, sys.kernarium.edges.boot)
    reads: list[tuple[float, float, bool]]
    final_shows: (
        bool | None
    )  # the display after the observation equals the expected geometry; None when it could not be read
    final_note: str = ""
    t_l: float | None = None
    marks: dict[str, float | None] = dataclasses.field(default_factory=dict)
    configuration: list[tuple[float, int]] = dataclasses.field(default_factory=list)
    hooks: list[tuple[float, str]] = dataclasses.field(default_factory=list)
    crashes: list[str] = dataclasses.field(default_factory=list)
    cmdline: str = ""
    mode: str = ""
    frame: str = ""
    window_height: str = ""
    offset: str = ""


def cmdline_problem(cmdline: str, value: str | None) -> str | None:
    """The kernel command line carries the argument once with exactly the value, or (for none) no argument of that name at all:
    whole arguments are compared, so a stray argument with another value or a bare one is not taken for the run's."""
    found = [argument for argument in cmdline.split() if argument.split("=", 1)[0] == ARGUMENT]
    want = [f"{ARGUMENT}={value}"] if value else []
    if found == want:
        return None
    return f"the kernel command line does not agree with the run (arguments {found}, expected {want}): {cmdline.strip()[-300:]}"


def state_problems(facts: Facts) -> list[str]:
    """The state property of the boot: applied:<digest> for a value, none for no value, from its first non-empty reading on, and
    never empty after the framework's boot line (the readings keep the empty ones: before the framework's step the property is
    not set, and after it a reading that is empty is a property that was not set)."""
    want = f"applied:{facts.digest}" if facts.value else "none"
    if not facts.states:
        return [f"{STATE_PROPERTY} was never read"]
    given = [state for _, state in facts.states if state]
    if not given:
        return [f"{STATE_PROPERTY} was empty at all {len(facts.states)} readings"]
    if given[0] != want:
        return [f"the first reading of {STATE_PROPERTY} is {given[0]!r}, not {want!r}"]
    problems = []
    odd = sorted({state for state in given if state != want})
    if odd:
        problems.append(f"{STATE_PROPERTY} changed: {odd}")
    if facts.hooks:
        empty = [
            when
            for when, state in facts.states
            if not state and when is not None and when > facts.hooks[0][0] + HOOK_SLACK
        ]
        if empty:
            problems.append(
                f"{STATE_PROPERTY} is empty at guest uptime {empty[:3]}, after the framework's boot line at {facts.hooks[0][0]}"
            )
    return problems


def judge_boot(facts: Facts, control: Facts | None) -> tuple[list[str], list[str]]:
    """(the problems, the lines to report) of one boot. `control` is the boot with no value that the row ran just before a
    boot with one (the configuration changes of the two are compared), and just before a boot with none that follows one with
    a value (the taskbar's window and the navigationBars frame are compared)."""
    problems: list[str] = []
    lines: list[str] = []
    label = facts.label
    lines.append(
        f"{label}: value {facts.value or '(none)'}; t_L {facts.t_l}; navigation {facts.mode}; "
        f"marks {facts.marks}"
    )
    problem = cmdline_problem(facts.cmdline, facts.value)
    if problem:
        problems.append(problem)
    expected_size = f"Physical size: {facts.width}x{facts.height}"
    sized = [size for size in facts.sizes if "size:" in size]
    if not sized:
        problems.append("no answer of `wm size` was read")
    elif any(expected_size not in size or "Override" in size for size in sized):
        problems.append(f"`wm size` is not {expected_size} at every answer: {sorted(set(sized))}")
    problems += state_problems(facts)
    # the framework's own line of the boot, with a value and with none: it says what it did, and before t_L
    want_hook = facts.digest if facts.value else "none"
    if not facts.hooks:
        problems.append("no `KernariumEdges` boot line of the framework in the log")
    elif facts.t_l is not None and facts.hooks[0][0] >= facts.t_l:
        problems.append(
            f"the framework's boot line ({facts.hooks[0][0]}) is not before t_L ({facts.t_l})"
        )
    elif facts.hooks[0][1] != want_hook:
        problems.append(f"the framework's boot line names {facts.hooks[0][1]!r}, not {want_hook!r}")
    if facts.t_l is not None and not any(after < facts.t_l for _, after, _ in facts.reads):
        problems.append(f"no display read ends before t_L ({len(facts.reads)} reads)")
    if facts.value is None:
        # Every read, and the one after the observation, equals the geometry of a display that was told nothing: a corner or
        # a padding that is left is a difference, whether or not the rest of the previous shape is there.
        differing = [before for before, _, equals in facts.reads if not equals]
        if differing:
            problems.append(
                f"{len(differing)} display read(s) differ from the geometry of a display that was told nothing "
                f"(guest uptime {differing[:4]})"
            )
        if facts.final_shows is None:
            problems.append(
                f"the display after the observation was not read{': ' + facts.final_note if facts.final_note else ''}"
            )
        elif not facts.final_shows:
            problems.append(
                "the display after the observation differs from the geometry of a display that was told nothing"
                f"{': ' + facts.final_note if facts.final_note else ''}"
            )
        for name, have in (
            ("taskbar window height", facts.window_height),
            ("navigationBars frame", facts.frame),
        ):
            if have == NOT_MEASURED:
                problems.append(f"the {name} was not measured")
        if control is not None:
            for name, have, want in (
                ("taskbar window height", facts.window_height, control.window_height),
                ("navigationBars frame", facts.frame, control.frame),
            ):
                if want == NOT_MEASURED:
                    problems.append(
                        f"the control's {name} was not measured: nothing to compare with"
                    )
                elif have != want:
                    problems.append(
                        f"{name} {have} is not the control's {want}: the cutout of the boot before is still laid out"
                    )
            lines.append(
                f"{label}: taskbar {facts.window_height}, {facts.frame}; the control's {control.window_height}, {control.frame}"
            )
    else:
        first = next(
            (
                (before, after, index)
                for index, (before, after, shows) in enumerate(facts.reads)
                if shows
            ),
            None,
        )
        if first is None:
            problems.append("no display read shows the shape")
        else:
            lost = [before for before, _, shows in facts.reads[first[2] :] if not shows]
            lines.append(
                f"{label}: the display shows the shape from the read at guest uptime {first[0]} to {first[1]}; "
                f"{len(facts.reads)} reads, {len(lost)} after it that lose it"
            )
            if lost:
                problems.append(f"the display loses the shape again at {lost[:5]}")
            if facts.t_l is not None and first[1] >= facts.t_l:
                problems.append(f"the shape is not in force before t_L ({first[1]} >= {facts.t_l})")
            done = facts.marks.get("wm_boot_animation_done")
            if done is not None and first[1] >= done:
                problems.append(
                    f"the shape is not in force before the boot animation is done ({first[1]} >= {done})"
                )
        if facts.final_shows is None:
            problems.append(
                f"the display after the observation was not read{': ' + facts.final_note if facts.final_note else ''}"
            )
        elif not facts.final_shows:
            problems.append(
                f"the display after the observation does not show the shape{': ' + facts.final_note if facts.final_note else ''}"
            )
        problems += configuration_problems(
            facts.configuration, control.configuration if control else None, facts.t_l
        )
        lines.append(f"{label}: configuration_changed {[mask for _, mask in facts.configuration]}")
    if facts.t_l is None:
        problems.append("no wm_set_resumed_activity of the launcher in the events log")
    if facts.crashes:
        problems.append(
            f"{len(facts.crashes)} crash, ANR, fatal signal or illegal instruction line(s): {facts.crashes[:4]}"
        )
    return problems, lines
