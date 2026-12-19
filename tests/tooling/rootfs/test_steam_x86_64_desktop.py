#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Plasma desktop of the Deckarium image: the switch between it and Steam's session, the units that keep
the two apart, and the launchers of the desktop folder."""

from __future__ import annotations

import atexit
import contextlib
import fcntl
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
import re
import shutil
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


SHELL_STUB = "#!/bin/sh\n"
_DISPATCHER: list[Path] = []


def stub_dispatcher() -> Path:
    """The one program every shell stub of the tests links to. macOS looks at a script it has not run before,
    by its text, and holds the first run back for a fifth of a second; a stub whose text carried its case's own
    paths was new text in every case and cost that in each. The text here never changes: what a stub does is
    the file `<name>.body` beside its link, which the shell reads (sources), and nothing runs it."""
    if not _DISPATCHER:
        directory = tempfile.mkdtemp(prefix="stubs-")
        atexit.register(shutil.rmtree, directory, ignore_errors=True)
        program = Path(directory) / "stub"
        program.write_text(f'{SHELL_STUB}. "$0.body"\n')
        program.chmod(0o755)
        _DISPATCHER.append(program)
    return _DISPATCHER[0]


def write_stubs(directory: Path, stubs: dict[str, str]) -> None:
    """Put the programs of `stubs` (name to text) in `directory`: one that starts `#!/bin/sh` as a link to the
    dispatcher with its body beside it, any other as the file it is."""
    for name, text in stubs.items():
        program = directory / name
        program.unlink(missing_ok=True)
        if text.startswith(SHELL_STUB):
            (directory / f"{name}.body").write_text(text.removeprefix(SHELL_STUB))
            program.symlink_to(stub_dispatcher())
        else:
            program.write_text(text)
            program.chmod(0o755)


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

    def test_a_session_that_stays_is_killed_tried_once_more_and_then_given_up(self) -> None:
        runner = Runner()
        runner.sessions = [[row("7")]]
        clock = Clock()
        self.assertFalse(session.clear_seat(runner, clock.sleep, clock))
        kill = ["systemctl", "kill", "--signal=SIGKILL", "--kill-whom=all", "session-7.scope"]
        self.assertLess(
            runner.calls.index(["loginctl", "terminate-session", "7"]), runner.calls.index(kill)
        )
        self.assertEqual(runner.calls.count(["loginctl", "terminate-session", "7"]), 2)
        self.assertEqual(runner.calls.count(kill), 2, "each round ends with the kill")
        self.assertLessEqual(
            clock.now, session.CLEAR_ROUNDS * (session.LEAVE_SECONDS + session.KILLED_SECONDS) + 1
        )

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

    def test_a_seat_that_is_clear_in_the_second_round_is_cleared(self) -> None:
        clock = Clock()
        calls: list[list[str]] = []

        def answer(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            calls.append(command)
            if command[:2] == ["loginctl", "list-sessions"]:
                stuck = sum(c[:2] == ["loginctl", "terminate-session"] for c in calls) < 2
                return subprocess.CompletedProcess(
                    command, 0, json.dumps([row("7")] if stuck else []), ""
                )
            return subprocess.CompletedProcess(command, 0, "", "")

        self.assertTrue(session.clear_seat(answer, clock.sleep, clock))

    def swap(self, name: str, value):
        original = getattr(session, name)
        setattr(session, name, value)
        self.addCleanup(setattr, session, name, original)

    def test_a_seat_that_stays_held_fails_the_start_and_a_broken_logind_does_not(self) -> None:
        def stuck(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            rows = [row("7")] if command[:2] == ["loginctl", "list-sessions"] else []
            return subprocess.CompletedProcess(command, 0, json.dumps(rows), "")

        def broken(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(command, 1, "", "no logind")

        original = session.clear_seat
        self.addCleanup(setattr, session, "clear_seat", original)

        def clear_with(runner):
            clock = Clock()
            return lambda: original(runner, clock.sleep, clock)

        for runner, expected in ((stuck, 1), (broken, 0)):
            with self.subTest(runner=runner.__name__):
                session.clear_seat = clear_with(runner)
                self.assertEqual(session.main(["clear-seat"]), expected)


class Systemd:
    """A stand-in for systemd and its tools for the switcher: unit states, queued jobs, a start limit and failures.

    Each command takes `step` seconds on the clock; one in `slow` takes its whole bound and times out.
    """

    UNITS = (session.GAMING, session.DESKTOP)

    def __init__(
        self, *, active=session.GAMING, clock: Clock | None = None, limit: int = 0
    ) -> None:
        self.state = {unit: "inactive" for unit in self.UNITS}
        if active:
            self.state[active] = "active"
        self.clock = clock or Clock()
        self.calls: list[list[str]] = []
        self.failing: set[tuple[str, ...]] = set()
        self.slow: set[tuple[str, ...]] = set()
        self.dies: dict[tuple[str, ...], Exception] = {}
        self.jobs: list[str] = []
        self.running = "running"
        self.limit = limit
        self.starts = {unit: 0 for unit in self.UNITS}
        self.step = 0.1
        # Steam saves and then exits with status 0 at this time; `Restart=on-failure` does not restart that.
        self.exits_at: float | None = None

    @staticmethod
    def done(command, code=0, out="", err=""):
        return subprocess.CompletedProcess(command, code, out, err)

    def settle(self) -> None:
        if (
            self.exits_at is not None
            and self.clock.now >= self.exits_at
            and self.state[session.GAMING] == "active"
        ):
            self.state[session.GAMING] = "inactive"

    def __call__(self, command: list[str], seconds: float) -> subprocess.CompletedProcess:
        self.settle()
        self.calls.append(command)
        key = tuple(command)
        if key in self.dies:
            raise self.dies.pop(key)
        if key in self.slow:
            self.clock.now += seconds
            if command[:2] == ["systemctl", "start"]:
                # The job goes on without its client.
                self.state[command[2]] = "activating"
            return self.done(command, 124, "", "timed out")
        self.clock.now += self.step
        if command[:2] == ["systemctl", "show"]:
            return self.done(command, 0, f"ActiveState={self.state[command[-1]]}\n")
        if command[:2] == ["systemctl", "list-jobs"]:
            return self.done(
                command, 0, "".join(f"{n} {job}\n" for n, job in enumerate(self.jobs, 1))
            )
        if command[:2] == ["systemctl", "is-system-running"]:
            return self.done(command, 0 if self.running == "running" else 1, self.running + "\n")
        if command[:2] == ["systemctl", "stop"]:
            self.state[command[2]] = "inactive"
            return self.done(command)
        if command[:2] == ["systemctl", "reset-failed"]:
            self.starts[command[2]] = 0
            if self.state[command[2]] == "failed":
                self.state[command[2]] = "inactive"
            return self.done(command)
        if command[:2] == ["systemctl", "start"]:
            unit = command[2]
            self.starts[unit] += 1
            if key in self.failing:
                self.state[unit] = "failed"
                return self.done(command, 1, "", "Job failed")
            if self.limit and self.starts[unit] > self.limit:
                self.state[unit] = "failed"
                return self.done(command, 1, "", "start-limit-hit")
            for other in self.UNITS:
                if other != unit:
                    self.state[other] = "inactive"
            self.state[unit] = "active"
            return self.done(command)
        return self.done(command)

    def actions(self) -> list[str]:
        """The commands that change something, as text."""
        queries = ("show", "list-jobs", "is-system-running")
        return [
            " ".join(call)
            for call in self.calls
            if not (call[0] == "systemctl" and call[1] in queries)
        ]

    def started(self) -> list[str]:
        return [call[2] for call in self.calls if call[:2] == ["systemctl", "start"]]

    def running_session(self) -> list[str]:
        return [unit for unit, state in self.state.items() if state in ("active", "activating")]


def start_command(unit: str) -> tuple[str, ...]:
    return ("systemctl", "start", unit)


class Killed(BaseException):
    """The worker is killed (a signal that nothing in it answers): it does not return, and no cleanup runs."""


class Switch(Quiet):
    def setUp(self) -> None:
        super().setUp()
        self.console = Path(self.enterContext(tempfile.TemporaryDirectory())) / "console"
        original = session.CONSOLE
        session.CONSOLE = str(self.console)
        self.addCleanup(setattr, session, "CONSOLE", original)
        self.phase = Path(self.console.parent) / "phase"
        original = session.PHASE
        session.PHASE = str(self.phase)
        self.addCleanup(setattr, session, "PHASE", original)

    def test_to_the_desktop_steam_is_asked_to_exit_then_stopped_and_the_desktop_started(
        self,
    ) -> None:
        systemd = Systemd()
        self.assertEqual(session.switch("desktop", systemd, systemd.clock), 0)
        self.assertEqual(
            systemd.actions(),
            [
                "/usr/local/libexec/steam-shutdown",
                "systemctl stop steam-gaming.service",
                "systemctl reset-failed kernarium-desktop.service",
                "systemctl start kernarium-desktop.service",
            ],
        )
        self.assertEqual(systemd.running_session(), [session.DESKTOP])

    def test_to_gaming_the_desktop_is_stopped_and_steam_started(self) -> None:
        systemd = Systemd(active=session.DESKTOP)
        self.assertEqual(session.switch("gaming", systemd, systemd.clock), 0)
        self.assertEqual(
            systemd.actions(),
            [
                "systemctl stop kernarium-desktop.service",
                "systemctl reset-failed steam-gaming.service",
                "systemctl start steam-gaming.service",
            ],
        )

    def test_a_desktop_that_does_not_start_gives_the_seat_back_to_steam(self) -> None:
        systemd = Systemd()
        systemd.failing.add(start_command(session.DESKTOP))
        self.assertEqual(session.switch("desktop", systemd, systemd.clock), 1)
        self.assertEqual(
            systemd.actions()[-2:],
            ["systemctl reset-failed steam-gaming.service", "systemctl start steam-gaming.service"],
        )
        self.assertEqual(systemd.running_session(), [session.GAMING])

    def test_a_stop_that_fails_still_starts_the_other_session(self) -> None:
        systemd = Systemd(active=session.DESKTOP)
        systemd.failing = set()
        original = systemd.__call__

        def call(command, seconds):
            if command == ["systemctl", "stop", session.DESKTOP]:
                systemd.calls.append(command)
                return systemd.done(command, 1, "", "busy")
            return original(command, seconds)

        self.assertEqual(session.switch("gaming", call, systemd.clock), 0)
        self.assertEqual(systemd.actions()[-1], "systemctl start steam-gaming.service")

    def test_steam_that_does_not_start_is_tried_again_and_the_desktop_is_the_last_resort(
        self,
    ) -> None:
        systemd = Systemd(active=session.DESKTOP)
        systemd.failing.add(start_command(session.GAMING))
        self.assertEqual(session.switch("gaming", systemd, systemd.clock), 1)
        self.assertEqual(systemd.started(), [session.GAMING, session.GAMING, session.DESKTOP])
        self.assertEqual(systemd.running_session(), [session.DESKTOP], "a session runs at the end")
        self.assertFalse(self.console.exists(), "nobody is told what a working desktop shows")

    def test_when_nothing_starts_the_person_is_told_on_the_console(self) -> None:
        systemd = Systemd(active=session.DESKTOP)
        systemd.failing.update({start_command(session.GAMING), start_command(session.DESKTOP)})
        self.assertEqual(session.switch("gaming", systemd, systemd.clock), 1)
        self.assertEqual(systemd.running_session(), [])
        self.assertIn(session.NOTHING_STARTS, self.console.read_text())

    def test_a_switch_that_ends_in_the_middle_leaves_a_session_running(self) -> None:
        for target, active in (("desktop", session.GAMING), ("gaming", session.DESKTOP)):
            for step in ("stop", "reset-failed", "start"):
                with self.subTest(target=target, step=step):
                    systemd = Systemd(active=active)
                    leaving = session.GAMING if target == "desktop" else session.DESKTOP
                    arriving = session.DESKTOP if target == "desktop" else session.GAMING
                    unit = leaving if step == "stop" else arriving
                    systemd.dies[("systemctl", step, unit)] = RuntimeError("the worker broke here")
                    self.assertEqual(session.switch(target, systemd, systemd.clock), 1)
                    self.assertEqual(
                        len(systemd.running_session()), 1, "one session, never none or both"
                    )

    def test_a_worker_that_ends_after_the_stop_is_answered_by_the_failure_handler(self) -> None:
        # The stop completed and the start was never submitted: neither session runs, and the recover unit
        # starts Steam.
        systemd = Systemd(active=None)
        self.assertTrue(session.restore(systemd, session.Budget(10, systemd.clock)))
        self.assertEqual(systemd.started(), [session.GAMING])
        self.assertEqual(systemd.running_session(), [session.GAMING])

    def test_the_failure_handler_starts_nothing_while_a_session_runs_or_starts(self) -> None:
        for state in ("active", "activating", "reloading"):
            for unit in (session.GAMING, session.DESKTOP):
                with self.subTest(state=state, unit=unit):
                    systemd = Systemd(active=None)
                    systemd.state[unit] = state
                    self.assertTrue(session.restore(systemd, session.Budget(10, systemd.clock)))
                    self.assertEqual(systemd.started(), [])
        systemd = Systemd(active=None)
        systemd.jobs = [f"{session.DESKTOP} start waiting"]
        self.assertTrue(session.restore(systemd, session.Budget(10, systemd.clock)))
        self.assertEqual(systemd.started(), [], "a queued start is a session that is starting")
        systemd = Systemd(active=None)
        systemd.jobs = [f"{session.GAMING} stop running"]
        session.restore(systemd, session.Budget(10, systemd.clock))
        self.assertEqual(systemd.started(), [session.GAMING], "a queued stop is not")

    def test_the_failure_handler_resets_a_failed_unit_before_it_starts_it(self) -> None:
        systemd = Systemd(active=None)
        systemd.state[session.DESKTOP] = "failed"
        systemd.state[session.GAMING] = "failed"
        session.restore(systemd, session.Budget(10, systemd.clock))
        self.assertEqual(
            systemd.actions(),
            ["systemctl reset-failed steam-gaming.service", "systemctl start steam-gaming.service"],
        )

    def test_nothing_is_started_while_the_system_shuts_down(self) -> None:
        for label, setup in (
            ("stopping", lambda systemd: setattr(systemd, "running", "stopping")),
            (
                "a power-off job",
                lambda systemd: systemd.jobs.append("poweroff.target start waiting"),
            ),
            ("a reboot job", lambda systemd: systemd.jobs.append("reboot.target start waiting")),
        ):
            with self.subTest(label):
                systemd = Systemd(active=None)
                setup(systemd)
                self.assertTrue(session.restore(systemd, session.Budget(10, systemd.clock)))
                self.assertEqual(systemd.started(), [])
                for target in session.SESSIONS:
                    systemd = Systemd()
                    setup(systemd)
                    self.assertEqual(session.switch(target, systemd, systemd.clock), 0)
                    self.assertEqual(
                        [c for c in systemd.actions() if " stop " in c or " start " in c], []
                    )
                self.assertFalse(self.console.exists())

    def test_a_start_that_outlasted_its_bound_is_not_started_again(self) -> None:
        systemd = Systemd(active=session.DESKTOP)
        systemd.slow.add(start_command(session.GAMING))
        self.assertEqual(session.switch("gaming", systemd, systemd.clock), 0)
        self.assertEqual(systemd.started(), [session.GAMING], "the job in flight is the session")
        self.assertFalse(self.console.exists())

    def test_a_deliberate_start_never_counts_towards_the_limit_on_crashes(self) -> None:
        # Steam's unit allows three starts in a window; a person who returns four times is no crash loop.
        systemd = Systemd(active=session.GAMING, limit=3)
        for _ in range(6):
            self.assertEqual(session.switch("desktop", systemd, systemd.clock), 0)
            self.assertEqual(session.switch("gaming", systemd, systemd.clock), 0)
            self.assertEqual(systemd.running_session(), [session.GAMING])
        mutant = Systemd(active=session.GAMING, limit=3)
        for _ in range(4):
            mutant("systemctl start steam-gaming.service".split(), 1)
        self.assertEqual(mutant.state[session.GAMING], "failed", "the stand-in does count crashes")

    ASK = ("/usr/local/libexec/steam-shutdown",)

    def worker_killed(self, target: str, *, saving: float | None = 40.0) -> Systemd:
        """A switch whose worker is killed while Steam is asked to exit (to the desktop) or while the desktop
        is stopped (to Steam); Steam saves and exits `saving` seconds later, on its own."""
        active = session.GAMING if target == "desktop" else session.DESKTOP
        systemd = Systemd(active=active)
        if saving is not None:
            systemd.exits_at = systemd.clock.now + saving
        systemd.dies[
            self.ASK if target == "desktop" else ("systemctl", "stop", session.DESKTOP)
        ] = Killed()
        with self.assertRaises(Killed):
            session.switch(target, systemd, systemd.clock)
        return systemd

    def test_a_switch_records_where_it_goes_before_steam_is_asked_to_exit(self) -> None:
        systemd = Systemd()
        seen: list[str | None] = []
        original = systemd.__call__

        def call(command, seconds):
            if tuple(command) == self.ASK:
                seen.append(self.phase.read_text().split()[0] if self.phase.exists() else None)
            return original(command, seconds)

        session.switch("desktop", call, systemd.clock)
        self.assertEqual(seen, ["desktop"])

    def test_the_record_is_gone_when_a_switch_ends(self) -> None:
        for kwargs, expected in (
            ({}, 0),
            ({"failing": start_command(session.DESKTOP)}, 1),
            ({"failing": start_command(session.DESKTOP), "also": start_command(session.GAMING)}, 1),
        ):
            with self.subTest(kwargs=kwargs):
                systemd = Systemd()
                systemd.failing.update(kwargs.values())
                self.assertEqual(session.switch("desktop", systemd, systemd.clock), expected)
                self.assertFalse(self.phase.exists())
        systemd = Systemd()
        systemd.running = "stopping"
        session.switch("desktop", systemd, systemd.clock)
        self.assertFalse(self.phase.exists())

    def test_a_worker_that_is_killed_leaves_its_record(self) -> None:
        self.worker_killed("desktop")
        self.assertEqual(self.phase.read_text().split()[0], "desktop")

    def test_a_record_that_cannot_be_written_does_not_stop_the_switch(self) -> None:
        session.PHASE = str(self.phase / "no" / "folder")
        systemd = Systemd()
        self.assertEqual(session.switch("desktop", systemd, systemd.clock), 0)
        self.assertEqual(systemd.running_session(), [session.DESKTOP])

    def test_a_worker_killed_while_steam_saves_is_finished_by_the_recovery(self) -> None:
        # The client still saves and its unit is active; it exits cleanly a little later (before the recovery
        # starts, during it, or after it) and nothing restarts it. The recovery does not take the active unit
        # for a session: it finishes the switch, to the session the record names.
        for target, saving in [("desktop", seconds) for seconds in (0.0, 0.25, 0.45, 40.0)] + [
            ("gaming", None)
        ]:
            with self.subTest(target=target, saving=saving):
                systemd = self.worker_killed(target, saving=saving)
                arriving = session.DESKTOP if target == "desktop" else session.GAMING
                self.assertTrue(session.recover(systemd, systemd.clock))
                self.assertEqual(systemd.running_session(), [arriving])
                self.assertEqual(systemd.started(), [arriving])
                systemd.clock.now += 120
                systemd.settle()
                self.assertEqual(
                    systemd.running_session(), [arriving], "still, when Steam has exited"
                )
                self.assertFalse(self.phase.exists())

    def test_a_recovery_that_only_looked_at_the_units_would_leave_the_screen_black(self) -> None:
        # The stand-in of the failure the record answers: restore alone finds Steam active and does nothing.
        systemd = self.worker_killed("desktop")
        self.assertTrue(session.restore(systemd, session.Budget(10, systemd.clock)))
        self.assertEqual(systemd.started(), [])
        systemd.clock.now += 120
        systemd.settle()
        self.assertEqual(systemd.running_session(), [], "nothing runs: a black screen")

    def test_a_record_of_an_earlier_switch_than_the_bound_is_not_finished(self) -> None:
        systemd = self.worker_killed("desktop", saving=None)
        systemd.clock.now += session.PHASE_SECONDS + 1
        self.assertTrue(session.recover(systemd, systemd.clock))
        self.assertEqual(systemd.started(), [], "a session runs, and nobody's record moves it")
        self.assertEqual(systemd.running_session(), [session.GAMING])
        self.assertFalse(self.phase.exists(), "an old record is removed")

    def test_a_record_that_is_not_one_is_not_finished(self) -> None:
        for text in ("", "elsewhere 0.0\n", "desktop\n", "desktop soon\n", "\x00\x01"):
            with self.subTest(text=text):
                self.phase.write_text(text)
                systemd = Systemd(active=session.GAMING)
                self.assertTrue(session.recover(systemd, systemd.clock))
                self.assertEqual(systemd.started(), [])
                self.assertEqual(systemd.running_session(), [session.GAMING])
                self.assertFalse(self.phase.exists())

    def test_a_recovery_without_a_record_only_makes_sure_a_session_runs(self) -> None:
        systemd = Systemd(active=None)
        self.assertTrue(session.recover(systemd, systemd.clock))
        self.assertEqual(systemd.started(), [session.GAMING])
        systemd = Systemd(active=session.DESKTOP)
        self.assertTrue(session.recover(systemd, systemd.clock))
        self.assertEqual(systemd.started(), [])

    def test_a_recovery_that_cannot_finish_the_switch_still_leaves_a_session(self) -> None:
        systemd = self.worker_killed("desktop")
        systemd.failing.add(start_command(session.DESKTOP))
        self.assertTrue(session.recover(systemd, systemd.clock))
        self.assertEqual(systemd.running_session(), [session.GAMING], "Steam comes back")
        self.assertFalse(self.phase.exists())
        systemd = self.worker_killed("desktop")
        systemd.failing.update({start_command(session.DESKTOP), start_command(session.GAMING)})
        self.assertFalse(session.recover(systemd, systemd.clock))
        self.assertIn(session.NOTHING_STARTS, self.console.read_text())

    def test_a_recovery_that_is_asked_while_the_system_shuts_down_starts_nothing(self) -> None:
        systemd = self.worker_killed("desktop")
        systemd.running = "stopping"
        session.recover(systemd, systemd.clock)
        self.assertEqual(systemd.started(), [])
        self.assertFalse(self.phase.exists())

    def test_the_command_line_recovers_under_the_lock(self) -> None:
        # `recover` finishes the record under the same lock a switch holds.
        lock = self.phase.parent / "lock"
        original = session.LOCK
        session.LOCK = str(lock)
        self.addCleanup(setattr, session, "LOCK", original)
        systemd = self.worker_killed("desktop")
        original_recover = session.recover
        seen: list[bool] = []

        def recover(runner=systemd, clock=systemd.clock):
            handle = os.open(lock, os.O_RDWR)
            try:
                fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
                seen.append(False)
            except OSError:
                seen.append(True)
            finally:
                os.close(handle)
            return original_recover(runner, clock)

        session.recover = recover
        self.addCleanup(setattr, session, "recover", original_recover)
        self.assertEqual(session.main(["recover"]), 0)
        self.assertEqual(seen, [True], "the lock was held while it ran")

    def test_the_whole_switch_and_its_recovery_are_bounded(self) -> None:
        # The worst case: every step that can wait waits its whole bound and ends without result.
        clock = Clock()
        calls: list[list[str]] = []

        def hung(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            calls.append(command)
            clock.now += seconds
            return subprocess.CompletedProcess(command, 124, "", "timed out")

        self.assertEqual(session.switch("desktop", hung, clock), 1)
        queries = 8 * session.QUERY_SECONDS
        self.assertLessEqual(
            clock.now, session.TRANSACTION_SECONDS + session.RECOVERY_SECONDS + queries
        )
        self.assertIn(session.NOTHING_STARTS, self.console.read_text())
        unit = unit_settings(UNITS / "kernarium-session-switch@.service")
        self.assertGreater(
            int(unit["TimeoutStartSec"][0]),
            session.LOCK_SECONDS + session.TRANSACTION_SECONDS + session.RECOVERY_SECONDS + queries,
            "the unit's own timeout never cuts the recovery short",
        )

    def test_the_recovery_of_an_interrupted_switch_is_bounded_and_the_unit_waits_for_all_of_it(
        self,
    ) -> None:
        # The worst case: the record is there, and every step of the finished switch and of the restore after
        # it waits its whole bound and ends without result.
        clock = Clock()
        session.write_phase("desktop", clock)

        def hung(command: list[str], seconds: float) -> subprocess.CompletedProcess:
            clock.now += seconds
            return subprocess.CompletedProcess(command, 124, "", "timed out")

        self.assertFalse(session.recover(hung, clock))
        self.assertLessEqual(clock.now, 2 * session.RECOVERY_SECONDS + 12 * session.QUERY_SECONDS)
        recover = unit_settings(UNITS / "kernarium-session-recover.service")
        self.assertGreater(
            int(recover["TimeoutStartSec"][0]),
            session.LOCK_SECONDS + clock.now + session.QUERY_SECONDS,
            "the failure handler's own timeout never cuts the finished switch and the restore short",
        )

    def test_the_command_line_names_one_of_two_sessions(self) -> None:
        self.assertEqual(session.main(["switch", "elsewhere"]), 2)
        self.assertEqual(session.main([]), 2)


class SeatLock(Quiet):
    def test_a_second_switch_waits_for_the_first_a_bounded_time(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = str(Path(directory) / "lock")
            held = session.take_lock(1, path=path)
            self.assertIsNotNone(held)
            started = time.monotonic()
            self.assertIsNone(session.take_lock(0.5, path=path), "not free: no lock")
            self.assertGreaterEqual(time.monotonic() - started, 0.5)
            os.close(held)
            freed = session.take_lock(1, path=path)
            self.assertIsNotNone(freed)
            os.close(freed)

    def test_a_worker_that_cannot_get_the_lock_ends_with_an_error_for_the_failure_handler(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = str(Path(directory) / "lock")
            held = session.take_lock(1, path=path)
            originals = (session.LOCK, session.LOCK_SECONDS)
            session.LOCK, session.LOCK_SECONDS = path, 0.3
            try:
                self.assertEqual(session.main(["switch", "gaming"]), 1)
                self.assertEqual(session.main(["recover"]), 1)
            finally:
                session.LOCK, session.LOCK_SECONDS = originals
                os.close(held)


class SelectStandIn(unittest.TestCase):
    """steamos-session-select, run with its commands replaced."""

    def run_select(
        self, *arguments: str, desktop_active: bool = False
    ) -> tuple[int, list[str], str]:
        with tempfile.TemporaryDirectory() as directory:
            bin_directory = Path(directory)
            log = bin_directory / "log"
            write_stubs(
                bin_directory,
                {
                    **{
                        name: f'{SHELL_STUB}echo "{name} $*" >> "{log}"\n'
                        for name in ("logger", "kernarium-desktop-return")
                    },
                    "systemctl": f'{SHELL_STUB}echo "systemctl $*" >> "{log}"\n'
                    f'if [ "$1" = is-active ]; then exit {0 if desktop_active else 3}; fi\nexit 0\n',
                },
            )
            result = subprocess.run(
                ["/bin/sh", str(SELECT), *arguments],
                capture_output=True,
                text=True,
                env={"PATH": f"{bin_directory}:/usr/bin:/bin"},
            )
            lines = log.read_text().splitlines() if log.exists() else []
            lines = [line for line in lines if not line.startswith("systemctl is-active")]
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

    def test_a_return_from_a_running_desktop_is_the_desktops_own_logout(self) -> None:
        for arguments in (("gamescope",), ("gaming",), ()):
            with self.subTest(arguments=arguments):
                code, lines, _ = self.run_select(*arguments, desktop_active=True)
                self.assertEqual(code, 0)
                self.assertEqual(lines[1:], ["kernarium-desktop-return "])

    def test_the_desktop_is_never_asked_for_while_it_runs_through_the_return(self) -> None:
        code, lines, _ = self.run_select("plasma", desktop_active=True)
        self.assertEqual(code, 0)
        self.assertEqual(
            lines[1:], ["systemctl start --no-block kernarium-session-switch@desktop.service"]
        )

    def test_another_session_is_refused_and_logged(self) -> None:
        code, lines, error = self.run_select("sddm")
        self.assertEqual(code, 1)
        self.assertIn("unknown session", error)
        self.assertEqual(len(lines), 1)
        self.assertTrue(lines[0].startswith("logger "))


class DesktopReturn(unittest.TestCase):
    """kernarium-desktop-return, run with its commands replaced: the desktop's own logout, and a desktop that
    never answers ended only on the person's word (or a second request soon after the first, when the question
    cannot be shown; each of the two questions remembers its own)."""

    COMMAND = OVERLAY / "usr/local/bin/kernarium-desktop-return"
    QUESTIONS = ("installing", "unanswered")
    QUESTION = "The desktop isn't responding."
    INSTALL_QUESTION = "An app is still installing."
    WINDOW = 300

    @staticmethod
    def lslocks_body(
        log: Path, held: str, installing: str, pull_after_look: bool, locks_unlistable: bool | str
    ) -> str:
        """What the lslocks stub does after it logs: fail, fail at the second look, list a pull or list a lock."""
        if locks_unlistable is True:
            return "exit 1"
        if locks_unlistable == "second":
            return f'if grep -q "^sleep" "{log}"; then exit 1; fi\necho /run/user/1000/some.lock'
        if installing == "pull":
            return f'echo "{held}"'
        if pull_after_look:
            return f'if grep -q "^sleep" "{log}"; then echo "{held}"; fi'
        return "echo /run/user/1000/some.lock"

    def run_return(
        self,
        *,
        logout: str = "ok",
        installing: str = "no",
        dialog: str = "continue",
        pending_before: str | bool = False,
        pending_for: tuple[str, ...] = QUESTIONS,
        lock_held: bool = False,
        store_open: bool = False,
        pull_after_look: bool = False,
        locks_unlistable: bool | str = False,
        processes_unlistable: bool | str = False,
        runtime: Path | None = None,
        lang: str | None = None,
        marker_is_a_folder: bool = False,
    ) -> tuple[int, list[str], bool]:
        """`logout`: ok, unknown (no Plasma on the bus) or timeout (no reply); `installing`: no, lock, helper or
        pull (a lock on a child repository of Flatpak's); `dialog`: continue, once (continue to the first
        question and none to the next), cancel, none (not there) or crash (it ends on a signal): the last two
        cannot be shown; `store_open`: a store or a flatpak command
        runs; `pull_after_look`: the lock files are free at the first look and held at the second;
        `locks_unlistable` and `processes_unlistable`: lslocks and pgrep fail (True), pgrep only for the helper
        (`revokefs`) or the store (`store`), lslocks only at the second look (`second`); `pending_before`: a request
        whose question could not be shown, fresh (a second ago), stale (past the window), junk (not a time)
        or future (a time to come), or True for a fresh one, remembered for the questions of `pending_for`;
        `marker_is_a_folder`: the request cannot be remembered. The markers the run leaves are `self.markers`
        (by question, None where there is none) and the third result says whether there is any."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            bin_directory = root / "bin"
            runtime = runtime or root / "run"
            bin_directory.mkdir()
            if not runtime.is_file():
                runtime.mkdir(exist_ok=True)
            log = root / "log"
            answers = {
                "ok": "exit 0",
                "unknown": 'echo "Error org.freedesktop.DBus.Error.ServiceUnknown: no owner" >&2; exit 1',
                "timeout": 'echo "Error org.freedesktop.DBus.Error.NoReply: did not receive a reply" >&2; exit 1',
            }
            dialogs = {
                "continue": "exit 0",
                # The first question is answered, the next cannot be shown.
                "once": f'[ "$(grep -c "^kdialog" "{log}")" -le 1 ] && exit 0\nexit 127',
                "cancel": "exit 1",
                "none": "exit 127",
                "crash": "exit 139",
            }
            held = "/var/tmp/flatpak-cache-X1/repo-A-lock"
            stubs = {
                "dbus-send": f'echo "dbus-send $*" >> "{log}"\n{answers[logout]}',
                "kdialog": f'echo "kdialog $*" >> "{log}"\n{dialogs[dialog]}',
                "logger": f'echo "logger $*" >> "{log}"',
                "systemctl": f'echo "systemctl $*" >> "{log}"',
                # revokefs-fuse for a helper, a store or a flatpak command for the second look.
                "pgrep": (
                    'case "$*" in *revokefs-fuse*) '
                    + (
                        "exit 2"
                        if processes_unlistable in (True, "revokefs")
                        else ("exit 0" if installing == "helper" else "exit 1")
                    )
                    + " ;; *bazaar*) "
                    + (
                        "exit 2"
                        if processes_unlistable in (True, "store")
                        else ("exit 0" if (store_open or pull_after_look) else "exit 1")
                    )
                    + " ;; esac\nexit 1"
                ),
                "flock": "exit 1" if (installing == "lock" or lock_held) else "exit 0",
                "sleep": f'echo "sleep $*" >> "{log}"',
                # The first look finds the lock files free when the pull passes from one ref to the next.
                "lslocks": f'echo "lslocks $*" >> "{log}"\n'
                + self.lslocks_body(log, held, installing, pull_after_look, locks_unlistable),
            }
            write_stubs(
                bin_directory, {name: f"{SHELL_STUB}{body}\n" for name, body in stubs.items()}
            )
            if installing == "lock" or lock_held:
                (runtime / "kernarium-bazaar.lock").touch()
            now = int(time.time())
            markers = {q: runtime / f"kernarium-return-pending-{q}" for q in self.QUESTIONS}
            if marker_is_a_folder:
                for marker in markers.values():
                    marker.mkdir()
            elif pending_before:
                when = {
                    True: now,
                    "fresh": now - 1,
                    "stale": now - 10 * self.WINDOW,
                    "junk": "not a time",
                    "future": now + 10 * self.WINDOW,
                }[pending_before]
                for question in pending_for:
                    markers[question].write_text(f"{when}\n")
            result = subprocess.run(
                ["/bin/sh", str(self.COMMAND)],
                capture_output=True,
                text=True,
                timeout=30,
                env={
                    "PATH": f"{bin_directory}:/usr/bin:/bin",
                    "XDG_RUNTIME_DIR": str(runtime),
                    "KERNARIUM_RETURN_TRIES": "3",
                    "KERNARIUM_RETURN_PAUSE": "5",
                    "KERNARIUM_RETURN_WINDOW": str(self.WINDOW),
                    **({} if lang is None else {"LANG": lang}),
                },
            )
            lines = log.read_text(encoding="utf-8").splitlines() if log.exists() else []
            self.markers = {
                question: marker.read_text().strip() if marker.is_file() else None
                for question, marker in markers.items()
            }
            self.stderr = result.stderr
            return result.returncode, lines, any(marker.exists() for marker in markers.values())

    @staticmethod
    def commands(lines: list[str], name: str) -> list[str]:
        return [line for line in lines if line.startswith(name + " ")]

    END = "systemctl start --no-block kernarium-session-switch@gaming.service"

    def test_the_logout_is_asked_of_plasma_and_nothing_stops_the_desktop(self) -> None:
        code, lines, pending = self.run_return()
        self.assertEqual(code, 0)
        asked = self.commands(lines, "dbus-send")
        self.assertEqual(len(asked), 1)
        self.assertIn("--dest=org.kde.Shutdown /Shutdown org.kde.Shutdown.logout", asked[0])
        self.assertFalse(self.commands(lines, "systemctl") + self.commands(lines, "kdialog"))
        self.assertFalse(pending)

    def test_a_logout_that_is_answered_never_reaches_the_switch_unit(self) -> None:
        for kwargs in ({}, {"installing": "lock", "dialog": "continue"}):
            with self.subTest(kwargs=kwargs):
                _, lines, _ = self.run_return(**kwargs)
                self.assertFalse(self.commands(lines, "systemctl"))

    def test_an_answered_logout_forgets_what_an_earlier_request_could_not_ask(self) -> None:
        code, _, pending = self.run_return(pending_before=True)
        self.assertEqual(code, 0)
        self.assertFalse(pending)

    def test_an_install_in_progress_is_told_and_the_person_chooses(self) -> None:
        for installing in ("lock", "helper", "pull"):
            with self.subTest(installing=installing, choice="stay"):
                code, lines, pending = self.run_return(installing=installing, dialog="cancel")
                self.assertEqual(code, 0)
                self.assertEqual(len(self.commands(lines, "kdialog")), 1)
                self.assertFalse(self.commands(lines, "dbus-send"), "nothing else is asked")
                self.assertFalse(self.commands(lines, "systemctl"))
                self.assertIn(self.INSTALL_QUESTION, lines[-1])
                self.assertIn("Return anyway", lines[-1])
                self.assertIn("Stay on the desktop", lines[-1])
                self.assertFalse(pending)
            with self.subTest(installing=installing, choice="return"):
                code, lines, _ = self.run_return(installing=installing, dialog="continue")
                self.assertEqual(code, 0)
                kdialog = [i for i, line in enumerate(lines) if line.startswith("kdialog ")]
                self.assertEqual(len(kdialog), 1)
                self.assertIn("org.kde.Shutdown.logout", lines[kdialog[0] + 1])

    def test_no_install_means_no_question(self) -> None:
        for kwargs in ({}, {"store_open": True}):
            with self.subTest(kwargs=kwargs):
                _, lines, _ = self.run_return(installing="no", **kwargs)
                self.assertFalse(self.commands(lines, "kdialog"))

    def test_a_store_that_is_only_open_does_not_hold_the_return_back(self) -> None:
        # An open store (or a flatpak command) is looked at twice, and neither look finds a pull.
        _, lines, _ = self.run_return(store_open=True)
        self.assertEqual(len(self.commands(lines, "lslocks")), 2)
        self.assertEqual(self.commands(lines, "sleep"), ["sleep 0.3"])
        self.assertFalse(self.commands(lines, "kdialog"))

    def test_without_a_store_or_a_flatpak_command_the_pull_is_looked_for_once_and_without_a_pause(
        self,
    ) -> None:
        _, lines, _ = self.run_return()
        self.assertEqual(len(self.commands(lines, "lslocks")), 1)
        self.assertFalse(self.commands(lines, "sleep"))

    def test_a_pull_between_two_refs_is_found_by_the_second_look(self) -> None:
        code, lines, _ = self.run_return(pull_after_look=True, dialog="cancel")
        self.assertEqual(code, 0)
        self.assertEqual(len(self.commands(lines, "lslocks")), 2)
        self.assertTrue(any(self.INSTALL_QUESTION in line for line in lines))
        self.assertFalse(self.commands(lines, "dbus-send"))

    def test_a_lock_that_is_not_a_pull_of_flatpak_is_not_an_install(self) -> None:
        _, lines, _ = self.run_return(installing="no", store_open=True)
        self.assertFalse([line for line in lines if self.INSTALL_QUESTION in line])

    def test_an_install_question_that_cannot_be_shown_stays_and_the_next_request_goes_on(
        self,
    ) -> None:
        # The question could not be shown, so there is no answer: the install is not stopped by the first
        # request, which is remembered. A second one soon after is the person asking again.
        for dialog in ("none", "crash"):
            with self.subTest(dialog=dialog):
                code, lines, pending = self.run_return(installing="pull", dialog=dialog)
                self.assertEqual(code, 0)
                self.assertFalse(
                    self.commands(lines, "dbus-send"), "no logout on the first request"
                )
                self.assertFalse(self.commands(lines, "systemctl"))
                self.assertTrue(pending)
                self.assertTrue((self.markers["installing"] or "").isdigit(), self.markers)
                self.assertIsNone(self.markers["unanswered"])
                self.assertTrue(
                    any("could not be shown" in line for line in self.commands(lines, "logger"))
                )
                code, lines, pending = self.run_return(
                    installing="pull",
                    dialog=dialog,
                    pending_before="fresh",
                    pending_for=("installing",),
                )
                self.assertEqual(code, 0)
                self.assertEqual(
                    len(self.commands(lines, "dbus-send")), 1, "the second request goes on"
                )
                self.assertFalse(
                    self.commands(lines, "systemctl"), "to Plasma's logout, which ends nothing"
                )
                self.assertFalse(pending, "the logout answered")

    def test_a_second_request_that_finds_no_logout_either_ends_the_desktop(self) -> None:
        # Both questions have been asked of the person before and could not be shown.
        code, lines, pending = self.run_return(
            installing="pull", dialog="none", logout="timeout", pending_before="fresh"
        )
        self.assertEqual(code, 0)
        self.assertEqual(len(self.commands(lines, "dbus-send")), 3)
        self.assertEqual(lines[-1], self.END, "the desktop that answers nothing is ended")
        self.assertFalse(pending)

    def test_a_request_that_cannot_be_remembered_stays_on_the_desktop(self) -> None:
        # A first request that cannot be written down is still a first request: it does not end anything.
        with tempfile.TemporaryDirectory() as directory:
            blocked = Path(directory) / "not-a-folder"
            blocked.write_text("")
            for kwargs in (
                {"installing": "pull", "dialog": "none"},
                {"logout": "timeout", "dialog": "none"},
            ):
                for name, options in (
                    ("runtime is not a folder", {"runtime": blocked}),
                    ("marker is a folder", {"marker_is_a_folder": True}),
                ):
                    with self.subTest(kwargs=kwargs, case=name):
                        code, lines, _ = self.run_return(**kwargs, **options)
                        self.assertEqual(code, 0)
                        self.assertFalse(self.commands(lines, "systemctl"))
                        if "installing" in kwargs:
                            self.assertFalse(self.commands(lines, "dbus-send"))
                        self.assertTrue(
                            any(
                                "could not be remembered" in line
                                for line in self.commands(lines, "logger")
                            )
                        )

    def test_a_request_is_remembered_only_for_a_short_time(self) -> None:
        # A request from long ago (or from a clock that was ahead) is not the person asking twice.
        for before in ("stale", "junk", "future"):
            with self.subTest(before=before):
                code, lines, pending = self.run_return(
                    logout="timeout",
                    dialog="none",
                    pending_before=before,
                    pending_for=("unanswered",),
                )
                self.assertEqual(code, 0)
                self.assertFalse(self.commands(lines, "systemctl"))
                self.assertTrue(pending)
                marker = self.markers["unanswered"]
                self.assertTrue(marker.isdigit(), "the window starts again")
                self.assertGreater(int(marker), int(time.time()) - 60)
                self.assertEqual(self.stderr, "", "a marker that is no time is not a shell error")

    def test_a_second_request_in_the_window_ends_a_desktop_that_can_neither_ask_nor_log_out(
        self,
    ) -> None:
        code, lines, pending = self.run_return(
            logout="timeout", dialog="none", pending_before="fresh", pending_for=("unanswered",)
        )
        self.assertEqual(code, 0)
        self.assertEqual(lines[-1], self.END)
        self.assertFalse(pending, "ending the desktop forgets the request")

    def test_an_install_that_cannot_be_told_from_a_look_that_failed_is_asked_about(self) -> None:
        # A lock inspection that fails is "unknown", and unknown asks the question in the words it has.
        for name, options in (
            ("lslocks fails", {"locks_unlistable": True}),
            ("pgrep fails", {"processes_unlistable": True}),
            ("pgrep fails for the helper", {"processes_unlistable": "revokefs"}),
            ("pgrep fails for the store", {"processes_unlistable": "store"}),
            ("the second look fails", {"locks_unlistable": "second", "store_open": True}),
            ("neither lists", {"locks_unlistable": True, "processes_unlistable": True}),
            ("a store runs and lslocks fails", {"locks_unlistable": True, "store_open": True}),
        ):
            with self.subTest(name, choice="stay"):
                code, lines, pending = self.run_return(dialog="cancel", **options)
                self.assertEqual(code, 0)
                self.assertTrue(any(self.INSTALL_QUESTION in line for line in lines), lines)
                self.assertFalse(self.commands(lines, "dbus-send"))
                self.assertFalse(self.commands(lines, "systemctl"))
                self.assertFalse(pending)
            with self.subTest(name, choice="return"):
                code, lines, _ = self.run_return(dialog="continue", **options)
                self.assertEqual(code, 0)
                self.assertTrue(self.commands(lines, "dbus-send"))
                self.assertFalse(self.commands(lines, "systemctl"))

    def test_an_unknown_install_whose_question_cannot_be_shown_stays_first(self) -> None:
        code, lines, pending = self.run_return(locks_unlistable=True, dialog="none")
        self.assertEqual(code, 0)
        self.assertFalse(self.commands(lines, "dbus-send"))
        self.assertTrue(pending)
        code, lines, pending = self.run_return(
            locks_unlistable=True,
            dialog="none",
            pending_before="fresh",
            pending_for=("installing",),
        )
        self.assertTrue(self.commands(lines, "dbus-send"))
        self.assertFalse(pending)

    def test_a_lock_that_is_listed_and_free_is_not_unknown(self) -> None:
        for options in ({}, {"store_open": True}):
            with self.subTest(options):
                _, lines, _ = self.run_return(**options)
                self.assertFalse(self.commands(lines, "kdialog"))

    def test_a_pull_that_is_found_is_the_same_question_whatever_the_marker_says(self) -> None:
        # The person answered: that answer decides, and what an earlier request left is forgotten.
        for dialog in ("continue", "cancel"):
            with self.subTest(dialog=dialog):
                code, lines, pending = self.run_return(
                    installing="pull", dialog=dialog, pending_before="fresh"
                )
                self.assertEqual(code, 0)
                self.assertEqual(bool(self.commands(lines, "dbus-send")), dialog == "continue")
                self.assertFalse(pending)

    def test_the_answer_to_the_install_question_forgets_an_earlier_request(self) -> None:
        # "Return anyway" decides; a desktop that then cannot be asked is a first request again, not a second.
        code, lines, pending = self.run_return(
            installing="pull", dialog="once", logout="unknown", pending_before="fresh"
        )
        self.assertEqual(code, 0)
        self.assertEqual(len(self.commands(lines, "kdialog")), 2, lines)
        self.assertFalse(self.commands(lines, "systemctl"))
        self.assertTrue(pending)
        self.assertIsNone(self.markers["installing"])
        self.assertTrue(self.markers["unanswered"].isdigit())

    def test_a_desktop_that_does_not_answer_is_asked_a_bounded_number_of_times_and_then_the_person_is_asked(
        self,
    ) -> None:
        code, lines, pending = self.run_return(logout="timeout", dialog="cancel")
        self.assertEqual(code, 0)
        self.assertEqual(len(self.commands(lines, "dbus-send")), 3)
        self.assertEqual(len(self.commands(lines, "sleep")), 2)
        self.assertEqual(len(self.commands(lines, "kdialog")), 1)
        self.assertIn(self.QUESTION, lines[-1])
        self.assertIn("Return anyway", lines[-1])
        self.assertIn("Stay on the desktop", lines[-1])
        self.assertFalse(self.commands(lines, "systemctl"), "nothing ends the desktop unasked")
        self.assertFalse(pending)

    def test_a_desktop_that_does_not_answer_is_ended_when_the_person_says_so(self) -> None:
        for logout in ("timeout", "unknown"):
            with self.subTest(logout=logout):
                code, lines, pending = self.run_return(logout=logout, dialog="continue")
                self.assertEqual(code, 0)
                self.assertEqual(lines[-1], self.END)
                self.assertTrue(
                    any(self.QUESTION in line for line in lines[:-1]), "asked before it ended"
                )
                self.assertFalse(pending)

    def test_a_bus_without_plasma_is_asked_about_at_once_and_not_ended(self) -> None:
        _, lines, _ = self.run_return(logout="unknown", dialog="cancel")
        self.assertEqual(len(self.commands(lines, "dbus-send")), 1)
        self.assertFalse(self.commands(lines, "systemctl"))
        self.assertFalse(self.commands(lines, "sleep"))

    def test_a_question_that_cannot_be_shown_waits_once_and_the_second_request_ends_the_desktop(
        self,
    ) -> None:
        for dialog in ("none", "crash"):
            with self.subTest(dialog=dialog), tempfile.TemporaryDirectory() as directory:
                runtime = Path(directory)
                code, lines, pending = self.run_return(
                    logout="timeout", dialog=dialog, runtime=runtime
                )
                self.assertEqual(code, 0)
                self.assertFalse(
                    self.commands(lines, "systemctl"), "the first request ends nothing"
                )
                self.assertTrue(pending, "it is remembered")
                code, lines, pending = self.run_return(
                    logout="timeout",
                    dialog=dialog,
                    pending_before="fresh",
                    pending_for=("unanswered",),
                    runtime=runtime,
                )
                self.assertEqual(code, 0)
                self.assertEqual(lines[-1], self.END)
                self.assertFalse(pending)

    def test_the_remembered_request_of_one_question_never_counts_for_the_other(self) -> None:
        # An install that the person could not be told of is not an unsaved-work question that they could not
        # be asked, and the other way round: each is a first request until its own question is asked twice.
        code, lines, _ = self.run_return(
            logout="timeout", dialog="none", pending_before="fresh", pending_for=("installing",)
        )
        self.assertEqual(code, 0)
        self.assertFalse(
            self.commands(lines, "systemctl"), "the install's request is not this one's"
        )
        self.assertTrue(self.markers["unanswered"].isdigit())
        code, lines, _ = self.run_return(
            installing="pull", dialog="none", pending_before="fresh", pending_for=("unanswered",)
        )
        self.assertEqual(code, 0)
        self.assertFalse(self.commands(lines, "dbus-send"), "the other's request is not this one's")
        self.assertTrue(self.markers["installing"].isdigit())
        # The install question that goes on to a logout that gets no answer does not carry the next one.
        code, lines, _ = self.run_return(
            installing="pull",
            dialog="none",
            logout="timeout",
            pending_before="fresh",
            pending_for=("installing",),
        )
        self.assertEqual(code, 0)
        self.assertEqual(len(self.commands(lines, "dbus-send")), 3)
        self.assertFalse(self.commands(lines, "systemctl"), lines)
        self.assertTrue(self.markers["unanswered"].isdigit())

    def test_each_question_is_asked_twice_before_a_desktop_that_cannot_ask_is_ended(self) -> None:
        # An install is running, no question can be shown and the desktop does not log out: the first request
        # stays, the second goes on to a logout that gets no answer and stays again, and the third ends it.
        with tempfile.TemporaryDirectory() as directory:
            options = {
                "installing": "pull",
                "dialog": "none",
                "logout": "timeout",
                "runtime": Path(directory),
            }
            code, lines, _ = self.run_return(**options)
            self.assertEqual(code, 0)
            self.assertFalse(self.commands(lines, "dbus-send"))
            self.assertFalse(self.commands(lines, "systemctl"))
            code, lines, _ = self.run_return(**options)
            self.assertEqual(len(self.commands(lines, "dbus-send")), 3)
            self.assertFalse(self.commands(lines, "systemctl"))
            self.assertTrue(self.markers["installing"].isdigit(), self.markers)
            self.assertTrue(self.markers["unanswered"].isdigit(), self.markers)
            code, lines, pending = self.run_return(**options)
            self.assertEqual(code, 0)
            self.assertEqual(lines[-1], self.END)
            self.assertFalse(pending)

    def test_a_pending_request_is_not_a_choice_of_the_person(self) -> None:
        # The person answered this time: that answer decides, whatever an earlier request left.
        code, lines, pending = self.run_return(
            logout="timeout", dialog="cancel", pending_before="fresh"
        )
        self.assertEqual(code, 0)
        self.assertFalse(self.commands(lines, "systemctl"))
        self.assertFalse(pending)

    def test_a_logout_that_is_answered_after_a_request_that_could_not_ask_is_not_ended(
        self,
    ) -> None:
        code, lines, pending = self.run_return(logout="ok", dialog="none", pending_before="fresh")
        self.assertEqual(code, 0)
        self.assertFalse(self.commands(lines, "systemctl"))
        self.assertFalse(pending)

    def test_the_desktop_is_never_left_for_the_gaming_mode_on_one_request_that_got_no_answer(
        self,
    ) -> None:
        # Whatever cannot be shown, written or looked at, one request alone never ends the desktop.
        cases = (
            {"logout": "timeout", "dialog": "none"},
            {"logout": "timeout", "dialog": "crash"},
            {"logout": "unknown", "dialog": "none"},
            {"logout": "timeout", "dialog": "none", "marker_is_a_folder": True},
            {"logout": "timeout", "dialog": "none", "pending_before": "stale"},
            {"logout": "timeout", "dialog": "none", "pending_before": "junk"},
            {"logout": "timeout", "dialog": "none", "locks_unlistable": True},
            {"logout": "timeout", "dialog": "none", "processes_unlistable": True},
        )
        for kwargs in cases:
            with self.subTest(kwargs):
                code, lines, _ = self.run_return(**kwargs)
                self.assertEqual(code, 0)
                self.assertFalse(self.commands(lines, "systemctl"), lines)


