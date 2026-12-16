#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Plasma desktop of the Deckarium image: the switch between it and Steam's session, the units that keep
the two apart, and the launchers of the desktop folder."""

from __future__ import annotations

import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

__import__("sys").dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
PRODUCER = ROOT / "tools/rootfs/steam-x86_64"
OVERLAY = PRODUCER / "overlay"
LIBEXEC = OVERLAY / "usr/local/libexec"
UNITS = OVERLAY / "etc/systemd/system"
SELECT = OVERLAY / "usr/bin/steamos-session-select"
BAZAAR = OVERLAY / "usr/local/bin/kernarium-bazaar"
SESSION = OVERLAY / "usr/local/bin/kernarium-desktop-session"
sys.path.insert(0, str(LIBEXEC))


def load(name: str, path: Path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    assert spec
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    loader.exec_module(module)
    return module


session = load("desktop_session_switch", LIBEXEC / "kernarium-session")


def unit_settings(path: Path) -> dict[str, list[str]]:
    """Every `Key=Value` of a unit file, by key, in order of appearance."""
    found: dict[str, list[str]] = {}
    for line in path.read_text().splitlines():
        if line and not line.startswith(("#", "[")) and "=" in line:
            key, _, value = line.partition("=")
            found.setdefault(key, []).append(value)
    return found


class Runner:
    """A stand-in for subprocess.run that records each command and answers from a table."""

    def __init__(self, answers: dict[tuple[str, ...], tuple[int, str, str]] | None = None) -> None:
        self.calls: list[list[str]] = []
        self.answers = answers or {}
        self.sessions: list[list[dict]] = []

    def __call__(self, command: list[str], seconds: float) -> subprocess.CompletedProcess:
        self.calls.append(command)
        if command[:2] == ["loginctl", "list-sessions"]:
            rows = (
                self.sessions.pop(0)
                if len(self.sessions) > 1
                else (self.sessions[0] if self.sessions else [])
            )
            return subprocess.CompletedProcess(command, 0, json.dumps(rows), "")
        code, out, err = self.answers.get(tuple(command), (0, "", ""))
        return subprocess.CompletedProcess(command, code, out, err)


def row(session_id: str, uid: int = 1000, seat: str | None = "seat0") -> dict:
    return {"session": session_id, "uid": uid, "user": "deck", "seat": seat}


class Clock:
    def __init__(self) -> None:
        self.now = 0.0

    def __call__(self) -> float:
        return self.now

    def sleep(self, seconds: float) -> None:
        self.now += seconds


class Quiet(unittest.TestCase):
    """The switcher says what it does on the console; the tests do not need to hear it."""

    def setUp(self) -> None:
        self.enterContext(contextlib.redirect_stdout(io.StringIO()))
        self.enterContext(contextlib.redirect_stderr(io.StringIO()))


class SeatSessions(unittest.TestCase):
    def test_only_sessions_of_the_session_user_on_the_seat_count(self) -> None:
        runner = Runner()
        runner.sessions = [
            [row("1", seat=None), row("2"), row("3", uid=0), row("4", seat="seat1"), row("5")]
        ]
        self.assertEqual(session.seat_sessions(runner), ["2", "5"])

    def test_a_failing_or_unreadable_list_is_an_error(self) -> None:
        for code, out in ((1, ""), (0, "not json")):
            with self.subTest(code=code):

                def run(
                    command: list[str], seconds: float, code=code, out=out
                ) -> subprocess.CompletedProcess:
                    return subprocess.CompletedProcess(command, code, out, "")

                with self.assertRaises(RuntimeError):
                    session.seat_sessions(run)


class ClearSeat(Quiet):
    def test_a_free_seat_is_left_alone(self) -> None:
        runner = Runner()
        runner.sessions = [[row("1", seat=None)]]
        clock = Clock()
        self.assertTrue(session.clear_seat(runner, clock.sleep, clock))
        self.assertEqual([call[1] for call in runner.calls], ["list-sessions"])

    def test_a_session_on_the_seat_is_ended_and_waited_for(self) -> None:
        runner = Runner()
        runner.sessions = [[row("7")], [row("7")], [row("7")], []]
        clock = Clock()
        self.assertTrue(session.clear_seat(runner, clock.sleep, clock))
        self.assertIn(["loginctl", "terminate-session", "7"], runner.calls)
        self.assertIn(["systemctl", "stop", "--no-block", "session-7.scope"], runner.calls)
        self.assertNotIn("kill", [call[1] for call in runner.calls])

    def test_a_session_that_stays_is_killed_and_then_given_up(self) -> None:
        runner = Runner()
        runner.sessions = [[row("7")]]
        clock = Clock()
        self.assertFalse(session.clear_seat(runner, clock.sleep, clock))
        self.assertLess(
            runner.calls.index(["loginctl", "terminate-session", "7"]),
            runner.calls.index(
                ["systemctl", "kill", "--signal=SIGKILL", "--kill-whom=all", "session-7.scope"]
            ),
        )
        self.assertLessEqual(clock.now, session.LEAVE_SECONDS + session.KILLED_SECONDS + 1)

    def test_a_session_that_leaves_after_the_kill_is_cleared(self) -> None:
        runner = Runner()
        clock = Clock()

        def answer(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            runner.calls.append(command)
            if command[:2] == ["loginctl", "list-sessions"]:
                rows = [row("7")] if not any(c[1] == "kill" for c in runner.calls) else []
                return subprocess.CompletedProcess(command, 0, json.dumps(rows), "")
            return subprocess.CompletedProcess(command, 0, "", "")

        self.assertTrue(session.clear_seat(answer, clock.sleep, clock))

    def test_the_command_never_stops_a_start(self) -> None:
        def broken(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(command, 1, "", "no logind")

        original = session.clear_seat
        session.clear_seat = lambda *args, **kwargs: original(broken, lambda _: None)
        try:
            self.assertEqual(session.main(["clear-seat"]), 0)
        finally:
            session.clear_seat = original


class Switch(Quiet):
    def commands(self, runner: Runner) -> list[str]:
        return [" ".join(call) for call in runner.calls]

    def test_to_the_desktop_steam_is_asked_to_exit_then_stopped_and_the_desktop_started(
        self,
    ) -> None:
        runner = Runner()
        self.assertEqual(session.switch("desktop", runner), 0)
        self.assertEqual(
            self.commands(runner),
            [
                "/usr/local/libexec/steam-shutdown",
                "systemctl stop steam-gaming.service",
                "systemctl start kernarium-desktop.service",
            ],
        )

    def test_to_gaming_the_desktop_is_stopped_and_steam_started(self) -> None:
        runner = Runner()
        self.assertEqual(session.switch("gaming", runner), 0)
        self.assertEqual(
            self.commands(runner),
            ["systemctl stop kernarium-desktop.service", "systemctl start steam-gaming.service"],
        )

    def test_a_desktop_that_does_not_start_gives_the_seat_back_to_steam(self) -> None:
        runner = Runner({("systemctl", "start", "kernarium-desktop.service"): (1, "", "failed")})
        self.assertEqual(session.switch("desktop", runner), 1)
        self.assertEqual(
            self.commands(runner)[-2:],
            ["systemctl reset-failed steam-gaming.service", "systemctl start steam-gaming.service"],
        )

    def test_a_stop_that_fails_still_starts_the_other_session(self) -> None:
        runner = Runner({("systemctl", "stop", "kernarium-desktop.service"): (1, "", "busy")})
        self.assertEqual(session.switch("gaming", runner), 0)
        self.assertEqual(self.commands(runner)[-1], "systemctl start steam-gaming.service")

    def test_steam_that_does_not_start_is_reported(self) -> None:
        runner = Runner({("systemctl", "start", "steam-gaming.service"): (1, "", "failed")})
        self.assertEqual(session.switch("gaming", runner), 1)

    def test_the_command_line_names_one_of_two_sessions(self) -> None:
        self.assertEqual(session.main(["switch", "elsewhere"]), 2)
        self.assertEqual(session.main([]), 2)


class SelectStandIn(unittest.TestCase):
    """steamos-session-select, run with its three commands replaced."""

    def run_select(self, *arguments: str) -> tuple[int, list[str], str]:
        with tempfile.TemporaryDirectory() as directory:
            bin_directory = Path(directory)
            log = bin_directory / "log"
            for name in ("logger", "systemctl"):
                program = bin_directory / name
                program.write_text(f'#!/bin/sh\necho "{name} $*" >> "{log}"\n')
                program.chmod(0o755)
            result = subprocess.run(
                ["/bin/sh", str(SELECT), *arguments],
                capture_output=True,
                text=True,
                env={"PATH": f"{bin_directory}:/usr/bin:/bin"},
            )
            lines = log.read_text().splitlines() if log.exists() else []
            return result.returncode, lines, result.stderr

    def test_the_sessions_of_the_desktop_ask_for_the_desktop(self) -> None:
        for argument in (
            "plasma",
            "plasma-persistent",
            "plasma-wayland-persistent",
            "plasma-x11-persistent",
            "desktop",
        ):
            with self.subTest(argument=argument):
                code, lines, _ = self.run_select(argument)
                self.assertEqual(code, 0)
                self.assertEqual(
                    lines[0], f"logger -t steamos-session-select -- called with: {argument}"
                )
                self.assertEqual(
                    lines[1], "systemctl start --no-block kernarium-session-switch@desktop.service"
                )

    def test_gamescope_and_no_argument_ask_for_steam(self) -> None:
        for arguments in (("gamescope",), ("gaming",), ()):
            with self.subTest(arguments=arguments):
                code, lines, _ = self.run_select(*arguments)
                self.assertEqual(code, 0)
                self.assertEqual(
                    lines[1], "systemctl start --no-block kernarium-session-switch@gaming.service"
                )

    def test_another_session_is_refused_and_logged(self) -> None:
        code, lines, error = self.run_select("sddm")
        self.assertEqual(code, 1)
        self.assertIn("unknown session", error)
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith("logger "))


class Units(unittest.TestCase):
    def test_the_desktop_session_is_never_enabled_and_always_hands_the_seat_to_steam(self) -> None:
        text = (UNITS / "kernarium-desktop.service").read_text()
        self.assertNotIn("[Install]", text)
        settings = unit_settings(UNITS / "kernarium-desktop.service")
        # Two different units: systemd does not propagate an exit status to one named by both.
        self.assertEqual(settings["OnSuccess"], ["kernarium-session-switch@gaming.service"])
        self.assertEqual(settings["OnFailure"], ["steam-gaming.service"])
        self.assertEqual(settings["SuccessExitStatus"], ["143"])
        self.assertIn("steam-gaming.service", settings["Conflicts"][0].split())
        self.assertIn("getty@tty1.service", settings["Conflicts"][0].split())
        self.assertNotIn("Restart", settings)
        self.assertEqual(settings["User"], ["deck"])
        self.assertEqual(settings["TTYPath"], ["/dev/tty1"])
        for line in (PRODUCER / "enabled-units.txt").read_text().splitlines():
            self.assertNotIn("desktop", line)
            self.assertNotIn("switch", line)

    def test_no_process_of_the_desktop_holds_a_capability_bubblewrap_would_refuse(self) -> None:
        # pam_systemd makes CAP_WAKE_ALARM ambient for a local session; the sandbox of Flatpak refuses
        # to start from a process with a capability that is not setuid. Dropping only that capability
        # from the bounding set keeps the setuid helpers (FUSE, sudo) working.
        settings = unit_settings(UNITS / "kernarium-desktop.service")
        self.assertEqual(settings["CapabilityBoundingSet"], ["~CAP_WAKE_ALARM"])
        self.assertNotIn("AmbientCapabilities", settings)

    def test_each_session_clears_the_seat_before_it_starts(self) -> None:
        for name in ("steam-gaming.service", "kernarium-desktop.service"):
            with self.subTest(name=name):
                starts = unit_settings(UNITS / name)["ExecStartPre"]
                self.assertEqual(starts[0], "+/usr/local/libexec/kernarium-session clear-seat")

    def test_steam_and_the_desktop_exclude_each_other(self) -> None:
        gaming = unit_settings(UNITS / "steam-gaming.service")["Conflicts"][0].split()
        self.assertIn("kernarium-desktop.service", gaming)

    def test_a_start_may_take_the_wait_for_the_seat(self) -> None:
        for name in ("steam-gaming.service", "kernarium-desktop.service"):
            seconds = int(unit_settings(UNITS / name)["TimeoutStartSec"][0])
            self.assertGreater(seconds, session.LEAVE_SECONDS + session.KILLED_SECONDS)

    def test_the_switch_is_a_unit_of_its_own_with_room_for_both_waits(self) -> None:
        settings = unit_settings(UNITS / "kernarium-session-switch@.service")
        self.assertEqual(settings["Type"], ["oneshot"])
        self.assertEqual(settings["ExecStart"], ["/usr/local/libexec/kernarium-session switch %i"])
        needed = session.ASK_SECONDS + session.STOP_SECONDS + session.START_SECONDS
        self.assertGreaterEqual(int(settings["TimeoutStartSec"][0]), needed)

    def test_the_polkit_rule_answers_for_the_wheel_user_of_the_session_and_of_flatpak(self) -> None:
        rule = (OVERLAY / "etc/polkit-1/rules.d/49-deckarium.rules").read_text()
        session_rule, _, flatpak_rule = rule.partition(
            'action.id.indexOf("org.freedesktop.Flatpak.")'
        )
        for condition in ('subject["local"]', "subject.active", 'subject.isInGroup("wheel")'):
            self.assertIn(condition, session_rule)
        # A Flatpak app is not in the login session, so its own install or appstream update is Flatpak's
        # action of the wheel group alone, and nothing else is answered outside the session.
        self.assertIn('=== 0 && subject.isInGroup("wheel")', flatpak_rule)
        self.assertNotIn("subject.active", flatpak_rule)
        self.assertEqual(rule.count("polkit.Result.YES"), 2)


class Launchers(unittest.TestCase):
    def test_every_script_is_valid_shell_and_executable(self) -> None:
        for path in (SELECT, BAZAAR, SESSION):
            with self.subTest(path=path.name):
                self.assertTrue(path.stat().st_mode & stat.S_IXUSR)
                subprocess.run(["/bin/sh", "-n", str(path)], check=True)

    def test_the_desktop_entries_name_the_commands_the_image_has(self) -> None:
        entries = {}
        for name in ("kernarium-bazaar", "kernarium-return-to-gaming"):
            text = (OVERLAY / f"usr/share/applications/{name}.desktop").read_text()
            entries[name] = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
            self.assertEqual(entries[name]["Type"], "Application")
        self.assertEqual(entries["kernarium-bazaar"]["Exec"], "kernarium-bazaar")
        self.assertEqual(entries["kernarium-bazaar"]["Name"], "Bazaar")
        self.assertEqual(
            entries["kernarium-return-to-gaming"]["Exec"], "steamos-session-select gamescope"
        )
        self.assertEqual(entries["kernarium-return-to-gaming"]["Name"], "Return to Gaming Mode")
        # The session script copies exactly these two to the desktop folder.
        self.assertIn("kernarium-bazaar kernarium-return-to-gaming", SESSION.read_text())

    def test_both_sessions_list_the_apps_flatpak_exports(self) -> None:
        for path in (SESSION, OVERLAY / "usr/local/bin/steam-gaming-session"):
            with self.subTest(path=path.name):
                text = path.read_text()
                self.assertIn("/var/lib/flatpak/exports/share", text)
                self.assertIn("$HOME/.local/share/flatpak/exports/share", text)

    def test_the_desktop_session_has_no_display_manager_and_no_user_manager_boot(self) -> None:
        text = SESSION.read_text()
        self.assertIn("dbus-run-session -- startplasma-wayland &", text)
        self.assertEqual(
            unit_settings(OVERLAY / "etc/xdg/startkderc").get("systemdBoot"), ["false"]
        )


class Panel(unittest.TestCase):
    LAYOUT = (
        OVERLAY
        / "usr/share/plasma/layout-templates/org.kde.plasma.desktop.defaultPanel/contents/layout.js"
    )

    def test_the_panel_pins_only_programs_the_image_has(self) -> None:
        text = self.LAYOUT.read_text()
        pinned = re.findall(r'"applications:([^"]+)"', text)
        self.assertEqual(
            pinned,
            ["systemsettings.desktop", "org.kde.dolphin.desktop", "org.kde.konsole.desktop"],
        )
        self.assertNotIn("preferred://", text)
        self.assertIn('panel.addWidget("org.kde.plasma.systemtray")', text)
        self.assertEqual(text.count("{"), text.count("}"))
        self.assertEqual(text.count("["), text.count("]"))


class DesktopSessionWatch(unittest.TestCase):
    """kernarium-desktop-session with the session and the process list replaced: it ends the desktop when the
    session manager is gone for good, and only then."""

    def start(self, directory: Path, session: str, locale: str | None = None) -> subprocess.Popen:
        bin_directory = directory / "bin"
        bin_directory.mkdir()
        (directory / ".config").mkdir()
        (directory / ".config/kernarium-desktop-launchers").write_text("")
        programs = {
            "dbus-run-session": f"#!/bin/sh\n{session}\n",
            "pgrep": '#!/bin/sh\n[ -e "$MANAGER" ]\n',
            "flatpak": '#!/bin/sh\necho "flatpak $*" >> "$FLATPAK_LOG"\n',
            # The helper that reads the client's language: it answers `LOCALE`, or fails when that is "fail".
            "python3": (
                '#!/bin/sh\necho "python3 $*" >> "$PYTHON_LOG"\n'
                '[ "${LOCALE:-}" != fail ] || exit 1\n'
                '[ -z "${LOCALE:-}" ] || echo "$LOCALE"\n'
            ),
            # Plasma's own settings tool.
            "kwriteconfig6": '#!/bin/sh\necho "kwriteconfig6 $*" >> "$PYTHON_LOG"\n',
        }
        for name, body in programs.items():
            (bin_directory / name).write_text(body)
            (bin_directory / name).chmod(0o755)
        process = subprocess.Popen(
            ["/bin/sh", str(SESSION)],
            stderr=subprocess.PIPE,
            text=True,
            env={
                "PATH": f"{bin_directory}:/usr/bin:/bin",
                "HOME": str(directory),
                "KERNARIUM_DESKTOP_POLL": "0.05",
                "MANAGER": str(directory / "manager"),
                "LOG": str(directory / "log"),
                "FLATPAK_LOG": str(directory / "flatpak"),
                "PYTHON_LOG": str(directory / "python"),
                **({} if locale is None else {"LOCALE": locale}),
            },
        )
        self.addCleanup(process.stderr.close)
        return process

    RUNNING = "trap 'echo terminated >> \"$LOG\"; exit 143' TERM\nwhile :; do sleep 0.05; done"

    def test_a_session_whose_manager_is_gone_is_ended(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            process = self.start(path, self.RUNNING)
            try:
                time.sleep(0.5)
                self.assertIsNone(process.poll(), "a session with its manager stays")
                (path / "manager").unlink()
                process.wait(timeout=10)
            finally:
                process.kill()
            self.assertEqual((path / "log").read_text(), "terminated\n")
            self.assertEqual(process.returncode, 143)
            self.assertIn("session manager is gone", process.stderr.read())

    def test_a_session_whose_manager_never_comes_is_ended(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            process = self.start(Path(directory), self.RUNNING)
            try:
                process.wait(timeout=30)
            finally:
                process.kill()
            self.assertEqual(process.returncode, 143)

    def test_a_session_that_ends_by_itself_ends_with_its_status(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            process = self.start(path, "sleep 0.3\nexit 3")
            try:
                process.wait(timeout=10)
            finally:
                process.kill()
            self.assertEqual(process.returncode, 3)
            self.assertFalse((path / "log").exists())

    def flatpak_calls(self, overrides: str | None) -> list[str]:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            if overrides is not None:
                (path / ".local/share/flatpak/overrides").mkdir(parents=True)
                (path / ".local/share/flatpak/overrides/global").write_text(overrides)
            process = self.start(path, self.RUNNING)
            try:
                time.sleep(0.5)
                process.terminate()
                process.wait(timeout=10)
            finally:
                process.kill()
            log = path / "flatpak"
            return log.read_text().splitlines() if log.exists() else []

    def test_flatpak_apps_get_the_vulkan_renderer_for_gtk(self) -> None:
        self.assertEqual(
            self.flatpak_calls(None), ["flatpak override --user --env=GSK_RENDERER=vulkan"]
        )
        self.assertEqual(
            self.flatpak_calls("[Context]\n\n[Environment]\nOTHER=1\n"),
            ["flatpak override --user --env=GSK_RENDERER=vulkan"],
        )

    def test_a_renderer_the_person_chose_for_flatpak_stays(self) -> None:
        self.assertEqual(self.flatpak_calls("[Environment]\nGSK_RENDERER=cairo\n"), [])

    def language_of_session(self, locale: str | None) -> tuple[list[str], list[str]]:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            process = self.start(path, 'echo "lang=${LANG:-none}" >> "$LOG"', locale)
            try:
                process.wait(timeout=10)
            finally:
                process.kill()
            return (path / "python").read_text().splitlines(), (
                path / "log"
            ).read_text().splitlines()

    def test_the_language_the_person_chose_in_steam_is_the_desktops(self) -> None:
        calls, session = self.language_of_session("LANG=ja_JP.UTF-8")
        command, registry = calls[0].split(" -B ")[1].rsplit(" ", 1)
        self.assertEqual(command, "/usr/local/libexec/kernarium_system.py --client-locale")
        self.assertTrue(registry.endswith("/.steam/registry.vdf"))
        self.assertEqual(session, ["lang=ja_JP.UTF-8"])
        # Plasma's own settings file follows, and a language list of its own goes.
        self.assertEqual(
            calls[1:3],
            [
                "kwriteconfig6 --file plasma-localerc --group Formats --key LANG ja_JP.UTF-8",
                "kwriteconfig6 --file plasma-localerc --group Translations --key LANGUAGE --delete",
            ],
        )

    def test_a_desktop_without_a_chosen_language_keeps_the_environments_own(self) -> None:
        for answer in (None, "fail", "rm -rf /", "LANG="):
            with self.subTest(answer=answer):
                calls, session = self.language_of_session(answer)
                self.assertEqual(session, ["lang=none"])
                self.assertFalse(
                    [call for call in calls if "plasma-localerc" in call],
                    "Plasma's settings file stays as it is",
                )

    def test_the_lock_screen_has_no_shortcut(self) -> None:
        # The lock screen of an account without a password cannot be left again, so Meta+L opens nothing.
        calls, _ = self.language_of_session(None)
        self.assertEqual(
            calls[-1],
            "kwriteconfig6 --file kglobalshortcutsrc --group ksmserver --key Lock Session"
            " none,Meta+L\tCtrl+Alt+L,Lock Session",
        )

    def test_a_stop_request_reaches_the_session(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            process = self.start(path, self.RUNNING)
            try:
                time.sleep(0.5)
                process.terminate()
                process.wait(timeout=10)
            finally:
                process.kill()
            self.assertEqual((path / "log").read_text(), "terminated\n")
            self.assertEqual(process.returncode, 143)


class BazaarIcon(unittest.TestCase):
    """kernarium-bazaar with its commands replaced: which one runs, in which order, and what is said."""

    def run_bazaar(
        self, *, installed: bool, network: bool, install_ok: bool, free_kb: int = 20_000_000
    ) -> tuple[int, list[str]]:
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory)
            bin_directory = home / "bin"
            bin_directory.mkdir()
            log = home / "log"
            scripts = {
                "flatpak": (
                    'echo "flatpak $*" >> "$LOG"\n'
                    'case "$1" in\n'
                    f"    info) exit {0 if installed else 1} ;;\n"
                    f'    install) echo "Installing org.example"; echo "error: Failed to install: no space"; exit {0 if install_ok else 1} ;;\n'
                    "esac\n"
                ),
                "curl": f'echo "curl $*" >> "$LOG"\nexit {0 if network else 6}\n',
                "kdialog": 'echo "kdialog $*" >> "$LOG"\ncase "$*" in *--progressbar*) echo "org.kde.kdialog-1 /ProgressDialog" ;; esac\n',
                "dbus-send": 'echo "dbus-send $*" >> "$LOG"\n',
                "flock": "exit 0\n",
                "df": 'echo "df $*" >> "$LOG"\necho Avail\necho " $FREE_KB"\n',
            }
            for name, body in scripts.items():
                program = bin_directory / name
                program.write_text(f"#!/bin/sh\n{body}")
                program.chmod(0o755)
            result = subprocess.run(
                ["/bin/sh", str(BAZAAR)],
                capture_output=True,
                text=True,
                env={
                    "PATH": f"{bin_directory}:/usr/bin:/bin",
                    "HOME": str(home),
                    "XDG_RUNTIME_DIR": str(home),
                    "LOG": str(log),
                    "FREE_KB": str(free_kb),
                },
            )
            return result.returncode, log.read_text().splitlines() if log.exists() else []

    def test_an_installed_bazaar_just_starts(self) -> None:
        code, lines = self.run_bazaar(installed=True, network=False, install_ok=False)
        self.assertEqual(code, 0)
        self.assertEqual(lines[-1], "flatpak run io.github.kolunmi.Bazaar")
        self.assertFalse([line for line in lines if line.startswith(("kdialog", "curl"))])

    def test_the_first_click_installs_with_a_window_that_says_so_and_then_starts(self) -> None:
        code, lines = self.run_bazaar(installed=False, network=True, install_ok=True)
        self.assertEqual(code, 0)
        text = "\n".join(lines)
        self.assertRegex(
            text, r"kdialog --title Bazaar --progressbar Installing Bazaar from Flathub"
        )
        install = next(i for i, line in enumerate(lines) if line.startswith("flatpak install"))
        progress = next(i for i, line in enumerate(lines) if "--progressbar" in line)
        self.assertLess(progress, install)
        self.assertIn(
            "flatpak install --system --noninteractive --assumeyes flathub io.github.kolunmi.Bazaar",
            lines,
        )
        self.assertTrue(
            any(line.startswith("dbus-send") and "ProgressDialog.close" in line for line in lines)
        )
        self.assertEqual(lines[-1], "flatpak run io.github.kolunmi.Bazaar")

    def test_the_window_of_the_install_offers_no_cancel_that_would_not_cancel(self) -> None:
        _, lines = self.run_bazaar(installed=False, network=True, install_ok=True)
        calls = [line for line in lines if line.startswith("dbus-send")]
        self.assertEqual(len(calls), 2)
        self.assertRegex(
            calls[0],
            r"--dest=org\.kde\.kdialog-1 /ProgressDialog "
            r"org\.kde\.kdialog\.ProgressDialog\.showCancelButton boolean:false$",
        )
        self.assertTrue(calls[1].endswith("ProgressDialog.close"))
        install = next(i for i, line in enumerate(lines) if line.startswith("flatpak install"))
        self.assertLess(lines.index(calls[0]), install)
        self.assertLess(install, lines.index(calls[1]))

    def test_the_store_does_not_keep_the_lock_of_the_install(self) -> None:
        text = BAZAAR.read_text()
        self.assertIn('exec flatpak run "$app" 9>&-', text)
        self.assertLess(text.index("flock -n 9"), text.index('exec flatpak run "$app" 9>&-'))

    def test_without_a_network_it_says_so_and_installs_nothing(self) -> None:
        code, lines = self.run_bazaar(installed=False, network=False, install_ok=True)
        self.assertEqual(code, 1)
        self.assertTrue(
            any("--sorry" in line and "no connection to Flathub" in line for line in lines)
        )
        self.assertFalse([line for line in lines if line.startswith("flatpak install")])

    def test_a_failed_install_closes_the_window_and_reports_the_last_message(self) -> None:
        code, lines = self.run_bazaar(installed=False, network=True, install_ok=False)
        self.assertEqual(code, 1)
        self.assertTrue(
            any("--error" in line and "Failed to install: no space" in line for line in lines)
        )
        self.assertTrue(any("ProgressDialog.close" in line for line in lines))
        self.assertNotIn("flatpak run io.github.kolunmi.Bazaar", lines)

    def test_a_failed_install_on_a_full_disk_says_the_disk_is_full(self) -> None:
        code, lines = self.run_bazaar(
            installed=False, network=True, install_ok=False, free_kb=300_000
        )
        self.assertEqual(code, 1)
        self.assertTrue(
            any("--error" in line and "the disk is full" in line for line in lines),
            lines,
        )
        self.assertTrue(
            any(line.startswith("df ") and "/var/lib/flatpak" in line for line in lines)
        )
        self.assertFalse(any("Failed to install" in line for line in lines))

    def test_the_installers_message_is_kept_in_memory_and_not_on_the_data_disk(self) -> None:
        text = BAZAAR.read_text()
        self.assertIn('log="${XDG_RUNTIME_DIR:-/tmp}/kernarium-bazaar.log"', text)
        self.assertNotIn(".cache", text)


class StoragePlace(unittest.TestCase):
    def test_flatpaks_install_on_the_data_disk(self) -> None:
        storage = load("desktop_storage", LIBEXEC / "kernarium-storage.py")
        self.assertIn("lib/flatpak", storage.USER_VAR)
        build = (PRODUCER / "build.sh").read_text()
        match = re.search(
            r"for name in ([a-z/A-Z0-9 -]+); do\n\tsudo -n install -d \"\$root/var/\$name\"", build
        )
        self.assertIsNotNone(match)
        self.assertEqual(tuple(match.group(1).split()), storage.USER_VAR)


if __name__ == "__main__":
    os.environ.setdefault("PYTHONDONTWRITEBYTECODE", "1")
    unittest.main()
