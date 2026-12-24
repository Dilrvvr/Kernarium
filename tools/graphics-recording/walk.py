#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The walk that draws what is recorded: system programs only.

The launcher's app drawer, Settings, the notification shade, the recents
screen and the keyboard, each proven by what the screen shows. A change to what
the walk opens or how it moves is a new revision of the walk
(recording_contract.WALK), and the recording is made again.
"""

from __future__ import annotations

import html
import subprocess
import time
import xml.etree.ElementTree as ElementTree
from pathlib import Path

SETTINGS = "com.android.settings/.Settings"
SETTINGS_PACKAGE = "com.android.settings"
FILES = "com.android.documentsui/.files.FilesActivity"
PHOTOS = "org.lineageos.glimpse/.MainActivity"
# The display the walk's swipes and taps are written for.
WIDTH, HEIGHT = 720, 1280
OPEN_DRAWER = "input swipe 360 1100 360 100 100"
CLOSE_DRAWER = "input swipe 360 300 360 1100 100"


class WalkError(Exception):
    pass


class Guest:
    """The booted guest, driven over ADB."""

    def __init__(self, adb: Path, serial: str, pictures: Path, note) -> None:
        self.adb, self.serial, self.pictures, self.note = str(adb), serial, pictures, note
        self.failed: list[str] = []
        pictures.mkdir(parents=True, exist_ok=True)

    def shell(self, text: str, timeout: int = 60) -> str:
        return subprocess.run(
            [self.adb, "-s", self.serial, "shell", text],
            capture_output=True,
            text=True,
            errors="replace",
            timeout=timeout,
            check=False,
        ).stdout

    def picture(self, name: str) -> None:
        data = subprocess.run(
            [self.adb, "-s", self.serial, "exec-out", "screencap", "-p"],
            capture_output=True,
            timeout=90,
            check=False,
        ).stdout
        (self.pictures / f"{name}.png").write_bytes(data)

    def nodes(self) -> list[tuple[str, str, tuple[int, int]]]:
        """(text, description, centre) of every node on the screen."""
        self.shell("uiautomator dump /sdcard/walk.xml >/dev/null 2>&1", timeout=90)
        return parse_nodes(self.shell("cat /sdcard/walk.xml"))

    def labels(self) -> list[str]:
        return [text or description for text, description, _ in self.nodes() if text or description]

    def find(self, word: str, *, exact: bool = True) -> tuple[int, int] | None:
        for text, description, centre in self.nodes():
            if exact and word in (text, description):
                return centre
            if not exact and word.lower() in (text or description).lower():
                return centre
        return None

    def focused(self) -> str:
        return " ".join(
            self.shell("dumpsys window | grep -E 'mCurrentFocus|mFocusedApp' | head -3").split()
        )

    def check(self, name: str, shown: bool) -> None:
        self.note(f"check {name}: {'ok' if shown else 'NOT SHOWN'}")
        if not shown:
            self.failed.append(name)

    def act(self, command: str, hold: float) -> None:
        self.shell(command)
        time.sleep(hold)


def parse_nodes(xml: str) -> list[tuple[str, str, tuple[int, int]]]:
    """The nodes of a uiautomator dump; none for a dump that is not one."""
    start = xml.find("<")
    if start < 0:
        return []
    try:
        tree = ElementTree.fromstring(xml[start:])
    except ElementTree.ParseError:
        return []
    found = []
    for node in tree.iter("node"):
        bounds = node.get("bounds", "").replace("][", ",").strip("[]").split(",")
        if len(bounds) != 4 or not all(part.lstrip("-").isdigit() for part in bounds):
            continue
        left, top, right, bottom = map(int, bounds)
        found.append(
            (
                html.unescape(node.get("text", "")),
                html.unescape(node.get("content-desc", "")),
                ((left + right) // 2, (top + bottom) // 2),
            )
        )
    return found


def home(guest: Guest) -> None:
    guest.shell("input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard; input keyevent KEYCODE_HOME")


def prepare(guest: Guest) -> None:
    """Portrait, awake and offline, with the keyboard shown beside a hardware one."""
    guest.shell("settings put system accelerometer_rotation 0; settings put system user_rotation 0")
    guest.shell(
        "svc power stayon true; svc wifi disable; svc data disable; "
        "settings put secure show_ime_with_hard_keyboard 1"
    )
    home(guest)
    time.sleep(3)


def drawer_open(guest: Guest) -> bool:
    return "Search apps" in guest.labels()


def drawer(guest: Guest) -> None:
    """The app drawer flung open, scrolled and flung closed, twice."""
    home(guest)
    time.sleep(3)
    for turn in (1, 2):
        guest.act(OPEN_DRAWER, 4)
        opened = drawer_open(guest)
        if not opened:
            guest.act(OPEN_DRAWER, 4)
            opened = drawer_open(guest)
        guest.picture(f"drawer-{turn}")
        guest.check(f"drawer-{turn}", opened)
        guest.act("input swipe 360 800 360 400 200", 1.5)
        guest.act(CLOSE_DRAWER, 2.5)
    guest.check(
        "drawer-closed", not drawer_open(guest) and "NotificationShade" not in guest.focused()
    )
    guest.act("input keyevent KEYCODE_HOME", 3)


def settings(guest: Guest) -> None:
    guest.shell(f"am force-stop {SETTINGS_PACKAGE}")
    guest.act(f"am start -n {SETTINGS}", 5)
    guest.picture("settings")
    guest.check("settings", SETTINGS_PACKAGE in guest.focused())
    for word, name in (("Network & internet", "network"), ("Display", "display")):
        centre = guest.find(word)
        if centre:
            guest.act(f"input tap {centre[0]} {centre[1]}", 4)
            guest.picture(f"settings-{name}")
            guest.act("input keyevent KEYCODE_BACK", 2)
        guest.check(f"settings-{name}", centre is not None)
    for _ in range(3):
        guest.act("input swipe 360 900 360 350 250", 1.2)
    guest.act("input swipe 360 350 360 900 250", 1.2)
    guest.act("input keyevent KEYCODE_HOME", 3)


def shade(guest: Guest) -> None:
    home(guest)
    time.sleep(2)
    for turn in (1, 2):
        guest.act("cmd statusbar expand-notifications", 3)
        if turn == 1:
            guest.picture("shade")
            state = guest.shell("dumpsys window | grep -E 'mCurrentFocus' | head -1")
            guest.check("shade", "NotificationShade" in state)
        guest.act("cmd statusbar expand-settings", 3)
        if turn == 1:
            guest.picture("shade-settings")
        guest.act("cmd statusbar collapse", 3)


def recents(guest: Guest) -> None:
    for component in (SETTINGS, FILES, PHOTOS):
        guest.act(f"am start -n {component}", 5)
    guest.act("input keyevent KEYCODE_APP_SWITCH", 4)
    guest.picture("recents")
    state = guest.focused().lower()
    guest.check("recents", "launcher" in state or "recents" in state)
    guest.act("input swipe 200 600 560 600 300", 2)
    guest.act("input swipe 200 600 560 600 300", 2)
    guest.picture("recents-scrolled")
    guest.act("input swipe 560 600 200 600 300", 2)
    guest.act("input tap 360 640", 4)
    guest.picture("recents-picked")
    guest.act("input keyevent KEYCODE_HOME", 3)


def keyboard(guest: Guest) -> None:
    guest.shell(f"am force-stop {SETTINGS_PACKAGE}")
    guest.act(f"am start -n {SETTINGS}", 5)
    centre = guest.find("Search", exact=False)
    if centre is None:
        guest.check("keyboard", False)
        return
    guest.act(f"input tap {centre[0]} {centre[1]}", 5)
    guest.act("input text hello", 3)
    guest.picture("keyboard")
    guest.check(
        "keyboard", "mInputShown=true" in guest.shell("dumpsys input_method | grep -m1 mInputShown")
    )
    guest.act("input keyevent KEYCODE_BACK", 2)
    guest.act("input keyevent KEYCODE_BACK", 2)
    guest.act("input keyevent KEYCODE_HOME", 3)


STEPS = (prepare, drawer, settings, shade, recents, keyboard)


def walk(guest: Guest) -> None:
    """The whole walk; fails after it when a screen did not show."""
    for step in STEPS:
        guest.note(f"walk: {step.__name__}")
        step(guest)
    if guest.failed:
        raise WalkError("the walk did not show: " + ", ".join(guest.failed))