class PolkitRule(unittest.TestCase):
    """The rule the image's polkit reads, evaluated by a JavaScript engine of the host."""

    RULE = OVERLAY / "etc/polkit-1/rules.d/49-deckarium.rules"
    STORE = (
        "app-install",
        "runtime-install",
        "app-update",
        "runtime-update",
        "app-uninstall",
        "runtime-uninstall",
        "appstream-update",
        "metadata-update",
    )
    OTHER_FLATPAK = (
        "configure-remote",
        "modify-repo",
        "install-bundle",
        "configure",
        "update-remote",
        "override-parental-controls",
    )

    @staticmethod
    def engine() -> list[str] | None:
        for candidate in (
            shutil.which("node"),
            "/System/Library/Frameworks/JavaScriptCore.framework/Versions/A/Helpers/jsc",
            shutil.which("jsc"),
        ):
            if candidate and os.access(candidate, os.X_OK):
                return [candidate]
        return None

    def evaluate(self, cases: list[dict]) -> list[str | None]:
        engine = self.engine()
        if engine is None:
            self.skipTest("no JavaScript engine on this host")
        script = (
            "var rules = [];\n"
            'var polkit = {addRule: function (rule) { rules.push(rule); }, Result: {YES: "yes", NO: "no"}};\n'
            + self.RULE.read_text()
            + f"\nvar cases = {json.dumps(cases)};\n"
            + "var answers = cases.map(function (item) {\n"
            + '    var subject = {"local": item["local"], active: item.active, user: item.user,\n'
            + "        isInGroup: function (group) { return item.groups.indexOf(group) >= 0; }};\n"
            + "    for (var i = 0; i < rules.length; i++) {\n"
            + "        var answer = rules[i]({id: item.action}, subject);\n"
            + "        if (answer !== undefined && answer !== null) { return answer; }\n"
            + "    }\n"
            + "    return null;\n"
            + "});\n"
            + "var text = JSON.stringify(answers);\n"
            + 'if (typeof print === "function") { print(text); } else { console.log(text); }\n'
        )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "rule.js"
            path.write_text(script)
            result = subprocess.run(
                [*engine, str(path)],
                capture_output=True,
                text=True,
                timeout=60,
                stdin=subprocess.DEVNULL,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout.strip().splitlines()[-1])

    @staticmethod
    def case(action, *, local=True, active=True, user="deck", groups=("wheel", "users")) -> dict:
        return {
            "action": action,
            "local": local,
            "active": active,
            "user": user,
            "groups": list(groups),
        }

    def test_the_active_local_session_of_a_wheel_user_is_granted_everything(self) -> None:
        # Intended: one user, no password, the person's own system. Nothing narrower is wanted, so a rule that
        # lists the actions it grants fails here, and the rule says why beside it.
        self.assertIn("That is intended", self.RULE.read_text())
        actions = [
            "org.freedesktop.NetworkManager.settings.modify.system",
            "org.freedesktop.udisks2.filesystem-mount",
        ]
        actions += [f"org.freedesktop.Flatpak.{name}" for name in self.STORE + self.OTHER_FLATPAK]
        answers = self.evaluate([self.case(action) for action in actions])
        self.assertEqual(set(answers), {"yes"})

    def test_an_inactive_session_is_granted_nothing_but_the_stores_own_actions(self) -> None:
        cases = [
            self.case(f"org.freedesktop.Flatpak.{name}", active=False)
            for name in self.OTHER_FLATPAK
        ]
        cases += [self.case("org.freedesktop.NetworkManager.settings.modify.system", active=False)]
        self.assertEqual(set(self.evaluate(cases)), {None})

    def test_a_subject_outside_every_session_gets_the_store_actions_and_no_other(self) -> None:
        # What Flatpak asks for an app that Bazaar installs: no login session, the user of the image.
        store = [
            self.case(f"org.freedesktop.Flatpak.{name}", local=False, active=False)
            for name in self.STORE
        ]
        other = [
            self.case(f"org.freedesktop.Flatpak.{name}", local=False, active=False)
            for name in self.OTHER_FLATPAK
        ]
        other += [
            self.case(
                "org.freedesktop.NetworkManager.settings.modify.system", local=False, active=False
            )
        ]
        self.assertEqual(set(self.evaluate(store)), {"yes"})
        self.assertEqual(set(self.evaluate(other)), {None})

    def test_another_user_or_a_user_outside_the_wheel_group_is_granted_nothing(self) -> None:
        cases = []
        for name in (*self.STORE, *self.OTHER_FLATPAK):
            action = f"org.freedesktop.Flatpak.{name}"
            cases.append(
                self.case(action, user="guest", groups=("wheel",), local=False, active=False)
            )
            cases.append(self.case(action, local=False, active=False, groups=("users",)))
            cases.append(self.case(action, user="guest", groups=("users",)))
            cases.append(self.case(action, user="guest", groups=("wheel",), active=False))
        self.assertEqual(set(self.evaluate(cases)), {None})
        # A foreign user's active local session is not the image's wheel user either.
        self.assertEqual(
            self.evaluate(
                [self.case("org.freedesktop.Flatpak.app-install", user="guest", groups=("users",))]
            ),
            [None],
        )

    def test_the_rule_names_no_flatpak_action_by_prefix(self) -> None:
        # No wheel-wide Flatpak rule: a store action is granted by its exact name.
        self.assertNotIn("indexOf", self.RULE.read_text())


class Units(unittest.TestCase):
    def test_the_desktop_session_is_never_enabled_and_always_hands_the_seat_to_steam(self) -> None:
        text = (UNITS / "kernarium-desktop.service").read_text()
        self.assertNotIn("[Install]", text)
        settings = unit_settings(UNITS / "kernarium-desktop.service")
        # Two different units: systemd does not propagate an exit status to one named by both.
        self.assertEqual(settings["OnSuccess"], ["kernarium-session-switch@gaming.service"])
        self.assertEqual(settings["OnFailure"], ["kernarium-session-recover.service"])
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
        self.assertEqual(
            unit_settings(UNITS / "kernarium-desktop.service")["ExecStartPre"][0],
            "+/usr/local/libexec/kernarium-session clear-seat",
        )
        starts = unit_settings(UNITS / "steam-gaming.service")["ExecStartPre"]
        self.assertTrue(starts[0].startswith("+/bin/sh -c '"), starts[0])
        self.assertIn(" exec /usr/local/libexec/kernarium-session clear-seat", starts[0])

    def test_no_start_step_of_the_gaming_unit_opens_a_login_session_of_its_own(self) -> None:
        # PAMName= opens a session for every command that runs as the unit's user, and a step that
        # ran as `deck` made logind create one and remove it before the session of the client.
        for step in unit_settings(UNITS / "steam-gaming.service")["ExecStartPre"]:
            with self.subTest(step=step[:60]):
                self.assertIn("+", step.partition("/")[0])

    def gaming_seat_guard(self, directory: Path, script: Path) -> list[str]:
        """The gaming unit's first start step, with the logind directory and the script put in a sandbox."""
        step = unit_settings(UNITS / "steam-gaming.service")["ExecStartPre"][0]
        text = step.removeprefix("+/bin/sh -c '").removesuffix("'")
        text = text.replace("/run/systemd/sessions", str(directory))
        text = text.replace("/usr/local/libexec/kernarium-session", str(script))
        return ["/bin/sh", "-c", text]

    def test_the_gaming_start_skips_the_seat_query_when_logind_holds_no_session(self) -> None:
        # At boot nobody has a session, and the query (a Python start and a call to logind) is over half
        # a second of the start: the shell step says there is nothing to clear.
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        ran = root / "ran"
        script = root / "kernarium-session"
        script.write_text(f'#!/bin/sh\necho "$@" > {ran}\nexit ${{SESSION_STATUS:-0}}\n')
        script.chmod(0o755)
        sessions = root / "sessions"
        for existing, status, expected in (
            (None, "0", False),
            ([], "0", False),
            (["c1"], "0", True),
            (["c2", "c1.ref"], "1", True),
        ):
            with self.subTest(sessions=existing, status=status):
                shutil.rmtree(sessions, ignore_errors=True)
                ran.unlink(missing_ok=True)
                if existing is not None:
                    sessions.mkdir()
                    for name in existing:
                        (sessions / name).touch()
                done = subprocess.run(
                    self.gaming_seat_guard(sessions, script),
                    env={**os.environ, "SESSION_STATUS": status},
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(ran.exists(), expected)
                self.assertEqual(done.returncode, int(status) if expected else 0, done.stderr)
                if expected:
                    self.assertEqual(ran.read_text(), "clear-seat\n")

    def test_a_login_waits_for_remote_filesystems_and_not_for_the_network(self) -> None:
        # The gaming session waits for user sessions, and the packaged unit's own order puts network.target,
        # that is NetworkManager's start, in front of them. An empty After= does not reset that list (systemd
        # 262 keeps it), so the image carries the unit itself.
        settings = unit_settings(UNITS / "systemd-user-sessions.service")
        self.assertEqual(settings["After"], ["remote-fs.target nss-user-lookup.target home.mount"])
        self.assertEqual(settings["Type"], ["oneshot"])
        self.assertEqual(settings["RemainAfterExit"], ["yes"])
        self.assertEqual(settings["ExecStart"], ["/usr/lib/systemd/systemd-user-sessions start"])
        self.assertEqual(settings["ExecStop"], ["/usr/lib/systemd/systemd-user-sessions stop"])
        self.assertNotIn(
            "network", (UNITS / "systemd-user-sessions.service").read_text().split("[Unit]")[1]
        )
        gaming = (UNITS / "steam-gaming.service").read_text()
        self.assertNotIn("network.target", gaming)
        self.assertIn("After=systemd-user-sessions.service\n", gaming)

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
        self.assertGreaterEqual(
            int(settings["TimeoutStartSec"][0]),
            session.LOCK_SECONDS + session.TRANSACTION_SECONDS + session.RECOVERY_SECONDS,
        )

    def test_a_failed_switch_and_a_failed_desktop_have_the_one_failure_handler(self) -> None:
        for name in ("kernarium-session-switch@.service", "kernarium-desktop.service"):
            with self.subTest(name=name):
                self.assertEqual(
                    unit_settings(UNITS / name)["OnFailure"], ["kernarium-session-recover.service"]
                )
        recover = unit_settings(UNITS / "kernarium-session-recover.service")
        self.assertEqual(recover["Type"], ["oneshot"])
        self.assertEqual(recover["ExecStart"], ["/usr/local/libexec/kernarium-session recover"])
        self.assertNotIn("OnFailure", recover, "the failure handler has none of its own")
        self.assertNotIn("[Install]", (UNITS / "kernarium-session-recover.service").read_text())

    def test_no_failure_handler_starts_a_session_by_itself(self) -> None:
        # A unit that starts steam-gaming.service from an OnFailure would not wait for the other's lock, would
        # start while the system shuts down, and would count a deliberate switch against the start limit.
        for path in UNITS.glob("*.service"):
            with self.subTest(path=path.name):
                for value in unit_settings(path).get("OnFailure", []):
                    self.assertNotIn("steam-gaming.service", value)
                    self.assertNotIn("kernarium-desktop.service", value)

    def test_the_polkit_rule_exists_and_is_in_the_overlay_only(self) -> None:
        self.assertTrue((OVERLAY / "etc/polkit-1/rules.d/49-deckarium.rules").is_file())


class Launchers(unittest.TestCase):
    def test_every_script_is_valid_shell_and_executable(self) -> None:
        for path in (SELECT, BAZAAR, SESSION, OVERLAY / "usr/local/bin/kernarium-desktop-return"):
            with self.subTest(path=path.name):
                self.assertTrue(path.stat().st_mode & stat.S_IXUSR)
                subprocess.run(["/bin/sh", "-n", str(path)], check=True)

    def test_the_messages_are_a_file_the_scripts_source_and_not_a_program(self) -> None:
        path = LIBEXEC / "kernarium-messages.sh"
        self.assertFalse(path.stat().st_mode & 0o111)
        subprocess.run(["/bin/sh", "-n", str(path)], check=True)
        self.assertFalse(path.read_text(encoding="utf-8").startswith("#!"))

    def test_the_desktop_entries_name_the_commands_the_image_has(self) -> None:
        entries = {}
        for name in ("kernarium-bazaar", "kernarium-return-to-gaming"):
            text = (OVERLAY / f"usr/share/applications/{name}.desktop").read_text(encoding="utf-8")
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

    def test_the_desktop_entries_speak_the_languages_of_the_messages(self) -> None:
        expected = {
            "kernarium-bazaar": {
                "Comment": "Get apps from Flathub",
                "Comment[ja]": "Flathubからアプリを入手",
                "Comment[zh_CN]": "从Flathub获取应用",
                "Comment[zh_TW]": "從Flathub取得應用程式",
            },
            "kernarium-return-to-gaming": {
                "Name": "Return to Gaming Mode",
                "Name[ja]": "ゲーミングモードに戻る",
                "Name[zh_CN]": "返回游戏模式",
                "Name[zh_TW]": "返回遊戲模式",
                "Comment": "Go back to Steam",
                "Comment[ja]": "Steamに戻る",
                "Comment[zh_CN]": "回到Steam",
                "Comment[zh_TW]": "回到Steam",
            },
        }
        for name, keys in expected.items():
            text = (OVERLAY / f"usr/share/applications/{name}.desktop").read_text(encoding="utf-8")
            entry = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
            with self.subTest(name=name):
                for key, value in keys.items():
                    self.assertEqual(entry.get(key), value, key)
                # Only these languages, and the name of the store is the store's own.
                localised = {k for k in entry if "[" in k}
                self.assertLessEqual(
                    {k.split("[")[1].rstrip("]") for k in localised}, {"ja", "zh_CN", "zh_TW"}
                )
        bazaar = (OVERLAY / "usr/share/applications/kernarium-bazaar.desktop").read_text(
            encoding="utf-8"
        )
        self.assertNotIn("Name[", bazaar)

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


class Autostart(unittest.TestCase):
    """What the desktop session leaves unstarted, which nothing in the image could use."""

    HIDDEN = {
        "polkit-kde-authentication-agent-1": "49-deckarium.rules",
        "gmenudbusmenuproxy": "layout.js",
    }

    def test_the_entries_the_image_replaces_are_hidden_and_start_nothing(self) -> None:
        for name in self.HIDDEN:
            with self.subTest(name=name):
                text = (OVERLAY / f"etc/xdg/autostart/{name}.desktop").read_text(encoding="utf-8")
                entry = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
                self.assertEqual(entry["Hidden"], "true")
                self.assertEqual(entry["Type"], "Application")
                self.assertNotIn("Exec", entry)
                self.assertIn("SPDX-License-Identifier: GPL-2.0-or-later", text.splitlines()[0])

    def test_no_prompt_needs_the_polkit_agent_because_the_rule_grants_every_request(self) -> None:
        rule = (OVERLAY / "etc/polkit-1/rules.d/49-deckarium.rules").read_text()
        self.assertIn('subject["local"] && subject.active && subject.isInGroup("wheel")', rule)
        self.assertIn("return polkit.Result.YES;", rule.split("polkit.addRule")[1])

    def test_the_panel_has_no_global_menu_for_the_proxy_to_feed(self) -> None:
        layout = (Panel.LAYOUT).read_text()
        self.assertNotIn("appmenu", layout.lower())
        self.assertNotIn("globalmenu", layout.lower())

    def test_the_entries_that_stay_are_not_replaced(self) -> None:
        # The shell, the global shortcuts, the power and sound policy and the tray's proxy are the
        # desktop; only an entry named in HIDDEN is replaced.
        names = sorted(path.stem for path in (OVERLAY / "etc/xdg/autostart").glob("*.desktop"))
        self.assertEqual(names, sorted(self.HIDDEN))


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

    def start(
        self,
        directory: Path,
        session: str,
        locale: str | None = None,
        *,
        marker: bool = True,
        programs: dict[str, str] | None = None,
        env: dict[str, str] | None = None,
    ) -> subprocess.Popen:
        bin_directory = directory / "bin"
        bin_directory.mkdir(exist_ok=True)
        (directory / ".config").mkdir(exist_ok=True)
        if marker:
            (directory / ".config/kernarium-desktop-launchers").write_text("")
        applications = directory / "applications"
        applications.mkdir(exist_ok=True)
        for launcher in ("kernarium-bazaar", "kernarium-return-to-gaming"):
            (applications / f"{launcher}.desktop").write_text(f"[Desktop Entry]\nName={launcher}\n")
        stubs = {
            "dbus-run-session": f"#!/bin/sh\n{session}\n",
            # The session manager is there while MANAGER is.
            # Each look for it is a line of POLL_LOG: the tests wait for looks and not for a time.
            "pgrep": '#!/bin/sh\ncase "$*" in\n*ksmserver*) echo look >> "$POLL_LOG"; [ -e "$MANAGER" ] ;;\n'
            "*) exit 1 ;;\nesac\n",
            "flatpak": '#!/bin/sh\necho "flatpak $*" >> "$FLATPAK_LOG"\n',
            # The helper that reads the client's language: it answers `LOCALE`, or fails when that is "fail".
            "python3": (
                '#!/bin/sh\necho "python3 $*" >> "$PYTHON_LOG"\n'
                '[ "${LOCALE:-}" != fail ] || exit 1\n'
                '[ -z "${LOCALE:-}" ] || echo "$LOCALE"\n'
            ),
            # coreutils' digest tool, which the test's PATH may not reach.
            "sha256sum": (
                f"#!{sys.executable}\nimport hashlib, sys\n"
                "for name in sys.argv[1:]:\n"
                "    print(hashlib.sha256(open(name, 'rb').read()).hexdigest() + '  ' + name)\n"
            ),
            # Plasma's own settings tool.
            "kwriteconfig6": '#!/bin/sh\necho "kwriteconfig6 $*" >> "$PYTHON_LOG"\n',
            # logind: this session's own state, and the unlock request. The screen is locked while LOCKED is.
            "loginctl": (
                '#!/bin/sh\necho "loginctl $*" >> "$LOGIN_LOG"\n'
                'case "$1" in\n'
                "show-session)\n"
                '    echo "User=${SESSION_USER:-$(id -u)}"\n'
                '    if [ -e "$LOCKED" ]; then echo LockedHint=yes; else echo LockedHint=no; fi ;;\n'
                'unlock-session) [ -e "$STUCK" ] || rm -f "$LOCKED" ;;\n'
                "esac\n"
            ),
            **(programs or {}),
        }
        write_stubs(bin_directory, stubs)
        process = subprocess.Popen(
            ["/bin/sh", str(SESSION)],
            stderr=subprocess.PIPE,
            text=True,
            env={
                "PATH": f"{bin_directory}:/usr/bin:/bin",
                "HOME": str(directory),
                "KERNARIUM_DESKTOP_POLL": "0.01",
                "KERNARIUM_APPLICATIONS": str(applications),
                "XDG_SESSION_ID": "c3",
                "MANAGER": str(directory / "manager"),
                "LOCKED": str(directory / "locked"),
                "STUCK": str(directory / "stuck"),
                "LOGIN_LOG": str(directory / "login"),
                "POLL_LOG": str(directory / "polls"),
                "LOG": str(directory / "log"),
                "FLATPAK_LOG": str(directory / "flatpak"),
                "PYTHON_LOG": str(directory / "python"),
                **({} if locale is None else {"LOCALE": locale}),
                **(env or {}),
            },
        )
        self.addCleanup(process.stderr.close)
        return process

    # The loop ends with the test's directory, so a session a failing test leaves behind does not run on. The
    # file `running` says that it is up and takes a stop request.
    RUNNING = (
        "trap 'echo terminated >> \"$LOG\"; exit 143' TERM\n"
        ': > "$HOME/running"\n'
        'while [ -d "$HOME" ]; do sleep 0.05; done'
    )

    @staticmethod
    def looks(path: Path) -> int:
        """How many times the session has looked for its manager."""
        log = path / "polls"
        return len(log.read_text().splitlines()) if log.exists() else 0

    def wait_for_looks(self, path: Path, process: subprocess.Popen, more: int) -> None:
        """Wait until the session has looked `more` times again (or has ended)."""
        wanted = self.looks(path) + more
        deadline = time.monotonic() + 20
        while self.looks(path) < wanted and process.poll() is None and time.monotonic() < deadline:
            time.sleep(0.005)

    def wait_until_running(self, path: Path, process: subprocess.Popen) -> None:
        deadline = time.monotonic() + 20
        while (
            not (path / "running").exists()
            and process.poll() is None
            and time.monotonic() < deadline
        ):
            time.sleep(0.005)

    def test_a_session_whose_manager_is_gone_is_ended(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            process = self.start(path, self.RUNNING)
            try:
                self.wait_for_looks(path, process, 6)
                self.assertIsNone(process.poll(), "a session with its manager stays")
                (path / "manager").unlink()
                process.wait(timeout=10)
            finally:
                process.kill()
            self.assertEqual((path / "log").read_text(), "terminated\n")
            self.assertEqual(process.returncode, 143)
            self.assertIn("session manager is gone", process.stderr.read())

    def test_what_an_earlier_session_left_of_its_return_is_not_this_sessions(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            runtime = path / "run"
            runtime.mkdir()
            for question in DesktopReturn.QUESTIONS:
                (runtime / f"kernarium-return-pending-{question}").write_text("")
            (runtime / "kernarium-bazaar.lock").write_text("")
            (path / "manager").write_text("")
            process = self.start(path, self.RUNNING, env={"XDG_RUNTIME_DIR": str(runtime)})
            try:
                self.wait_for_looks(path, process, 2)
                for question in DesktopReturn.QUESTIONS:
                    self.assertFalse((runtime / f"kernarium-return-pending-{question}").exists())
                self.assertTrue(
                    (runtime / "kernarium-bazaar.lock").exists(), "the store's lock is its own"
                )
            finally:
                process.kill()

    def test_a_session_whose_manager_never_comes_is_ended(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            # No session of its own to ask about: a look is a pause and one command, sixty of them are the wait.
            process = self.start(
                Path(directory),
                self.RUNNING,
                env={"KERNARIUM_DESKTOP_POLL": "0.001", "XDG_SESSION_ID": ""},
            )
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
                self.wait_for_looks(path, process, 1)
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
                self.wait_until_running(path, process)
                process.terminate()
                process.wait(timeout=10)
            finally:
                process.kill()
            self.assertEqual((path / "log").read_text(), "terminated\n")
            self.assertEqual(process.returncode, 143)

    def launchers(self, path: Path) -> list[str]:
        folder = path / "Desktop"
        return sorted(entry.name for entry in folder.iterdir()) if folder.is_dir() else []

    def run_to_the_end(self, path: Path, session: str = "exit 3", **keywords) -> subprocess.Popen:
        (path / "manager").write_text("")
        process = self.start(path, session, **keywords)
        try:
            process.wait(timeout=20)
        finally:
            process.kill()
        return process

    def test_the_first_start_places_both_launchers_and_then_the_marker(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            process = self.run_to_the_end(path, marker=False)
            self.assertEqual(process.returncode, 3)
            self.assertEqual(
                self.launchers(path),
                ["kernarium-bazaar.desktop", "kernarium-return-to-gaming.desktop"],
            )
            self.assertTrue((path / ".config/kernarium-desktop-launchers").exists())
            self.assertTrue(os.access(path / "Desktop/kernarium-bazaar.desktop", os.X_OK))

    def test_a_copy_that_failed_is_tried_again_at_the_next_start_and_the_session_runs_anyway(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            failing = {"install": '#!/bin/sh\necho install >> "$LOG"\nexit 1\n'}
            process = self.run_to_the_end(path, marker=False, programs=failing)
            self.assertEqual(process.returncode, 3, "the session started and ran")
            self.assertFalse((path / ".config/kernarium-desktop-launchers").exists())
            self.assertEqual(self.launchers(path), [], "no half copy under a real name")
            self.assertIn("launchers were not placed", process.stderr.read())
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            # First start: only the second launcher cannot be copied.
            once = {
                "install": (
                    '#!/bin/sh\ncase "$*" in *return-to-gaming*) exit 1 ;; esac\n'
                    'exec /usr/bin/install "$@"\n'
                )
            }
            self.run_to_the_end(path, marker=False, programs=once)
            self.assertFalse((path / ".config/kernarium-desktop-launchers").exists())
            self.assertEqual(self.launchers(path), ["kernarium-bazaar.desktop"])
            (path / "bin/install").unlink()
            second = self.run_to_the_end(path, marker=False)
            self.assertEqual(second.returncode, 3)
            self.assertEqual(
                self.launchers(path),
                ["kernarium-bazaar.desktop", "kernarium-return-to-gaming.desktop"],
                "the missing one is placed at the next start",
            )
            self.assertTrue((path / ".config/kernarium-desktop-launchers").exists())

    def test_a_marker_that_cannot_be_written_is_tried_again_at_the_next_start(self) -> None:
        # Both icons are there; only the last step fails. The marker is what says they were placed.
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            failing = {"touch": '#!/bin/sh\necho touch >> "$LOG"\nexit 1\n'}
            process = self.run_to_the_end(path, marker=False, programs=failing)
            self.assertEqual(process.returncode, 3, "the session started and ran")
            self.assertEqual(
                self.launchers(path),
                ["kernarium-bazaar.desktop", "kernarium-return-to-gaming.desktop"],
            )
            self.assertFalse((path / ".config/kernarium-desktop-launchers").exists())
            self.assertIn("touch", (path / "log").read_text().split())
            self.assertIn("launchers were not placed", process.stderr.read())
            (path / "bin/touch").unlink()
            second = self.run_to_the_end(path, marker=False)
            self.assertEqual(second.returncode, 3)
            self.assertTrue((path / ".config/kernarium-desktop-launchers").exists())

    def test_a_desktop_folder_that_cannot_be_made_does_not_stop_the_session(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "Desktop").write_text("not a folder")
            process = self.run_to_the_end(path, 'echo ran >> "$LOG"', marker=False)
            self.assertEqual(process.returncode, 0)
            self.assertEqual((path / "log").read_text(), "ran\n")
            self.assertFalse((path / ".config/kernarium-desktop-launchers").exists())

    def test_a_launcher_that_is_there_is_never_replaced_and_a_deleted_one_stays_deleted(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "Desktop").mkdir()
            (path / "Desktop/kernarium-bazaar.desktop").write_text("mine\n")
            self.run_to_the_end(path, marker=False)
            self.assertEqual((path / "Desktop/kernarium-bazaar.desktop").read_text(), "mine\n")
            self.assertTrue((path / "Desktop/kernarium-return-to-gaming.desktop").exists())
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "Desktop").mkdir()
            self.run_to_the_end(path, marker=True)
            self.assertEqual(self.launchers(path), [], "after the marker nothing is put back")

    def test_a_launcher_that_appears_while_the_copy_is_made_is_not_replaced(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            late = {
                "install": (
                    '#!/bin/sh\n/usr/bin/install "$@" || exit 1\n'
                    'case "$*" in *kernarium-bazaar*) echo mine > "$HOME/Desktop/kernarium-bazaar.desktop" ;; esac\n'
                )
            }
            self.run_to_the_end(path, marker=False, programs=late)
            self.assertEqual((path / "Desktop/kernarium-bazaar.desktop").read_text(), "mine\n")

    # The launchers that earlier images placed, byte for byte.
    EARLIER = {
        "kernarium-bazaar": "\n".join(
            [
                "# SPDX-License-Identifier: GPL-2.0-or-later",
                "[Desktop Entry]",
                "Type=Application",
                "Name=Bazaar",
                "Comment=Get apps from Flathub",
                "Exec=kernarium-bazaar",
                "Icon=system-software-install",
                "Terminal=false",
                "Categories=System;",
            ]
        )
        + "\n",
        "kernarium-return-to-gaming": "\n".join(
            [
                "# SPDX-License-Identifier: GPL-2.0-or-later",
                "[Desktop Entry]",
                "Type=Application",
                "Name=Return to Gaming Mode",
                "Comment=Leave the desktop and go back to Steam",
                "Exec=steamos-session-select gamescope",
                "Icon=input-gaming",
                "Terminal=false",
                "Categories=System;",
            ]
        )
        + "\n",
    }

    def desktop_with(self, path: Path, copies: dict[str, str]) -> None:
        (path / "Desktop").mkdir(exist_ok=True)
        for launcher, text in copies.items():
            (path / f"Desktop/{launcher}.desktop").write_text(text)

    def image_launcher(self, path: Path, launcher: str) -> str:
        return (path / f"applications/{launcher}.desktop").read_text()

    def test_the_digests_are_those_of_the_launchers_earlier_images_placed(self) -> None:
        text = SESSION.read_text()
        for launcher, earlier in self.EARLIER.items():
            digest = hashlib.sha256(earlier.encode()).hexdigest()
            self.assertIn(f'"{launcher} {digest}"', text)
        # The launchers this tree ships are not among them: a current copy is nobody's to refresh.
        for launcher in self.EARLIER:
            shipped = (OVERLAY / f"usr/share/applications/{launcher}.desktop").read_bytes()
            self.assertNotIn(hashlib.sha256(shipped).hexdigest(), text)

    def test_a_copy_that_is_still_an_earlier_launcher_is_refreshed(self) -> None:
        for marker in (True, False):
            with self.subTest(marker=marker), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                self.desktop_with(path, self.EARLIER)
                process = self.run_to_the_end(path, marker=marker)
                self.assertEqual(process.returncode, 3, "the session started and ran")
                for launcher in self.EARLIER:
                    target = path / f"Desktop/{launcher}.desktop"
                    self.assertEqual(target.read_text(), self.image_launcher(path, launcher))
                    self.assertTrue(os.access(target, os.X_OK))
                self.assertEqual(
                    self.launchers(path),
                    ["kernarium-bazaar.desktop", "kernarium-return-to-gaming.desktop"],
                    "no staged copy is left",
                )

    def test_a_copy_the_person_changed_or_replaced_is_not_refreshed(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            mine = self.EARLIER["kernarium-bazaar"] + "# mine\n"
            self.desktop_with(
                path,
                {
                    "kernarium-bazaar": mine,
                    "kernarium-return-to-gaming": self.EARLIER["kernarium-return-to-gaming"],
                },
            )
            self.run_to_the_end(path, marker=True)
            self.assertEqual((path / "Desktop/kernarium-bazaar.desktop").read_text(), mine)
            self.assertEqual(
                (path / "Desktop/kernarium-return-to-gaming.desktop").read_text(),
                self.image_launcher(path, "kernarium-return-to-gaming"),
                "the other launcher is refreshed",
            )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "Desktop").mkdir()
            elsewhere = path / "elsewhere.desktop"
            elsewhere.write_text(self.EARLIER["kernarium-bazaar"])
            (path / "Desktop/kernarium-bazaar.desktop").symlink_to(elsewhere)
            self.run_to_the_end(path, marker=True)
            self.assertTrue((path / "Desktop/kernarium-bazaar.desktop").is_symlink())
            self.assertEqual(elsewhere.read_text(), self.EARLIER["kernarium-bazaar"])
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            # An earlier launcher's text under the other launcher's name is nobody's own copy.
            self.desktop_with(
                path,
                {"kernarium-bazaar": self.EARLIER["kernarium-return-to-gaming"]},
            )
            self.run_to_the_end(path, marker=True)
            self.assertEqual(
                (path / "Desktop/kernarium-bazaar.desktop").read_text(),
                self.EARLIER["kernarium-return-to-gaming"],
            )

    def test_the_text_of_the_other_earlier_launcher_is_not_a_launchers_own(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            self.desktop_with(
                path,
                {"kernarium-return-to-gaming": self.EARLIER["kernarium-bazaar"]},
            )
            self.run_to_the_end(path, marker=True)
            self.assertEqual(
                (path / "Desktop/kernarium-return-to-gaming.desktop").read_text(),
                self.EARLIER["kernarium-bazaar"],
            )

    def test_only_a_regular_file_is_read_and_a_copy_that_cannot_be_moved_leaves_nothing(
        self,
    ) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "Desktop").mkdir()
            os.mkfifo(path / "Desktop/kernarium-bazaar.desktop")
            process = self.run_to_the_end(path, marker=True)
            self.assertEqual(process.returncode, 3, "a pipe on the name does not stop the session")
            self.assertTrue(
                stat.S_ISFIFO((path / "Desktop/kernarium-bazaar.desktop").lstat().st_mode)
            )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            self.desktop_with(path, self.EARLIER)
            process = self.run_to_the_end(path, marker=True, programs={"mv": "#!/bin/sh\nexit 1\n"})
            self.assertEqual(process.returncode, 3)
            self.assertEqual(
                self.launchers(path),
                ["kernarium-bazaar.desktop", "kernarium-return-to-gaming.desktop"],
                "no staged copy is left behind",
            )
            self.assertIn("was not refreshed", process.stderr.read())

    def test_a_launcher_that_is_current_is_left_alone_and_a_deleted_one_stays_deleted(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "applications").mkdir()
            self.desktop_with(
                path, {"kernarium-return-to-gaming": self.EARLIER["kernarium-return-to-gaming"]}
            )
            (path / "Desktop/kernarium-bazaar.desktop").write_text(
                "[Desktop Entry]\nName=kernarium-bazaar\n"
            )
            before = (path / "Desktop/kernarium-bazaar.desktop").stat().st_ino
            self.run_to_the_end(path, marker=True)
            self.assertEqual((path / "Desktop/kernarium-bazaar.desktop").stat().st_ino, before)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            self.desktop_with(
                path, {"kernarium-return-to-gaming": self.EARLIER["kernarium-return-to-gaming"]}
            )
            self.run_to_the_end(path, marker=True)
            self.assertEqual(
                self.launchers(path),
                ["kernarium-return-to-gaming.desktop"],
                "the deleted Bazaar icon is not put back by a refresh",
            )

    def test_a_refresh_that_fails_leaves_the_copy_and_the_session_runs(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            self.desktop_with(path, self.EARLIER)
            failing = {"install": '#!/bin/sh\necho install >> "$LOG"\nexit 1\n'}
            process = self.run_to_the_end(path, marker=True, programs=failing)
            self.assertEqual(process.returncode, 3, "the session started and ran")
            for launcher, earlier in self.EARLIER.items():
                self.assertEqual((path / f"Desktop/{launcher}.desktop").read_text(), earlier)
            self.assertEqual(
                self.launchers(path),
                ["kernarium-bazaar.desktop", "kernarium-return-to-gaming.desktop"],
                "no half copy",
            )
            self.assertIn("was not refreshed", process.stderr.read())
            (path / "bin/install").unlink()
            second = self.run_to_the_end(path, marker=True)
            self.assertEqual(second.returncode, 3)
            self.assertEqual(
                (path / "Desktop/kernarium-bazaar.desktop").read_text(),
                self.image_launcher(path, "kernarium-bazaar"),
                "the next start refreshes it",
            )

    def locked_session(self, directory: Path, *, stuck: bool = False, env=None) -> subprocess.Popen:
        (directory / "manager").write_text("")
        (directory / "locked").write_text("")
        if stuck:
            (directory / "stuck").write_text("")
        return self.start(directory, self.RUNNING, env=env)

    def login_calls(self, path: Path) -> list[str]:
        log = path / "login"
        return log.read_text().splitlines() if log.exists() else []

    def test_a_screen_an_application_locked_is_unlocked_through_its_own_session(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            process = self.locked_session(path)
            try:
                deadline = time.monotonic() + 10
                while (path / "locked").exists() and time.monotonic() < deadline:
                    time.sleep(0.05)
                self.assertFalse((path / "locked").exists(), "the lock was lifted")
                self.assertIsNone(process.poll(), "the session goes on")
                # An application asks again: that lock is lifted too.
                (path / "locked").write_text("")
                while (path / "locked").exists() and time.monotonic() < deadline:
                    time.sleep(0.05)
                self.assertFalse((path / "locked").exists(), "the repeated lock was lifted")
                process.terminate()
                process.wait(timeout=10)
            finally:
                process.kill()
            calls = self.login_calls(path)
            self.assertIn("loginctl unlock-session c3", calls)
            self.assertEqual(
                [c for c in calls if c.startswith("loginctl unlock")].count(
                    "loginctl unlock-session c3"
                ),
                2,
            )
            self.assertEqual(
                [
                    c
                    for c in calls
                    if not c.startswith(("loginctl show-session c3", "loginctl unlock-session c3"))
                ],
                [],
                "only this session is asked about or unlocked",
            )

    def test_the_unlock_asks_for_its_own_validated_session_only(self) -> None:
        for label, env in (
            ("another user's session", {"SESSION_USER": "0"}),
            ("no session", {"XDG_SESSION_ID": ""}),
            ("an odd name", {"XDG_SESSION_ID": "c3;reboot"}),
        ):
            with self.subTest(label), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                process = self.locked_session(path, env={**env, "KERNARIUM_LOCKED_LIMIT": "1000"})
                try:
                    self.wait_for_looks(path, process, 6)
                    self.assertIsNone(process.poll())
                    process.terminate()
                    process.wait(timeout=10)
                finally:
                    process.kill()
                self.assertFalse([c for c in self.login_calls(path) if "unlock" in c], label)
                self.assertTrue((path / "locked").exists())

    def test_unlocking_is_bounded_and_a_screen_that_stays_locked_ends_the_session(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            process = self.locked_session(path, stuck=True, env={"KERNARIUM_LOCKED_LIMIT": "8"})
            try:
                process.wait(timeout=20)
            finally:
                process.kill()
            self.assertEqual(process.returncode, 143)
            self.assertEqual((path / "log").read_text(), "terminated\n")
            self.assertIn("screen stays locked", process.stderr.read())
            unlocks = [c for c in self.login_calls(path) if c.startswith("loginctl unlock")]
            self.assertEqual(len(unlocks), 5, "five tries for one lock, then none")

    def test_a_lock_that_lifts_by_itself_does_not_count_against_the_next_one(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            process = self.locked_session(path, stuck=True, env={"KERNARIUM_LOCKED_LIMIT": "40"})
            try:
                self.wait_for_looks(path, process, 4)
                (path / "locked").unlink()
                self.wait_for_looks(path, process, 4)
                (path / "locked").write_text("")
                self.wait_for_looks(path, process, 4)
                self.assertIsNone(process.poll(), "a new lock starts counting again")
                process.terminate()
                process.wait(timeout=10)
            finally:
                process.kill()

    def test_the_limit_is_for_one_lock_and_not_for_all_of_them_together(self) -> None:
        # The screen is found locked by the first four polls and the four after two that find it open: each
        # lock is shorter than the limit, together they are longer.
        stub = (
            '#!/bin/sh\necho "loginctl $*" >> "$LOGIN_LOG"\n'
            'case "$1" in\nshow-session)\n'
            "    n=$(grep -c '^loginctl show-session' \"$LOGIN_LOG\")\n"
            '    echo "User=$(id -u)"\n'
            '    if [ "$n" -le 4 ] || { [ "$n" -ge 7 ] && [ "$n" -le 10 ]; }; then echo LockedHint=yes;\n'
            "    else echo LockedHint=no; fi ;;\nesac\n"
        )
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "manager").write_text("")
            process = self.start(
                path,
                self.RUNNING,
                programs={"loginctl": stub},
                env={"KERNARIUM_LOCKED_LIMIT": "6", "KERNARIUM_UNLOCK_TRIES": "5"},
            )
            try:
                deadline = time.monotonic() + 30
                while (
                    len(
                        [c for c in self.login_calls(path) if c.startswith("loginctl show-session")]
                    )
                    < 12
                    and process.poll() is None
                    and time.monotonic() < deadline
                ):
                    time.sleep(0.05)
                self.assertIsNone(process.poll(), "two short locks are not one long one")
                process.terminate()
                process.wait(timeout=10)
            finally:
                process.kill()


class BazaarIcon(unittest.TestCase):
    """kernarium-bazaar with its commands replaced: which one runs, in which order, and what is said."""

    def run_bazaar(
        self,
        *,
        installed: bool,
        network: bool,
        install_ok: bool,
        silent: bool = False,
        free_kb: int = 20_000_000,
        mounted: bool = True,
        bind_ok: bool = True,
        holder: bool = False,
        finished_by_holder: bool = False,
        run_status: int = 0,
        run_seconds: int = 0,
        stale_lock: bool = False,
        lang: str | None = None,
    ) -> tuple[int, list[str]]:
        """`holder`: another click holds the install's lock; `finished_by_holder`: it has installed Bazaar by the
        time the lock is free; `run_status` and `run_seconds`: how Bazaar itself ends and after how long."""
        with tempfile.TemporaryDirectory() as directory:
            home = Path(directory)
            bin_directory = home / "bin"
            bin_directory.mkdir()
            log = home / "log"
            clock = home / "clock"
            clock.write_text("1000\n")
            lock = home / "kernarium-bazaar.lock"
            if stale_lock:
                lock.touch()
            # The fd 9 test: the store must run with the install's lock released.
            info_ok = "0" if installed else "1"
            scripts = {
                "flatpak": (
                    'echo "flatpak $*" >> "$LOG"\n'
                    'case "$1" in\n'
                    f'    info) echo seen >> "{home}/seen-info"; '
                    f'[ "{int(finished_by_holder)}" = 1 ] && [ "$(wc -l < "{home}/seen-info")" -gt 2 ] && exit 0; '
                    f"exit {info_ok} ;;\n"
                    f"    install) {'' if silent else 'echo Installing org.example; echo error: Failed to install: no space; '}"
                    f"exit {0 if install_ok else 1} ;;\n"
                    f'    run) if ( : >&9 ) 2>/dev/null; then echo "the lock is still held by the store" >> "$LOG"; fi\n'
                    f'        echo $(( $(cat "{clock}") + {run_seconds} )) > "{clock}"; exit {run_status} ;;\n'
                    "esac\n"
                ),
                "curl": f'echo "curl $*" >> "$LOG"\nexit {0 if network else 6}\n',
                "kdialog": 'echo "kdialog $*" >> "$LOG"\ncase "$*" in *--progressbar*) echo "org.kde.kdialog-1 /ProgressDialog" ;; esac\n',
                "dbus-send": 'echo "dbus-send $*" >> "$LOG"\n',
                "mountpoint": f'echo "mountpoint $*" >> "$LOG"\nexit {0 if mounted else 1}\n',
                "sudo": f'echo "sudo $*" >> "$LOG"\nexit {0 if bind_ok else 1}\n',
                "date": f'cat "{clock}"\n',
                "df": 'echo "df $*" >> "$LOG"\necho Avail\necho " $FREE_KB"\n',
            }
            write_stubs(
                bin_directory, {name: f"{SHELL_STUB}{body}" for name, body in scripts.items()}
            )
            # The real thing: flock(2) on the descriptor the script opened, which a stub of exit 0 would never test.
            flock = bin_directory / "flock"
            flock.write_text(
                f"#!{sys.executable}\nimport fcntl, sys\n"
                "try:\n    fcntl.flock(int(sys.argv[-1]), fcntl.LOCK_EX | fcntl.LOCK_NB)\n"
                "except BlockingIOError:\n    sys.exit(1)\n"
            )
            flock.chmod(0o755)
            held = None
            if holder:
                import fcntl

                held = os.open(lock, os.O_RDWR | os.O_CREAT, 0o600)
                fcntl.flock(held, fcntl.LOCK_EX)
            try:
                result = subprocess.run(
                    ["/bin/sh", str(BAZAAR)],
                    capture_output=True,
                    text=True,
                    timeout=60,
                    env={
                        "PATH": f"{bin_directory}:/usr/bin:/bin",
                        "HOME": str(home),
                        "XDG_RUNTIME_DIR": str(home),
                        "LOG": str(log),
                        "FREE_KB": str(free_kb),
                        **({} if lang is None else {"LANG": lang}),
                    },
                )
            finally:
                if held is not None:
                    os.close(held)
            return result.returncode, log.read_text(
                encoding="utf-8"
            ).splitlines() if log.exists() else []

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

    def test_the_store_runs_with_the_lock_of_the_install_released(self) -> None:
        for installed in (True, False):
            with self.subTest(installed=installed):
                code, lines = self.run_bazaar(installed=installed, network=True, install_ok=True)
                self.assertEqual(code, 0)
                self.assertEqual(lines[-1], "flatpak run io.github.kolunmi.Bazaar")
                self.assertNotIn("the lock is still held by the store", lines)

    def test_a_second_click_while_the_first_installs_says_so_and_changes_nothing(self) -> None:
        code, lines = self.run_bazaar(installed=False, network=True, install_ok=True, holder=True)
        self.assertEqual(code, 0)
        self.assertTrue(
            any("--msgbox" in line and "already being installed" in line for line in lines), lines
        )
        self.assertFalse(
            [
                line
                for line in lines
                if line.startswith(("flatpak install", "flatpak run", "curl", "sudo"))
            ]
        )

    def test_an_install_that_the_holder_of_the_lock_finished_is_not_installed_again(self) -> None:
        # The first click's install ended between this click's check and its lock: the lock is free, and the
        # recheck under it finds Bazaar installed.
        code, lines = self.run_bazaar(
            installed=False, network=True, install_ok=True, finished_by_holder=True
        )
        self.assertEqual(code, 0)
        self.assertGreaterEqual(len([line for line in lines if line.startswith("flatpak info")]), 3)
        self.assertFalse([line for line in lines if line.startswith(("flatpak install", "curl"))])
        self.assertEqual(lines[-1], "flatpak run io.github.kolunmi.Bazaar")

    def test_the_click_after_an_install_that_was_ended_installs_again(self) -> None:
        # An ended install leaves its lock file and no lock: the kernel released it.
        code, lines = self.run_bazaar(
            installed=False, network=True, install_ok=True, stale_lock=True
        )
        self.assertEqual(code, 0)
        self.assertTrue(any(line.startswith("flatpak install") for line in lines))
        self.assertEqual(lines[-1], "flatpak run io.github.kolunmi.Bazaar")

    def test_a_store_that_does_not_start_says_so(self) -> None:
        code, lines = self.run_bazaar(
            installed=True, network=True, install_ok=True, run_status=1, run_seconds=2
        )
        self.assertEqual(code, 1)
        self.assertTrue(
            any("--error" in line and "Bazaar couldn't start" in line for line in lines), lines
        )

    def test_a_store_that_ran_and_ended_badly_later_is_not_reported(self) -> None:
        code, lines = self.run_bazaar(
            installed=True, network=True, install_ok=True, run_status=1, run_seconds=300
        )
        self.assertEqual(code, 1)
        self.assertFalse([line for line in lines if line.startswith("kdialog")])

    def test_a_store_that_ends_well_is_not_reported(self) -> None:
        code, lines = self.run_bazaar(installed=True, network=True, install_ok=True, run_seconds=1)
        self.assertEqual(code, 0)
        self.assertFalse([line for line in lines if line.startswith("kdialog")])

    def test_the_stores_disk_is_bound_when_the_start_could_not_and_there_is_room_now(self) -> None:
        code, lines = self.run_bazaar(installed=False, network=True, install_ok=True, mounted=False)
        self.assertEqual(code, 0)
        sudo = next(i for i, line in enumerate(lines) if line.startswith("sudo"))
        self.assertEqual(
            lines[sudo],
            "sudo -n python3 -B /usr/local/libexec/kernarium-storage.py --bind-flatpak",
        )
        install = next(i for i, line in enumerate(lines) if line.startswith("flatpak install"))
        self.assertLess(sudo, install)

    def test_with_no_room_for_the_stores_disk_nothing_is_installed_into_the_image(self) -> None:
        code, lines = self.run_bazaar(
            installed=False, network=True, install_ok=True, mounted=False, bind_ok=False
        )
        self.assertEqual(code, 1)
        self.assertTrue(
            any(
                "--error" in line
                and "Not enough space to install Bazaar" in line
                and "Free up some space" in line
                for line in lines
            ),
            lines,
        )
        self.assertFalse([line for line in lines if line.startswith(("flatpak install", "curl"))])

    def test_a_bound_store_is_not_bound_again(self) -> None:
        _, lines = self.run_bazaar(installed=False, network=True, install_ok=True, mounted=True)
        self.assertFalse([line for line in lines if line.startswith("sudo")])

    def test_without_a_network_it_says_so_and_installs_nothing(self) -> None:
        code, lines = self.run_bazaar(installed=False, network=False, install_ok=True)
        self.assertEqual(code, 1)
        self.assertTrue(any("--sorry" in line and "Can't reach Flathub" in line for line in lines))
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
            any(
                "--error" in line and "Not enough space to install Bazaar" in line for line in lines
            ),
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


class DesktopWords(unittest.TestCase):
    """What the two desktop scripts say, in the language of Steam's choice: the sourced messages file, and
    the scripts that use it. The text console stays English."""

    MESSAGES = LIBEXEC / "kernarium-messages.sh"
    ENGLISH = {
        "MSG_RETURN_TITLE": "Return to Gaming Mode",
        "MSG_RETURN_INSTALLING": "An app is still installing. Returning now will stop it, and you'll need to "
        "start the install again later.",
        "MSG_RETURN_NO_ANSWER": "The desktop isn't responding. Return to Gaming Mode anyway? Anything you "
        "haven't saved will be lost.",
        "MSG_RETURN_ANYWAY": "Return anyway",
        "MSG_RETURN_STAY": "Stay on the desktop",
        "MSG_BAZAAR_START_FAIL": "Bazaar couldn't start. Click the icon to try again.",
        "MSG_BAZAAR_ALREADY": "Bazaar is already being installed.",
        "MSG_BAZAAR_NO_SPACE": "Not enough space to install Bazaar. Free up some space and click the icon "
        "again.",
        "MSG_BAZAAR_OFFLINE": "Can't reach Flathub right now. Connect to the internet and click the icon "
        "again.",
        "MSG_BAZAAR_INSTALLING": "Installing Bazaar from Flathub. This might take a few minutes.",
        "MSG_BAZAAR_FAILED": "Couldn't install Bazaar. ",
        "MSG_BAZAAR_TRY_LATER": "Try again later.",
    }
    # The three languages of Steam's choice that have words, by the locale the desktop session exports.
    LANGUAGES = {"ja_JP.UTF-8": "ja", "zh_CN.UTF-8": "zh_CN", "zh_TW.UTF-8": "zh_TW"}
    CJK = re.compile("[぀-ヿ㐀-鿿]")

    def words(self, lang: str | None) -> dict[str, str]:
        """The variables the file sets under `lang` (unset when None), read by a shell that treats an unset
        variable as an error."""
        names = " ".join(self.ENGLISH)
        script = (
            '. "$0"; for name in '
            + names
            + '; do eval "value=\\${$name}"; printf "%s\\000" "$value"; done'
        )
        result = subprocess.run(
            ["/bin/sh", "-u", "-c", script, str(self.MESSAGES)],
            capture_output=True,
            timeout=30,
            env={"PATH": "/usr/bin:/bin", **({} if lang is None else {"LANG": lang})},
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        values = result.stdout.decode("utf-8").split("\0")[:-1]
        return dict(zip(self.ENGLISH, values, strict=True))

    def test_any_language_without_words_is_english(self) -> None:
        for lang in (
            None,
            "",
            "C",
            "C.UTF-8",
            "en_US.UTF-8",
            "fr_FR.UTF-8",
            "de_DE.UTF-8",
            "ko_KR.UTF-8",
        ):
            with self.subTest(lang=lang):
                self.assertEqual(self.words(lang), self.ENGLISH)

    def test_the_languages_of_steams_choice_have_all_their_words(self) -> None:
        english = self.words("en_US.UTF-8")
        for lang in self.LANGUAGES:
            with self.subTest(lang=lang):
                words = self.words(lang)
                self.assertEqual(set(words), set(english))
                for name, value in words.items():
                    self.assertTrue(value, name)
                    self.assertNotEqual(value, english[name], name)
                    self.assertRegex(value, self.CJK, name)
                    self.assertNotIn("\n", value, name)
                # A sentence in these languages is not joined to the next by a space.
                self.assertFalse(words["MSG_BAZAAR_FAILED"].endswith(" "))
        self.assertTrue(english["MSG_BAZAAR_FAILED"].endswith(" "))

    def test_regional_forms_of_the_same_languages_speak_them(self) -> None:
        for lang, same in (
            ("ja", "ja_JP.UTF-8"),
            ("ja_JP", "ja_JP.UTF-8"),
            ("zh_CN", "zh_CN.UTF-8"),
            ("zh_SG.UTF-8", "zh_CN.UTF-8"),
            ("zh_TW", "zh_TW.UTF-8"),
            ("zh_HK.UTF-8", "zh_TW.UTF-8"),
            ("zh_MO", "zh_TW.UTF-8"),
        ):
            with self.subTest(lang=lang):
                self.assertEqual(self.words(lang), self.words(same))

    def test_the_spellings_are_those_of_the_review(self) -> None:
        ja, cn, tw = (self.words(lang) for lang in self.LANGUAGES)
        self.assertEqual(ja["MSG_RETURN_TITLE"], "ゲーミングモードに戻る")
        self.assertEqual(cn["MSG_RETURN_TITLE"], "返回游戏模式")
        self.assertEqual(tw["MSG_RETURN_TITLE"], "返回遊戲模式")
        self.assertEqual(ja["MSG_RETURN_ANYWAY"], "このまま戻る")
        self.assertEqual(cn["MSG_RETURN_STAY"], "留在桌面")
        self.assertEqual(tw["MSG_RETURN_ANYWAY"], "仍要返回")
        # The sentence of a second click stays the one it was in every language.
        self.assertEqual(ja["MSG_BAZAAR_ALREADY"], "Bazaarはすでにインストール中です。")
        self.assertEqual(cn["MSG_BAZAAR_ALREADY"], "Bazaar已在安装中。")
        self.assertEqual(tw["MSG_BAZAAR_ALREADY"], "Bazaar已在安裝中。")
        for words in (ja, cn, tw):
            self.assertIn("Flathub", words["MSG_BAZAAR_OFFLINE"])
            self.assertIn("Bazaar", words["MSG_BAZAAR_INSTALLING"])

    def test_the_text_console_stays_english(self) -> None:
        self.assertEqual(
            session.NOTHING_STARTS,
            "Couldn't start Steam or the desktop. Restart to try again.",
        )
        self.assertTrue(session.NOTHING_STARTS.isascii())
        # The two scripts source the words; the session that writes to the console does not.
        self.assertNotIn("kernarium-messages", (LIBEXEC / "kernarium-session").read_text())
        for path in (BAZAAR, OVERLAY / "usr/local/bin/kernarium-desktop-return"):
            with self.subTest(path=path.name):
                self.assertIn('. "${0%/*}/../libexec/kernarium-messages.sh"', path.read_text())

    def test_no_dialog_of_either_script_carries_a_sentence_of_its_own(self) -> None:
        for path in (BAZAAR, OVERLAY / "usr/local/bin/kernarium-desktop-return"):
            text = path.read_text()
            with self.subTest(path=path.name):
                for kind in (
                    "--error",
                    "--sorry",
                    "--msgbox",
                    "--progressbar",
                    "--warningcontinuecancel",
                ):
                    for line in text.splitlines():
                        if kind in line and not line.lstrip().startswith("#"):
                            self.assertNotRegex(line, rf'{kind} "[A-Z]', line)
                self.assertNotRegex(text, r'--(?:continue|cancel)-label "[A-Za-z]')

    def test_the_return_dialog_speaks_the_language(self) -> None:
        for lang, key in (
            ("ja_JP.UTF-8", "ja"),
            ("zh_CN.UTF-8", "zh_CN"),
            ("zh_TW.UTF-8", "zh_TW"),
        ):
            words = self.words(lang)
            with self.subTest(lang=key, question="install"):
                _, lines, _ = DesktopReturn().run_return(
                    installing="lock", dialog="cancel", lang=lang
                )
                (dialog,) = [line for line in lines if line.startswith("kdialog ")]
                self.assertEqual(
                    dialog,
                    f"kdialog --title {words['MSG_RETURN_TITLE']} --warningcontinuecancel "
                    f"{words['MSG_RETURN_INSTALLING']} --continue-label {words['MSG_RETURN_ANYWAY']} "
                    f"--cancel-label {words['MSG_RETURN_STAY']}",
                )
            with self.subTest(lang=key, question="no answer"):
                _, lines, _ = DesktopReturn().run_return(
                    logout="timeout", dialog="cancel", lang=lang
                )
                (dialog,) = [line for line in lines if line.startswith("kdialog ")]
                self.assertIn(words["MSG_RETURN_NO_ANSWER"], dialog)
                self.assertIn(words["MSG_RETURN_STAY"], dialog)
        for lang in (None, "fr_FR.UTF-8"):
            with self.subTest(lang=lang):
                _, lines, _ = DesktopReturn().run_return(
                    installing="lock", dialog="cancel", lang=lang
                )
                (dialog,) = [line for line in lines if line.startswith("kdialog ")]
                self.assertIn(self.ENGLISH["MSG_RETURN_INSTALLING"], dialog)
                self.assertIn("--title Return to Gaming Mode", dialog)

    def dialogs(self, lines: list[str]) -> list[str]:
        return [line for line in lines if line.startswith("kdialog ")]

    def test_every_bazaar_dialog_speaks_the_language(self) -> None:
        icon = BazaarIcon()
        for lang in ("ja_JP.UTF-8", "zh_CN.UTF-8", "zh_TW.UTF-8", "fr_FR.UTF-8", None):
            words = self.words(lang)
            with self.subTest(lang=lang):
                _, lines = icon.run_bazaar(
                    installed=True,
                    network=True,
                    install_ok=True,
                    run_status=1,
                    run_seconds=2,
                    lang=lang,
                )
                self.assertEqual(
                    self.dialogs(lines),
                    [f"kdialog --title Bazaar --error {words['MSG_BAZAAR_START_FAIL']}"],
                )
                _, lines = icon.run_bazaar(
                    installed=False, network=True, install_ok=True, holder=True, lang=lang
                )
                self.assertEqual(
                    self.dialogs(lines),
                    [f"kdialog --title Bazaar --msgbox {words['MSG_BAZAAR_ALREADY']}"],
                )
                _, lines = icon.run_bazaar(
                    installed=False,
                    network=True,
                    install_ok=True,
                    mounted=False,
                    bind_ok=False,
                    lang=lang,
                )
                self.assertEqual(
                    self.dialogs(lines),
                    [f"kdialog --title Bazaar --error {words['MSG_BAZAAR_NO_SPACE']}"],
                )
                _, lines = icon.run_bazaar(
                    installed=False, network=False, install_ok=True, lang=lang
                )
                self.assertEqual(
                    self.dialogs(lines),
                    [f"kdialog --title Bazaar --sorry {words['MSG_BAZAAR_OFFLINE']}"],
                )
                _, lines = icon.run_bazaar(
                    installed=False, network=True, install_ok=True, lang=lang
                )
                self.assertEqual(
                    self.dialogs(lines),
                    [f"kdialog --title Bazaar --progressbar {words['MSG_BAZAAR_INSTALLING']} 0"],
                )
                _, lines = icon.run_bazaar(
                    installed=False, network=True, install_ok=False, lang=lang
                )
                self.assertIn(
                    f"kdialog --title Bazaar --error {words['MSG_BAZAAR_FAILED']}error: Failed to install: no space",
                    self.dialogs(lines),
                )
                _, lines = icon.run_bazaar(
                    installed=False, network=True, install_ok=False, silent=True, lang=lang
                )
                self.assertIn(
                    f"kdialog --title Bazaar --error {words['MSG_BAZAAR_FAILED']}{words['MSG_BAZAAR_TRY_LATER']}",
                    self.dialogs(lines),
                )
                _, lines = icon.run_bazaar(
                    installed=False, network=True, install_ok=False, free_kb=300_000, lang=lang
                )
                self.assertIn(
                    f"kdialog --title Bazaar --error {words['MSG_BAZAAR_NO_SPACE']}",
                    self.dialogs(lines),
                )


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


# Each case starts many processes, so under a loaded host the module is slow in proportion; ctest runs it as
# three tests: the session wrapper (`--session`), the words of the Bazaar icon and of the scripts (`--words`)
# and the rest (`--rest`), which takes every class that is not named here.
GROUPS = {"session": ("DesktopSessionWatch",), "words": ("BazaarIcon", "DesktopWords")}


def suite_classes() -> list[str]:
    return sorted(
        name
        for name, value in globals().items()
        if isinstance(value, type) and issubclass(value, unittest.TestCase)
    )


def classes(group: str) -> list[str]:
    named = {name for names in GROUPS.values() for name in names}
    return [
        name
        for name in suite_classes()
        if (name not in named if group == "rest" else name in GROUPS[group])
    ]


class Registration(unittest.TestCase):
    """The groups are the whole module, and ctest runs each."""

    def test_each_class_is_in_one_group_and_every_group_is_registered(self) -> None:
        every = [name for group in (*GROUPS, "rest") for name in classes(group)]
        self.assertEqual(sorted(every), suite_classes(), "each class once, none left out")
        for group, names in GROUPS.items():
            self.assertEqual(sorted(classes(group)), sorted(names), "a name that is no class")
        self.assertTrue(classes("rest"))
        registry = (Path(__file__).parent / "ToolingTests.cmake").read_text()
        for group in (*GROUPS, "rest"):
            self.assertRegex(registry, rf"test_steam_x86_64_desktop\.py\s+--{group}\n")


if __name__ == "__main__":
    os.environ.setdefault("PYTHONDONTWRITEBYTECODE", "1")
    arguments = sys.argv[1:]
    for group in (*GROUPS, "rest"):
        if f"--{group}" in arguments:
            arguments.remove(f"--{group}")
            arguments += classes(group)
    unittest.main(argv=[sys.argv[0], *arguments])
