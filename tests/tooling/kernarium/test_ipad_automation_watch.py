#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""`ipad-automation.py watch` keeps a device's UI automation host serving.

A host whose runner iOS ended is replaced by a new one the moment it stops
serving when xcodebuild's relaunch of the runner initialized, because the
system still holds the approval and nobody is needed at the device. The watch
parks when a runner may have asked for approval and waits for a serving host.
Every test runs the real script (its
supervisor included) against `automation_fakes.FakeDevice`, an `xcrun` and an
`xcodebuild` that are files in a scratch folder, so no call reaches a device or
Xcode; the rules about time run on a `ManualClock` that only the test moves.
The watch's waits are scaled down for the tests that run real processes; each
test names the rule it pins.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import datetime
import fcntl
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock
import warnings

sys.path.insert(0, str(Path(__file__).resolve().parent))
import automation_shards  # noqa: E402
from automation_fakes import (  # noqa: E402
    FakeDevice,
    LAUNCH_FAILED_BLOCK,
    LOST_BLOCK,
    guard_device_tools,
)

SCRIPT = Path(__file__).resolve().parents[3] / "Kernarium/scripts/ipad-automation.py"
SPEC = importlib.util.spec_from_file_location("ipad_automation", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
automation = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(automation)

# The watch's real bounds, scaled so that a test takes seconds. HEARTBEAT_STALE
# stays well above the fake host's 0.1 s beat, and a test that does not wait
# for it to pass raises it further.
SCALED = {
    "WATCH_POLL": 0.1,
    "WATCH_IDLE_HEARTBEAT_INTERVAL": 0.3,
    "HEARTBEAT_STALE": 6.0,
    "WATCH_GONE_AGE": 1.0,
    "WATCH_RUNNER_WAIT": 4.0,
    "WATCH_BUSY_LIMIT": 1000,
    "WATCH_ATTEMPTS": 4,
    "WATCH_BACKOFF": (0.05, 0.05, 0.05),
    "WATCH_COMMAND_WAIT": 30,
    "WATCH_ALIVE_FRESH": 2.0,
    "WATCH_END_WAIT": 20,
    "SUPERVISOR_TERM_WAIT": 5,
    "CHILD_TERM_WAIT": 1,
    "FOREIGN_SETTLE": 0.6,
    "SEND_LIVENESS_EVERY": 0.5,
    "WATCH_UNKNOWN_LIMIT": 4.0,
    "WATCH_RECONNECT_WAIT": 6.0,
    "WATCH_RECONNECT_POLL": 0.3,
}
SECONDS = 3 * 3600
# A `start` that is killed between spawning the supervisor and publishing its
# pid, as the reviewer's probe makes one: it pauses there, and the test kills it.
CRASH_STARTER = """
import importlib.util, os, pathlib, sys, time
spec = importlib.util.spec_from_file_location("ipad_automation", sys.argv[1])
a = importlib.util.module_from_spec(spec)
spec.loader.exec_module(a)
real = a.write_json
def gated(path, data):
    if pathlib.Path(path).name == "host.json" and data.get("supervisor"):
        (pathlib.Path(os.environ["FAKE_ROOT"]) / "before-pid-publication").write_text("x")
        time.sleep(60)
    return real(path, data)
a.write_json = gated
a.launch_host(a.parse(sys.argv[2:]))
"""
PROMPT = (
    "2026-11-13 16:04:14.424136+0900 KernariumAutomation-Runner[11111:2222222] "
    "[Default] Failed to initialize for UI testing: Error Domain="
    'com.apple.dt.XCTest.XCTFuture Code=1000 "Timed out while enabling '
    'automation mode." UserInfo={NSLocalizedDescription=Timed out while '
    "enabling automation mode.}"
)


class ManualClock:
    """Time that moves only when the code under test waits or a test says so.

    A wait advances both clocks and also yields the processor for a moment, so
    that the real processes the watch looks at get to run."""

    def __init__(self) -> None:
        self.mono = 5000.0
        self.wall = 1_800_000_000.0
        self.waited = 0.0
        self.hooks: list = []

    def monotonic(self) -> float:
        return self.mono

    def time(self) -> float:
        return self.wall

    def advance(self, seconds: float) -> None:
        self.mono += seconds
        self.wall += seconds

        for hook in list(self.hooks):
            hook(self)

    def suspend(self, seconds: float) -> None:
        """The Mac sleeps: the wall clock moves, the monotonic one does not."""
        self.wall += seconds

    def sleep(self, seconds: float) -> None:
        self.waited += seconds
        if self.waited > 1000:
            raise RuntimeError("the code under test waits without a bound")
        self.advance(seconds)
        time.sleep(0.01)

    def wait(self, event: threading.Event, seconds: float) -> bool:
        if event.is_set():
            return True
        self.sleep(seconds)
        return event.is_set()


class Running:
    """A `watch` running in a thread of the test."""

    def __init__(self, options, stop: threading.Event) -> None:
        self.stop = stop
        self.code: int | None = None
        self.thread = threading.Thread(target=self.run, args=(options,), daemon=True)
        self.thread.start()

    def run(self, options) -> None:
        self.code = automation.command_watch(options, self.stop)

    def join(self, seconds: float = 30) -> int | None:
        self.thread.join(seconds)
        return None if self.thread.is_alive() else self.code

    def end(self) -> int | None:
        self.stop.set()
        return self.join()


class WatchTestCase(unittest.TestCase):
    def setUp(self) -> None:
        # Some subtests start another fixture. Close the first one before
        # replacing its PATH, directory and process lists.
        self.doCleanups()
        # A watch that ends leaves the hosts it started running; the device's
        # cleanup ends them, after their Popen objects are gone.
        warnings.simplefilter("ignore", ResourceWarning)
        self.device = FakeDevice()
        self.addCleanup(self.device.cleanup)
        environment = mock.patch.dict(os.environ, self.device.environment)
        environment.start()
        self.addCleanup(environment.stop)
        self.messages: list[str] = []
        self.patch(automation, "log", self.messages.append)
        for name, value in SCALED.items():
            self.patch(automation, name, value)
        self.launches: list = []
        self.watches: list[Running] = []
        self.addCleanup(self.reap, self.watches, self.launches)

    def patch(self, target, name: str, value) -> None:
        patcher = mock.patch.object(target, name, value)
        patcher.start()
        self.addCleanup(patcher.stop)

    def tune(self, **constants) -> None:
        for name, value in constants.items():
            self.patch(automation, name, value)

    def reap(self, watches, launches) -> None:
        for watch in watches:
            watch.stop.set()
        for watch in watches:
            watch.end()
        for launch in launches:
            automation.end_host({"nonce": launch.nonce}, launch.process, 2)
        self.assertFalse(
            any(watch.thread.is_alive() for watch in watches), "fake watch did not stop"
        )

    def options(self, *command: str):
        return automation.parse(
            [
                "--device",
                self.device.udid,
                "--state-dir",
                str(self.device.state_dir),
                "--derived-data",
                str(self.device.derived),
                *command,
            ]
        )

    def reports(self) -> list[str]:
        return ["--device-reports-dir", str(self.device.reports), "--leave-device-reports"]

    def watch_options(self, *extra: str):
        return self.options(
            "watch",
            "--hours",
            "3",
            "--wait",
            "20",
            "--mac-diagnostic-reports-dir",
            str(self.device.root / "mac-reports"),
            *self.reports(),
            *extra,
        )

    def run_watch(self, *extra: str) -> Running:
        watch = Running(self.watch_options(*extra), threading.Event())
        self.watches.append(watch)
        return watch

    def start_host(self, hours: float = 1):
        """A host the way `start` makes one, serving before it returns."""
        launch = automation.launch_host(
            self.options("start", "--hours", str(hours), *self.reports())
        )
        self.launches.append(launch)
        self.device.wait(lambda: self.device.serving(launch.nonce), 30, "the first host serves")
        return launch

    def watch_over_host(self, *extra: str) -> str:
        """A host the way `start` makes one, and a watch that follows it: the
        watch replaces a host it has seen serve. Returns the host's nonce; the
        watch is `self.last_watch`."""
        host = self.start_host(hours=3)
        self.last_watch = self.run_watch(*extra)
        self.wait_record(state=automation.WATCHING)
        return host.nonce

    def record(self) -> dict:
        return automation.read_watch_record(self.options("status"))

    def wait_record(self, **expected) -> dict:
        def held():
            record = self.record()
            return (
                record if all(record.get(key) == value for key, value in expected.items()) else None
            )

        return self.device.wait(held, 30, f"the watch record says {expected}")

    def parked(self, watch: Running) -> dict:
        record = self.wait_record(state=automation.NEEDS_APPROVAL)
        self.assertTrue(watch.thread.is_alive(), self.messages)
        return record

    def nonces(self) -> list[str]:
        return [item["nonce"] for item in self.device.invocations()]

    def watching(self, restarts: int) -> str:
        """Waits until the watch has the host that is its restart number
        `restarts`, and returns its nonce."""
        record = self.wait_record(state=automation.WATCHING, restarts=restarts)
        return record["host"]

    def progress(self, count: int = 3) -> None:
        """Waits until the watch has seen the host's heartbeat advance `count`
        more times (its record's alive_at moves each time): it has looked at
        the host that often, and whatever it did, it did by then."""
        last = [self.record().get("alive_at")]
        seen = [0]

        def moved() -> bool:
            now = self.record().get("alive_at")
            if now != last[0]:
                last[0] = now
                seen[0] += 1
            return seen[0] >= count

        self.device.wait(moved, 60, "the watch sees the heartbeat advance")

    def invoked(self, count: int) -> None:
        self.assertEqual(len(self.device.invocations()), count, self.messages)


class FixtureTests(WatchTestCase):
    def test_replacing_a_fixture_joins_its_parked_watch(self):
        automation.ApprovalLatch(self.options("status")).set(
            "observed", "synthetic", "synthetic.log", "approval needed"
        )
        watch = self.run_watch()
        self.parked(watch)
        self.setUp()
        self.assertFalse(watch.thread.is_alive())


class AdoptionTests(WatchTestCase):
    def test_a_serving_host_is_adopted_and_left_alone(self) -> None:
        # Rule: the watch never stops or restarts a host that serves.
        self.tune(HEARTBEAT_STALE=30)
        host = self.start_host()
        # Nothing but the heartbeat says which host this is, as for a host
        # that something else started.
        (self.device.state_dir / self.device.udid / "host.json").unlink()
        watch = self.run_watch()
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], host.nonce)
        self.assertEqual(record["restarts"], 0)
        self.progress()
        self.invoked(1)
        self.assertIsNone(host.process.poll())
        self.assertTrue(self.device.serving(host.nonce))
        self.assertEqual(watch.end(), 0)
        self.assertEqual(self.record()["state"], automation.STOPPED)
        # Ending the watch alone leaves the host as it was.
        self.assertIsNone(host.process.poll())
        self.assertTrue(self.device.serving(host.nonce))

    def test_the_last_beat_of_a_host_that_just_ended_is_not_a_host(self) -> None:
        # Rule: adoption needs a heartbeat that advances between two reads. The
        # last beat of a host that ended a moment ago still looks recent, and
        # adopting it would leave the device without a host until it aged out.
        self.tune(HEARTBEAT_STALE=60)
        host = self.start_host()
        self.device.control(host.nonce, "die")
        self.device.wait(lambda: host.process.poll() is not None, 15, "the host ended")
        self.run_watch()
        record = self.wait_record(state=automation.WATCHING)
        self.assertNotEqual(record["host"], host.nonce)
        self.assertEqual(record["restarts"], 1)
        self.invoked(2)

    def test_a_host_that_is_still_starting_is_waited_for(self) -> None:
        # Rule: a `start` in flight is not taken over; the owner may be
        # approving it, and a second host would put a second prompt up.
        self.tune(HEARTBEAT_STALE=30)
        self.device.scenarios([{"kind": "serve", "hold": True}])
        launch = automation.launch_host(self.options("start", "--hours", "1", *self.reports()))
        self.launches.append(launch)
        self.device.wait(
            lambda: (
                self.device.invocations()
                and automation.recorded_supervisor(automation.local_record(self.options("status")))
            ),
            30,
            "the supervisor runs the held host",
        )
        watch = self.run_watch()
        self.device.wait(
            lambda: any("waiting for it" in message for message in self.messages),
            30,
            "the watch waits for the host",
        )
        self.invoked(1)
        self.assertEqual(self.record()["state"], automation.STARTING)
        self.assertIsNone(launch.process.poll())
        self.device.control(launch.nonce, "go")
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], launch.nonce)
        self.progress()
        self.invoked(1)
        self.assertEqual(watch.end(), 0)

    def test_a_device_with_nothing_to_read_is_not_a_device_without_a_host(self) -> None:
        # Rule (R3): the watch starts a host only for one it has seen. A device
        # whose heartbeat cannot be read (a host that never was, or a read that
        # fails) is a device it cannot tell about: it says so after the bound,
        # replaced nothing, and ends with its own status.
        watch = self.run_watch()
        self.assertEqual(watch.join(), automation.EXIT_WATCH_CANNOT_OBSERVE, self.messages)
        record = self.record()
        self.assertEqual(record["state"], automation.CANNOT_OBSERVE)
        self.assertIn("nothing was replaced", record["detail"])
        self.assertEqual(self.device.invocations(), [])


class ReplacementTests(WatchTestCase):
    def test_a_host_that_ends_is_replaced_with_the_watchs_options(self) -> None:
        # Rule: a host that stops serving is replaced at once, with the watch's
        # own options (here --hours 3 against the first host's 1).
        host = self.start_host(hours=1)
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        self.assertEqual(self.device.invocations()[0]["seconds"], 3600)
        self.device.control(host.nonce, "die")
        new = self.watching(restarts=1)
        invocations = self.device.invocations()
        self.assertEqual([item["nonce"] for item in invocations], [host.nonce, new])
        replacement = invocations[1]
        self.assertEqual(replacement["seconds"], SECONDS)
        supervisor = replacement["supervisor"]
        self.assertIn(f"--seconds {SECONDS}", supervisor)
        # Each collection of the device's reports gets a directory of its own
        # beneath the one configured.
        self.assertIn(f"--device-reports-dir {self.device.reports}/host-", supervisor)
        self.assertIn("--leave-device-reports", supervisor)
        self.assertIn(f"--state-dir {self.device.state_dir}", supervisor)
        self.assertIn(f"platform=iOS,id={self.device.udid}", replacement["argv"])
        self.assertTrue(self.device.serving(new))
        self.assertIn("supervisor ended", self.record()["last_end"]["reason"])
        self.device.wait(
            lambda: host.process.poll() is not None, 15, "the first host's supervisor has ended"
        )

    def test_the_supervised_xcodebuild_collects_no_device_diagnostics(self) -> None:
        # Rule: a failed run must not write the device's diagnostics archive
        # (personal data of the device) into the result bundle, so the
        # supervised xcodebuild is told never to collect them, for the host
        # `start` makes and for the one the watch makes.
        host = self.start_host(hours=1)
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        self.device.control(host.nonce, "die")
        self.watching(restarts=1)
        invocations = self.device.invocations()
        self.assertEqual(len(invocations), 2)
        for item in invocations:
            argv = item["argv"]
            self.assertIn("-collect-test-diagnostics", argv)
            self.assertEqual(argv[argv.index("-collect-test-diagnostics") + 1], "never")

    def test_the_host_the_watch_starts_is_watched_too(self) -> None:
        # Rule: the replacement is watched like the host before it.
        first = self.watch_over_host()
        self.device.control(first, "die")
        second = self.watching(restarts=1)
        self.device.control(second, "die")
        third = self.watching(restarts=2)
        self.assertEqual(len({first, second, third}), 3)
        self.assertEqual(self.nonces(), [first, second, third])

    def test_a_silent_host_is_replaced_when_its_heartbeat_goes_stale(self) -> None:
        # Rule: with the processes alive and nothing logged, a host whose
        # heartbeat stops is replaced after HEARTBEAT_STALE, and ended.
        self.tune(HEARTBEAT_STALE=2.0)
        first = self.watch_over_host()
        self.device.control(first, "silent")
        began = time.monotonic()
        second = self.watching(restarts=1)
        self.assertGreater(time.monotonic() - began, 1.0)
        old = self.device.invocations()[0]
        self.device.wait(
            lambda: not self.device.alive(old["pid"]), 15, "the silent xcodebuild is ended"
        )
        self.assertIn("heartbeat", self.record()["last_end"]["reason"])
        self.assertTrue(self.device.serving(second))

    def test_a_host_whose_supervisor_alone_ended_still_serves(self) -> None:
        # Rule: the processes only hurry the verdict. A runner that keeps
        # beating serves, whatever happened to its supervisor.
        self.tune(HEARTBEAT_STALE=30)
        first = self.watch_over_host()
        supervisor = self.device.invocations()[0]["ppid"]
        os.kill(supervisor, 9)
        self.device.wait(lambda: not self.device.alive(supervisor), 10, "the supervisor ends")
        # Each read the watch makes from here on is one that the supervisor's
        # end makes quick, and none of them may end the host.
        self.progress(10)
        self.assertTrue(self.device.serving(first))
        self.assertEqual(self.record()["restarts"], 0)
        self.invoked(1)

    def test_a_busy_host_is_not_a_dead_one(self) -> None:
        # Rule: a command that runs long leaves the heartbeat fresh, because
        # the host beats from a queue no command blocks, and the host is left
        # alone; only a command past WATCH_BUSY_LIMIT is a hung host.
        self.tune(WATCH_BUSY_LIMIT=1000, HEARTBEAT_STALE=2.0)
        first = self.watch_over_host()
        self.device.control(first, "busy")
        self.device.wait(
            lambda: (self.device.heartbeat() or {}).get("command"),
            10,
            "the heartbeat shows the command",
        )
        self.progress(10)
        self.assertTrue(self.device.serving(first))
        self.invoked(1)

    def test_a_host_stuck_in_one_command_is_replaced(self) -> None:
        self.tune(WATCH_BUSY_LIMIT=1.5)
        first = self.watch_over_host()
        self.device.control(first, "busy")
        second = self.watching(restarts=1)
        self.assertNotEqual(first, second)
        self.assertIn("hung", self.record()["last_end"]["reason"])

    def test_a_host_that_reaches_its_lifetime_is_replaced(self) -> None:
        # Rule: a host whose own lifetime (--hours) ended is replaced too.
        first = self.watch_over_host()
        self.device.control(first, "lifetime")
        self.watching(restarts=1)
        self.assertIn("lifetime", self.record()["last_end"]["reason"])

    def test_a_failed_read_does_not_end_a_serving_host(self) -> None:
        # Rule (R3): a heartbeat that cannot be read is not a heartbeat that
        # stopped. The fake host beats on while every read fails for far longer
        # than HEARTBEAT_STALE, and the watch leaves it alone.
        self.tune(HEARTBEAT_STALE=1.0, WATCH_GONE_AGE=0.5, WATCH_UNKNOWN_LIMIT=1000)
        host = self.start_host()
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        real = automation.host_state
        failures = []
        failing = threading.Event()
        failing.set()

        def host_state(options, timeout=60):
            if failing.is_set() and threading.current_thread().name != "MainThread":
                failures.append(time.monotonic())
                return None
            return real(options, timeout)

        self.patch(automation, "host_state", host_state)
        self.device.wait(
            lambda: (
                len(failures) >= 1 and failures[-1] - failures[0] > 3 * automation.HEARTBEAT_STALE
            ),
            60,
            "reads fail for longer than the heartbeat bound",
        )
        failing.clear()
        self.progress()
        self.invoked(1)
        self.assertTrue(self.device.serving(host.nonce))
        self.assertEqual(self.record()["restarts"], 0)

    def test_a_watch_that_cannot_read_a_serving_host_leaves_it_alone(self) -> None:
        # Rule (R3, the startup case): a watch that starts over a host that has
        # served for an hour, and whose every read fails, is a watch that does
        # not know the host is gone. It replaces nothing and ends with the
        # status that says so; the host beats on.
        host = self.start_host()
        record = automation.local_record(self.options("status"))
        record["started"] = time.time() - 3600
        automation.write_json(self.device.state_dir / self.device.udid / "host.json", record)
        self.device.unreachable(True)
        watch = self.run_watch()
        self.assertEqual(watch.join(), automation.EXIT_WATCH_CANNOT_OBSERVE, self.messages)
        self.device.unreachable(False)
        self.assertEqual(self.record()["state"], automation.CANNOT_OBSERVE)
        self.assertIsNone(host.process.poll())
        self.assertTrue(self.device.serving(host.nonce))
        self.assertLess(self.device.silent_for(), 2)
        self.invoked(1)


class FailureTests(WatchTestCase):
    def test_the_watch_parks_after_approval_and_adopts_a_manual_start(self) -> None:
        self.tune(HEARTBEAT_STALE=3.0)
        self.device.scenarios([{"kind": "serve"}, {"kind": "approval"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.parked(watch)
        invocations = self.device.invocations()
        self.assertEqual(len(invocations), 2)
        record = self.record()
        self.assertEqual(record["state"], automation.NEEDS_APPROVAL)
        self.assertIn("start", record["detail"])
        self.assertGreater(record["since"], 0)
        self.assertFalse(self.device.alive(invocations[1]["ppid"]))
        status = automation.watch_summary(self.options("status"))
        self.assertTrue(status["running"])
        self.assertEqual(status["meaning"], "needs approval at the device")
        self.assertIn("observed", status["approval"])
        # The parked watch still holds the lock.
        self.assertEqual(self.run_watch().join(), automation.EXIT_WATCH_LOCKED)
        self.invoked(2)
        self.assertEqual(self.record()["state"], automation.NEEDS_APPROVAL)
        # A `start` the owner approved ends the refusal. The first host's last
        # heartbeat still counts as serving for HEARTBEAT_STALE.
        self.device.wait(
            lambda: self.device.silent_for() > automation.HEARTBEAT_STALE,
            30,
            "the first host's heartbeat goes stale",
        )
        self.device.scenarios([{"kind": "serve"}])
        self.assertEqual(
            automation.command_start(self.options("start", "--hours", "1", *self.reports())), 0
        )
        automation.require_command_approval(self.options("status"))
        third = self.device.invocations()[-1]
        self.assertEqual(self.wait_record(state=automation.WATCHING)["host"], third["nonce"])
        self.assertNotIn("approval", automation.watch_summary(self.options("status")))
        self.assertEqual(watch.end(), 0)

    def test_a_cancelled_authentication_fails_the_watch_like_the_timeout(self) -> None:
        # Rule (R1/R2): the device's own failure when the owner's
        # authentication for UI automation was cancelled (by the system, here)
        # is the approval signal too: park without a retry and keep the latch.
        self.tune(HEARTBEAT_STALE=3.0)
        self.device.scenarios([{"kind": "serve"}, {"kind": "approval", "signal": "authentication"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.parked(watch)
        self.invoked(2)
        self.assertEqual(self.record()["state"], automation.NEEDS_APPROVAL)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "observed")
        self.assertIn("LocalAuthentication", latch["detail"])
        self.assertEqual(watch.end(), 0)
        self.parked(self.run_watch())
        self.invoked(2)

    def test_start_says_a_cancelled_authentication_was_not_approved(self) -> None:
        self.device.scenarios([{"kind": "approval", "signal": "authentication"}])
        status = automation.command_start(
            self.options("start", "--hours", "1", "--wait", "30", *self.reports())
        )
        self.assertEqual(status, automation.EXIT_NO_HOST)
        self.assertTrue(
            any("approval it asked for was not given" in message for message in self.messages),
            self.messages,
        )

    def test_a_relaunched_runner_the_device_would_not_approve_ends_the_watch(self) -> None:
        # Rule (R1): a host served, its runner died, and xcodebuild started the
        # runner again; that runner may ask the device for its approval. The
        # watch does not start a host that would put the same prompt up
        # again: it exits 4, with the latch, having started nothing. Whether
        # the failure line came before it looked (observed) or not (possible:
        # the log says nothing of how the runner's initialization went, and
        # nothing is not taken for safe) makes no difference to what it does.
        for failure, kind in (
            ("authentication", "observed"),
            ("authentication-localized", "observed"),
            ("timeout", "observed"),
            ("quiet", "possible"),
        ):
            with self.subTest(failure):
                self.setUp()
                self.device.scenarios([{"kind": "serve"}])
                first = self.watch_over_host()
                watch = self.last_watch
                self.device.control(first, f"relaunch-{failure}")
                self.parked(watch)
                self.invoked(1)
                self.assertEqual(self.record()["state"], automation.NEEDS_APPROVAL)
                latch = automation.ApprovalLatch(self.options("status")).read()
                self.assertEqual(latch["kind"], kind)
                self.assertEqual(self.record()["restarts"], 0)
                self.assertEqual(watch.end(), 0)
                self.parked(self.run_watch())
                self.invoked(1)

    def test_a_relaunched_runner_that_initialized_is_replaced_at_once(self) -> None:
        # Rule (round 4): xcodebuild started the runner again and the log shows
        # it initialized (the restart notice, then the totals of a run of no
        # tests): the system still held the approval, a new host serves with
        # nobody at the device, so there is no approval risk. The watch
        # replaces the host without a latch and keeps watching.
        self.device.scenarios([{"kind": "serve"}, {"kind": "serve"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "relaunch-initialized")
        second = self.watching(restarts=1)
        self.assertNotEqual(first, second)
        self.assertIsNone(watch.code)
        self.invoked(2)
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())
        self.assertTrue(self.device.serving(second))
        self.assertTrue(
            any("initialized" in line and "replacing the host" in line for line in self.messages),
            self.messages,
        )
        self.assertFalse(self.device.alive(self.device.invocations()[0]["ppid"]))

    def test_the_replacement_of_an_initialized_relaunch_that_fails_ends_the_watch(self) -> None:
        # Rule (round 4, the residual case): one replacement per death. When
        # the replacement itself fails to initialize, the watch ends with
        # needs-approval as it always did, and starts no third host.
        self.device.scenarios([{"kind": "serve"}, {"kind": "approval"}, {"kind": "serve"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "relaunch-initialized")
        self.parked(watch)
        self.invoked(2)
        self.assertEqual(self.record()["state"], automation.NEEDS_APPROVAL)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "observed")
        self.assertEqual(latch["nonce"], self.device.invocations()[1]["nonce"])

    def test_a_relaunch_that_initialized_and_a_later_one_that_failed_needs_the_owner(self) -> None:
        # Rule (round 4, the mixed case): one relaunched runner initialized and
        # the runner started again after it failed to initialize. The failure
        # is the owner's to answer: the watch exits 4 and starts nothing.
        for failure in ("timeout", "authentication"):
            with self.subTest(failure):
                self.setUp()
                self.device.scenarios([{"kind": "serve"}, {"kind": "serve"}])
                first = self.watch_over_host()
                watch = self.last_watch
                self.device.control(first, f"relaunch-initialized-then-{failure}")
                self.parked(watch)
                self.invoked(1)
                latch = automation.ApprovalLatch(self.options("status")).read()
                self.assertEqual(latch["kind"], "observed")
                self.assertEqual(latch["nonce"], first)

    def test_a_log_cut_in_the_middle_of_the_relaunch_is_not_taken_for_safe(self) -> None:
        # Rule (round 4, an unknown): the relaunched runner came up and
        # xcodebuild's restart notice is there, but the totals that show the
        # run are not. A runner that is still starting may be waiting for a
        # prompt that nobody answers, and a host started now would put a
        # second one up: the watch records "possible", exits 4, and starts
        # nothing. Only a log that shows the whole pattern lets it restart.
        self.device.scenarios([{"kind": "serve"}, {"kind": "serve"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "relaunch-restarting")
        self.parked(watch)
        self.invoked(1)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")
        self.assertEqual(latch["nonce"], first)

    def test_a_watch_that_takes_over_after_an_initialized_relaunch_replaces_the_host(self) -> None:
        # Rule (round 4): the watch that follows a host did not see the death;
        # the log it reads shows the relaunch initialized, so the stale
        # heartbeat is a dead host to replace, not one that waits for the
        # owner.
        self.device.scenarios([{"kind": "serve"}, {"kind": "serve"}])
        host = self.start_host()
        self.device.control(host.nonce, "relaunch-initialized")
        self.device.wait(
            lambda: host.process.poll() is not None,
            20,
            "xcodebuild ends and the supervisor with it",
        )
        watch = self.run_watch()
        second = self.watching(restarts=1)
        self.assertNotEqual(host.nonce, second)
        self.assertIsNone(watch.code)
        self.invoked(2)
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_a_relaunched_runner_whose_outcome_comes_late_is_not_retired_unrecorded(self) -> None:
        # Rule (R1, sequence 1): the relaunched runner's approval outcome
        # does not arrive within the scaled runner wait (never here, so that
        # no delay on the watch's side lets it in). The watch records that
        # the device may have been asked before it ends the runner, and
        # starts no second host that would put a second prompt up.
        self.device.scenarios([{"kind": "serve", "relaunch_after": 3600}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "relaunch-authentication")
        self.parked(watch)
        self.invoked(1)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")
        self.assertEqual(latch["nonce"], first)
        self.assertFalse(self.device.alive(self.device.invocations()[0]["ppid"]))

    def test_a_takeover_reads_what_a_relaunched_runner_said_not_an_old_heartbeat(self) -> None:
        # Rule (R1, sequence 2): the old test left a heartbeat, the relaunched
        # runner logged the failed authentication and exited, and a new watch
        # takes over. The heartbeat that stands still is not a host that serves,
        # and the log's failure is not suppressed by it: nothing is started.
        host = self.start_host()
        self.device.control(host.nonce, "relaunch-authentication")
        self.device.wait(
            lambda: host.process.poll() is not None,
            20,
            "the relaunch fails and the supervisor ends",
        )
        self.assertIn("LocalAuthentication", host.log_path.read_text())
        watch = self.run_watch()
        self.parked(watch)
        self.invoked(1)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "observed")
        self.assertEqual(latch["nonce"], host.nonce)

    def test_a_producer_killed_before_it_says_how_initialization_went_is_not_retried(self) -> None:
        # Rule (R1, sequence 3): the replacement's runner came up and xcodebuild
        # was killed before the device's outcome reached the log. The watch does
        # not take that for an ordinary failure: it records that the device may
        # have been asked, exits 4 and starts no second host.
        self.device.scenarios([{"kind": "serve"}, {"kind": "early-death"}, {"kind": "serve"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.parked(watch)
        self.invoked(2)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")
        self.assertEqual(latch["nonce"], self.device.invocations()[1]["nonce"])
        self.assertEqual(watch.end(), 0)
        self.parked(self.run_watch())
        self.invoked(2)

    def test_a_runner_that_comes_up_and_never_serves_may_have_asked_for_approval(self) -> None:
        # Rule (R1): a runner that is up and silent for WATCH_RUNNER_WAIT is
        # not shown to have asked for nothing, and is not retried: the
        # watch ends it, records "possible" and exits 4.
        self.tune(WATCH_RUNNER_WAIT=1.0)
        self.device.scenarios([{"kind": "serve"}, {"kind": "up-silent"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.parked(watch)
        self.invoked(2)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")
        for item in self.device.invocations():
            self.assertFalse(self.device.alive(item["ppid"]))

    def test_a_start_that_fails_before_any_runner_is_not_tried_again(self) -> None:
        # Rule: a launch whose runner never came up (xcodebuild ended with an
        # error, no device) asked nothing of the device; it ends the watch with
        # its own state and no latch, and no second host is started after one
        # death.
        self.device.scenarios([{"kind": "serve"}, {"kind": "exit", "status": 70}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP, self.messages)
        self.invoked(2)
        record = self.record()
        self.assertEqual(record["state"], automation.START_FAILED)
        self.assertIn("status 70", record["detail"])
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_a_runner_that_does_not_come_up_in_time_asked_nothing(self) -> None:
        # The runner is the first thing that can ask for an approval; one that
        # never came up cannot have. The watch's wait for it begins when the
        # launch that never brings one up has been made, and is over at once.
        self.device.scenarios([{"kind": "serve"}, {"kind": "no-runner"}])
        wait_for_the_runner = automation.Watch.await_launch

        def once_launched(watch, launch):
            self.device.wait(lambda: len(self.device.invocations()) == 2, 30, "the second launch")
            watch.options.wait = 0
            return wait_for_the_runner(watch, launch)

        self.patch(automation.Watch, "await_launch", once_launched)
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.assertEqual(watch.join(90), automation.EXIT_WATCH_GAVE_UP, self.messages)
        self.invoked(2)
        self.assertIn("did not come up", self.record()["detail"])
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_a_missing_device_is_retried_a_bounded_number_of_times(self) -> None:
        # Rule: a start that is refused before anything starts is tried a few
        # times with a short backoff, then ends the watch; never an endless loop.
        calls = []
        real = automation.check_report_slots

        def refuse(options, processes):
            if options.command == "watch":
                calls.append(1)
                return False
            return real(options, processes)

        self.patch(automation, "check_report_slots", refuse)
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP)
        self.assertEqual(len(calls), automation.WATCH_ATTEMPTS)
        self.invoked(1)
        record = self.record()
        self.assertEqual(record["state"], automation.START_FAILED)
        self.assertIn("report store", record["detail"])

    def test_a_store_short_of_report_slots_ends_the_watch_at_the_first_refusal(self) -> None:
        # Rule: a refusal for want of free slots, with nothing moved, is
        # recorded and ends the watch with its own status. Waiting does not
        # free a slot, so it is not tried again; the next watch, once the
        # owner of the device's reports made room, starts fresh.
        calls = []
        real = automation.check_report_slots

        def short(options, processes):
            if options.command == "watch":
                calls.append(1)
                raise automation.ios_device_reports.ReportsShort(
                    "the device's report store is short of 5 free slots (JetsamEvent 2 free)",
                    automation.ios_device_reports.ReportSlots({}, {}),
                )
            return real(options, processes)

        self.patch(automation, "check_report_slots", short)
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.assertEqual(watch.join(), automation.ios_device_reports.EXIT_REPORTS_SHORT)
        self.assertEqual(len(calls), 1)
        self.invoked(1)
        record = self.record()
        self.assertEqual(record["state"], automation.REPORTS_SHORT)
        self.assertIn("short of 5 free slots", record["detail"])
        self.assertIn("(exit status 10)", record["detail"])
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_no_built_host_ends_the_watch_at_once(self) -> None:
        # Rule: a failure that trying again cannot change is not retried.
        first = self.watch_over_host()
        watch = self.last_watch
        for run in (self.device.derived / "Build/Products").glob("*.xctestrun"):
            run.unlink()
        self.device.control(first, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP)
        self.assertEqual(self.record()["state"], automation.CANNOT_START)
        self.assertIn("run `build` first", self.record()["detail"])
        self.invoked(1)

    def test_too_many_restarts_in_an_hour_end_the_watch(self) -> None:
        # Rule: more than --max-restarts replacements in an hour end the watch
        # with a state of its own, and a new watch inside that hour does too.
        self.tune(HEARTBEAT_STALE=2.0)
        first = self.watch_over_host("--max-restarts", "2")
        watch = self.last_watch
        self.device.control(first, "die")
        second = self.watching(restarts=1)
        self.device.control(second, "die")
        third = self.watching(restarts=2)
        self.device.control(third, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP)
        record = self.record()
        self.assertEqual(record["state"], automation.RESTART_STORM)
        self.assertIn("bound is 2", record["detail"])
        self.invoked(3)
        again = self.run_watch("--max-restarts", "2")
        self.assertEqual(again.join(), automation.EXIT_WATCH_GAVE_UP)
        self.invoked(3)
        self.assertEqual(self.record()["state"], automation.RESTART_STORM)

    def test_restarts_older_than_an_hour_do_not_count(self) -> None:
        # Rule: only replacements inside the window count. Two old ones, with
        # a bound of two, would end the watch before it starts a host.
        host = self.start_host()
        self.device.control(host.nonce, "die")
        self.device.wait(lambda: host.process.poll() is not None, 15, "the host ended")
        directory = self.device.state_dir / self.device.udid
        old = time.time() - 2 * automation.WATCH_STORM_WINDOW
        (directory / "watch.json").write_text(
            json.dumps({"state": automation.STOPPED, "restart_times": [old, old + 1]})
        )
        watch = self.run_watch("--max-restarts", "2")
        self.watching(restarts=1)
        self.assertEqual(watch.end(), 0)


class ReconnectTests(WatchTestCase):
    """The device's connection drops while a replacement starts. Nothing the
    device was asked can be unanswered when the runner never came up, or when
    the test that serves had started (it runs only after the runner initialized
    for UI testing), so the watch waits, bounded, for the device to answer and
    tries again within its attempt bound. A runner that was up and had not
    started the test may have asked for an approval: that stays the owner's."""

    def waiting(self) -> dict:
        """The watch record once the watch says it waits for the device."""

        def held():
            record = self.record()
            return (
                record
                if str(record.get("detail", "")).startswith("waiting for device connection")
                else None
            )

        return self.device.wait(held, 20, "the watch waits for the device")

    def assert_lock_free(self) -> None:
        descriptor = os.open(
            self.device.state_dir / self.device.udid / "launch.lock", os.O_RDWR | os.O_CREAT, 0o600
        )
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            os.close(descriptor)

    def test_a_start_the_tunnel_dropped_under_is_retried_once_the_device_answers(self) -> None:
        # Rule: the replacement's xcodebuild ended with the device gone before
        # any runner came up, so nothing was asked of the device. The watch
        # waits for the device to answer, outside the launch lock, then starts
        # the replacement again: no start-failed, no latch.
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.waiting()
        self.assert_lock_free()
        self.assertIsNone(watch.code, self.messages)
        self.device.unreachable(False)
        second = self.watching(restarts=1)
        self.assertEqual(self.nonces()[0], first)
        self.assertEqual(self.nonces()[-1], second)
        self.invoked(3)
        self.assertIsNone(watch.code, self.messages)
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())
        self.assertTrue(self.device.serving(second))

    def test_a_connection_lost_after_the_test_started_is_retried_not_latched(self) -> None:
        # Rule: "Test Case ... testServe started" is printed only once the
        # runner initialized for UI testing, so a connection lost after it left
        # the device asked for nothing. The first runner of the replacement
        # came up and the loss ended it: still no latch, and a second start.
        self.device.scenarios(
            [{"kind": "serve"}, {"kind": "lost-during-start", "test": True}, {"kind": "serve"}]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        second = self.watching(restarts=1)
        self.invoked(3)
        self.assertIsNone(watch.code, self.messages)
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())
        self.assertNotIn(second, [item["nonce"] for item in self.device.invocations()[:2]])

    def test_a_runner_up_that_lost_its_connection_before_the_test_started_needs_the_owner(
        self,
    ) -> None:
        # Rule (the safety control): the replacement's runner came up and the
        # connection was lost before the test that serves started. Whether the
        # device asked for an approval is not known: latched "possible", exit
        # 4, and no second start.
        self.device.scenarios([{"kind": "serve"}, {"kind": "lost-during-start"}, {"kind": "serve"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.parked(watch)
        self.invoked(2)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")
        self.assertEqual(self.record()["state"], automation.NEEDS_APPROVAL)

    def test_connection_losses_during_a_replacement_end_at_the_attempt_bound(self) -> None:
        # Rule: the retries are the watch's own attempts, not an extra loop:
        # WATCH_ATTEMPTS starts of the replacement in all, then start-failed.
        self.device.scenarios([{"kind": "serve"}, {"kind": "lost-during-start", "test": True}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP, self.messages)
        self.invoked(1 + automation.WATCH_ATTEMPTS)
        self.assertEqual(self.record()["state"], automation.START_FAILED)
        self.assertIn("lost", self.record()["detail"])
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_the_wait_for_the_device_is_bounded(self) -> None:
        # Rule: a device that does not answer within WATCH_RECONNECT_WAIT ends
        # the watch with start-failed; nothing else is started.
        self.tune(WATCH_RECONNECT_WAIT=1.5)
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP, self.messages)
        self.invoked(2)
        record = self.record()
        self.assertEqual(record["state"], automation.START_FAILED)
        self.assertIn("did not answer within", record["detail"])
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_a_stop_during_the_wait_ends_the_watch_and_starts_nothing(self) -> None:
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.waiting()
        self.assertEqual(watch.end(), 0, self.messages)
        self.invoked(2)
        self.assertEqual(self.record()["state"], automation.STOPPED)

    def test_a_host_another_start_made_during_the_wait_is_not_started_beside(self) -> None:
        # Rule (R2): the watch's own record cannot show a start made from
        # another state directory for the same device. Before the second
        # start it reads the device's own heartbeat, and one that names a host
        # outside the attempts it retired sends it back to observing: the host
        # is followed, and nothing is launched beside it.
        self.tune(HEARTBEAT_STALE=1, WATCH_BACKOFF=(7, 0.1, 0.1))
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.waiting()
        self.device.unreachable(False)
        self.device.wait(
            lambda: self.device.silent_for() > automation.HEARTBEAT_STALE,
            10,
            "the dead host's last beat is stale",
        )
        manual = self.options("start", "--wait", "15", *self.reports())
        manual.state_dir = str(self.device.root / "other-state")
        with mock.patch.object(automation, "log", lambda message: None):
            self.assertEqual(automation.command_start(manual), 0)
        human = automation.local_record(manual)["nonce"]
        self.assertTrue(self.device.serving(human))
        self.wait_record(state=automation.WATCHING, host=human)
        self.invoked(3)
        self.assertIsNone(watch.code, self.messages)
        self.assertTrue(self.device.serving(human))
        self.assertEqual(
            sum(self.device.alive(item["pid"]) for item in self.device.invocations()), 1
        )

    def test_a_tap_can_reach_an_adopted_host_despite_the_retired_record(self):
        options = self.options("tap", "--id", "button")
        directory = automation.state_dir(options)
        automation.write_json(directory / "host.json", {"nonce": "retired"})
        automation.WatchRecord(options).update(state=automation.WATCHING, host="adopted")
        heartbeat = {"nonce": "adopted", "time": time.time()}

        def reply(_options, _source, destination, _timeout):
            destination.write_text('{"ok": true}')
            return True

        with (
            mock.patch.object(automation, "wait_for_replacement"),
            mock.patch.object(automation, "recorded_supervisor", return_value=None),
            mock.patch.object(automation, "host_state", return_value=heartbeat),
            mock.patch.object(automation, "push") as push,
            mock.patch.object(automation, "pull", side_effect=reply),
            mock.patch.object(automation, "watch_summary", return_value={}),
            contextlib.redirect_stdout(io.StringIO()) as output,
        ):
            self.assertEqual(automation.send(options, {"op": "tap"}, 15), {"ok": True})
            push.assert_called_once()
            self.assertEqual(automation.command_status(options), 0)
        status = json.loads(output.getvalue())
        self.assertFalse(status["serving_recorded_host"])
        self.assertTrue(status["serving_adopted_host"])

    def test_a_start_refused_before_anything_began_is_tried_again_after_the_backoff(self) -> None:
        # Rule (R3): the report preflight refused once, and the dead host's
        # heartbeat file is gone from the container; the device itself is
        # connected. Nothing started, so the next start follows the bounded
        # backoff and reaches a serving host; the watch does not wait for a
        # file that is not there.
        self.tune(WATCH_RECONNECT_WAIT=1.5)
        first = self.watch_over_host()
        real = automation.check_report_slots
        refusals = []

        def preflight(options, processes):
            if options.command == "watch" and not refusals:
                refusals.append(1)
                (self.device.channel / "state.json").unlink()
                return False
            return real(options, processes)

        with mock.patch.object(automation, "check_report_slots", preflight):
            self.device.control(first, "die")
            second = self.watching(restarts=1)
        self.assertEqual(len(refusals), 1)
        self.invoked(2)
        self.assertEqual(self.nonces()[-1], second)
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_a_connected_device_with_no_heartbeat_file_is_answering(self) -> None:
        # Rule (R3): the wait is for the device, not for a host to have written
        # its heartbeat. The tunnel returns with the heartbeat file gone from
        # the container: the device answers (its error is the file's), and the
        # watch starts again.
        self.tune(WATCH_RECONNECT_WAIT=2.5)
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.waiting()
        (self.device.channel / "state.json").unlink()
        self.device.unreachable(False)
        self.watching(restarts=1)
        self.invoked(3)
        self.assertIsNone(watch.code, self.messages)

    def test_a_host_the_reconnect_read_shows_is_followed_when_the_retry_check_fails(self) -> None:
        # Rule (R2): a start from another state directory finishes while the
        # watch waits for the device, so the read that finds the device
        # answering shows that host. The watch follows it. The check made before
        # a second start, which fails once here, is never what decides.
        self.tune(HEARTBEAT_STALE=1, WATCH_RECONNECT_WAIT=15, WATCH_BACKOFF=(1, 1, 1))
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        reached, resume = threading.Event(), threading.Event()
        in_restart = threading.local()
        failed = []
        real_await = automation.Watch.await_device
        real_restart = automation.Watch.restart
        real_read = automation.host_state

        def await_device(watch, detail):
            reached.set()
            if not resume.wait(20):
                raise AssertionError("the manual start did not finish")
            return real_await(watch, detail)

        def restart(watch, *arguments):
            in_restart.on = True
            try:
                return real_restart(watch, *arguments)
            finally:
                in_restart.on = False

        def read(options, *arguments, **keywords):
            if getattr(in_restart, "on", False) and not failed:
                failed.append(1)
                return None
            return real_read(options, *arguments, **keywords)

        with (
            mock.patch.object(automation.Watch, "await_device", await_device),
            mock.patch.object(automation.Watch, "restart", restart),
            mock.patch.object(automation, "host_state", read),
        ):
            self.device.control(first, "die")
            self.assertTrue(reached.wait(20), self.messages)
            self.device.unreachable(False)
            self.device.wait(
                lambda: self.device.silent_for() > automation.HEARTBEAT_STALE,
                5,
                "the dead host's last beat is stale",
            )
            manual = self.options("start", "--wait", "15", *self.reports())
            manual.state_dir = str(self.device.root / "other-state")
            try:
                with mock.patch.object(automation, "log", lambda message: None):
                    self.assertEqual(automation.command_start(manual), 0)
                human = automation.local_record(manual)["nonce"]
            finally:
                resume.set()
            self.wait_record(state=automation.WATCHING, host=human)
            self.invoked(3)
        self.assertEqual(
            sum(self.device.alive(item["pid"]) for item in self.device.invocations()), 1
        )

    def test_an_approval_failure_recorded_during_the_wait_is_not_retried_over(self) -> None:
        # Rule: whatever is latched while the watch waits is read again before
        # anything starts: a device that needs the owner gets no second start.
        self.device.scenarios(
            [
                {"kind": "serve"},
                {"kind": "exit", "status": 70, "unreachable": True},
                {"kind": "serve"},
            ]
        )
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.waiting()
        automation.ApprovalLatch(self.options("status")).set(
            "observed", "n" * 32, "a.log", "the approval was not given"
        )
        self.device.unreachable(False)
        self.parked(watch)
        self.invoked(2)


class DeviceAnswerTests(WatchTestCase):
    """What the watch calls the device answering, against the fake device."""

    def answers(self) -> bool:
        return automation.device_reply(self.options("status"), timeout=20)[0]

    def test_the_device_answers_with_a_heartbeat_or_with_only_the_files_absence(self) -> None:
        # Rule (R3): a connected device answers whether or not a host ever
        # wrote its heartbeat; one that is not connected does not.
        self.device.channel.mkdir(parents=True, exist_ok=True)
        (self.device.channel / "state.json").write_text("{}")
        self.assertTrue(self.answers())
        (self.device.channel / "state.json").unlink()
        self.assertTrue(self.answers())
        self.device.unreachable(True)
        self.assertFalse(self.answers())
        self.device.unreachable(False)
        (self.device.channel / "state.json").write_text("not json")
        self.assertTrue(self.answers())


class OneWatchTests(WatchTestCase):
    def test_a_second_watch_for_the_device_refuses(self) -> None:
        # Rule: one watch per device and state directory.
        self.tune(HEARTBEAT_STALE=30)
        host = self.start_host()
        first = self.run_watch()
        self.wait_record(state=automation.WATCHING)
        status = automation.watch_summary(self.options("status"))
        self.assertTrue(status["running"])
        self.assertEqual(status["pid"], os.getpid())
        second = Running(self.watch_options(), threading.Event())
        self.watches.append(second)
        self.assertEqual(second.join(10), automation.EXIT_WATCH_LOCKED)
        self.assertEqual(self.record()["state"], automation.WATCHING)
        self.assertEqual(first.end(), 0)
        self.assertFalse(automation.watch_summary(self.options("status"))["running"])
        third = self.run_watch()
        self.assertEqual(self.wait_record(state=automation.WATCHING)["host"], host.nonce)
        self.assertEqual(third.end(), 0)


class CommandTests(WatchTestCase):
    def ping(self, results: list, timeout: int = 20) -> threading.Thread:
        def send() -> None:
            try:
                results.append(automation.send(self.options("ping"), {"op": "ping"}, timeout))
            except automation.NoHost as error:
                results.append(error)

        thread = threading.Thread(target=send, daemon=True)
        thread.start()
        return thread

    def finished(self, thread: threading.Thread, timeout: int = 20) -> None:
        """Waits for a sender to end. It ends by its own bounds, the wait for
        a replacement and then its command's, so this join is a hang guard
        beyond them and a sender that fails says why."""
        thread.join(automation.WATCH_COMMAND_WAIT + timeout + 30 + 10)
        self.assertFalse(thread.is_alive(), self.messages)

    def test_a_command_waits_through_a_replacement(self) -> None:
        # Rule: a command sent while the watch is starting a host waits for it
        # and is answered by it.
        self.device.scenarios([{"kind": "serve"}, {"kind": "serve", "hold": True}])
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.wait_record(state=automation.RESTARTING)
        self.device.wait(lambda: len(self.device.invocations()) == 2, 15, "the replacement starts")
        results: list = []
        thread = self.ping(results)
        self.device.wait(
            lambda: any("its watch is starting" in message for message in self.messages),
            15,
            "the command says it waits",
        )
        self.assertEqual(results, [])
        second = self.device.invocations()[1]["nonce"]
        self.device.control(second, "go")
        self.finished(thread)
        self.assertEqual(len(results), 1, self.messages)
        self.assertEqual(results[0]["nonce"], second)

    def test_a_command_waits_for_a_host_that_stopped_beating(self) -> None:
        # Rule: the watch may not have noticed a host that stopped beating
        # yet; a command is sent only while the watch has seen the heartbeat
        # advance lately, and is answered by the successor.
        self.tune(HEARTBEAT_STALE=3.0, WATCH_ALIVE_FRESH=1.0)
        first = self.watch_over_host()
        self.device.control(first, "silent")
        # The command goes only when the watch has seen a beat lately, in its
        # own record: wait until that is no longer so, and the watch has not
        # yet ended the host.
        self.device.wait(
            lambda: (
                time.time() - self.record().get("alive_at", 0) > automation.WATCH_ALIVE_FRESH + 0.2
            ),
            10,
            "the watch has not seen the host beat lately",
        )
        results: list = []
        self.finished(self.ping(results))
        self.assertEqual(len(results), 1, self.messages)
        second = self.device.invocations()[-1]["nonce"]
        self.assertNotEqual(second, first)
        self.assertEqual(results[0]["nonce"], second)

    def test_a_command_is_not_held_back_by_the_devices_clock(self) -> None:
        # Rule (R3): freshness is the watch's own observation, in the Mac's
        # time. A device whose clock is hours off beats as it always did, and a
        # command is sent at once.
        self.tune(HEARTBEAT_STALE=30)
        host = self.start_host()
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        self.progress()
        state = self.device.heartbeat()
        self.assertIsNotNone(state)
        real = automation.host_state
        self.patch(
            automation,
            "host_state",
            lambda options, timeout=60: dict(real(options, timeout) or {}, time=time.time() + 7200),
        )
        results: list = []
        self.finished(self.ping(results))
        self.assertEqual(len(results), 1, self.messages)
        self.assertEqual(results[0]["nonce"], host.nonce)
        self.assertFalse(any("waiting up to" in message for message in self.messages))

    def test_a_command_still_fails_without_a_watch(self) -> None:
        # Rule: with no watch running, a command to a host that ended fails
        # with status 3 as before.
        host = self.start_host()
        self.device.control(host.nonce, "die")
        self.tune(HEARTBEAT_STALE=1.5)
        self.device.wait(lambda: not self.device.serving(), 10, "the host ended")
        self.assertEqual(
            automation.main(
                [
                    "--device",
                    self.device.udid,
                    "--state-dir",
                    str(self.device.state_dir),
                    "--timeout",
                    "5",
                    "ping",
                ]
            ),
            automation.EXIT_NO_HOST,
        )
        self.assertNotIn("replacing", " ".join(self.messages))

    def test_a_command_gives_up_when_the_replacement_is_not_made(self) -> None:
        # Rule: the wait is bounded. The replacement never serves here.
        self.tune(WATCH_COMMAND_WAIT=2, WATCH_RUNNER_WAIT=30)
        self.device.scenarios([{"kind": "serve"}, {"kind": "up-silent"}])
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.wait_record(state=automation.RESTARTING)
        self.device.wait(lambda: len(self.device.invocations()) == 2, 15, "the replacement starts")
        results: list = []
        self.ping(results).join(20)
        self.assertEqual(len(results), 1)
        self.assertIsInstance(results[0], automation.NoHost)
        self.assertIn("still being replaced", str(results[0]))

    def test_a_command_lost_to_a_replacement_gets_the_no_host_result(self) -> None:
        # Rule (D): a command pushed to a host that has just ended is not
        # replayed to its successor, which clears the inbox: the sender is told
        # the host was replaced, and does not wait out its whole timeout. The
        # dead host's last beat is made to count for ever, so that only the
        # replacement can tell the sender; the wait before sending is made to
        # pass, as when the watch has not yet noticed.
        self.tune(HEARTBEAT_STALE=3600, SEND_LIVENESS_EVERY=2.0)
        self.patch(automation, "wait_for_replacement", lambda options, clock=None: None)
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.device.wait(lambda: not self.device.serving(first), 10, "the host ended")
        results: list = []
        self.ping(results, timeout=3).join(60)
        self.assertEqual(len(results), 1, self.messages)
        self.assertIsInstance(results[0], automation.NoHost)
        self.assertIn("replaced", str(results[0]))
        self.assertNotIn("no result", str(results[0]))
        self.assertEqual(self.device.heartbeat()["served"], 0)

    def blind(self) -> dict | None:
        """The watch's record once it says the heartbeat cannot be read."""
        record = self.record()
        return record if record.get("blind_since") is not None else None

    def answered(self, results: list, seconds: float = 90) -> object:
        """What a ping came to, once it has come to something: the join is a
        generous bound for a busy machine, not a measure (the clock rows prove
        that the command waits for nothing)."""
        thread = self.ping(results)
        thread.join(seconds)
        self.assertFalse(thread.is_alive(), f"the command did not end in {seconds} s")
        self.assertTrue(results, "the command ended without a result")
        return results[0]

    def test_a_blind_watch_says_so_and_a_command_is_told_at_once(self) -> None:
        # Rule (R3, unchanged): nothing is replaced while the heartbeat cannot
        # be read. The watch's record says so from WATCH_BLIND_SAY, and a
        # command that would wait for a replacement is told, at once, that
        # none is under way; a read that works again clears the record and the
        # command goes through.
        # (as in production, a beat is no longer fresh when the watch says it is blind)
        self.tune(WATCH_BLIND_SAY=1.0, WATCH_ALIVE_FRESH=0.2, WATCH_UNKNOWN_LIMIT=60)
        first = self.watch_over_host()
        self.device.unreachable(True)
        record = self.device.wait(self.blind, 30, "the watch says it cannot read the heartbeat")
        self.assertEqual(record["state"], automation.WATCHING)
        self.assertIn("cannot be read since", record["detail"])
        self.assertIn("its supervisor has not ended", record["detail"])
        self.assertIs(record["blind_supervisor_ended"], False)
        # The words are the running watch's own: its lock names the invocation.
        owner = json.loads((self.device.state_dir / self.device.udid / "watch.lock").read_text())
        self.assertEqual(record["blind_invocation"], owner["invocation"])
        summary = automation.watch_summary(self.options("status"))
        self.assertIn("blind_since", summary)
        self.assertIs(summary["blind_supervisor_ended"], False)
        results: list = []
        told = self.answered(results)
        self.assertIsInstance(told, automation.NoHost, results)
        self.assertIn("cannot read the host's heartbeat", str(told))
        self.assertIn("no replacement is under way", str(told))
        self.assertFalse(any("its watch is starting" in message for message in self.messages))
        self.invoked(1)
        self.assertTrue(self.device.serving(first))
        self.device.unreachable(False)
        self.device.wait(lambda: self.blind() is None, 30, "the record stops saying it")
        self.assertEqual(self.record()["detail"], "")
        self.assertNotIn("blind_since", automation.watch_summary(self.options("status")))
        # A beat that is fresh now only for as long as the watch's read cadence
        # keeps it so: leave the command a window a busy machine cannot miss.
        self.tune(WATCH_ALIVE_FRESH=20.0)
        self.progress()
        results.clear()
        reply = self.answered(results)
        self.assertEqual(reply["nonce"], first, self.messages)
        self.invoked(1)

    def test_a_blind_watch_says_its_supervisor_ended_and_still_replaces_nothing(self) -> None:
        # Rule (R3, unchanged): the supervisor's end is evidence that is said,
        # not acted on. The host dies while its heartbeat cannot be read: the
        # record says the supervisor ended, a command is told so, and nothing
        # is started until a read works; then the watch replaces the host as
        # it always did.
        # (as in production, a beat is no longer fresh when the watch says it is blind)
        self.tune(WATCH_BLIND_SAY=1.0, WATCH_ALIVE_FRESH=0.2, WATCH_UNKNOWN_LIMIT=60)
        first = self.watch_over_host()
        self.device.unreachable(True)
        self.device.control(first, "die")
        record = self.device.wait(
            lambda: (self.blind() or {}).get("blind_supervisor_ended") and self.blind(),
            30,
            "the watch says the supervisor ended",
        )
        self.assertEqual(record["state"], automation.WATCHING)
        self.assertIn("its supervisor has ended", record["detail"])
        results: list = []
        told = self.answered(results)
        self.assertIsInstance(told, automation.NoHost, results)
        self.assertIn("the host's supervisor has ended", str(told))
        self.assertIn("no replacement is under way", str(told))
        self.invoked(1)
        self.assertEqual(self.record()["restarts"], 0)
        self.device.unreachable(False)
        second = self.watching(restarts=1)
        self.assertNotEqual(second, first)
        self.assertIsNone(self.record().get("blind_since"))
        self.invoked(2)


class ClockBoundTests(unittest.TestCase):
    """What the watch does with time, run on a clock the test moves."""

    def setUp(self) -> None:
        self.scratch = __import__("tempfile").TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.clock = ManualClock()
        self.messages: list[str] = []
        for name, value in (("log", self.messages.append),):
            patcher = mock.patch.object(automation, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def options(self, *command: str):
        return automation.parse(
            ["--device", "00000000-0000000000000000", "--state-dir", self.scratch.name, *command]
        )

    def record(self, **fields) -> None:
        directory = Path(self.scratch.name) / "00000000-0000000000000000"
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "watch.json").write_text(json.dumps(fields))

    def test_tap_waiting_for_replacement_is_refused_before_publication(self):
        options = self.options("tap", "--id", "button")
        self.record(state=automation.RESTARTING, turn_at=self.clock.time())

        def fail_approval(_):
            self.record(state=automation.NEEDS_APPROVAL)

        self.clock.hooks.append(fail_approval)
        with (
            mock.patch.object(automation, "watcher_pid", return_value=1),
            mock.patch.object(automation, "host_state", return_value=None),
            mock.patch.object(automation, "push") as push,
            mock.patch.object(automation, "pull", return_value=False),
        ):
            with self.assertRaisesRegex(automation.ApprovalRequired, "stop and report"):
                automation.send(options, {"op": "tap"}, 15, self.clock)
            push.assert_not_called()
        self.assertGreater(self.clock.waited, 0)

    def test_approval_that_changes_during_the_heartbeat_read_blocks_publication(self):
        options = self.options("tap", "--id", "button")

        def read(*_):
            automation.ApprovalLatch(options).set(
                "observed", "synthetic-host", "synthetic.log", "approval timed out"
            )
            return {"nonce": "synthetic-host", "time": self.clock.time()}

        with (
            mock.patch.object(automation, "wait_for_replacement"),
            mock.patch.object(automation, "host_state", side_effect=read),
            mock.patch.object(automation, "push") as push,
            mock.patch.object(automation, "pull", return_value=False),
        ):
            with self.assertRaises(automation.ApprovalRequired):
                automation.send(options, {"op": "tap"}, 15, self.clock)
            push.assert_not_called()

    def test_replacement_failure_cannot_publish_while_a_tap_holds_the_launch_lock(self):
        options = self.options("tap", "--id", "button")
        watcher = automation.Watch(self.options("watch"), clock=self.clock)
        nonce = "replacement"
        watcher.record.update(state=automation.RESTARTING, pending={"nonce": nonce})
        path = automation.state_dir(options)
        automation.write_json(path / "host.json", {"nonce": nonce})
        log = path / "replacement.log"
        log.write_text(PROMPT + "\n")
        launch = automation.Launch(mock.Mock(), log, nonce)
        entered = threading.Event()
        attempted = threading.Event()
        result = []
        check = automation.require_command_approval
        latch = watcher.latch.set
        checks = 0

        def check_while_locked(opts):
            nonlocal checks
            check(opts)
            checks += 1
            if checks == 3:
                entered.set()
                self.assertTrue(attempted.wait(3))
                self.assertIsNone(watcher.latch.read())

        def publish(*args):
            latch(*args)
            attempted.set()

        def finish():
            if entered.wait(4):
                result.append(watcher.finish(launch, automation.LogScan(log), "approval"))

        thread = threading.Thread(target=finish, daemon=True)
        with (
            mock.patch.object(automation, "wait_for_replacement"),
            mock.patch.object(automation, "require_command_approval", check_while_locked),
            mock.patch.object(watcher, "turn", attempted.set),
            mock.patch.object(watcher.latch, "set", publish),
            mock.patch.object(
                automation, "host_state", return_value={"nonce": nonce, "time": self.clock.time()}
            ),
            mock.patch.object(automation, "end_host", return_value=automation.ENDED),
            mock.patch.object(automation, "push") as push,
            mock.patch.object(automation, "pull", return_value=False),
        ):
            thread.start()
            try:
                with self.assertRaisesRegex(automation.NoHost, "replacement serves"):
                    automation.send(options, {"op": "tap"}, 15, self.clock)
                push.assert_not_called()
            finally:
                thread.join(5)
        self.assertFalse(thread.is_alive())
        self.assertEqual(result[0][0], "approval")
        self.assertEqual(watcher.latch.read()["nonce"], nonce)

    def test_failed_first_heartbeat_read_refuses_without_publishing(self):
        options = self.options("tap", "--id", "button")
        automation.write_json(automation.state_dir(options) / "host.json", {"nonce": "serving"})
        serving = {"nonce": "serving", "time": self.clock.time()}
        with (
            mock.patch.object(automation, "wait_for_replacement"),
            mock.patch.object(automation, "host_state", side_effect=[None, serving]),
            mock.patch.object(automation, "push") as push,
        ):
            with self.assertRaisesRegex(
                automation.NoHost, "heartbeat cannot be read; nothing was sent"
            ):
                automation.send(options, {"op": "tap"}, 15, self.clock)
            push.assert_not_called()

    def test_an_unsettled_record_is_not_the_watched_host(self):
        options = self.options("tap", "--id", "button")
        self.record(state=automation.WATCHING, host="adopted")
        automation.write_json(
            automation.state_dir(options) / "host.json", {"nonce": "new", "started": time.time()}
        )
        with (
            mock.patch.object(automation, "wait_for_replacement"),
            mock.patch.object(automation, "recorded_supervisor", return_value=mock.Mock()),
            mock.patch.object(
                automation,
                "host_state",
                return_value={"nonce": "adopted", "time": self.clock.time()},
            ),
            mock.patch.object(automation, "push") as push,
        ):
            with self.assertRaises(automation.ApprovalRequired):
                automation.send(options, {"op": "tap"}, 15, self.clock)
            push.assert_not_called()

    def test_approval_that_changes_during_launch_preflight_has_its_own_status(self):
        options = self.options("launch")

        def count(*_):
            self.record(state=automation.NEEDS_APPROVAL)

        with (
            mock.patch.object(automation, "report_slots_refusal", side_effect=count),
            mock.patch.object(automation, "push") as push,
        ):
            self.assertEqual(automation.main(options.argv), automation.EXIT_NEEDS_APPROVAL)
            push.assert_not_called()

    def test_activate_does_not_publish_its_state_probe_after_approval_failure(self):
        options = self.options("--bundle", automation.andarium.BUNDLE_ID, "activate")

        def count(*_):
            self.record(state=automation.NEEDS_APPROVAL)

        with (
            mock.patch.object(automation, "report_slots_refusal", side_effect=count),
            mock.patch.object(automation, "push") as push,
            mock.patch.object(automation, "host_state", return_value=None),
            mock.patch.object(automation, "pull", return_value=False),
        ):
            self.assertEqual(automation.main(options.argv), automation.EXIT_NEEDS_APPROVAL)
            push.assert_not_called()

    def test_the_command_wait_is_a_hard_bound_with_no_device_read(self) -> None:
        # Rule (R9): a command waits at most WATCH_COMMAND_WAIT for a
        # replacement, however slow the device is: the wait makes no device
        # read at all, so no read can carry it past the bound.
        options = self.options("ping")
        self.record(state=automation.STARTING, alive_at=0)

        def never(*arguments, **keywords):
            raise AssertionError("the wait read the device")

        with (
            mock.patch.object(automation, "watcher_pid", lambda options: 1),
            mock.patch.object(automation, "host_state", never),
            mock.patch.object(automation, "pull", never),
        ):
            began = self.clock.monotonic()
            with self.assertRaises(automation.NoHost):
                automation.wait_for_replacement(options, self.clock)
        waited = self.clock.monotonic() - began
        self.assertGreaterEqual(waited, automation.WATCH_COMMAND_WAIT)
        self.assertLessEqual(waited, automation.WATCH_COMMAND_WAIT + 2)

    def test_questions_about_processes_never_carry_the_wait_past_its_bound(self) -> None:
        # Rule (R9, the reviewer's probe): each lookup of the watch's identity
        # can block, and the deadline starts before the first. Every one is
        # given what is left of it, an expired deadline fails the command even
        # when the record has just turned ready, and nothing outlasts the bound
        # by more than the 0.1 s a lookup is always given.
        options = self.options("ping")
        clock = self.clock
        asked = []

        def watcher(_):
            allowed = automation.query_timeout(10)
            asked.append(allowed)
            clock.advance(allowed)  # a lookup that takes as long as it may
            return 77

        def record(_):
            if clock.monotonic() - began >= 176:
                return {"state": automation.WATCHING, "alive_at": clock.time()}
            return {"state": automation.STARTING, "alive_at": 0}

        began = clock.monotonic()
        with (
            mock.patch.object(automation, "watcher_pid", watcher),
            mock.patch.object(automation, "read_watch_record", record),
        ):
            with self.assertRaises(automation.NoHost):
                automation.wait_for_replacement(options, clock)
        self.assertLessEqual(clock.monotonic() - began, automation.WATCH_COMMAND_WAIT + 0.2)
        self.assertLess(min(asked), 10)
        # A record that is ready in time is accepted.
        began = clock.monotonic()
        with (
            mock.patch.object(automation, "watcher_pid", lambda options: 77),
            mock.patch.object(
                automation,
                "read_watch_record",
                lambda options: {"state": automation.WATCHING, "alive_at": clock.time()},
            ),
        ):
            automation.wait_for_replacement(options, clock)
        self.assertEqual(clock.monotonic() - began, 0)

    def test_a_budget_gives_a_process_question_what_is_left(self) -> None:
        self.assertEqual(automation.query_timeout(10), 10)
        left = [3.0]
        with automation.Budget(lambda: left[0]):
            self.assertEqual(automation.query_timeout(10), 3.0)
            left[0] = -5
            self.assertEqual(automation.query_timeout(10), 0.1)
            with mock.patch.object(automation.subprocess, "run") as run:
                run.return_value = mock.Mock(returncode=1, stdout="")
                automation.process_instance(1)
            self.assertEqual(run.call_args.kwargs["timeout"], 0.1)
        self.assertEqual(automation.query_timeout(10), 10)

    def test_the_reads_of_a_command_never_outlast_its_own_wait(self) -> None:
        # Rule (R9): each device read of `send` is given what is left of the
        # command's own wait (at most 60 s), not a flat 60 s that could carry it
        # past its deadline.
        options = self.options("ping")
        timeouts = []

        def read(options, *arguments, **keywords):
            timeouts.append(arguments[-1] if arguments else keywords["timeout"])
            return None

        def state(options, timeout=60):
            timeouts.append(timeout)
            return {"nonce": "n" * 32, "time": time.time()}

        with (
            mock.patch.object(automation, "wait_for_replacement", lambda options, clock=None: None),
            mock.patch.object(automation, "host_state", state),
            mock.patch.object(automation, "push", lambda *a, **k: None),
            mock.patch.object(
                automation,
                "pull",
                lambda options, source, destination, timeout=60: (timeouts.append(timeout), False)[
                    1
                ],
            ),
        ):
            with self.assertRaises(automation.NoHost):
                automation.send(options, {"op": "ping"}, 20, self.clock)
        self.assertTrue(timeouts)
        self.assertLessEqual(max(timeouts), 50)
        # Near the end of the wait, a read is given only what remains of it.
        self.assertLessEqual(min(timeouts), 2)

    def test_a_command_goes_once_the_watch_has_seen_the_host_beat(self) -> None:
        options = self.options("ping")
        self.record(state=automation.WATCHING, alive_at=0)

        def beat(clock) -> None:
            if clock.monotonic() - 5000 >= 10:
                self.record(state=automation.WATCHING, alive_at=clock.time())

        self.clock.hooks.append(beat)
        with mock.patch.object(automation, "watcher_pid", lambda options: 1):
            automation.wait_for_replacement(options, self.clock)
        self.assertGreaterEqual(self.clock.monotonic() - 5000, 10)
        self.assertLess(self.clock.monotonic() - 5000, 14)

    def lock(self, **fields) -> None:
        """The watch lock as the watch that holds it wrote it."""
        directory = Path(self.scratch.name) / "00000000-0000000000000000"
        directory.mkdir(parents=True, exist_ok=True)
        identity = {"pid": 1, "invocation": "current-watch", **fields}
        (directory / "watch.lock").write_text(json.dumps(identity) + "\n")

    def blind_record(self, **fields) -> None:
        """The record of a watch that cannot read the heartbeat, in the
        invocation that holds the lock, and whose beat is long past."""
        now = self.clock.time()
        self.record(
            **{
                "state": automation.WATCHING,
                "alive_at": now - 100,
                "turn_at": now,
                "blind_since": now - 100,
                "blind_supervisor_ended": False,
                "blind_invocation": "current-watch",
                **fields,
            }
        )

    def wait_for(self, options=None, pid=1):
        """A command that waits for a replacement, with the lock held by
        `pid` (or the answer of a function, for a lookup that takes time)."""
        options = options or self.options("ping")
        holder = pid if callable(pid) else lambda options: pid
        with mock.patch.object(automation, "watcher_pid", holder):
            return automation.wait_for_replacement(options, self.clock)

    def test_a_command_is_told_at_once_when_the_watch_cannot_read_the_heartbeat(self) -> None:
        # Rule (R3, R9): a watch that cannot read the heartbeat replaces
        # nothing, so a command that would wait for a replacement fails at
        # once, with what the record says of the supervisor and no wait. Where
        # the record cannot say whether it ended, the command is not told.
        self.lock()
        said = {
            None: None,
            False: "the host's supervisor has not ended",
            True: "the host's supervisor has ended",
        }
        for ended, supervisor in said.items():
            with self.subTest(supervisor_ended=ended):
                self.blind_record(blind_supervisor_ended=ended)
                waited = self.clock.waited
                with self.assertRaises(automation.NoHost) as caught:
                    self.wait_for()
                self.assertEqual(self.clock.waited, waited)
                message = str(caught.exception)
                self.assertIn("cannot read the host's heartbeat (since ", message)
                self.assertIn("no replacement is under way", message)
                if supervisor is None:
                    self.assertNotIn("supervisor", message)
                else:
                    self.assertIn(supervisor, message)
        self.assertFalse(any("waiting up to" in message for message in self.messages))

    def test_a_blind_record_is_not_believed_of_a_stuck_watch_or_a_host_that_beats(self) -> None:
        # Rule (R3, R9): the record's word is the watch's own. A watch that
        # stopped turning says nothing (the command goes to the host without
        # it), and a heartbeat the watch has just seen advance is a read that
        # worked, whatever the record has not yet cleared. The first case is
        # the control: the same record, neither of those, is refused.
        self.lock()
        now = self.clock.time()
        for name, fields in (
            ("control", {}),
            ("stuck", {"turn_at": now - 1000, "alive_at": 0}),
            ("beating", {"alive_at": now}),
        ):
            with self.subTest(name):
                self.blind_record(**fields)
                if name == "control":
                    with self.assertRaises(automation.NoHost):
                        self.wait_for()
                else:
                    self.wait_for()
                    self.assertEqual(self.clock.waited, 0)

    def test_a_blind_record_is_believed_only_of_the_watch_that_wrote_it(self) -> None:
        # Rule (R3, R9): the words belong to the invocation that published them
        # and to the lock's holder now. A new watch that holds the lock before
        # its first write, an older script's watch that wrote the record again
        # and kept the fields, and a holder that cannot be named say nothing of
        # this host: the command waits for the replacement as it always did
        # (here, until the watch sees the host beat).
        for name, lock, pid, fields in (
            ("the writer", {}, 1, {}),
            ("another invocation", {"invocation": "the-new-watch"}, 1, {}),
            ("a record that names none", {}, 1, {"blind_invocation": None}),
            ("another process", {"pid": 2}, 1, {}),
            ("a holder that is not known", {}, 0, {}),
            ("a state a watch does not publish it in", {}, 1, {"state": automation.RESTARTING}),
        ):
            with self.subTest(name):
                self.lock(**lock)
                self.blind_record(**fields)
                self.clock.hooks[:] = [self.beats]
                waited = self.clock.waited
                if name == "the writer":
                    with self.assertRaises(automation.NoHost) as caught:
                        self.wait_for(pid=pid)
                    self.assertIn("cannot read the host's heartbeat", str(caught.exception))
                    self.assertEqual(self.clock.waited, waited)
                else:
                    self.wait_for(pid=pid)
                    self.assertGreater(self.clock.waited, waited)

    def test_a_blind_record_that_the_watch_clears_meanwhile_does_not_fail_the_command(self) -> None:
        # Rule (R3, R9): the record is read again after the lock's holder is
        # looked up, and what the watch has published meanwhile is judged. A
        # read that works again, with the beat fresh or not yet, is the case
        # where the command was once refused on the snapshot it had read.
        self.lock()
        for name, after, waits in (
            ("a beat that is fresh", {"alive_at": self.clock.time()}, False),
            ("a beat that is not fresh yet", {"alive_at": self.clock.time() - 100}, True),
            ("a watch that ended", {"state": automation.STOPPED}, False),
        ):
            with self.subTest(name):
                self.blind_record()
                self.clock.hooks[:] = [self.beats]
                waited = self.clock.waited
                published = []

                def holder(options, after=after, published=published):
                    # The lookup of the lock's holder takes this long: the
                    # watch publishes while it runs.
                    if not published:
                        published.append(True)
                        self.blind_record(
                            **{**after, "blind_since": None, "blind_invocation": None}
                        )
                    return 1

                self.wait_for(pid=holder)
                self.assertEqual(self.clock.waited > waited, waits)

    def test_a_blind_record_whose_watch_sees_a_beat_or_stops_meanwhile_is_not_refused(self) -> None:
        # Rule (R3, R9): the record read again after the lock's holder is
        # looked up is judged as the first read is: a host that serves on the
        # returning device (another launch's) makes the watch publish a fresh
        # beat and nothing else, the words still stand, and the command goes to
        # that host; a watch that has stopped turning by then says nothing. The
        # first case is the control: nothing changes, and the command is told.
        self.lock()
        real = automation.blind_is_current
        for name in ("nothing changes", "only the beat freshens", "the watch stops turning"):
            with self.subTest(name):
                self.blind_record()
                self.clock.hooks[:] = []
                waited = self.clock.waited
                before = json.loads(
                    (Path(self.scratch.name) / "00000000-0000000000000000/watch.json").read_text()
                )
                changed = []

                def holder(options, name=name, before=before, changed=changed):
                    # The lookup of the lock's holder takes this long: a read
                    # of the host's beat works meanwhile.
                    if name == "only the beat freshens" and not changed:
                        self.blind_record(alive_at=self.clock.time())
                        after = json.loads(
                            (
                                Path(self.scratch.name) / "00000000-0000000000000000/watch.json"
                            ).read_text()
                        )
                        changed.extend(key for key in after if after[key] != before.get(key))
                    return 1

                def slow(options, record, pid, name=name):
                    # (the reread follows this check of the lock's owner)
                    answer = real(options, record, pid)
                    if name == "the watch stops turning":
                        self.clock.advance(automation.WATCH_STUCK_AGE + 1)
                    return answer

                with mock.patch.object(automation, "blind_is_current", slow):
                    if name == "nothing changes":
                        with self.assertRaises(automation.NoHost):
                            self.wait_for(pid=holder)
                    else:
                        self.wait_for(pid=holder)
                if name == "only the beat freshens":
                    self.assertEqual(changed, ["alive_at"])
                self.assertEqual(self.clock.waited, waited)

    def beats(self, clock) -> None:
        """The watch sees the host beat, as soon as the command has waited."""
        self.record(state=automation.WATCHING, turn_at=clock.time(), alive_at=clock.time())

    def test_status_shows_what_the_running_watch_says_of_its_heartbeat_only(self) -> None:
        # Rule (R3, R9): `status` tells the heartbeat cannot be read of the
        # watch that runs and wrote it, and of the end that kept it; the
        # record a watch that ended, or another invocation, left says nothing,
        # in its fields or in the `detail` that said it.
        options = self.options("status")
        for name, lock, pid, fields, shown in (
            ("the writer", {}, 1, {}, True),
            ("another invocation", {"invocation": "the-new-watch"}, 1, {}, False),
            ("no watch", {}, None, {}, False),
            ("the end that keeps it", {}, None, {"state": automation.CANNOT_OBSERVE}, True),
        ):
            with self.subTest(name):
                self.lock(**lock)
                self.blind_record(
                    detail="the host's heartbeat cannot be read since 10:00:00", **fields
                )
                summary = self.summary(options, pid)
                self.assertEqual("blind_since" in summary, shown, summary)
                # (so does the detail that said it: a previous watch's words)
                self.assertEqual("detail" in summary, shown, summary)
        with self.subTest("a detail that says nothing of the heartbeat"):
            self.lock(invocation="the-new-watch")
            self.record(state=automation.WATCHING, detail="adopted a serving host")
            summary = self.summary(options, 1)
            self.assertEqual(summary.get("detail"), "adopted a serving host")
            self.assertNotIn("blind_since", summary)

    def summary(self, options, pid):
        with (
            mock.patch.object(automation, "watcher_pid", lambda options: pid),
            mock.patch.object(automation, "starting_watches", lambda options: []),
        ):
            return automation.watch_summary(options)

    def test_a_start_that_waits_longer_than_the_watch_is_waited_for(self) -> None:
        # Rule (R4): the wait the starting `start` recorded is the one the
        # watch honours, not the watch's own --wait.
        options = self.options("watch", "--wait", "10")
        directory = Path(self.scratch.name) / "00000000-0000000000000000"
        directory.mkdir(parents=True)
        (directory / "host.json").write_text(
            json.dumps(
                {
                    "supervisor": 1,
                    "nonce": "n" * 32,
                    "log": str(directory / "x.log"),
                    "started": self.clock.time() - 400,
                    "wait": 600,
                }
            )
        )
        watch = automation.Watch(options, threading.Event(), self.clock)
        with (
            mock.patch.object(automation, "host_state", lambda *a, **k: None),
            mock.patch.object(automation, "recorded_supervisor", lambda r: 1),
        ):
            before = self.clock.time()
            watch.settle_last_launch()
        # 600 s of its own, 400 elapsed: about 200 s remain, not the 14 of
        # the watch's own bounds.
        self.assertGreater(self.clock.time() - before, 150)


class FastClock(ManualClock):
    """A clock whose waits cost no real time: for a watch that runs for hours
    of the policy's time in a moment of the test's."""

    def __init__(self) -> None:
        super().__init__()
        self.wait_calls = 0

    def sleep(self, seconds: float) -> None:
        self.advance(seconds)

    def wait(self, event: threading.Event, seconds: float) -> bool:
        self.wait_calls += 1
        if self.wait_calls > 1000:
            raise RuntimeError("the code under test waits without a bound")
        return super().wait(event, seconds)


class BeforeLock:
    """A write lock for a record that lets another writer take it first: the
    writer's `action` runs, once, as the lock is asked for, before the lock is
    granted."""

    def __init__(self, lock, action) -> None:
        self.lock = lock
        self.action = action

    def acquire(self, blocking: bool = True) -> bool:
        action, self.action = self.action, None
        if action is not None:
            action()
        return self.lock.acquire(blocking)

    def release(self) -> None:
        self.lock.release()

    def __enter__(self) -> BeforeLock:
        self.acquire()
        return self

    def __exit__(self, *exception) -> None:
        self.release()


# The reads that VerdictBoundaryTests.setUp replaces, for the rows that want the
# real second copy.
REAL_SECOND_READ = automation.second_read
REAL_RECORDED_SUPERVISOR = automation.recorded_supervisor


class VerdictBoundaryTests(unittest.TestCase):
    """The policy's boundaries after a verdict, as the reviewer's final probe
    drew them, on a clock that costs nothing: a host that stopped beating is
    given a verdict, and what the watch does next rests on what it can show."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.options = automation.parse(
            ["--device", "synthetic", "--state-dir", self.tmp.name, "watch"]
        )
        self.clock = FastClock()
        self.log = Path(self.tmp.name) / "host.log"
        self.log.write_text(automation.RUNNER_UP_LINE + "\n")
        self.record = {
            "nonce": "same-launch",
            "log": str(self.log),
            "supervisor": None,
            "started": 0,
            "wait": 20,
        }
        self.state = {
            "nonce": "same-launch",
            "time": 10000,
            "started": 9000,
            "deadline": 20000,
            "finished": False,
        }
        self.patch(automation, "log", lambda _: None)
        # No test of the policy asks a device: whatever a read that failed
        # leaves unsaid stays unsaid.
        self.patch(automation, "second_read", lambda *args, **kwargs: (False, None))
        self.patch(automation, "local_record", lambda _: dict(self.record))
        self.patch(automation, "recorded_supervisor", lambda _: None)
        self.patch(automation, "host_state", lambda *args, **kwargs: dict(self.state))
        self.watch = automation.Watch(self.options, clock=self.clock)
        self.watch.retired = {"same-launch"}
        scan = automation.LogScan(self.log)
        scan.read()
        self.watch.observer = automation.HostObserver(
            self.options, "same-launch", dict(self.state), scan=scan, clock=self.clock
        )
        self.clock.advance(3)
        self.assertIsNone(self.watch.observer.check())
        self.clock.advance(3)
        self.reason = self.watch.observer.check()
        self.assertIsNotNone(self.reason)

    def patch(self, target, name, value):
        patcher = mock.patch.object(target, name, value)
        result = patcher.start()
        self.addCleanup(patcher.stop)
        return result

    def assert_lock_free(self) -> None:
        descriptor = os.open(
            automation.state_dir(self.options) / "launch.lock", os.O_RDWR | os.O_CREAT, 0o600
        )
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            os.close(descriptor)

    def test_fresh_progress_a_new_start_and_a_failed_read_drop_the_verdict(self) -> None:
        # Rule (R3, R4): the verdict rests on a heartbeat that has not moved; a
        # beat, another launch's record or a read that fails each drop it with
        # nothing signalled and nothing launched, the launch lock released.
        for kind in ("progress", "published", "unreadable"):
            with self.subTest(kind):
                state, record = dict(self.state), dict(self.record)
                if kind == "progress":
                    self.state["time"] += 1
                if kind == "published":
                    self.record["nonce"] = "another-launch"
                read = (
                    mock.patch.object(automation, "host_state", return_value=None)
                    if kind == "unreadable"
                    else mock.patch.object(
                        automation, "host_state", side_effect=lambda *x, **y: dict(self.state)
                    )
                )
                with (
                    read,
                    mock.patch.object(self.watch, "end_all") as end,
                    mock.patch.object(automation, "launch_host") as launch,
                ):
                    self.assertEqual(self.watch.replace(self.reason), automation.AGAIN)
                end.assert_not_called()
                launch.assert_not_called()
                self.assert_lock_free()
                self.state, self.record = state, record

    def test_an_existing_latch_refuses_a_launch_and_releases_the_lock(self) -> None:
        self.watch.latch.set("possible", "same-launch", self.log, "earlier unresolved approval")
        with (
            mock.patch.object(self.watch, "end_all") as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(self.watch.replace(self.reason), 4)
        end.assert_not_called()
        launch.assert_not_called()
        self.assert_lock_free()

    def append_log(self, *lines: str) -> None:
        with self.log.open("a") as stream:
            stream.write("\n".join(lines) + "\n")

    def log_after(self, *lines: str, seconds: float, resumes=False) -> None:
        began = self.clock.monotonic()

        def publish(clock):
            if clock.monotonic() - began >= seconds:
                self.append_log(*lines)
                if resumes:
                    self.state["time"] += 1
                clock.hooks.remove(publish)

        self.clock.hooks.append(publish)

    def pending_relaunch(self, *lines: str, after: float, resumes=False) -> float:
        self.append_log(automation.RUNNER_UP_LINE)
        if lines:
            self.log_after(*lines, seconds=after, resumes=resumes)
        return self.clock.monotonic()

    def check_relaunch_left_alone(self, began: float, elapsed: float, result) -> None:
        with (
            mock.patch.object(self.watch, "end_all") as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(self.watch.replace(self.reason), result)
        self.assertEqual(self.clock.monotonic() - began, elapsed)
        self.assertIsNone(self.watch.latch.read())
        end.assert_not_called()
        launch.assert_not_called()
        self.assert_lock_free()

    def test_a_pending_relaunch_that_initializes_and_serves_is_kept(self) -> None:
        began = self.pending_relaunch(
            automation.RESTART_LINE, automation.NO_TESTS_LINE, after=60, resumes=True
        )
        self.check_relaunch_left_alone(began, 60, automation.AGAIN)

    def check_relaunch_refusal(self, began: float, elapsed: float, kind: str) -> None:
        def cleanup(verdict, remainder):
            self.assertEqual(self.clock.monotonic() - began, elapsed)
            self.assertEqual(self.watch.latch.read()["kind"], kind)
            return automation.ENDED

        with (
            mock.patch.object(self.watch, "end_all", side_effect=cleanup) as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(self.watch.replace(self.reason), automation.EXIT_NEEDS_APPROVAL)
        end.assert_called_once()
        launch.assert_not_called()
        self.assertEqual(self.watch.latch.read()["kind"], kind)
        self.assert_lock_free()

    def test_a_pending_relaunch_that_fails_approval_is_recorded_as_observed(self) -> None:
        began = self.pending_relaunch(PROMPT, after=60)
        self.check_relaunch_refusal(began, 60, "observed")

    def test_a_pending_relaunch_that_exits_stops_the_wait(self) -> None:
        began = self.pending_relaunch(f"{automation.EXIT_STATUS_LINE} 65", after=12)
        self.check_relaunch_refusal(began, 12, "possible")

    def test_a_pending_relaunch_without_an_outcome_is_recorded_at_the_bound(self) -> None:
        began = self.pending_relaunch(after=0)
        self.check_relaunch_refusal(began, automation.WATCH_RUNNER_WAIT, "possible")

    def test_a_relaunch_during_the_outcome_heartbeat_copy_gets_a_wait(self) -> None:
        began = self.pending_relaunch(automation.RESTART_LINE, automation.NO_TESTS_LINE, after=12)
        self.log_after(PROMPT, seconds=24)

        def copy(options, timeout=60):
            if self.clock.monotonic() - began == 12:
                self.append_log(automation.RUNNER_UP_LINE)
            return dict(self.state)

        with mock.patch.object(automation, "host_state", side_effect=copy):
            self.check_relaunch_refusal(began, 24, "observed")

    def test_a_partial_relaunch_line_completed_for_the_risk_scan_gets_a_wait(self) -> None:
        with self.log.open("a") as stream:
            stream.write(automation.RUNNER_UP_LINE)
        scan = self.watch.observer.scan
        scan.read()
        self.assertEqual(scan.relaunches, [])
        began = self.clock.monotonic()
        self.log_after(PROMPT, seconds=12)
        assess = self.watch.approval_risk
        completed = False

        def assess_completed_line(scans):
            nonlocal completed
            if not completed:
                self.append_log("")
                completed = True
            return assess(scans)

        with mock.patch.object(self.watch, "approval_risk", side_effect=assess_completed_line):
            self.check_relaunch_refusal(began, 12, "observed")

    def test_a_relaunch_late_in_the_first_wait_has_its_own_deadline(self) -> None:
        began = self.pending_relaunch(automation.RUNNER_UP_LINE, after=88)
        self.check_relaunch_refusal(began, 88 + automation.WATCH_RUNNER_WAIT, "possible")

    def test_repeated_scans_of_the_same_runner_keep_the_deadline(self) -> None:
        # The restart notice changes the outcome of the same runner.
        began = self.pending_relaunch(automation.RESTART_LINE, after=40)
        copies = []

        def copy(options, timeout=60):
            copies.append((self.clock.monotonic() - began, timeout))
            return dict(self.state)

        with mock.patch.object(automation, "host_state", side_effect=copy):
            self.check_relaunch_refusal(began, automation.WATCH_RUNNER_WAIT, "possible")
        self.assertEqual(
            copies[-2:], [(88, automation.WATCH_READ_WAIT), (90, automation.WATCH_READ_WAIT)]
        )

    def test_slow_heartbeat_copies_allow_the_pending_relaunch_to_time_out(self) -> None:
        for tenths in range(1, 41):
            with self.subTest(cost=tenths / 10):
                self.setUp()
                began = self.pending_relaunch(after=0)

                def copy(options, timeout=60):
                    cost = tenths / 10
                    self.clock.advance(min(cost, timeout))
                    return dict(self.state) if cost <= timeout else None

                def cleanup(verdict, remainder):
                    self.assertEqual(self.watch.latch.read()["kind"], "possible")
                    return automation.ENDED

                with (
                    mock.patch.object(automation, "host_state", side_effect=copy),
                    mock.patch.object(self.watch, "end_all", side_effect=cleanup) as end,
                    mock.patch.object(automation, "launch_host") as launch,
                ):
                    self.assertEqual(
                        self.watch.replace(self.reason), automation.EXIT_NEEDS_APPROVAL
                    )
                elapsed = self.clock.monotonic() - began
                self.assertGreaterEqual(elapsed, automation.WATCH_RUNNER_WAIT)
                self.assertLessEqual(
                    elapsed, automation.WATCH_RUNNER_WAIT + 2 * automation.WATCH_READ_WAIT
                )
                end.assert_called_once()
                launch.assert_not_called()
                self.assert_lock_free()

    def test_one_unreadable_heartbeat_in_the_wait_is_no_news(self) -> None:
        began = self.pending_relaunch(after=0)

        def copy(options, timeout=60):
            if self.clock.monotonic() - began == 40:
                self.clock.advance(1.5)
                return None
            return dict(self.state)

        with mock.patch.object(automation, "host_state", side_effect=copy):
            self.check_relaunch_refusal(began, automation.WATCH_RUNNER_WAIT, "possible")

    def test_a_heartbeat_that_advances_in_the_last_poll_keeps_the_host(self) -> None:
        began = self.pending_relaunch(after=0)
        copies = []

        def copy(options, timeout=60):
            elapsed = self.clock.monotonic() - began
            state = dict(self.state)
            if elapsed >= 89:
                state["time"] += 1
            copies.append((elapsed, state["time"], timeout))
            return state

        with mock.patch.object(automation, "host_state", side_effect=copy):
            self.check_relaunch_left_alone(began, 90, automation.AGAIN)
        self.assertEqual(
            copies[-2:],
            [
                (88, self.state["time"], automation.WATCH_READ_WAIT),
                (90, self.state["time"] + 1, automation.WATCH_READ_WAIT),
            ],
        )

    def test_an_unreadable_final_recheck_keeps_the_same_runner_window_spent(self) -> None:
        began = self.pending_relaunch(after=0)
        final_copies = []

        def copy(options, timeout=60):
            elapsed = self.clock.monotonic() - began
            if timeout == automation.WATCH_READ_WAIT and elapsed >= automation.WATCH_RUNNER_WAIT:
                final_copies.append(elapsed)
                self.clock.advance(1)
                if len(final_copies) < 3:
                    return None
            return dict(self.state)

        def observe_again():
            for _ in range(3):
                self.clock.advance(3)
                reason = self.watch.observer.check()
            self.assertIsNotNone(reason)
            self.reason = reason
            return self.clock.monotonic()

        with mock.patch.object(automation, "host_state", side_effect=copy):
            self.check_relaunch_left_alone(began, 91, automation.AGAIN)
            self.check_relaunch_left_alone(observe_again(), 1, automation.AGAIN)
            self.check_relaunch_refusal(observe_again(), 1, "possible")
        self.assertEqual(final_copies, [90, 100, 110])

    def test_a_runner_seen_during_the_expiry_copy_gets_its_own_wait(self) -> None:
        began = self.pending_relaunch(after=0)
        self.log_after(PROMPT, seconds=101)

        def copy(options, timeout=60):
            if self.clock.monotonic() - began == 90:
                self.clock.advance(1)
                self.append_log(automation.RUNNER_UP_LINE)
            return dict(self.state)

        with mock.patch.object(automation, "host_state", side_effect=copy):
            self.check_relaunch_refusal(began, 101, "observed")

    def test_a_third_pending_relaunch_exhausts_the_follow_limit(self) -> None:
        began = self.pending_relaunch(automation.RUNNER_UP_LINE, after=12)
        self.log_after(automation.RUNNER_UP_LINE, seconds=24)
        with mock.patch.object(self.watch, "say", wraps=self.watch.say) as say:
            self.check_relaunch_refusal(began, 24, "possible")
        waits = [message for (message,), _ in say.call_args_list if "waiting up to" in message]
        self.assertEqual(len(waits), 2)

    def test_a_new_runner_does_not_erase_earlier_approval_failure(self) -> None:
        began = self.pending_relaunch(PROMPT, automation.RUNNER_UP_LINE, after=12)
        self.check_relaunch_refusal(began, 12, "observed")

    def test_a_heartbeat_that_resumes_during_a_silent_relaunch_ends_the_wait(self) -> None:
        began = self.pending_relaunch(after=0)
        self.clock.hooks.append(
            lambda clock: self.state.update(time=10001) if clock.monotonic() - began >= 2 else None
        )
        self.check_relaunch_left_alone(began, 2, automation.AGAIN)

    def test_a_stop_during_the_relaunch_wait_ends_and_starts_nothing(self) -> None:
        began = self.pending_relaunch(after=0)
        self.clock.hooks.append(
            lambda clock: self.watch.stop.set() if clock.monotonic() - began >= 10 else None
        )
        self.check_relaunch_left_alone(began, 10, 0)

    def test_a_relaunch_is_latched_before_cleanup_even_if_cleanup_crashes(self) -> None:
        with self.log.open("a") as stream:
            stream.write(automation.RUNNER_UP_LINE + "\n")

        def crash(verdict, remainder):
            self.assertEqual(self.watch.latch.read()["kind"], "possible")
            raise RuntimeError("interrupted after the durable latch")

        with (
            mock.patch.object(self.watch, "end_all", crash),
            mock.patch.object(automation, "launch_host") as launch,
        ):
            with self.assertRaises(RuntimeError):
                self.watch.replace(self.reason)
        launch.assert_not_called()
        self.assert_lock_free()
        successor = automation.Watch(self.options, clock=self.clock)
        self.assertEqual(successor.latch.read()["kind"], "possible")

    def test_a_relaunch_that_shows_initialized_only_during_cleanup_stays_recorded(self) -> None:
        # Rule (round 4): the relaunched runner's log was cut when the watch
        # looked (a risk, recorded before anything is ended), and the rest of
        # the pattern arrives while the host is ended. What was not known when
        # the risk was recorded does not undo it: the watch exits 4 and starts
        # nothing, as it would for a log that never said.
        with self.log.open("a") as stream:
            stream.write(automation.RUNNER_UP_LINE + "\n")

        def cleanup(verdict, remainder):
            self.assertEqual(self.watch.latch.read()["kind"], "possible")
            with self.log.open("a") as stream:
                stream.write(
                    "Restarting after unexpected exit, crash, or test timeout\n"
                    "\t Executed 0 tests, with 0 failures (0 unexpected)\n"
                )
            return automation.ENDED

        with (
            mock.patch.object(self.watch, "end_all", cleanup),
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(self.watch.replace(self.reason), 4)
        self.assertEqual(self.watch.latch.read()["kind"], "possible")
        launch.assert_not_called()
        self.assert_lock_free()

    def test_a_relaunch_that_initialized_is_replaced_without_a_latch(self) -> None:
        # Rule (round 4): the log shows the whole pattern, so the host is ended
        # and its replacement launched, with nothing recorded.
        with self.log.open("a") as stream:
            stream.write(
                automation.RUNNER_UP_LINE + "\n"
                "Restarting after unexpected exit, crash, or test timeout\n"
                "\t Executed 0 tests, with 0 failures (0 unexpected)\n"
            )
        launch = automation.Launch(mock.Mock(), self.log, "new-launch")
        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "launch_host", return_value=launch) as started,
            mock.patch.object(
                self.watch, "await_launch", return_value=("failed", "the one started host failed")
            ),
        ):
            self.assertEqual(self.watch.replace(self.reason), 5)
        self.assertEqual(started.call_count, 1)
        self.assertIsNone(self.watch.latch.read())
        self.assert_lock_free()

    def test_an_approval_line_that_appears_during_cleanup_is_latched(self) -> None:
        def cleanup(verdict, remainder):
            with self.log.open("a") as stream:
                stream.write(
                    "Failed to initialize for UI testing: Error Domain="
                    'com.apple.LocalAuthentication Code=-4 "localized"\n'
                )
            return automation.ENDED

        with (
            mock.patch.object(self.watch, "end_all", cleanup),
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(self.watch.replace(self.reason), 4)
        self.assertEqual(self.watch.latch.read()["kind"], "observed")
        launch.assert_not_called()
        self.assert_lock_free()

    def test_the_launch_lock_is_released_before_the_wait_for_a_published_host(self) -> None:
        launch = automation.Launch(mock.Mock(), self.log, "new-launch")

        def await_launch(value):
            self.assertIs(value, launch)
            self.assert_lock_free()
            return ("failed", "the one started host failed")

        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "launch_host", return_value=launch) as started,
            mock.patch.object(self.watch, "await_launch", await_launch),
        ):
            self.assertEqual(self.watch.replace(self.reason), 5)
        self.assertEqual(started.call_count, 1)
        self.assert_lock_free()

    def start_again(self, outcomes, device="answers", records=None):
        """`replace` with launches that each end as `outcomes` say; `device`
        is what the wait for the device returns, run with the lock checked
        free. The launches started, and what the watch returned."""
        launches = [
            automation.Launch(mock.Mock(), self.log, f"launch-{number}")
            for number in range(len(outcomes))
        ]
        waits = []

        def await_device(detail):
            self.assert_lock_free()
            waits.append(detail)
            if records is not None:
                records()
            return None if device == "answers" else device

        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "launch_host", side_effect=launches) as started,
            mock.patch.object(self.watch, "await_launch", side_effect=outcomes),
            mock.patch.object(self.watch, "await_device", await_device),
        ):
            result = self.watch.replace(self.reason)
        self.assert_lock_free()
        return result, started.call_count, waits

    def test_a_start_that_ended_with_the_device_gone_is_started_again_after_it_answers(
        self,
    ) -> None:
        # Rule: the second start is made after the wait for the device, and the
        # wait is made with the launch lock free.
        result, started, waits = self.start_again(
            [("retry", "the tunnel dropped"), ("failed", "the second start failed")]
        )
        self.assertEqual((result, started), (5, 2))
        self.assertEqual(waits, ["the tunnel dropped"])
        self.assertIn("the second start failed", self.watch.record.data["detail"])

    def test_the_starts_after_a_lost_device_end_at_the_attempt_bound(self) -> None:
        result, started, waits = self.start_again([("retry", "lost")] * automation.WATCH_ATTEMPTS)
        self.assertEqual((result, started), (5, automation.WATCH_ATTEMPTS))
        self.assertEqual(len(waits), automation.WATCH_ATTEMPTS - 1)
        self.assertEqual(self.watch.record.data["state"], automation.START_FAILED)
        self.assertIn("did not succeed", self.watch.record.data["detail"])

    def test_a_device_that_does_not_answer_or_a_stop_ends_the_waiting(self) -> None:
        result, started, _ = self.start_again([("retry", "lost")] * 2, "timeout")
        self.assertEqual((result, started), (5, 1))
        self.assertEqual(self.watch.record.data["state"], automation.START_FAILED)
        self.assertIn("did not answer within", self.watch.record.data["detail"])
        result, started, _ = self.start_again([("retry", "lost")] * 2, "stopped")
        self.assertEqual((result, started), (0, 1))

    def test_a_start_is_not_made_again_over_what_changed_while_the_watch_waited(self) -> None:
        # Rule: the launch lock was free during the wait. A start published
        # meanwhile is another launch's host: the watch looks again. An
        # approval latched meanwhile is the owner's: exit 4. Neither starts a
        # host.
        def published():
            self.record["nonce"] = "another-launch"

        result, started, _ = self.start_again([("retry", "lost")] * 2, records=published)
        self.assertEqual((result, started), (automation.AGAIN, 1))
        self.record["nonce"] = "same-launch"

        def latched():
            self.watch.latch.set("observed", "n" * 32, self.log, "the approval was not given")

        result, started, _ = self.start_again([("retry", "lost")] * 2, records=latched)
        self.assertEqual((result, started), (4, 1))

    def test_a_start_is_not_made_beside_a_host_the_watch_did_not_retire(self) -> None:
        # Rule (R2): under the lock, before a second start, the device's own
        # heartbeat is read. One that names a host outside the hosts this watch
        # retired (the one that died, the last launch, the attempts it made)
        # is a host another start made: no launch, and the watch looks again.
        def foreign():
            self.state = dict(self.state, nonce="manual-host", time=10_500)

        result, started, _ = self.start_again([("retry", "lost")] * 2, records=foreign)
        self.assertEqual((result, started), (automation.AGAIN, 1))
        self.assertIsNone(self.watch.observer.beat)
        # What the heartbeat shows of the hosts the watch retired is no reason
        # not to start (a heartbeat that cannot be read at all is another
        # matter: it is not permission either).
        self.state = dict(self.state, nonce="same-launch", time=10_000)

        def attempt():
            self.state = dict(self.state, nonce="launch-0", time=10_600)

        result, started, _ = self.start_again(
            [("retry", "lost"), ("failed", "no")], records=attempt
        )
        self.assertEqual((result, started), (5, 2))

    def test_a_host_the_reconnect_read_shows_is_followed_not_started_beside(self) -> None:
        # Rule (R2): the read that tells the watch the device answers may show
        # the heartbeat of a host another start made while it waited. The watch
        # goes back to observing it, whatever its later checks would say: the
        # check before the second start is not even made.
        reads = []

        def read(options, timeout=60):
            reads.append(1)
            if len(reads) == 1:
                return dict(self.state)  # the verdict's host, checked under the lock
            if len(reads) == 2:
                return dict(self.state, nonce="manual-host", time=10_500)
            return None  # a check that would fail

        launches = [
            automation.Launch(mock.Mock(), self.log, f"launch-{number}") for number in range(2)
        ]
        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "host_state", read),
            mock.patch.object(automation, "launch_host", side_effect=launches) as started,
            mock.patch.object(self.watch, "await_launch", side_effect=[("retry", "lost")] * 2),
        ):
            result = self.watch.replace(self.reason)
        self.assertEqual((result, started.call_count), (automation.AGAIN, 1))
        self.assertIsNone(self.watch.observer.beat)

    def test_a_heartbeat_the_second_copy_returns_is_checked_like_the_first(self) -> None:
        # Rule (R2): the check before a second start reads the heartbeat; when
        # that copy fails and the second copy of the file works, what the second
        # copy holds is the device's answer. A manual host's heartbeat in it is
        # a host the watch did not retire: no launch, and the watch looks again.
        manual = dict(self.state, nonce="manual-host", time=10_500)
        copies = []

        def devicectl(args, device, timeout=60):
            copies.append(args)
            Path(args[args.index("--destination") + 1]).write_text(json.dumps(manual))
            return 0, ""

        answers = iter([dict(self.state)])
        with (
            mock.patch.object(
                automation, "host_state", lambda *args, **kwargs: next(answers, None)
            ),
            mock.patch.object(automation, "second_read", REAL_SECOND_READ),
            mock.patch.object(automation, "devicectl", devicectl),
        ):
            result, started, _ = self.start_again([("retry", "lost")] * automation.WATCH_ATTEMPTS)
        self.assertEqual(len(copies), 1)
        self.assertEqual((result, started), (automation.AGAIN, 1))
        self.assertIsNone(self.watch.observer.beat)

    def test_a_heartbeat_that_cannot_be_verified_is_not_permission_to_start(self) -> None:
        # Rule (R2): before the second start the device's heartbeat is read. A
        # read that fails (the tunnel dropped again) says nothing of whether
        # another host serves, so it starts nothing: the watch waits for the
        # device again, within its attempts. A device that answers that the
        # heartbeat is not there is a confirmed absence, and the start is made.
        answers = iter([dict(self.state)])
        with mock.patch.object(
            automation, "host_state", lambda *args, **kwargs: next(answers, None)
        ):
            result, started, waits = self.start_again([("retry", "lost")] * 4)
        self.assertEqual((result, started), (5, 1))
        self.assertEqual(len(waits), automation.WATCH_ATTEMPTS - 1)
        self.assertEqual(self.watch.record.data["state"], automation.START_FAILED)
        answers = iter([dict(self.state)])
        with (
            mock.patch.object(
                automation, "host_state", lambda *args, **kwargs: next(answers, None)
            ),
            mock.patch.object(automation, "second_read", lambda *args, **kwargs: (True, None)),
        ):
            result, started, _ = self.start_again([("retry", "lost"), ("failed", "no")])
        self.assertEqual((result, started), (5, 2))

    def test_a_refused_start_is_tried_again_after_the_backoff_alone(self) -> None:
        # Rule (R3): a start refused before anything began (the report store
        # has no room, the device is not there) shares the attempt bound and
        # waits only the bounded backoff: it does not wait for the device to
        # answer, so a connected device with no heartbeat to read is no reason
        # to give up.
        waits = []

        def await_device(detail):
            waits.append(detail)

        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(
                automation, "launch_host", side_effect=automation.LaunchRefused("no room")
            ) as started,
            mock.patch.object(self.watch, "await_device", await_device),
        ):
            began = self.clock.monotonic()
            self.assertEqual(self.watch.replace(self.reason), 5)
        self.assertEqual(started.call_count, automation.WATCH_ATTEMPTS)
        self.assertEqual(waits, [])
        self.assertGreaterEqual(self.clock.monotonic() - began, sum(automation.WATCH_BACKOFF))
        self.assertIn("no room", self.watch.record.data["detail"])
        self.assertIn("were refused", self.watch.record.data["detail"])

    def test_the_wait_for_the_device_is_a_hard_bound(self) -> None:
        reads = []

        def unreadable(options, timeout=60):
            reads.append(timeout)

        with (
            mock.patch.object(automation, "host_state", unreadable),
            mock.patch.object(automation, "WATCH_RECONNECT_WAIT", 5),
            mock.patch.object(automation, "WATCH_RECONNECT_POLL", 1),
        ):
            began = self.clock.monotonic()
            self.assertEqual(self.watch.await_device("lost"), "timeout")
        waited = self.clock.monotonic() - began
        self.assertGreaterEqual(waited, 5)
        self.assertLessEqual(waited, 5 + 1)
        # No read after the first may outlast what is left of the bound.
        self.assertTrue(len(reads) > 1 and all(timeout <= 5 for timeout in reads[1:]), reads)
        self.assertEqual(self.watch.record.data["state"], automation.RESTARTING)
        self.assertIn("waiting for device connection", self.watch.record.data["detail"])
        answers = iter([None, None, None, dict(self.state)])
        with mock.patch.object(automation, "host_state", lambda options, timeout=60: next(answers)):
            self.assertIsNone(self.watch.await_device("lost"))
        # A device that answers at once costs no wait at all.
        before = self.clock.monotonic()
        self.assertIsNone(self.watch.await_device("lost"))
        self.assertEqual(self.clock.monotonic(), before)
        stopped = threading.Event()
        stopped.set()
        self.watch.stop = stopped
        with mock.patch.object(automation, "host_state", return_value=None):
            self.assertEqual(self.watch.await_device("lost"), "stopped")

    def waited_for_the_device(self, answer_after=None):
        """`await_device` against reads that each take as long as they are
        allowed, and answer only from `answer_after` seconds on (never, for
        None). The result, the seconds it took and the reads made."""
        began = self.clock.monotonic()
        reads = []

        def read(options, timeout=60):
            reads.append((self.clock.monotonic() - began, timeout))
            started = self.clock.monotonic() - began
            self.clock.advance(timeout)
            if answer_after is not None and started >= answer_after:
                return dict(self.state)
            return None

        with mock.patch.object(automation, "host_state", read):
            result = self.watch.await_device("the tunnel dropped")
        return result, self.clock.monotonic() - began, reads

    def test_the_wait_for_the_device_ends_at_its_deadline_whatever_the_reads_take(self) -> None:
        # Rule (R4): the deadline starts before the first read and covers the
        # reads and the sleeps. A device that never answers ends the wait at
        # WATCH_RECONNECT_WAIT (and a read that began just before it by no more
        # than that read's own time), not a read or two later.
        result, took, reads = self.waited_for_the_device()
        self.assertEqual(result, "timeout")
        self.assertLessEqual(took, automation.WATCH_RECONNECT_WAIT + 1)
        self.assertGreaterEqual(took, automation.WATCH_RECONNECT_WAIT)
        for began, timeout in reads:
            self.assertLessEqual(timeout, automation.WATCH_READ_WAIT)
            self.assertLessEqual(began + timeout, automation.WATCH_RECONNECT_WAIT + 1, reads[-3:])

    def test_a_reply_after_the_deadline_is_not_an_answer(self) -> None:
        # Rule (R4): a device that answers late has not answered in time; the
        # watch ends with start-failed, as for one that never answers.
        # The reads begin 25 s apart; the one that begins at 175 s is given
        # what is left (5 s) and ends at the deadline, with its answer.
        result, took, _ = self.waited_for_the_device(answer_after=160)
        self.assertEqual(result, "timeout")
        self.assertLessEqual(took, automation.WATCH_RECONNECT_WAIT + 1)
        result, took, _ = self.waited_for_the_device(answer_after=30)
        self.assertIsNone(result)
        self.assertLess(took, automation.WATCH_RECONNECT_WAIT)

    def test_a_stop_during_the_launch_ends_the_watch_without_another_read(self) -> None:
        # Rule (R4): SIGTERM arrives as the launch wait's read of the device
        # blocks. No read is started after it (not by the launch's ending, not
        # by the wait for the device), and no read is long: `end_watch` gives
        # the watch 90 s to end.
        self.watch.record.update(state=automation.RESTARTING)
        process = mock.Mock()
        process.poll.return_value = 1
        launch = automation.Launch(process, self.log, "replacement")
        self.log.write_text("")
        reads = []

        def read(options, timeout=60):
            reads.append((self.watch.stop.is_set(), timeout))
            if len(reads) == 1:
                return dict(self.state)  # the old host, its death confirmed
            self.watch.stop.set()
            self.clock.advance(timeout)
            return None

        began = self.clock.monotonic()
        with (
            mock.patch.object(automation, "host_state", read),
            mock.patch.object(automation, "launch_host", return_value=launch),
            mock.patch.object(automation, "end_host", return_value=automation.ENDED),
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
        ):
            result = self.watch.replace(self.reason)
        self.assertEqual(result, 0)
        self.assertLess(self.clock.monotonic() - began, automation.WATCH_END_WAIT / 2)
        self.assertEqual([stopped for stopped, _ in reads[1:]], [False], reads)
        self.assertTrue(
            all(timeout <= automation.WATCH_READ_WAIT for _, timeout in reads[1:]), reads
        )

    def overdue(self, test_start):
        """`replace` of a launch whose runner came up and never serves, with
        the first runner's test-start line `already` in the log, or arriving
        (`during`) while the launch is ended. The exit code and the watch
        record."""
        log = Path(self.tmp.name) / "replacement.log"
        log.write_text(
            automation.RUNNER_UP_LINE
            + "\n"
            + (automation.TEST_STARTED_LINE + "\n" if test_start == "already" else "")
        )
        process = mock.Mock()
        process.poll.return_value = None
        launch = automation.Launch(process, log, "new")

        def end(*args, **kwargs):
            if test_start == "during":
                with log.open("a") as stream:
                    print(automation.TEST_STARTED_LINE, file=stream)
            return automation.ENDED

        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "launch_host", return_value=launch),
            mock.patch.object(automation, "end_host", end),
        ):
            code = self.watch.replace(self.reason)
        return code, self.watch.record.data

    def test_a_started_test_whose_heartbeat_never_advanced_is_not_a_runner_that_never_came_up(
        self,
    ) -> None:
        # Rule (R6): the runner came up and its test started: nothing was asked
        # of the device, so start-failed with no latch, and the record says what
        # happened, not that the runner never came up.
        code, record = self.overdue("already")
        self.assertEqual(code, 5)
        self.assertEqual(record["state"], automation.START_FAILED)
        self.assertIsNone(self.watch.latch.read())
        self.assertIn("heartbeat did not advance", record["detail"])
        self.assertNotIn("did not come up", record["detail"])

    def test_a_risk_latched_before_the_test_started_is_honoured_in_the_exit(self) -> None:
        # Rule (R6): the first scan finds a runner that said nothing and
        # latches "possible"; the test's start line arrives while the launch is
        # ended. What was latched stands (the record blocks the next watch), so
        # the replacement returns the approval signal and the watch parks.
        code, record = self.overdue("during")
        self.assertEqual(code, automation.EXIT_NEEDS_APPROVAL)
        self.assertEqual(record["state"], automation.NEEDS_APPROVAL)
        self.assertEqual(self.watch.latch.read()["kind"], "possible")

    def copies_while_waiting_for_the_device(self, stop_from=None):
        """`await_device` against a device whose every copy takes as long as it
        is allowed and fails (the fallback copy of "no heartbeat" included).
        With `stop_from`, the watch is told to end during the first primary copy
        that begins at or after that many seconds. The result, and each copy as
        (kind, seconds from the start at which it began, its timeout)."""
        began = self.clock.monotonic()
        copies = []

        def primary(options, timeout=60):
            at = self.clock.monotonic() - began
            copies.append(("heartbeat", at, timeout))
            if stop_from is not None and at >= stop_from:
                self.watch.stop.set()
            self.clock.advance(timeout)
            return None

        def fallback(options, timeout=60):
            copies.append(("fallback", self.clock.monotonic() - began, timeout))
            self.clock.advance(timeout)
            return False, None

        with (
            mock.patch.object(automation, "host_state", primary),
            mock.patch.object(automation, "second_read", fallback),
        ):
            result = self.watch.await_device("the tunnel dropped")
        return result, copies

    def test_no_copy_begins_at_or_after_the_reconnect_deadline(self) -> None:
        # Rule (R4): the fallback copy that asks whether the file is simply not
        # there is made inside the same budget as the copy before it. A budget
        # the first copy used up leaves none for it, and it is not given a second
        # more.
        result, copies = self.copies_while_waiting_for_the_device()
        self.assertEqual(result, "timeout")
        for kind, at, timeout in copies:
            self.assertLess(at, automation.WATCH_RECONNECT_WAIT, (kind, at, timeout))
            self.assertLessEqual(
                at + timeout, automation.WATCH_RECONNECT_WAIT + 1e-6, (kind, at, timeout)
            )

    def test_a_stop_during_the_last_copy_is_a_stop_not_a_timeout(self) -> None:
        result, copies = self.copies_while_waiting_for_the_device(stop_from=170)
        self.assertEqual(result, "stopped")
        stopped_at = [at for kind, at, _ in copies if kind == "heartbeat"][-1]
        # No copy of any kind begins after the stop.
        self.assertEqual(
            [
                kind
                for kind, at, _ in copies
                if at > stopped_at or (at == stopped_at and kind == "fallback")
            ],
            [],
            copies[-3:],
        )

    def test_a_stop_during_the_check_before_a_second_start_starts_nothing(self) -> None:
        # Rule (R4): the check before a second start reads the device; a stop
        # that arrives during that read ends the watch there: no start, and
        # nothing begun after it that could take longer than `stop --force`
        # waits.
        reads = []

        def read(options, timeout=60):
            reads.append(self.watch.stop.is_set())
            if len(reads) == 1:
                return dict(self.state)  # the verdict's host, checked under the lock
            self.watch.stop.set()
            self.clock.advance(timeout)
            return dict(self.state)

        launches = [
            automation.Launch(mock.Mock(), self.log, f"launch-{number}") for number in range(2)
        ]
        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "host_state", read),
            mock.patch.object(automation, "launch_host", side_effect=launches) as started,
            mock.patch.object(self.watch, "await_device", lambda detail: None),
            mock.patch.object(self.watch, "await_launch", side_effect=[("retry", "lost")] * 2),
        ):
            began = self.clock.monotonic()
            result = self.watch.replace(self.reason)
        self.assertEqual((result, started.call_count), (0, 1))
        self.assertLess(self.clock.monotonic() - began, automation.WATCH_END_WAIT / 2)
        self.assertEqual(self.watch.record.data["state"], automation.STOPPED)

    def replaced(self, **launching):
        """What `replace` says of the host that stopped, and the launches it
        made, with a start that `launching` shapes."""
        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "launch_host", **launching) as started,
            mock.patch.object(self.watch, "await_device", lambda detail: None),
        ):
            return self.watch.replace(self.reason), started

    def test_a_store_short_at_a_replacement_ends_the_watch_and_is_not_retried(self) -> None:
        # Rule: nothing was started or moved, and the store does not change by
        # waiting. The watch records it and ends with the status every tool
        # gives that refusal, as it does for a state that needs a person; it
        # does not make the bounded attempts a missing device gets.
        refusal = automation.LaunchRefused("the store is short", reports_short=True)
        result, started = self.replaced(side_effect=refusal)
        self.assertEqual(result, automation.ios_device_reports.EXIT_REPORTS_SHORT)
        self.assertEqual(started.call_count, 1)
        self.assertEqual(self.watch.record.data["state"], automation.REPORTS_SHORT)
        self.assertIn("the store is short", self.watch.record.data["detail"])
        self.assertIn("(exit status 10)", self.watch.record.data["detail"])
        # The status is not one the watch already ends with for something else.
        taken = {
            automation.EXIT_FAILED,
            automation.EXIT_NO_HOST,
            automation.EXIT_NEEDS_APPROVAL,
            automation.EXIT_WATCH_GAVE_UP,
            automation.EXIT_WATCH_LOCKED,
            automation.EXIT_WATCH_CANNOT_OBSERVE,
            automation.EXIT_WATCH_REMAINDER,
            automation.EXIT_WATCH_STUCK,
        }
        self.assertNotIn(result, taken)

    def test_a_supervisor_that_refused_for_want_of_slots_ends_the_watch_the_same_way(self) -> None:
        launch = automation.Launch(mock.Mock(), self.log, "new-launch")
        with (
            mock.patch.object(self.watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(automation, "launch_host", return_value=launch) as started,
            mock.patch.object(
                self.watch, "await_launch", return_value=("reports", "refused (exit status 10)")
            ),
        ):
            result = self.watch.replace(self.reason)
        self.assertEqual(result, automation.ios_device_reports.EXIT_REPORTS_SHORT)
        self.assertEqual(started.call_count, 1)
        self.assertEqual(self.watch.record.data["state"], automation.REPORTS_SHORT)

    def test_finish_tells_a_supervisor_that_refused_for_want_of_slots_apart(self) -> None:
        log = Path(self.tmp.name) / "launch.log"
        log.write_text("the supervisor said it\n")
        for status, kind in (
            (automation.ios_device_reports.EXIT_REPORTS_SHORT, "reports"),
            (1, "failed"),
            (70, "failed"),
        ):
            with self.subTest(status=status):
                launch = automation.Launch(mock.Mock(returncode=status), log, "new-launch")
                with (
                    mock.patch.object(automation, "end_host", return_value=automation.ENDED),
                    mock.patch.object(automation, "host_state", return_value=dict(self.state)),
                ):
                    outcome = self.watch.finish(launch, automation.LogScan(log), "exited")
                self.assertEqual(outcome[0], kind)

    def finished(self, lines, unreadable=False, device_answers=True):
        """What `finish` says of a launch whose xcodebuild exited, with a log of
        `lines`."""
        log = Path(self.tmp.name) / "launch.log"
        text = "\n".join(lines) + "\n"
        log.write_text(text)
        launch = automation.Launch(mock.Mock(), log, "new-launch")
        with (
            mock.patch.object(automation, "end_host", return_value=automation.ENDED),
            mock.patch.object(
                automation,
                "host_state",
                return_value=(dict(self.state) if device_answers else None),
            ),
        ):
            return self.watch.finish(launch, automation.LogScan(log), "exited", unreadable)

    LOST = [
        line.replace("{stamp}", "2026-11-19 18:41:25.158").replace("{pid}", "123")
        for line in LOST_BLOCK
    ]
    UP = (
        "2026-11-19 18:44:44.641673+0900 KernariumAutomation-Runner[1:2] [Default] Running tests..."
    )
    STARTED = "Test Case '-[KernariumAutomation.AutomationHost testServe]' started."

    def test_a_launch_that_asked_nothing_and_lost_the_device_is_told_to_retry(self) -> None:
        # Rule: no runner came up, or the test that serves started: nothing
        # was asked of the device that is unanswered. With the connection lost
        # (or a read that failed, or a device that does not answer now) it is
        # started again; with none of those it is a plain failure.
        self.assertEqual(self.finished(self.LOST)[0], "retry")
        self.assertEqual(self.finished([self.UP, self.STARTED, *self.LOST])[0], "retry")
        self.assertEqual(self.finished(["xcodebuild: error"], unreadable=True)[0], "retry")
        self.assertEqual(self.finished(["xcodebuild: error"], device_answers=False)[0], "retry")
        self.assertEqual(self.finished(["xcodebuild: error"])[0], "failed")
        self.assertEqual(self.finished([self.UP, self.STARTED])[0], "failed")
        self.assertIsNone(self.watch.latch.read())

    def test_a_runner_up_before_the_test_started_and_the_device_lost_is_the_owners(self) -> None:
        # The safety control: whatever else is true, a runner that came up and
        # whose test never started may have asked for an approval.
        for unreadable in (False, True):
            outcome = self.finished(
                [self.UP, *self.LOST], unreadable=unreadable, device_answers=not unreadable
            )
            self.assertEqual(outcome[0], "approval")
            self.assertEqual(self.watch.latch.read()["kind"], "possible")
            self.watch.latch.clear()

    def await_replacement(self, beats, dead_from, gap=None):
        """`await_launch` of a replacement whose heartbeat reads are `beats`
        (None is a read that fails), in order; its supervisor has ended once
        read number `dead_from` was made. `gap` is "sleep" to have the Mac
        sleep after the first read. Returns the outcome and the reads made."""
        process = mock.Mock()
        launch = automation.Launch(process, self.log, "replacement")
        self.log.write_text(automation.RUNNER_UP_LINE + "\n" + automation.TEST_STARTED_LINE + "\n")
        reads = []

        def read(*args, **kwargs):
            reads.append(1)
            beat = beats[min(len(reads), len(beats)) - 1]
            return None if beat is None else dict(self.state, nonce=launch.nonce, time=beat)

        process.poll.side_effect = lambda: 1 if len(reads) >= dead_from else None
        hook = (
            (lambda clock: clock.suspend(3600) if len(reads) == 1 else None)
            if gap == "sleep"
            else None
        )
        if hook:
            self.clock.hooks.append(hook)
        try:
            with (
                mock.patch.object(automation, "host_state", read),
                mock.patch.object(automation, "end_host", return_value=automation.ENDED),
            ):
                return self.watch.await_launch(launch), len(reads)
        finally:
            if hook:
                self.clock.hooks.remove(hook)

    def test_a_replacements_first_beat_after_a_gap_is_not_a_host_that_serves(self) -> None:
        # Rule (R1): after a read that failed, or a sleep of the Mac, the next
        # beat read says nothing of whether the host beats now: it may be the
        # last one a dead host wrote. The host serves only when a read after
        # that one advances, and its supervisor has not ended.
        for gap, beats in (("copy failed", [10, None, 11]), ("sleep", [10, 11])):
            with self.subTest(gap):
                outcome, _ = self.await_replacement(
                    beats, dead_from=len(beats), gap="sleep" if gap == "sleep" else None
                )
                self.assertNotEqual(outcome[0], "served", gap)

    def test_a_replacement_that_beats_on_after_a_gap_serves_at_the_second_read(self) -> None:
        for gap, beats in (("copy failed", [10, None, 11, 12]), ("sleep", [10, 11, 12])):
            with self.subTest(gap):
                outcome, reads = self.await_replacement(
                    beats, dead_from=99, gap="sleep" if gap == "sleep" else None
                )
                self.assertEqual(outcome[0], "served", gap)
                self.assertEqual(reads, len(beats))

    def test_a_replacement_whose_supervisor_ended_is_not_a_host_that_serves(self) -> None:
        # Rule (R1): its supervisor ends only with xcodebuild, so a beat read
        # with no supervisor left is not proof of a host.
        outcome, _ = self.await_replacement([10, 11], dead_from=2)
        self.assertNotEqual(outcome[0], "served")

    def await_with_a_copy_that_spans_a_sleep(self, beats_after):
        """`await_launch` of a replacement whose first copy of the heartbeat
        (beat 10) is taken before the Mac sleeps and returns after it; the later
        reads show `beats_after`, one each, the last repeating. Its supervisor
        runs. The outcome and the reads made."""
        process = mock.Mock()
        process.poll.return_value = None
        launch = automation.Launch(process, self.log, "replacement")
        self.log.write_text(automation.RUNNER_UP_LINE + "\n" + automation.TEST_STARTED_LINE + "\n")
        reads = []

        def read(*args, **kwargs):
            if not reads:
                self.clock.suspend(3600)
                beat = 10
            else:
                beat = beats_after[min(len(reads), len(beats_after)) - 1]
            reads.append(beat)
            return dict(self.state, nonce=launch.nonce, time=beat)

        with (
            mock.patch.object(automation, "host_state", read),
            mock.patch.object(automation, "end_host", return_value=automation.ENDED),
        ):
            return self.watch.await_launch(launch), reads

    def test_a_copy_that_spans_a_sleep_is_not_kept_as_a_first_beat(self) -> None:
        # Rule (R1): a copy begun before a sleep and finished after it can hold
        # what the host wrote before the sleep. It is thrown away, and the next
        # read is the first one: the host died in its sleep after writing beat
        # 11, its supervisor is still up, and the frozen beat 11 is not served.
        outcome, reads = self.await_with_a_copy_that_spans_a_sleep([11])
        self.assertNotEqual(outcome[0], "served", reads[:8])

    def test_a_host_that_beats_on_after_a_copy_that_spanned_a_sleep_is_served(self) -> None:
        outcome, reads = self.await_with_a_copy_that_spans_a_sleep([11, 12])
        self.assertEqual(outcome[0], "served")
        self.assertEqual(reads, [10, 11, 12])

    def watch_over_a_copy_that_spans_a_sleep(self, beats_after):
        """A watch whose first copy of the heartbeat
        (beat 10) is begun before the Mac sleeps and returns after it; the
        later copies show `beats_after`, one each, the last repeating. It is
        stopped after its reads. The reads made."""
        watch = self.watch
        reads = []

        def read(*args, **kwargs):
            if not reads:
                self.clock.suspend(3600)
                beat = 10
            else:
                beat = beats_after[min(len(reads), len(beats_after)) - 1]
            reads.append(beat)
            return dict(self.state, time=beat)

        hook = lambda clock: watch.stop.set() if len(reads) > len(beats_after) else None
        self.clock.hooks.append(hook)
        try:
            with mock.patch.object(automation, "host_state", read):
                watch.run()
        finally:
            self.clock.hooks.remove(hook)
        return reads

    def test_the_observer_discards_a_copy_that_spans_a_sleep(self) -> None:
        # Rule (R1): a copy begun before a sleep and finished after it can hold
        # what the host wrote before; the host wrote its last beat, 11, during
        # the sleep and died. The copy is thrown away, the next read is the
        # first one, and the frozen beat 11 after it is no progress: the host is
        # not adopted and no heartbeat progress is recorded.
        self.watch_over_a_copy_that_spans_a_sleep([11])
        self.assertNotIn("alive_at", self.watch.record.data)
        self.assertFalse(self.watch.adopted)

    def test_a_host_that_beats_on_after_a_copy_that_spanned_a_sleep_is_adopted(self) -> None:
        self.watch_over_a_copy_that_spans_a_sleep([11, 12])
        self.assertTrue(self.watch.adopted)
        self.assertIn("alive_at", self.watch.record.data)
        self.assertIsNone(self.watch.latch.read())

    def test_a_copy_begun_after_a_sleep_in_the_process_lookup_is_a_fresh_baseline(self) -> None:
        # Rule (R1): the sleep fell before the copy began, so the copy is of the
        # host now. It is kept as the first read: the next read that advances
        # is progress.
        observer = self.watch.observer
        observer.on_progress = self.watch.progress

        def gone():
            self.clock.suspend(3600)
            return True

        self.state["time"] += 1
        with mock.patch.object(observer, "supervisor_gone", gone):
            observer.check()
        self.assertNotIn("alive_at", self.watch.record.data)
        self.state["time"] += 1
        self.clock.advance(6)
        with mock.patch.object(observer, "supervisor_gone", lambda: True):
            observer.check()
        self.assertIn("alive_at", self.watch.record.data)

    def test_a_sleep_during_the_process_lookup_makes_the_next_beat_no_progress(self) -> None:
        # Rule (R1): the observer's turn looks at the host's processes and then
        # copies its heartbeat; a sleep anywhere from the lookup through the copy
        # makes that copy a first read, not progress. The runner died in the
        # sleep after writing one more beat.
        observer = self.watch.observer
        observer.on_progress = self.watch.progress

        def gone():
            self.clock.suspend(3600)
            return True

        self.state["time"] += 1
        with mock.patch.object(observer, "supervisor_gone", gone):
            observer.check()
        self.assertNotIn("alive_at", self.watch.record.data)
        self.state["time"] += 1
        self.clock.advance(6)
        with mock.patch.object(observer, "supervisor_gone", lambda: True):
            observer.check()
        self.assertIn("alive_at", self.watch.record.data)

    def following(self, gap):
        """A watch that follows host A while host
        B's beats are read: A1, B10, then `gap`, then B11. The watch is stopped
        after the reads. Whether it adopted B, and published progress."""
        watch = self.watch
        states = [dict(self.state, nonce="A", time=1), dict(self.state, nonce="B", time=10)]
        if gap == "copy failed":
            states.append(None)
        states.append(dict(self.state, nonce="B", time=11))

        def tick(clock):
            if not states:
                watch.stop.set()
            elif gap == "sleep" and len(states) == 1:
                clock.suspend(3600)

        self.clock.hooks.append(tick)
        try:
            with mock.patch.object(automation, "host_state", lambda *args, **kwargs: states.pop(0)):
                watch.run()
        finally:
            self.clock.hooks.remove(tick)
        return watch

    def test_another_hosts_beat_after_a_gap_is_not_followed_or_published(self) -> None:
        # Rule (R1): the host another start made is followed once its beat
        # advances between two reads with no gap between them. A read that
        # failed or a sleep in between starts that count again: nothing is
        # adopted and no heartbeat progress is recorded.
        for gap in ("copy failed", "sleep"):
            with self.subTest(gap):
                watch = self.following(gap)
                self.assertNotEqual(watch.record.data.get("host"), "B")
                self.assertNotIn("alive_at", watch.record.data)

    def test_another_hosts_beat_that_advances_with_no_gap_is_followed(self) -> None:
        watch = self.watch
        states = [
            dict(self.state, nonce="A", time=1),
            dict(self.state, nonce="B", time=10),
            dict(self.state, nonce="B", time=11),
        ]
        self.clock.hooks.append(lambda clock: watch.stop.set() if not states else None)
        with mock.patch.object(automation, "host_state", lambda *args, **kwargs: states.pop(0)):
            watch.run()
        self.assertEqual(watch.record.data.get("host"), "B")

    def test_an_unreadable_recheck_under_the_lock_is_a_gap_in_what_was_seen(self) -> None:
        # Rule (R1): the verdict was dropped because the heartbeat could not be
        # read under the launch lock. The next read, which may show the last
        # beat a dead host wrote, is not progress.
        observer = self.watch.observer
        observer.on_progress = self.watch.progress
        with mock.patch.object(automation, "host_state", return_value=None):
            self.assertEqual(self.watch.replace(self.reason), automation.AGAIN)
        self.state["time"] += 1
        self.clock.advance(6)
        observer.check()
        self.assertNotIn("alive_at", self.watch.record.data)
        self.state["time"] += 1
        self.clock.advance(6)
        observer.check()
        self.assertIn("alive_at", self.watch.record.data)

    def test_a_sleep_during_a_read_makes_its_beat_no_progress(self) -> None:
        # Rule (R1): the copy of the heartbeat may have been taken before the
        # sleep or after it; either way it is a first read, not an advance.
        observer = self.watch.observer
        observer.on_progress = self.watch.progress

        def read(*args, **kwargs):
            self.clock.suspend(3600)
            return dict(self.state, time=self.state["time"] + 1)

        with mock.patch.object(automation, "host_state", read):
            observer.check()
        self.assertNotIn("alive_at", self.watch.record.data)

    def test_a_finished_snapshot_followed_only_by_failed_reads_ends_unknown(self) -> None:
        # Rule (R3, the reviewer's final probe): one snapshot that says the host
        # finished, then reads that all fail. The verdict it gave is cached and
        # every turn of the loop drops it for want of a fresh read, but the
        # bound on how long the heartbeat may stay unreadable applies all the
        # same: the watch ends with the cannot-observe status, and nothing was
        # ended or started.
        watch = automation.Watch(self.options, clock=self.clock)
        first = [dict(self.state, finished=True)]
        limit = self.clock.monotonic() + automation.WATCH_UNKNOWN_LIMIT + 20
        # (the bound of the probe stops a watch that does not end by itself)
        self.clock.hooks.append(
            lambda clock: watch.stop.set() if clock.monotonic() > limit + 600 else None
        )
        with (
            mock.patch.object(
                automation, "host_state", lambda *args, **kwargs: first.pop() if first else None
            ),
            mock.patch.object(automation, "end_host") as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            result = watch.run()
        self.assertEqual(result, automation.EXIT_WATCH_CANNOT_OBSERVE)
        self.assertEqual(watch.record.data.get("state"), automation.CANNOT_OBSERVE)
        self.assertLess(self.clock.monotonic(), limit + 600)
        end.assert_not_called()
        launch.assert_not_called()
        self.assert_lock_free()

    def blind_after(
        self,
        answered: float,
        first=None,
        cost: float = 0.0,
        lookup=None,
        suspend=None,
        finish: bool = False,
    ):
        """A watch that follows the host while the device answers for
        `answered` s (the beat advances) and not at all after it, run until it
        ends. Returns (the watch, what its record said at each step as
        (seconds blind, state, detail, blind_since, supervisor ended), the
        wall time the first read failed, the exit status, hosts ended, starts
        made). `cost`: how long each lookup of the host's supervisor takes.
        `lookup`: what that lookup answers, in place of "not there".
        `suspend`: (seconds blind, seconds) at which the Mac sleeps. `finish`:
        the last thing the host shows is that it finished. What was asked and
        written is left on `self.checks`, `self.lookups`, `self.writes` and
        `self.said` (what `say_blind` was given, and the state it found)."""
        watch = automation.Watch(self.options, clock=self.clock)
        began = self.clock.monotonic()
        failing = self.clock.time() + answered
        snapshots = []
        shown = [first] if first else []
        self.checks, self.lookups, self.writes, self.said = [], [], [], []
        asking = []
        finished = []
        suspended = []

        def device(*args, **kwargs):
            if shown:
                return dict(shown.pop())
            if self.clock.monotonic() - began >= answered:
                if finish and not finished:
                    finished.append(True)
                    return dict(self.state, time=self.state["time"] + 1, finished=True)
                return None
            self.state["time"] += 1
            return dict(self.state)

        def supervisor(record):
            self.lookups.append((bool(asking), self.clock.monotonic()))
            self.clock.advance(cost)
            return lookup(record) if lookup else None

        original = automation.HostObserver.check

        def check(observer, *args, **kwargs):
            self.checks.append(self.clock.monotonic())
            asking.append(True)
            try:
                return original(observer, *args, **kwargs)
            finally:
                asking.pop()

        def look(clock):
            data = watch.record.data
            snapshots.append(
                (
                    clock.time() - failing,
                    data.get("state"),
                    data.get("detail"),
                    data.get("blind_since"),
                    data.get("blind_supervisor_ended"),
                )
            )
            if suspend and not suspended and clock.monotonic() - began >= answered + suspend[0]:
                suspended.append(True)
                clock.suspend(suspend[1])
            # (the bound of the probe stops a watch that does not end by itself)
            if clock.monotonic() - began > answered + 2 * automation.WATCH_UNKNOWN_LIMIT:
                watch.stop.set()

        write = watch.record._update
        say = watch.say_blind

        def spy(fields):
            self.writes.append(dict(fields))
            return write(fields)

        def saying(*arguments):
            self.said.append((arguments[-1], watch.record.data.get("state")))
            return say(*arguments)

        self.clock.hooks.append(look)
        with (
            mock.patch.object(automation, "host_state", device),
            mock.patch.object(automation, "recorded_supervisor", supervisor),
            mock.patch.object(automation.HostObserver, "check", check),
            mock.patch.object(watch.record, "_update", spy),
            mock.patch.object(watch, "say_blind", saying),
            mock.patch.object(automation, "end_host") as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            result = watch.run()
        self.assert_lock_free()
        return watch, snapshots, failing, result, end.call_count, launch.call_count

    def test_a_record_says_the_heartbeat_cannot_be_read_from_the_first_minute(self) -> None:
        # Rule (R3, unchanged): the watch that cannot read the heartbeat
        # replaces nothing and ends, after WATCH_UNKNOWN_LIMIT, with the
        # cannot-observe status. From WATCH_BLIND_SAY its record says so, and
        # says whether the supervisor ended; it keeps saying it when the watch
        # ends, and never earlier.
        watch, snapshots, failing, result, ended, started = self.blind_after(20)
        self.assertEqual((result, ended, started), (automation.EXIT_WATCH_CANNOT_OBSERVE, 0, 0))
        self.assertEqual(watch.record.data["state"], automation.CANNOT_OBSERVE)
        self.assertTrue(
            watch.record.data["detail"].startswith("the host's heartbeat could not be read for ")
        )
        said = [item for item in snapshots if item[3] is not None]
        self.assertTrue(said)
        self.assertGreaterEqual(said[0][0], automation.WATCH_BLIND_SAY)
        self.assertLess(said[0][0], automation.WATCH_BLIND_SAY + 2 * automation.WATCH_POLL + 5)
        # Before it, the record says what it said of the host that served.
        quiet = [item for item in snapshots if 0 <= item[0] < automation.WATCH_BLIND_SAY - 5]
        self.assertTrue(quiet)
        self.assertEqual(
            {item[1:] for item in quiet},
            {(automation.WATCHING, "adopted a serving host", None, None)},
        )
        # While it cannot read, the watch is still watching, and the record
        # tells since when, and that the supervisor ended (the fixture's).
        blind = [item for item in said if item[1] == automation.WATCHING]
        self.assertTrue(blind)
        self.assertAlmostEqual(blind[0][3], failing, delta=5)
        self.assertEqual({item[3] for item in blind}, {blind[0][3]})
        self.assertEqual({item[4] for item in blind}, {True})
        self.assertTrue(all("cannot be read since" in item[2] for item in blind))
        self.assertTrue(all("its supervisor has ended" in item[2] for item in blind))
        # The end keeps the time, and the status still says it.
        self.assertEqual(watch.record.data["blind_since"], blind[0][3])
        summary = automation.watch_summary(self.options)
        self.assertEqual(summary["state"], automation.CANNOT_OBSERVE)
        self.assertIn("blind_since", summary)

    def test_a_watch_with_a_verdict_in_hand_leaves_the_record_to_the_replacement(self) -> None:
        # Rule (R3, unchanged): the host the watch follows reports that it
        # finished, and the reads after that fail, so the verdict stands every
        # turn and the replacement it leads to is tried (and drops at its
        # recheck for want of a read). The record is that replacement's: each
        # turn settles it back to watching before the verdict is looked at, and
        # it still does not say that nothing is replaced. The watch says so in
        # its log all the same.
        watch, snapshots, failing, result, ended, started = self.blind_after(20, finish=True)
        self.assertEqual((result, ended, started), (automation.EXIT_WATCH_CANNOT_OBSERVE, 0, 0))
        self.assertIn("adopted a serving host", {item[2] for item in snapshots})
        # (the guard was reached with the record at watching and a verdict in hand)
        self.assertIn((True, automation.WATCHING), self.said)
        self.assertEqual([fields for fields in self.writes if fields.get("blind_since")], [])
        self.assertEqual({item[3] for item in snapshots}, {None})
        self.assertIsNone(watch.record.data.get("blind_since"))
        self.assertIn("cannot be read since", watch.blind_said)

    def test_the_watch_looks_up_its_supervisor_once_a_turn(self) -> None:
        # Rule (R3, unchanged): the watch ends when the heartbeat has not been
        # read for WATCH_UNKNOWN_LIMIT, as the turn that reads last sees it,
        # and the lookup of the supervisor that each turn makes takes time
        # (here 0.75 s of each turn). Saying that the heartbeat cannot be read
        # looks nothing up of its own: the turns' lookups are all that is
        # asked. (The writes of the record cost no time here; on a slow volume
        # they take some, and this row does not pin the turn they end in.)
        cost = 0.75
        watch, snapshots, failing, result, ended, started = self.blind_after(20, cost=cost)
        self.assertEqual((result, ended, started), (automation.EXIT_WATCH_CANNOT_OBSERVE, 0, 0))
        self.assertTrue(watch.blind_said)
        period = automation.WATCH_POLL + cost
        blind = self.clock.monotonic() - watch.observer.unknown_since
        self.assertEqual(blind, period * -(-automation.WATCH_UNKNOWN_LIMIT // period))
        # (at most one lookup in a turn's check, none in the rest of the turn:
        # the turns before the host is followed look up nothing)
        turns = [lookup for lookup in self.lookups if lookup[1] >= self.checks[0]]
        self.assertEqual({asked for asked, _ in turns}, {True})
        self.assertLessEqual(len(turns), len(self.checks))
        self.assertGreaterEqual(len(turns), len(self.checks) - 3)

    def test_the_onset_is_when_the_first_read_failed_whatever_the_mac_slept(self) -> None:
        # Rule (R3, unchanged): the record says since when the heartbeat cannot
        # be read. The Mac sleeps for ten minutes in the second half minute; the
        # onset is the wall time of the read that failed first, not that time
        # and the sleep. (The watch ends at the same monotonic bound.)
        watch, snapshots, failing, result, ended, started = self.blind_after(20, suspend=(30, 600))
        self.assertEqual((result, ended, started), (automation.EXIT_WATCH_CANNOT_OBSERVE, 0, 0))
        said = [item for item in snapshots if item[3] is not None]
        self.assertTrue(said)
        self.assertEqual({item[3] for item in said}, {said[0][3]})
        self.assertAlmostEqual(said[0][3], failing, delta=5)
        self.assertAlmostEqual(watch.record.data["blind_since"], failing, delta=5)

    def test_a_supervisor_that_could_not_be_looked_up_is_not_said_to_have_ended(self) -> None:
        # Rule (R3, unchanged): the supervisor's end is said only as far as the
        # lookup showed it. A lookup that could not be made (the process list
        # timed out) counts for the verdict as it always did, and the record
        # says that it is not known, in words and in `blind_supervisor_ended`.
        run = subprocess.run

        def timed_out(arguments, *args, **kwargs):
            if arguments and arguments[0] == "ps":
                raise subprocess.TimeoutExpired(arguments, 10)
            return run(arguments, *args, **kwargs)

        self.record["supervisor"] = 4242
        with mock.patch.object(automation.subprocess, "run", timed_out):
            watch, snapshots, failing, result, ended, started = self.blind_after(
                20, lookup=REAL_RECORDED_SUPERVISOR
            )
        self.assertEqual((result, ended, started), (automation.EXIT_WATCH_CANNOT_OBSERVE, 0, 0))
        blind = [item for item in snapshots if item[3] is not None]
        self.assertTrue(blind)
        self.assertEqual({item[4] for item in blind}, {None})
        for item in blind:
            self.assertIn("cannot tell whether its supervisor has ended", item[2])
            self.assertNotIn("supervisor has ended (", item[2])

    def test_a_writer_that_took_the_record_first_keeps_what_it_wrote(self) -> None:
        # Rule (R3, unchanged): the watchdog of a loop that stalled writes the
        # watch's end into the record while the loop is held up, and the loop
        # resumes into its own turn. What the turn says of the heartbeat is
        # decided and merged under the record's write lock, so the end's
        # state and explanation are what remain.
        watch = self.watch
        observer = watch.observer
        fields = ("blind_since", "blind_supervisor_ended", "blind_invocation")
        for name in ("says", "clears"):
            with self.subTest(name):
                observer.lose(self.clock.monotonic())
                self.clock.advance(automation.WATCH_BLIND_SAY + 1)
                watch.record.update(state=automation.WATCHING, detail="", **dict.fromkeys(fields))
                watch.blind_said = None
                if name == "clears":
                    watch.watch_blind()
                    self.assertIsNotNone(watch.record.data["blind_since"])
                    # (a read works again)
                    observer.note(dict(self.state), self.clock.monotonic(), self.clock.monotonic())
                real = watch.record.write_lock

                def watchdog():
                    watch.record.update(
                        terminal=True,
                        state=automation.STOPPED,
                        last_stuck={"action": "ended"},
                        detail="told to end while its loop did not turn",
                    )

                watch.record.write_lock = BeforeLock(real, watchdog)
                try:
                    self.assertIsNone(watch.watch_blind())
                finally:
                    watch.record.write_lock = real
                data = watch.record.data
                self.assertEqual(data["state"], automation.STOPPED)
                self.assertEqual(data["detail"], "told to end while its loop did not turn")
                self.assertEqual(data["last_stuck"], {"action": "ended"})
                self.assertIsNone(data.get("blind_since"))
                self.assertEqual(
                    automation.read_watch_record(self.options)["detail"], data["detail"]
                )
                observer.note(dict(self.state), self.clock.monotonic(), self.clock.monotonic())

    def test_a_host_that_follows_one_that_finished_is_adopted_without_a_stall(self) -> None:
        # Rule (R3): the host the watch followed said it finished, and the
        # device shows another host's heartbeat from then on, one that beats
        # (the first host's replacement, started by a `start`). A read of the
        # other host is a read that said nothing about the first, so its
        # finished verdict is not given while those reads last: the verdict
        # that dropped at every read also cleared the other host's candidate,
        # and the watch never followed it, until it ended blind after
        # WATCH_UNKNOWN_LIMIT. The watch follows the other host once its beat
        # has advanced between two reads, and ends only on request.
        first = dict(self.state, finished=True)
        began = self.clock.monotonic()
        limit = began + automation.WATCH_UNKNOWN_LIMIT + 600
        reads = []

        def device(*args, **kwargs):
            reads.append(self.clock.monotonic())
            if len(reads) == 1:
                return dict(first)
            return {
                "nonce": "other-launch",
                "started": 49_000.0,
                "time": 50_000.0 + self.clock.monotonic() - began,
                "deadline": 99_999.0,
                "finished": False,
            }

        watch = automation.Watch(self.options, clock=self.clock)
        # (the bound of the probe stops a watch that does not end by itself)
        self.clock.hooks.append(
            lambda clock: watch.stop.set() if clock.monotonic() > limit else None
        )
        with (
            mock.patch.object(automation, "host_state", device),
            mock.patch.object(automation, "end_host") as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            result = watch.run()
        self.assertEqual(result, 0)
        self.assertGreater(self.clock.monotonic(), limit)
        self.assertTrue(watch.adopted)
        self.assertEqual(watch.observer.nonce, "other-launch")
        self.assertEqual(watch.observer.blind_for(), 0)
        end.assert_not_called()
        launch.assert_not_called()
        self.assert_lock_free()

    def replacement_over(self, answers):
        """The watch (its host's supervisor gone, the way a watch that follows
        a host sees it) over a device whose reads are answered by
        `answers(number)`: the state it shows, or None for a read that
        fails. The reads are counted from 1, those of the launch lock's
        recheck among them. The start it makes is refused for good, which ends
        the watch at once: (the exit status, starts made, hosts ended)."""
        first = dict(self.state, finished=True)
        limit = self.clock.monotonic() + 2 * automation.WATCH_UNKNOWN_LIMIT
        reads = [0]

        def device(*args, **kwargs):
            reads[0] += 1
            shown = answers(reads[0], first)
            return None if shown is None else dict(shown)

        watch = automation.Watch(self.options, clock=self.clock)
        # (the bound of the probe stops a watch that does not end by itself)
        self.clock.hooks.append(
            lambda clock: watch.stop.set() if clock.monotonic() > limit else None
        )
        with (
            mock.patch.object(automation, "host_state", device),
            mock.patch.object(watch, "end_all", return_value=automation.ENDED) as ended,
            mock.patch.object(
                automation,
                "launch_host",
                side_effect=automation.LaunchRefused("synthetic", permanent=True),
            ) as started,
        ):
            result = watch.run()
        self.assert_lock_free()
        return result, started.call_count, ended.call_count

    def test_a_host_that_finished_is_replaced_whatever_reads_failed_after_it(self) -> None:
        # Rule (R3): the snapshot that says the host finished is a verdict
        # while the reads after it fail: the read under the launch lock, which
        # reaches the host once the failures pass, decides. Here the second
        # and third reads fail and the fourth shows the host finished, which
        # the recheck takes under the lock; the replacement follows, as it does
        # for a host whose reads never fail, and the reads that fail from then
        # on do not matter.
        def answers(number, first):
            return first if number in (1, 4) else None

        self.assertEqual(self.replacement_over(answers), (automation.EXIT_WATCH_GAVE_UP, 1, 1))

    def test_a_host_that_finished_is_replaced_when_reads_alternate_after_it(self) -> None:
        # Rule (R3): the same, with reads that work and fail by turns from the
        # fourth on: the read that works is the recheck's or the loop's, and
        # either way the host that finished is retired, once.
        def answers(number, first):
            return first if number == 1 or (number >= 4 and number % 2 == 0) else None

        self.assertEqual(self.replacement_over(answers), (automation.EXIT_WATCH_GAVE_UP, 1, 1))

    def test_an_approval_failure_in_the_last_launch_is_latched_without_a_heartbeat(self) -> None:
        with self.log.open("a") as stream:
            stream.write(
                "Failed to initialize for UI testing: Error Domain="
                'com.apple.LocalAuthentication Code=-2 "localized"\n'
            )
        watch = automation.Watch(self.options, clock=self.clock)
        deadline = self.clock.monotonic() + 2 * automation.WATCH_UNKNOWN_LIMIT

        def stop_after_blind_limit(clock):
            if clock.monotonic() >= deadline:
                self.assertEqual(watch.record.data["state"], automation.NEEDS_APPROVAL)
                watch.stop.set()

        self.clock.hooks.append(stop_after_blind_limit)
        with (
            mock.patch.object(automation, "host_state", return_value=None),
            mock.patch.object(automation, "end_host") as end,
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(watch.run(), 0)
        self.assertGreaterEqual(self.clock.monotonic(), deadline)
        latch = watch.latch.read()
        self.assertIsNotNone(latch, "the approval failure was not recorded")
        self.assertEqual(latch["kind"], "observed")
        self.assertEqual(latch["nonce"], "same-launch")
        end.assert_not_called()
        launch.assert_not_called()

    def test_parked_device_reads_are_spaced_and_the_assertion_is_released(self):
        self.watch.latch.set("observed", "earlier", self.log, "prompt")
        reads = []
        awake = mock.Mock()
        self.watch.set_awake = awake
        limit = self.clock.monotonic() + 65
        self.clock.hooks.append(
            lambda clock: self.watch.stop.set() if clock.monotonic() >= limit else None
        )

        def read(*args, **kwargs):
            reads.append(self.clock.monotonic())
            return None

        with (
            mock.patch.object(automation, "host_state", side_effect=read),
            mock.patch.object(automation, "launch_host") as launch,
        ):
            self.assertEqual(self.watch.run(), 0)
        self.assertEqual(len(reads), 3)
        self.assertEqual([b - a for a, b in zip(reads, reads[1:])], [30, 30])
        awake.assert_called_once_with(False)
        launch.assert_not_called()

    def test_handover_of_a_host_that_already_finished_recovers_after_watch_restart(self):
        self.watch.latch.set("observed", "earlier", self.log, "previous prompt")
        self.record.update(
            start_latch=self.watch.latch.read(), handover=dict(self.state), start_watched=True
        )
        self.state.update(finished=True)
        watch = automation.Watch(self.options, clock=self.clock)
        limit = self.clock.monotonic() + 60
        self.clock.hooks.append(
            lambda clock: watch.stop.set() if clock.monotonic() >= limit else None
        )
        with (
            mock.patch.object(watch, "end_all", return_value=automation.ENDED),
            mock.patch.object(
                watch, "start_attempt", return_value=automation.EXIT_WATCH_GAVE_UP
            ) as replacement,
        ):
            self.assertEqual(watch.run(), automation.EXIT_WATCH_GAVE_UP)
        replacement.assert_called_once()
        self.assertEqual(watch.record.data["adopted_start"], self.record["nonce"])
        self.assertEqual(watch.record.data["last_end_host"], self.record["nonce"])
        self.assertIsNone(watch.latch.read())

    def adopted_start_with_later_approval_timeout(self, readable):
        self.record.update(start_latch=None, handover=dict(self.state), start_watched=True)
        self.watch.record.update(
            state=automation.STOPPED,
            host=self.record["nonce"],
            adopted_start=self.record["nonce"],
            alive_at=self.clock.time(),
        )
        with self.log.open("a") as stream:
            stream.write(PROMPT + "\n")
        # The first sample differs from the old receipt, but stays frozen.
        self.state["time"] += 1
        watch = automation.Watch(self.options, clock=self.clock)
        with mock.patch.object(automation, "WATCH_UNKNOWN_LIMIT", 65):
            limit = self.clock.monotonic() + (automation.WATCH_POLL if readable else 95)
            self.clock.hooks.append(
                lambda clock: watch.stop.set() if clock.monotonic() >= limit else None
            )
            with (
                mock.patch.object(
                    automation, "host_state", return_value=self.state if readable else None
                ),
                mock.patch.object(automation, "launch_host") as launch,
            ):
                code = watch.run()
            launch.assert_not_called()
        return watch, code

    def test_restart_preserves_later_approval_timeout_with_unreadable_device(self):
        watch, code = self.adopted_start_with_later_approval_timeout(False)
        self.assertEqual(code, automation.EXIT_WATCH_CANNOT_OBSERVE)
        self.assertIsNotNone(watch.latch.read(), "restart lost the approval timeout")
        self.assertEqual(watch.latch.read()["nonce"], self.record["nonce"])
        self.assertIn(automation.APPROVAL_TIMEOUT_LINE, watch.latch.read()["detail"])

    def test_restart_never_marks_frozen_heartbeat_as_approval_progress(self):
        watch, code = self.adopted_start_with_later_approval_timeout(True)
        self.assertEqual(code, 0)
        self.assertNotIn("alive_at", watch.record.data)
        with self.assertRaises(automation.ApprovalRequired):
            automation.require_command_approval(self.options)

    def test_outstanding_receipt_needs_two_current_heartbeat_samples_after_restart(self):
        self.watch.latch.set("observed", "previous", self.log, "prompt")
        self.record.update(
            start_latch=self.watch.latch.read(), handover=dict(self.state), start_watched=True
        )
        watch = automation.Watch(self.options, clock=self.clock)
        checks = []

        def read(*args, **kwargs):
            if len(checks) < 2:
                self.assertEqual(watch.record.data["adopted_start"], self.record["nonce"])
                self.assertNotIn("alive_at", watch.record.data)
                with self.assertRaises(automation.ApprovalRequired):
                    automation.require_command_approval(self.options)
            checks.append(1)
            return dict(self.state, time=self.state["time"] + len(checks))

        limit = self.clock.monotonic() + 10
        self.clock.hooks.append(
            lambda clock: (
                watch.stop.set()
                if watch.record.data.get("alive_at") or clock.monotonic() >= limit
                else None
            )
        )
        with mock.patch.object(automation, "host_state", side_effect=read):
            self.assertEqual(watch.run(), 0)
        self.assertEqual(len(checks), 2)
        self.assertIsNotNone(watch.record.data.get("alive_at"))
        automation.require_command_approval(self.options)

    def starter_disagrees_with_watch(self, starter_reads):
        self.watch.latch.set("possible", "earlier", self.log, "previous prompt")
        self.record.update(start_latch=self.watch.latch.read(), start_watched=True)
        self.watch.record.update(state=automation.NEEDS_APPROVAL)
        self.state["time"] = self.clock.time() - 60
        supervisor = mock.Mock()
        supervisor.poll.return_value = None
        launch = automation.Launch(supervisor, self.log, self.record["nonce"])
        messages = []

        def sleep(seconds):
            self.clock.advance(seconds)
            with mock.patch.object(automation, "host_state", return_value=self.state):
                self.watch.parked_turn()

        self.options.wait = 1
        with (
            mock.patch.object(automation, "launch_conflict", return_value=None),
            mock.patch.object(automation, "launch_host", return_value=launch),
            mock.patch.object(automation, "end_host") as end,
            mock.patch.object(automation, "host_state", return_value=starter_reads),
            mock.patch.object(automation, "log", side_effect=messages.append),
            mock.patch.object(automation.time, "time", self.clock.time),
            mock.patch.object(automation.time, "monotonic", self.clock.monotonic),
            mock.patch.object(automation.time, "sleep", sleep),
        ):
            self.assertEqual(automation.command_start(self.options), automation.EXIT_NO_HOST)
        self.assertEqual(self.watch.record.data["adopted_start"], launch.nonce)
        end.assert_not_called()
        self.assertTrue(any("the watch has the host" in message for message in messages))

    def test_starter_timeout_preserves_adopted_host_with_device_clock_behind(self):
        self.starter_disagrees_with_watch(self.state)

    def test_starter_timeout_preserves_adopted_host_when_only_watch_reads_succeed(self):
        self.starter_disagrees_with_watch(None)

    def test_adoption_bound_covers_parked_sampling_and_the_launch_lock(self):
        began = self.clock.monotonic()
        watch_delay = automation.WATCH_PARKED_PULL + automation.WATCH_READ_WAIT
        self.record.update(start_latch=None, start_watched=True)

        def sleep(seconds):
            self.clock.advance(seconds)
            if self.clock.monotonic() - began >= watch_delay:
                self.watch.record.update(
                    state=automation.WATCHING,
                    host=self.record["nonce"],
                    adopted_start=self.record["nonce"],
                )

        with (
            mock.patch.object(automation.time, "monotonic", self.clock.monotonic),
            mock.patch.object(automation.time, "sleep", sleep),
        ):
            self.assertEqual(automation.complete_manual_start(self.options, self.state), 0)
        self.assertGreaterEqual(
            automation.WATCH_ADOPTION_WAIT, watch_delay + automation.LAUNCH_LOCK_WAIT
        )

    def test_slow_starter_preserves_a_newer_latch_for_the_same_nonce(self):
        self.watch.latch.set("observed", "earlier", self.log, "previous prompt")
        original = self.watch.latch.read()
        self.record.update(start_latch=original, start_watched=True)
        self.watch.latch.set("possible", self.record["nonce"], self.log, "later prompt")
        later = self.watch.latch.read()
        self.assertEqual(
            automation.complete_manual_start(self.options, self.state), automation.EXIT_NO_HOST
        )
        self.assertEqual(self.watch.latch.read(), later)
        self.assertFalse((automation.state_path(self.options) / "host.json").exists())
        self.assertFalse(self.watch.take_handover(self.state))
        self.assertEqual(self.watch.latch.read(), later)

    def test_manual_start_times_out_without_the_matching_watch_acknowledgment(self):
        self.watch.latch.set("observed", "earlier", self.log, "previous prompt")
        original = self.watch.latch.read()
        self.record.update(start_latch=original, start_watched=True)
        self.watch.record.update(state=automation.WATCHING, adopted_start="another", host="another")
        began = self.clock.monotonic()
        with (
            mock.patch.object(automation, "WATCH_ADOPTION_WAIT", 1),
            mock.patch.object(automation.time, "monotonic", self.clock.monotonic),
            mock.patch.object(automation.time, "sleep", self.clock.sleep),
            mock.patch.object(automation, "end_host") as end,
        ):
            self.assertEqual(
                automation.complete_manual_start(self.options, self.state), automation.EXIT_NO_HOST
            )
        self.assertAlmostEqual(self.clock.monotonic() - began, 1)
        receipt = automation.read_json(automation.state_path(self.options) / "host.json")
        self.assertEqual(receipt["handover"], self.state)
        self.assertEqual(self.watch.latch.read(), original)
        end.assert_not_called()

    def test_parked_watch_recovers_a_finished_manual_host_without_the_starter(self):
        self.watch.latch.set("possible", "earlier", self.log, "previous prompt")
        original = self.watch.latch.read()
        self.watch.record.update(state=automation.NEEDS_APPROVAL)
        self.watch.observer = automation.HostObserver(
            self.options, "earlier", dict(self.state, nonce="earlier"), clock=self.clock
        )
        # Another host's beat must leave this latch intact.
        self.clock.advance(30)
        self.watch.parked_turn()
        self.assertEqual(self.watch.latch.read(), original)
        self.assertFalse(self.watch.adopted)
        self.record.update(start_latch=original, start_watched=True)
        self.state.update(finished=True)
        self.clock.advance(30)
        self.watch.parked_turn()
        self.assertEqual(self.watch.record.data["adopted_start"], self.record["nonce"])
        self.assertIsNone(self.watch.latch.read())
        self.assertTrue(self.watch.observer.state["finished"])

    def test_latest_replacement_remains_visible_after_a_backward_clock_step(self):
        self.watch.observer.verdict["reason"] = self.reason
        process = mock.Mock()
        for nonce, outcome, expected, restarts in (
            ("first", ("served", self.watch.observer), "serving", 1),
            ("second", ("approval", "prompt"), "waiting for approval", 1),
            ("third", ("failed", "could not start the runner"), "failed", 1),
        ):
            with self.subTest(outcome=expected):
                self.watch.observer.verdict["reason"] = self.reason
                self.clock.advance(1)
                if nonce == "second":
                    self.clock.suspend(-10)
                with (
                    mock.patch.object(
                        self.watch,
                        "transition",
                        return_value=automation.Launch(process, self.log, nonce),
                    ),
                    mock.patch.object(self.watch, "await_launch", return_value=outcome),
                    mock.patch.object(automation, "watcher_pid", return_value=None),
                    mock.patch.object(automation, "starting_watches", return_value=[]),
                ):
                    self.watch.replace(self.reason)
                    last = automation.watch_summary(self.options)["last_replacement"]
                self.assertEqual(
                    last, {"time": self.clock.time(), "reason": self.reason, "outcome": expected}
                )
                self.assertEqual(self.watch.restarts, restarts)


class OverrunClock(FastClock):
    """A fast clock whose next wait can take longer than it asked."""

    def __init__(self) -> None:
        super().__init__()
        self.extra = 0.0

    def sleep(self, seconds: float) -> None:
        extra, self.extra = self.extra, 0.0
        self.advance(seconds + extra)


class StallTests(unittest.TestCase):
    """The watch says when its loop was not scheduled: a turn that starts more
    than WATCH_STALL after the one before it is logged, with the gap and where
    the time went. It is what names a stall such as a watch that made no poll
    for over an hour while the Mac idled with its display off."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.options = automation.parse(
            ["--device", "synthetic", "--state-dir", self.tmp.name, "watch"]
        )
        self.clock = OverrunClock()
        self.messages: list[str] = []
        for name, value in (("log", self.messages.append), ("local_record", lambda _: {})):
            patcher = mock.patch.object(automation, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)

    def late(self) -> list[str]:
        return [message for message in self.messages if "poll loop" in message]

    def run_turns(self, *turns, replace=None) -> None:
        """Runs the watch's loop; each turn is what the observer's check does
        in that turn (it may take time, and returns a reason or None). The
        watch ends when the turns are over."""
        script = list(turns)
        del self.messages[:]
        self.watch = automation.Watch(self.options, clock=self.clock)

        def check(observer):
            if not script:
                self.watch.stop.set()
                return None
            return script.pop(0)(self.clock)

        with contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(automation.HostObserver, "check", check))
            if replace is not None:
                stack.enter_context(mock.patch.object(self.watch, "replace", replace))
            self.assertEqual(self.watch.run(), 0)

    @staticmethod
    def quiet(clock):
        return None

    @staticmethod
    def stalled(seconds: float):
        """The wait after this turn takes `seconds` longer than asked."""
        return lambda clock: setattr(clock, "extra", seconds)

    @staticmethod
    def works(seconds: float):
        """This turn's read of the device takes `seconds`."""
        return lambda clock: clock.advance(seconds)

    def test_a_loop_that_was_not_scheduled_says_so_with_the_gap(self) -> None:
        # Rule: one line, with the gap, for the turn that started late; the
        # turns on time say nothing.
        self.run_turns(*[self.quiet] * 5, self.stalled(4800), *[self.quiet] * 5)
        self.assertEqual(len(self.late()), 1, self.messages)
        message = self.late()[0]
        self.assertIn("did not run for 4802.0 s by the monotonic clock", message)
        self.assertIn("4802.0 s by the wall clock", message)
        self.assertIn(f"a poll comes every {automation.WATCH_POLL} s", message)
        self.assertIn("its wait took 4802.0 s and the rest of the turn 0.0 s", message)

    def test_polls_on_time_say_nothing(self) -> None:
        self.run_turns(*[self.quiet] * 40)
        self.assertEqual(self.late(), [])

    def test_the_bound_is_well_above_the_period(self) -> None:
        # Rule: a gap of exactly the bound is on time; one more is not.
        period = automation.WATCH_POLL
        self.assertGreaterEqual(automation.WATCH_STALL, 5 * period)
        self.run_turns(
            self.quiet, self.stalled(automation.WATCH_STALL - period), self.quiet, self.quiet
        )
        self.assertEqual(self.late(), [])
        self.run_turns(
            self.quiet, self.stalled(automation.WATCH_STALL - period + 0.5), self.quiet, self.quiet
        )
        self.assertEqual(len(self.late()), 1, self.messages)

    def test_each_late_turn_is_told_once(self) -> None:
        self.run_turns(
            self.quiet,
            self.stalled(100),
            self.quiet,
            self.quiet,
            self.stalled(200),
            self.quiet,
            self.quiet,
        )
        self.assertEqual(len(self.late()), 2, self.messages)
        self.assertIn("102.0 s", self.late()[0])
        self.assertIn("202.0 s", self.late()[1])

    def test_a_read_that_held_the_turn_is_told_apart_from_a_wait_that_did(self) -> None:
        # Rule: the line says where the time went, so that a read of the device
        # that timed out is not taken for a loop that was not run.
        self.run_turns(self.quiet, self.works(60), self.quiet, self.quiet)
        self.assertEqual(len(self.late()), 1, self.messages)
        self.assertIn("its wait took 2.0 s and the rest of the turn 60.0 s", self.late()[0])

    def test_a_sleep_of_the_mac_is_named_by_the_wall_clock(self) -> None:
        # The monotonic clock stops while the Mac sleeps; the wall clock does
        # not, and a turn that starts after the sleep is late by it.
        self.run_turns(self.quiet, lambda clock: clock.suspend(3600), self.quiet, self.quiet)
        self.assertEqual(len(self.late()), 1, self.messages)
        self.assertIn("2.0 s by the monotonic clock and 3602.0 s by the wall clock", self.late()[0])

    def test_a_stall_after_a_verdict_that_did_not_stand_is_still_told(self) -> None:
        # Rule: the time spent in a replacement is not a poll's, but the wait
        # after it is. When the verdict no longer stands (AGAIN) and the wait
        # that follows overruns, the next turn tells it: the baseline is set
        # at the end of the replacement, not deleted.
        def again(reason):
            self.clock.advance(100)
            self.clock.extra = 4800
            return automation.AGAIN

        self.run_turns(self.quiet, lambda clock: "dead", self.quiet, self.quiet, replace=again)
        self.assertEqual(len(self.late()), 1, self.messages)
        self.assertIn("did not run for 4802.0 s by the monotonic clock", self.late()[0])
        self.assertIn("its wait took 4802.0 s", self.late()[0])

    def test_a_replacement_is_not_a_late_turn(self) -> None:
        # Rule: a replacement takes minutes and is not a poll; the turn after
        # it is not late for it.
        def replacement(reason):
            self.clock.advance(100)

        self.run_turns(
            self.quiet, lambda clock: "dead", self.quiet, self.quiet, replace=replacement
        )
        self.assertEqual(self.late(), [])


class ObserverTests(unittest.TestCase):
    """When a host is dead, from what a scripted device shows, on a clock the
    test moves (the real WATCH_ constants; no host process runs)."""

    UDID = "00000000-0000000000000000"

    def setUp(self) -> None:
        self.scratch = __import__("tempfile").TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.clock = ManualClock()
        self.device_clock = 40_000.0  # the device's own clock, hours off the Mac's
        self.beating = True
        self.readable = True
        self.command: float | None = None
        self.nonce = "a" * 32
        self.reads = 0
        self.other: dict | None = None
        self.gone = False
        for name, value in (("host_state", self.read), ("log", lambda message: None)):
            patcher = mock.patch.object(automation, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.options = automation.parse(
            ["--device", self.UDID, "--state-dir", self.scratch.name, "status"]
        )
        process = mock.Mock()
        process.poll = lambda: 1 if self.gone else None
        self.observer = automation.HostObserver(
            self.options, self.nonce, self.state(), process, None, self.clock
        )

    def state(self) -> dict:
        state = {
            "nonce": self.nonce,
            "time": self.device_clock,
            "started": 39_000.0,
            "deadline": 99_999.0,
            "served": 0,
            "finished": False,
        }
        if self.command is not None:
            state.update(command="wait", commandStarted=self.command)
        return state

    def read(self, options, timeout=60):
        self.reads += 1
        if not self.readable:
            return None
        if self.other is not None:
            return self.other
        return self.state()

    def test_the_observer_keeps_what_its_one_lookup_of_the_supervisor_established(self):
        # Rule (R3, unchanged): the verdict counts a supervisor that is not found as
        # ended, a host record that is not this host's as not ended, as it
        # always did. What the turn's lookup establishes is kept for the watch
        # to say: ended or running when the question was answered, and nothing
        # when it could not be asked (the process list timed out or failed,
        # the record names no pid) or the record is not this host's.
        nonce = self.nonce
        directory = automation.state_dir(self.options)
        directory.mkdir(parents=True, exist_ok=True)
        running = f"python3 ipad-automation.py _supervise --nonce {nonce}"

        def ps(output="", returncode=0, error=None):
            def run(arguments, **kwargs):
                if error is not None:
                    raise error
                return subprocess.CompletedProcess(arguments, returncode, output, "")

            return run

        timeout = subprocess.TimeoutExpired("ps", 10)
        recorded = {"nonce": nonce, "supervisor": 4242}
        unnamed = {"nonce": nonce, "supervisor": None}
        listed = f"4242 4242 S {running}\n"
        cases = (
            # name, host record, what `ps` does, ended for the verdict, established
            ("running", recorded, ps(running), False, False),
            ("not there", recorded, ps("", 1), True, True),
            ("another process", recorded, ps("vim x"), True, True),
            ("a ps that timed out", recorded, ps(error=timeout), True, None),
            ("a ps that cannot run", recorded, ps(error=OSError()), True, None),
            ("a ps that a signal ended", recorded, ps("", -15), True, None),
            ("no pid recorded, found", unnamed, ps(listed), False, False),
            ("no pid recorded, not listed", unnamed, ps(""), True, True),
            ("no pid recorded, list failed", unnamed, ps("", 1), True, None),
            ("no pid recorded, list timed out", unnamed, ps(error=timeout), True, None),
            ("a pid that is not one", dict(recorded, supervisor=-1), ps(), True, None),
            ("another host's record", dict(recorded, nonce="b" * 32), ps(running), False, None),
            ("no record", {}, ps(running), False, None),
        )
        for name, record, run, gone, ended in cases:
            with self.subTest(name):
                automation.write_json(directory / "host.json", record)
                observer = automation.HostObserver(
                    self.options, nonce, self.state(), None, None, self.clock
                )
                self.assertIsNone(observer.supervisor_ended)
                with mock.patch.object(automation.subprocess, "run", run):
                    self.assertIs(observer.supervisor_gone(), gone)
                self.assertIs(observer.supervisor_ended, ended)
        for polled, expected in ((None, False), (1, True)):
            with self.subTest(f"the process the observer started: {polled}"):
                process = mock.Mock()
                process.poll = lambda polled=polled: polled
                observer = automation.HostObserver(
                    self.options, nonce, self.state(), process, None, self.clock
                )
                self.assertIs(observer.supervisor_gone(), expected)
                self.assertIs(observer.supervisor_ended, expected)

    def test_idle_heartbeat_interval_leaves_the_fast_observation_path_unchanged(self):
        self.assertEqual(automation.WATCH_IDLE_HEARTBEAT_INTERVAL, 5)
        self.observer.options = automation.parse(
            [
                "--device",
                self.UDID,
                "--state-dir",
                self.scratch.name,
                "watch",
                "--idle-heartbeat-interval",
                "11",
            ]
        )
        self.clock.advance(5)
        self.observer.check()
        self.assertEqual(self.reads, 0)
        self.clock.advance(6)
        self.observer.check()
        self.assertEqual(self.reads, 1)
        self.gone = True
        self.clock.advance(automation.WATCH_POLL)
        self.observer.check()
        self.assertEqual(self.reads, 2)

    def test_idle_setting_recovers_unreadable_pulls_and_honors_command_demand(self):
        self.options.idle_heartbeat_interval = 15
        self.readable = False
        self.clock.advance(15)
        self.observer.check()
        self.assertEqual(self.reads, 1)
        self.readable = True
        for _ in range(2):
            self.device_clock += 5
            self.clock.advance(5)
            self.observer.check()
        self.assertEqual(self.reads, 3)
        self.assertEqual(self.observer.blind_for(), 0)
        record = automation.WatchRecord(self.options, self.clock)
        record.update(
            state=automation.WATCHING, alive_at=self.clock.time() - 16, turn_at=self.clock.time()
        )
        self.clock.hooks.append(lambda _: self.observer.check())
        self.device_clock += 5
        self.observer.on_progress = lambda: record.update(alive_at=self.clock.time())
        began = self.clock.monotonic()
        with mock.patch.object(automation, "watcher_pid", return_value=123):
            automation.wait_for_replacement(self.options, self.clock)
        self.assertEqual(self.clock.monotonic() - began, 5)
        self.assertEqual(self.reads, 4)

    def test_idle_setting_preserves_the_silent_heartbeat_sampling_cadence(self):
        self.options.idle_heartbeat_interval = 15
        self.clock.advance(15)
        self.assertIsNone(self.observer.check())
        for _ in range(4):
            self.clock.advance(5)
            reason = self.observer.check()
        self.assertIsNotNone(reason)
        self.assertEqual(self.reads, 5)

    def test_idle_setting_rejects_values_above_fifteen(self):
        with contextlib.redirect_stderr(io.StringIO()) as error:
            with self.assertRaises(SystemExit) as exit_code:
                automation.parse(
                    ["--device", self.UDID, "watch", "--idle-heartbeat-interval", "16"]
                )
        self.assertEqual(exit_code.exception.code, 2)
        self.assertIn("between 1 and 15", error.getvalue())

    def run_for(self, seconds: float, step: float = 2.0):
        """Runs the watch's loop for `seconds` of the clock; the first verdict
        and when it came, or (None, seconds)."""
        began = self.clock.monotonic()
        while self.clock.monotonic() - began < seconds:
            if self.beating:
                self.device_clock += step
            reason = self.observer.check()
            if reason is not None:
                return reason, self.clock.monotonic() - began
            self.clock.advance(step)
        return None, seconds

    def test_a_beating_host_is_alive_whatever_the_devices_clock_says(self) -> None:
        # The device's clock is hours off the Mac's: only progress counts.
        self.assertEqual(self.run_for(600), (None, 600))

    def test_a_host_that_stops_beating_is_dead_after_the_heartbeat_bound(self) -> None:
        self.run_for(30)
        self.beating = False
        reason, after = self.run_for(120)
        self.assertIn("has not advanced", reason)
        self.assertGreaterEqual(after, automation.HEARTBEAT_STALE - 2)
        self.assertLessEqual(
            after, automation.HEARTBEAT_STALE + 2 * (automation.WATCH_IDLE_HEARTBEAT_INTERVAL + 2)
        )

    def test_a_host_whose_supervisor_ended_is_dead_after_a_few_seconds(self) -> None:
        self.run_for(30)
        self.beating = False
        self.gone = True
        reason, after = self.run_for(60)
        self.assertIn("supervisor ended", reason)
        self.assertLessEqual(after, automation.WATCH_GONE_AGE + 6)

    def test_a_beating_host_whose_supervisor_ended_is_alive(self) -> None:
        self.gone = True
        self.assertEqual(self.run_for(300), (None, 300))

    def test_reads_that_fail_are_not_a_death(self) -> None:
        # Rule (R3): the host beats on while no read works, for far longer
        # than the bound; the watch says nothing, and says how long it is blind.
        self.run_for(30)
        self.readable = False
        self.assertEqual(self.run_for(1000), (None, 1000))
        self.assertGreater(self.observer.blind_for(), 900)
        self.readable = True
        self.assertEqual(self.run_for(60), (None, 60))
        self.assertEqual(self.observer.blind_for(), 0)

    def test_a_host_that_died_while_unreadable_is_dead_when_read_again(self) -> None:
        # A read that works and shows the beat it showed long ago is evidence.
        self.run_for(30)
        self.readable = False
        self.beating = False
        self.run_for(100)
        self.readable = True
        reason, _ = self.run_for(60)
        self.assertIn("has not advanced", reason)

    def test_a_sleep_of_the_mac_is_not_a_death(self) -> None:
        # Rule (R3): the monotonic clock stops while the Mac sleeps, so the
        # last read looks young to it and the wall clock moves hours. A beating
        # host is not declared dead on waking; and a read is the first thing
        # made on waking.
        self.run_for(30)
        self.observer.pull()  # the last read is as young as it can be
        reads = self.reads
        self.clock.suspend(6 * 3600)
        self.device_clock += 6 * 3600
        self.assertIsNone(self.observer.check())
        self.assertEqual(self.reads, reads + 1)
        self.assertEqual(self.run_for(60), (None, 60))

    def test_a_host_that_did_not_survive_the_sleep_is_dead_after_the_bound(self) -> None:
        # The silence seen before the sleep (10 s of it here) does not count
        # towards the bound: the host is measured again from the wake.
        self.run_for(30)
        self.beating = False
        self.run_for(10)
        self.clock.suspend(6 * 3600)
        reason, after = self.run_for(120)
        self.assertIn("has not advanced", reason)
        self.assertGreaterEqual(after, automation.HEARTBEAT_STALE - 2)

    def watched(self, progressed: list):
        """An observer of the host that tells `progressed` each time it sees
        the heartbeat advance."""
        process = mock.Mock()
        process.poll = lambda: None
        return automation.HostObserver(
            self.options,
            self.nonce,
            self.state(),
            process,
            None,
            self.clock,
            on_progress=lambda: progressed.append(self.clock.monotonic()),
        )

    def test_the_first_read_after_a_blind_stretch_is_not_progress(self) -> None:
        # Rule: a read that works after reads that did not shows the beat the
        # host wrote before it died, which differs from the last beat read
        # before the stretch. It is not progress (it would let commands go to
        # a dead host); a later read that shows the beat advance is.
        progressed: list = []
        observer = self.watched(progressed)
        self.device_clock += 2
        observer.pull()
        self.assertEqual(len(progressed), 1)
        self.readable = False
        observer.pull()
        # The host beat once more after the last read and then died.
        self.device_clock += 2
        self.readable = True
        observer.pull()
        observer.pull()
        self.assertEqual(len(progressed), 1, "a dead host's old beat is not progress")
        # A host that does beat shows it on a later read.
        self.device_clock += 2
        observer.pull()
        self.assertEqual(len(progressed), 2)

    def test_the_first_read_after_a_sleep_of_the_mac_is_not_progress(self) -> None:
        # Rule: what was read before a sleep says nothing of the host now,
        # the beat included: a beat the host wrote just before it died is not
        # fresh progress on waking.
        progressed: list = []
        observer = self.watched(progressed)
        self.device_clock += 2
        observer.pull()
        self.assertEqual(len(progressed), 1)
        self.clock.suspend(6 * 3600)
        self.device_clock += 2
        self.assertIsNone(observer.check())
        self.assertEqual(len(progressed), 1, "a dead host's old beat is not progress")
        self.clock.advance(2)
        self.assertIsNone(observer.check())
        self.assertEqual(len(progressed), 1)

    def test_a_command_longer_than_the_busy_limit_is_a_hung_host(self) -> None:
        self.run_for(10)
        self.command = self.device_clock
        reason, after = self.run_for(automation.WATCH_BUSY_LIMIT + 100, 10)
        self.assertIn("hung", reason)
        self.assertGreaterEqual(after, automation.WATCH_BUSY_LIMIT - 10)

    def test_a_command_gets_its_own_longer_deadline(self) -> None:
        # Rule (C): a sender waiting 4000 s for its command, which the host may
        # run that long, is not waiting on a hung host at 1800 s.
        self.run_for(10)
        self.command = self.device_clock
        with automation.Inflight(self.options, "wait", 4000):
            reason, after = self.run_for(automation.WATCH_BUSY_LIMIT + 1000, 10)
            self.assertIsNone(reason)
            reason, after = self.run_for(2000, 10)
        self.assertIn("hung", reason)

    def test_a_sender_that_is_gone_does_not_extend_the_deadline(self) -> None:
        directory = Path(self.scratch.name) / self.UDID / "inflight"
        directory.mkdir(parents=True)
        (directory / "gone.json").write_text(
            json.dumps({"pid": os.getpid(), "start": "Mon Jan  1 00:00:00 2001", "limit": 9000})
        )
        (directory / "dead.json").write_text(
            json.dumps({"pid": 2**22 + 12345, "start": "x", "limit": 9000})
        )
        for command in ("gone", "dead", "live", "../live"):
            self.assertEqual(automation.inflight_limit(self.options, command), 0)
        with automation.Inflight(self.options, "live", 4000):
            self.assertEqual(automation.inflight_limit(self.options, "live"), 4000)
            self.assertEqual(automation.inflight_limit(self.options, "../live"), 0)
        self.assertEqual(automation.inflight_limit(self.options, "live"), 0)

    def test_a_late_delivery_of_the_last_beat_is_not_silence(self) -> None:
        # Rule (R3, the reviewer's probe): the supervisor has just ended, and a
        # quick read samples the last beat before the next one and delivers it 30
        # s later, in which time the host beat on. A read counts from the moment
        # it started: the transfer is not silence, and no verdict follows.
        self.run_for(30)
        self.gone = True
        delivered = []

        def delayed(options, timeout=60):
            # The sample is the beat the watch already has: the next one has
            # not been written yet when it is taken.
            snapshot = dict(self.state(), time=self.observer.beat)
            self.clock.advance(30)
            self.device_clock += 30
            delivered.append(1)
            return snapshot

        with mock.patch.object(automation, "host_state", delayed):
            self.assertIsNone(self.observer.check())
        self.assertTrue(delivered)
        # The next read shows the beats that came meanwhile.
        self.clock.advance(2)
        self.assertEqual(self.run_for(60), (None, 60))

    def test_death_needs_three_reads_in_a_row_that_all_showed_the_same_beat(self) -> None:
        # Rule (R3): one read, or two, however long after the first they come,
        # is not evidence that no beat came between them.
        self.run_for(30)
        self.beating = False
        self.observer.pull()
        self.clock.advance(100)
        self.assertIsNone(self.observer.check())  # the second read
        self.clock.advance(automation.WATCH_IDLE_HEARTBEAT_INTERVAL)
        self.assertIn("has not advanced", self.observer.check())  # the third

    def test_a_read_that_fails_starts_the_count_again(self) -> None:
        # Rule (R3): unknown resets the count, however many reads showed the
        # same beat before it.
        self.run_for(30)
        self.beating = False
        for _ in range(2):
            self.observer.pull()
            self.clock.advance(60)
        self.readable = False
        self.observer.pull()
        self.clock.advance(60)
        self.readable = True
        self.observer.pull()
        self.clock.advance(60)
        # The read that worked after the failure and this one are two reads, not
        # three (the ones before the failure do not count).
        self.assertIsNone(self.observer.check())
        self.clock.advance(automation.WATCH_IDLE_HEARTBEAT_INTERVAL)
        self.assertIn("has not advanced", self.observer.check())

    def test_a_watch_that_has_just_started_reasons_like_one_that_has_run_a_day(self) -> None:
        # Rule (R3): before it follows any host, a read that fails is unknown
        # and the count never starts: nothing is concluded, however long it
        # lasts, and the time it has been blind is told.
        fresh = automation.HostObserver(self.options, None, None, None, None, self.clock)
        self.readable = False
        for _ in range(500):
            self.assertIsNone(fresh.check())
            self.clock.advance(2)
        self.assertGreater(fresh.blind_for(), 900)
        self.assertIsNone(fresh.nonce)
        self.readable = True
        self.assertIsNone(fresh.check())
        self.assertEqual(fresh.nonce, self.nonce)
        self.assertEqual(fresh.blind_for(), 0)
        # It follows the host it can read, and needs the same evidence of its end.
        self.beating = False
        reason = None
        for _ in range(100):
            self.clock.advance(2)
            reason = fresh.check()
            if reason:
                break
        self.assertIn("has not advanced", reason)

    def test_another_senders_wait_does_not_extend_the_running_commands_deadline(self) -> None:
        # Rule (C, the reviewer's probe): a short command hangs and its sender
        # has given up; another command with a 4000 s wait queues behind it. The
        # hung command runs under its own sender's deadline, which is gone.
        self.run_for(10)
        self.command = self.device_clock - 2500
        self.clock.advance(automation.WATCH_IDLE_HEARTBEAT_INTERVAL)
        with automation.Inflight(self.options, "unrelated-long", 4000):
            self.assertIn("hung", self.observer.check())
        # The sender of the command the heartbeat names does extend it.
        self.clock.advance(automation.WATCH_IDLE_HEARTBEAT_INTERVAL)
        with automation.Inflight(self.options, "wait", 4000):
            self.assertIsNone(self.observer.check())

    def test_another_host_is_followed_only_once_it_advances(self) -> None:
        # What an earlier host left behind does not move; a new host does.
        other = {
            "nonce": "b" * 32,
            "time": 100.0,
            "started": 90.0,
            "deadline": 99_999.0,
            "served": 0,
            "finished": False,
        }
        self.other = other
        self.run_for(10)
        self.assertEqual(self.observer.nonce, "a" * 32)
        self.other = dict(other, time=104.0)
        self.run_for(6)
        self.assertEqual(self.observer.nonce, "b" * 32)


class SettleTests(WatchTestCase):
    """What the watch makes of a launch's log, and when."""

    def launched(self, *extra: str):
        launch = automation.launch_host(
            self.options("start", "--hours", "1", *extra, *self.reports())
        )
        self.launches.append(launch)
        return launch

    def test_an_approval_line_that_arrives_during_a_slow_read_is_not_lost(self) -> None:
        # Rule (R1): a read that takes its whole allowed time carries the
        # attempt past the runner's deadline, and XCTest's line arrives in it;
        # the attempt rereads the log before it says what happened.
        clock = ManualClock()
        self.device.scenarios([{"kind": "up-silent"}])
        real = automation.host_state
        reads = []

        def slow(options, timeout=60):
            record = automation.local_record(options)
            log = Path(record.get("log", "/nonexistent"))
            if log.exists() and automation.RUNNER_UP_LINE in log.read_text():
                reads.append(1)
                # The read after the one that saw the runner come up: the
                # runner's deadline is set by then, and this read passes it.
                if len(reads) == 2:
                    with open(log, "a") as handle:
                        handle.write(PROMPT + "\n")
                    clock.advance(100)
            return real(options, timeout)

        self.patch(automation, "host_state", slow)
        launch = self.launched()
        outcome = automation.Watch(self.watch_options(), threading.Event(), clock).await_launch(
            launch
        )
        self.assertEqual(outcome[0], "approval", outcome)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "observed")

    def test_an_approval_line_that_arrives_as_the_host_is_ended_is_not_lost(self) -> None:
        # Rule (R1): the host's last words come while it is ended; the attempt
        # that ended it rereads the log after, and the latch says what it read.
        clock = ManualClock()
        self.device.scenarios([{"kind": "up-silent"}])
        real_end = automation.end_host

        def end(record, process=None, wait=None, remainder=None, directory=None):
            with open(record["log"], "a") as handle:
                handle.write(PROMPT + "\n")
            return real_end(record, process, 2, remainder, directory)

        self.patch(automation, "end_host", end)
        self.tune(WATCH_RUNNER_WAIT=1.0)
        launch = self.launched()
        outcome = automation.Watch(self.watch_options(), threading.Event(), clock).await_launch(
            launch
        )
        self.assertEqual(outcome[0], "approval", outcome)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "observed")

    def dead_host_then(self, scenario: dict, **launch_options):
        """A host that ended (so that the heartbeat the watch reads is the stale
        one of a host that served), and then a launch of `scenario` that a watch
        that is gone began: its record is the last launch's."""
        self.tune(HEARTBEAT_STALE=2.0)
        old = self.start_host()
        self.device.control(old.nonce, "die")
        self.device.wait(lambda: old.process.poll() is not None, 15, "the old host ended")
        self.device.scenarios([scenario])
        return old

    def test_a_previous_attempts_approval_survives_a_watch_that_ended_mid_attempt(self) -> None:
        # Rule (R1): a watch killed during an attempt leaves its state
        # "starting"; that attempt's own log already says the device asked. The
        # next watch reads it before it launches anything.
        self.dead_host_then({"kind": "approval", "after": 0.1})
        launch = automation.launch_host(
            self.options("start", "--hours", "1", *self.reports()),
            record=lambda nonce, path: automation.WatchRecord(self.options("status")).update(
                state=automation.STARTING,
                pending={
                    "nonce": nonce,
                    "log": str(path),
                    "time": time.time(),
                    "replacement": True,
                },
            ),
        )
        self.launches.append(launch)
        self.device.wait(
            lambda: automation.APPROVAL_TIMEOUT_LINE in launch.log_path.read_text(),
            30,
            "the host's log says it",
        )
        self.device.wait(lambda: launch.process.poll() is not None, 30, "the supervisor ended")
        watch = self.run_watch()
        self.parked(watch)
        self.invoked(2)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "observed")

    def test_a_host_ended_before_it_could_say_whether_the_device_asked_counts(self) -> None:
        # Rule (R1): a watch killed while its runner was up and silent, and its
        # supervisor with it, left no line and no exit status. The device may
        # be asking: the next watch does not start another host.
        self.dead_host_then({"kind": "up-silent"})
        launch = self.launched("--wait", "30")
        self.device.wait(
            lambda: automation.RUNNER_UP_LINE in launch.log_path.read_text(), 30, "the runner is up"
        )
        os.killpg(launch.process.pid, signal.SIGKILL)
        self.device.wait(lambda: launch.process.poll() is not None, 10, "the supervisor ended")
        watch = self.run_watch()
        self.parked(watch)
        self.invoked(2)
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")

    def stopped_attempt(self, wait_for_runner: bool):
        """An attempt whose watch is stopped, by the first read of the host's
        heartbeat that has the runner's line in the log behind it (or by the
        first read at all), as `stop --force` would end it."""
        stop = threading.Event()
        watch = automation.Watch(self.watch_options(), stop, ManualClock())

        def read(options, timeout=60):
            log = Path(automation.local_record(options).get("log", "/nonexistent"))
            if not wait_for_runner or (
                log.exists() and automation.RUNNER_UP_LINE in log.read_text()
            ):
                stop.set()
            return None

        self.patch(automation, "host_state", read)
        return watch.await_launch(self.launched())

    def test_a_host_stopped_once_its_runner_was_up_counts(self) -> None:
        # Rule (R1): `stop` during an attempt ends the producer before it could
        # print; once the runner was up that may have been the prompt.
        self.device.scenarios([{"kind": "up-silent"}])
        self.assertEqual(self.stopped_attempt(True), ("stopped",))
        latch = automation.ApprovalLatch(self.options("status")).read()
        self.assertEqual(latch["kind"], "possible")

    def test_a_host_stopped_before_its_runner_came_up_does_not(self) -> None:
        self.device.scenarios([{"kind": "no-runner"}])
        self.assertEqual(self.stopped_attempt(False), ("stopped",))
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())

    def test_a_pending_replacement_is_waited_for_not_taken_for_a_ghost(self) -> None:
        # Rule (R1): the host that ended a moment ago still has a recent last
        # beat; a replacement that a watch started and that ended is still
        # coming up. The next watch waits for that replacement, and starts no
        # third host and ends none.
        self.tune(HEARTBEAT_STALE=60)
        old = self.start_host()
        self.device.scenarios([{"kind": "serve", "hold": True}])
        self.device.control(old.nonce, "die")
        self.device.wait(lambda: old.process.poll() is not None, 15, "the old host ended")
        pending = automation.launch_host(
            self.options("start", "--hours", "1", *self.reports()),
            record=lambda nonce, path: automation.WatchRecord(self.options("status")).update(
                state=automation.RESTARTING,
                pending={
                    "nonce": nonce,
                    "log": str(path),
                    "time": time.time(),
                    "replacement": True,
                },
            ),
        )
        self.launches.append(pending)
        self.device.wait(lambda: len(self.device.invocations()) == 2, 15, "the replacement starts")
        watch = self.run_watch()
        self.device.wait(
            lambda: any("waiting for it" in message for message in self.messages),
            30,
            "the watch waits for the replacement",
        )
        self.invoked(2)
        self.assertIsNone(pending.process.poll())
        self.device.control(pending.nonce, "go")
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], pending.nonce)
        self.invoked(2)
        self.assertEqual(watch.end(), 0)


class ApprovalLatchTests(WatchTestCase):
    def fail_for_approval(self) -> None:
        self.tune(HEARTBEAT_STALE=2.0)
        self.device.scenarios([{"kind": "serve"}, {"kind": "approval"}])
        first = self.watch_over_host()
        watch = self.last_watch
        self.device.control(first, "die")
        self.parked(watch)
        self.assertEqual(watch.end(), 0)
        self.invoked(2)
        # The host's own log, which a later watch could read the refusal from
        # again, is no longer what the record points at: only the latch is left.
        (self.device.state_dir / self.device.udid / "host.json").unlink()

    def test_the_refusal_survives_a_watch_that_is_stopped(self) -> None:
        # Rule (R2): a watch that starts and is stopped at once, before it has
        # read the device, must not clear the refusal for the next one.
        self.fail_for_approval()
        stopped = threading.Event()
        stopped.set()
        again = Running(self.watch_options(), stopped)
        self.watches.append(again)
        self.assertEqual(again.join(), 0)
        self.assertEqual(self.record()["state"], automation.STOPPED)
        third = self.run_watch()
        self.parked(third)
        self.invoked(2)

    def test_the_refusal_survives_a_watch_that_fails(self) -> None:
        # Rule (R2): a watch that raises ends in the state "error".
        self.fail_for_approval()
        with mock.patch.object(automation, "host_state", side_effect=RuntimeError("boom")):
            self.assertEqual(self.run_watch().join(), automation.EXIT_FAILED)
        self.assertEqual(self.record()["state"], automation.WATCH_ERROR)
        self.parked(self.run_watch())
        self.invoked(2)

    def test_the_refusal_survives_a_watch_that_was_killed(self) -> None:
        # Rule (R2): SIGKILL leaves the record "starting".
        self.fail_for_approval()
        automation.WatchRecord(self.options("status")).update(state=automation.STARTING, detail="")
        self.parked(self.run_watch())
        self.invoked(2)

    def test_only_a_host_that_serves_clears_it(self) -> None:
        # A serving host that a watch finds (a `start` by another route) does.
        self.fail_for_approval()
        self.tune(HEARTBEAT_STALE=30)
        self.device.scenarios([{"kind": "serve"}])
        self.device.wait(
            lambda: self.device.silent_for() > 2.5, 30, "the first host's last beat is old"
        )
        host = self.start_host()
        again = self.run_watch()
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], host.nonce)
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())
        self.assertEqual(again.end(), 0)


class LaunchTests(WatchTestCase):
    def test_a_watch_does_not_retire_under_a_start_that_is_bringing_up_a_host(self) -> None:
        # Rule (R4, the reviewer's gated probe): a `start` that has checked that
        # no watch runs and is in the report preflight, which can take minutes,
        # holds the launch lock. A watch that reaches its verdict on the old
        # host then waits for the lock, and once the `start` has published its
        # host it drops the verdict: it neither ends the `start`'s host nor
        # starts another beside it. (The old host's death is what the watch
        # judged.)
        old = self.start_host()
        self.device.control(old.nonce, "die")
        self.device.wait(lambda: old.process.poll() is not None, 15, "the old host ended")
        self.device.wait(
            lambda: self.device.silent_for() > automation.HEARTBEAT_STALE,
            30,
            "the old host's last beat is stale",
        )
        self.device.scenarios([{"kind": "serve", "hold": True}])
        inside = threading.Event()
        release = threading.Event()
        real = automation.check_report_slots
        first = []

        def preflight(options, processes):
            if not first:
                first.append(1)
                inside.set()
                release.wait(60)
            return real(options, processes)

        self.patch(automation, "check_report_slots", preflight)
        started: list[int] = []
        thread = threading.Thread(
            target=lambda: started.append(
                automation.command_start(
                    self.options("start", "--hours", "1", "--wait", "40", *self.reports())
                )
            ),
            daemon=True,
        )
        thread.start()
        self.assertTrue(inside.wait(30))
        self.tune(HEARTBEAT_STALE=1.5)
        watch = self.run_watch()
        self.device.wait(
            lambda: any("another launch" in message for message in self.messages),
            30,
            "the watch waits for the `start`'s launch",
        )
        self.invoked(1)
        release.set()
        self.device.wait(lambda: len(self.device.invocations()) == 2, 30, "the `start`'s host runs")
        self.device.wait(
            lambda: any("a start was published meanwhile" in message for message in self.messages),
            30,
            "the watch drops its verdict",
        )
        nonce = self.device.invocations()[1]["nonce"]
        self.assertTrue(self.device.alive(self.device.invocations()[1]["ppid"]))
        self.invoked(2)
        self.device.control(nonce, "go")
        thread.join(60)
        self.assertEqual(started, [0], self.messages)
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], nonce)
        self.invoked(2)
        self.assertTrue(self.device.serving(nonce))
        self.assertEqual(watch.end(), 0)

    def test_a_stop_during_the_report_preflight_starts_nothing(self) -> None:
        # Rule (R4): cancellation is checked again after the preflight and
        # before the supervisor is spawned.
        old = self.start_host()
        self.device.control(old.nonce, "die")
        self.device.wait(lambda: old.process.poll() is not None, 15, "the old host ended")
        stop = threading.Event()
        real = automation.check_report_slots

        def preflight(options, processes):
            result = real(options, processes)
            stop.set()
            return result

        self.patch(automation, "check_report_slots", preflight)
        watch = Running(self.watch_options(), stop)
        self.watches.append(watch)
        self.assertEqual(watch.join(), 0, self.messages)
        self.invoked(1)
        self.assertEqual(self.record()["state"], automation.STOPPED)
        self.assertEqual(
            len(list((self.device.state_dir / self.device.udid).glob("host-*.log"))), 1
        )

    def test_a_stop_before_the_report_preflight_starts_no_preflight(self) -> None:
        # Rule (R4): the preflight lists the device's reports, which can take
        # longer than `stop --force` waits; a launch told to end before it
        # begins does not make it.
        calls = []
        self.patch(
            automation, "check_report_slots", lambda options, processes: calls.append(1) or True
        )
        with self.assertRaises(automation.LaunchRefused) as raised:
            automation.launch_host(self.options("start", *self.reports()), cancelled=lambda: True)
        self.assertTrue(raised.exception.cancelled)
        self.assertEqual(calls, [])
        self.assertEqual(self.device.invocations(), [])

    def test_the_host_record_is_whole_before_the_supervisor_starts(self) -> None:
        # Rule (R4): host.json is written atomically, and before the
        # supervisor that a reader would look for exists; the recorded wait is
        # the starter's own.
        seen = []
        real = automation.subprocess.Popen

        def popen(arguments, *positional, **keywords):
            if "_supervise" in arguments:
                seen.append(
                    json.loads((self.device.state_dir / self.device.udid / "host.json").read_text())
                )
            return real(arguments, *positional, **keywords)

        self.patch(automation.subprocess, "Popen", popen)
        moved = []
        real_replace = os.replace
        self.patch(
            automation.os,
            "replace",
            lambda source, target: (moved.append(Path(target).name), real_replace(source, target))[
                1
            ],
        )
        launch = automation.launch_host(
            self.options("start", "--hours", "1", "--wait", "77", *self.reports())
        )
        self.launches.append(launch)
        # Moved into place both times, never written in place.
        self.assertEqual(moved.count("host.json"), 2)
        self.assertEqual(len(seen), 1)
        self.assertEqual(seen[0]["nonce"], launch.nonce)
        self.assertIsNone(seen[0]["supervisor"])
        self.assertEqual(seen[0]["wait"], 77)
        final = automation.local_record(self.options("status"))
        self.assertEqual(final["supervisor"], launch.process.pid)
        self.assertFalse(list((self.device.state_dir / self.device.udid).glob("host.json.*")))

    def test_a_record_that_ended_before_it_knew_the_pid_still_finds_the_supervisor(self) -> None:
        launch = self.start_host()
        record = automation.local_record(self.options("status"))
        record["supervisor"] = None
        self.assertEqual(automation.recorded_supervisor(record), launch.process.pid)

    def test_each_collection_of_reports_gets_a_directory_of_its_own(self) -> None:
        # Rule (R8): the collector refuses a destination that exists, and a
        # watch collects again and again. With report checks on, each
        # collection (the launch's and the supervisor's, two hosts over) goes
        # to a new directory beneath the configured one; the real destination
        # checks run, against a report store that is full every time.
        reports = automation.ios_device_reports

        class Store:
            copies = 0
            listings = 0

            def listing(self):
                # A collection counts the store, moves everything, and counts
                # again: the store is full each time it is first counted.
                Store.listings += 1
                if Store.listings % 2 == 0:
                    return []
                return [
                    reports.ListedFile(f"JetsamEvent-2000-01-01-000000.{i}.ips", 1)
                    for i in range(25)
                ]

            def resolve_udid(self):
                return "00000000-0000000000000000"

            def require_mover(self):
                pass

            def copy_verified(self, files, directory):
                Store.copies += 1

            def require_cable(self, udid):
                pass

            def remove_all(self, udid, directory):
                pass

        spawned = []

        class Process:
            pid = 99999

        real = automation.subprocess.Popen

        def popen(arguments, *positional, **keywords):
            if "_supervise" in arguments:
                spawned.append(arguments)
                return Process()
            return real(arguments, *positional, **keywords)

        base = self.device.root / "kept-reports"
        options = self.options(
            "watch", "--hours", "1", "--move-device-reports", "--device-reports-dir", str(base)
        )
        self.assertFalse(options.leave_device_reports)
        self.assertTrue(options.move_device_reports)
        with (
            mock.patch.object(reports, "DeviceStore", lambda device: Store()),
            mock.patch.object(automation.subprocess, "Popen", popen),
        ):
            automation.launch_host(options)
            automation.launch_host(options)
            for arguments in spawned:
                # The watch's choice to move reports reaches its supervisor.
                self.assertIn("--move-device-reports", arguments)
                supervised = automation.parse(arguments[arguments.index("--device") :])
                self.assertTrue(
                    automation.check_report_slots(supervised, automation.REPORT_PROCESSES),
                    self.messages,
                )
        self.assertEqual(Store.copies, 4)
        self.assertEqual(len(list(base.iterdir())), 4)
        self.assertFalse(any("already exists" in message for message in self.messages))


class CleanupTests(WatchTestCase):
    def test_a_replacement_ends_the_whole_of_a_host_that_ignores_sigterm(self) -> None:
        # Rule (R5): the supervisor stays until its children are gone. The
        # xcodebuild of this host ignores SIGTERM; the replacement waits for it
        # to be ended, and nothing of the first host is left beside the second.
        self.tune(HEARTBEAT_STALE=2.0)
        self.device.scenarios([{"kind": "serve", "stubborn": True}, {"kind": "serve"}])
        first = self.watch_over_host()
        old = self.device.invocations()[0]
        self.device.control(first, "silent")
        second = self.watching(restarts=1)
        self.assertNotEqual(first, second)
        self.assertFalse(self.device.alive(old["pid"]))
        self.assertFalse(self.device.alive(old["ppid"]))
        self.assertEqual(automation.group_members(old["ppid"]), [])

    def test_an_orphaned_xcodebuild_is_ended_by_its_nonce(self) -> None:
        # Rule (R5): the supervisor of an adopted host is gone and its
        # xcodebuild lives on, ignoring SIGTERM. The record's nonce, which the
        # run's result bundle name carries, shows it is the host's: it is ended
        # with SIGKILL, and only then does the replacement start.
        self.tune(HEARTBEAT_STALE=2.0)
        self.device.scenarios([{"kind": "serve", "stubborn": True}, {"kind": "serve"}])
        host = self.start_host()
        old = self.device.invocations()[0]
        os.kill(old["ppid"], signal.SIGKILL)
        self.device.wait(lambda: not self.device.alive(old["ppid"]), 10, "the supervisor ends")
        self.assertTrue(self.device.alive(old["pid"]))
        self.device.control(host.nonce, "silent")
        self.run_watch()
        second = self.watching(restarts=1)
        self.assertNotEqual(second, host.nonce)
        self.assertFalse(self.device.alive(old["pid"]))

    def test_an_unrelated_group_under_a_reused_pid_is_left_alone(self) -> None:
        # Rule (R5): no member of the group shows the record's nonce.
        decoy = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)"],
            stdin=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.addCleanup(lambda: (decoy.kill(), decoy.wait()))
        self.assertEqual(
            automation.end_host({"supervisor": decoy.pid, "nonce": "f" * 32}), automation.FOREIGN
        )
        self.assertIsNone(decoy.poll())

    def test_a_group_whose_leader_began_after_the_host_is_another_group(self) -> None:
        # Rule (R5): the supervisor's pid was reused by a process that leads a
        # group of its own and started after the host did; the host's group, which
        # that pid named, is gone, so nothing of the host remains. A leader older
        # than the host is not shown to be another.
        decoy = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)"],
            stdin=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.addCleanup(lambda: (decoy.kill(), decoy.wait()))
        self.assertEqual(
            automation.end_host(
                {"supervisor": decoy.pid, "nonce": "f" * 32, "started": time.time() - 3600}
            ),
            automation.ENDED,
        )
        self.assertIsNone(decoy.poll())
        self.assertEqual(
            automation.end_host(
                {"supervisor": decoy.pid, "nonce": "f" * 32, "started": time.time() + 3600}
            ),
            automation.FOREIGN,
        )
        self.assertIsNone(decoy.poll())

    def test_what_cannot_be_shown_gone_stops_the_watch_with_the_remainder(self) -> None:
        # Rule (R5): fail closed. Nothing starts beside a host that cannot be
        # ended, one whose remainder is not shown to be the host's, or one whose
        # processes cannot be listed: each ends the watch with the remainder
        # status, naming what is left.
        for result in (automation.STUCK, automation.FOREIGN, automation.UNKNOWN):
            with self.subTest(result):
                self.setUp()
                self.tune(HEARTBEAT_STALE=2.0)
                first = self.watch_over_host()
                watch = self.last_watch

                def end(
                    record, process=None, wait=None, remainder=None, directory=None, result=result
                ):
                    if remainder is not None:
                        remainder.append((4242, "a helper of the host"))
                    return result

                self.patch(automation, "end_host", end)
                self.device.control(first, "silent")
                self.assertEqual(watch.join(), automation.EXIT_WATCH_REMAINDER, self.messages)
                self.assertEqual(self.record()["state"], automation.REMAINDER)
                self.assertIn("4242", self.record()["detail"])
                self.assertIn(result, self.record()["detail"])
                self.invoked(1)

    def test_a_helper_that_survives_its_hosts_end_is_ended_with_the_host(self) -> None:
        # Rule (R5, the reviewer's orphan probe): the supervisor was killed, and
        # a helper in the group that carries no nonce ignores SIGTERM. The
        # nonce-bearing xcodebuild shows the group is the host's; that is held
        # through the call, so the helper is ended with SIGKILL, and the result
        # is ENDED only because the group was listed and is empty.
        helper = self.device.bin / "host-helper"
        ready = self.device.root / "helper-ready"
        helper.write_text(f"""#!{sys.executable}
import signal
import time
from pathlib import Path

signal.signal(signal.SIGTERM, signal.SIG_IGN)
Path({str(ready)!r}).write_text("ready")
time.sleep(120)
""")
        self.device.scenarios([{"kind": "serve", "child": True}])
        host = self.start_host()
        helper_pid = self.device.invocations()[0]["child"]
        self.device.wait(
            lambda: (self.device.root / "helper-ready").exists(), 10, "the helper is up"
        )
        os.kill(host.process.pid, signal.SIGKILL)
        host.process.wait(timeout=10)
        result = automation.end_host(automation.local_record(self.options("status")), wait=1)
        self.assertEqual(result, automation.ENDED)
        self.assertFalse(self.device.alive(helper_pid))
        self.assertEqual(automation.group_members(host.process.pid), [])

    def test_a_member_that_has_just_exited_does_not_make_its_group_foreign(self) -> None:
        # macOS refuses a signal to a process that has exited and is not reaped
        # yet: that is a group about to be empty, not one the watch may not
        # signal. A group that stays, and refuses, is FOREIGN.
        record = {"supervisor": 123456, "nonce": "owned"}
        member = [(123456, "_supervise --nonce owned")]
        with (
            mock.patch.object(automation, "group_members", side_effect=[member, member, []]),
            mock.patch.object(automation.os, "killpg", side_effect=PermissionError),
        ):
            self.assertEqual(automation.end_host(record, wait=1), automation.ENDED)
        left: list = []
        with (
            mock.patch.object(automation, "group_members", return_value=member),
            mock.patch.object(automation.os, "killpg", side_effect=PermissionError),
        ):
            self.assertEqual(
                automation.end_host(record, wait=1, remainder=left), automation.FOREIGN
            )
        self.assertEqual(left, member)

    def orphaned_after_a_starter_crash(self):
        """The real sequence of the reviewer's probe: a starter that has
        spawned the supervisor and is killed (SIGKILL) before it publishes the
        supervisor's pid; the host serves; later the supervisor and xcodebuild
        die and a helper of theirs stays in the group. Returns the host's
        invocation and the helper's pid."""
        self.device.scenarios([{"kind": "serve", "child": True}, {"kind": "serve"}])
        starter = subprocess.Popen(
            [
                sys.executable,
                "-I",
                "-c",
                CRASH_STARTER,
                str(SCRIPT),
                "--device",
                self.device.udid,
                "--state-dir",
                str(self.device.state_dir),
                "--derived-data",
                str(self.device.derived),
                "start",
                *self.reports(),
            ],
            env=self.device.environment,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.addCleanup(lambda: (starter.kill(), starter.wait()))
        self.device.wait(
            lambda: (self.device.root / "before-pid-publication").exists(),
            30,
            "the starter has spawned the supervisor",
        )
        self.device.wait(
            lambda: (
                self.device.invocations()
                and self.device.serving(self.device.invocations()[0]["nonce"])
            ),
            30,
            "the host serves",
        )
        old = self.device.invocations()[0]
        helper = old["child"]

        def end_helper() -> None:
            try:
                os.kill(helper, signal.SIGKILL)
            except ProcessLookupError:
                pass

        self.addCleanup(end_helper)
        self.assertIsNone(automation.local_record(self.options("status"))["supervisor"])
        starter.kill()
        starter.wait(timeout=10)
        os.kill(old["ppid"], signal.SIGKILL)
        os.kill(old["pid"], signal.SIGKILL)
        self.device.wait(
            lambda: not self.device.alive(old["ppid"]) and not self.device.alive(old["pid"]),
            10,
            "the supervisor and xcodebuild ended",
        )
        self.assertTrue(self.device.alive(helper))
        return old, helper

    def test_a_group_whose_identity_was_lost_with_its_starter_is_not_launched_beside(self) -> None:
        # Rule (R5, the reviewer's final probe): the record has no supervisor pid
        # and nothing that carries the nonce is left, but a helper is. That the
        # watch finds no nonce-bearing process proves nothing about the group:
        # it stops with the remainder status and starts no host beside the
        # helper. The supervisor's own published identity names the group; what
        # carries no nonce is not shown to be the host's, so it is left alone.
        old, helper = self.orphaned_after_a_starter_crash()
        watch = self.run_watch()
        self.assertEqual(watch.join(), automation.EXIT_WATCH_REMAINDER, self.messages)
        self.assertEqual(self.record()["state"], automation.REMAINDER)
        self.assertIn(str(helper), self.record()["detail"])
        self.invoked(1)
        self.assertTrue(self.device.alive(helper))

    def test_a_group_that_nothing_names_is_unknown_not_empty(self) -> None:
        # Rule (R5): with the supervisor's identity file gone too, nothing names
        # the group at all: UNKNOWN, status 8, no launch, the helper untouched.
        old, helper = self.orphaned_after_a_starter_crash()
        (self.device.state_dir / self.device.udid / f"supervisor-{old['nonce']}.json").unlink(
            missing_ok=True
        )
        watch = self.run_watch()
        self.assertEqual(watch.join(), automation.EXIT_WATCH_REMAINDER, self.messages)
        self.assertIn(automation.UNKNOWN, self.record()["detail"])
        self.invoked(1)
        self.assertTrue(self.device.alive(helper))

    def test_the_group_of_a_host_is_found_by_what_names_it(self) -> None:
        directory = self.device.state_dir
        directory.mkdir(parents=True, exist_ok=True)
        rows = [
            (10, 10, "S", "python3 xcodebuild -resultBundlePath a/host-" + "n" * 32 + ".xcresult"),
            (11, 12, "S", "sleep 3600"),
        ]
        with mock.patch.object(automation, "process_table", return_value=rows):
            # Nothing names a host: nothing to end.
            self.assertEqual(automation.host_group({}, None), (None, True))
            # A pid in the record, or a process that carries the nonce.
            self.assertEqual(
                automation.host_group({"nonce": "n" * 32, "supervisor": 77}, None), (77, True)
            )
            self.assertEqual(automation.host_group({"nonce": "n" * 32}, None), (10, True))
            # A zombie that carries it is the remains of a process, not a group.
            with mock.patch.object(
                automation,
                "process_table",
                return_value=[
                    (
                        13,
                        13,
                        "Z",
                        "python3 xcodebuild -resultBundlePath a/host-" + "w" * 32 + ".xcresult",
                    )
                ],
            ):
                self.assertEqual(automation.host_group({"nonce": "w" * 32}, None), (None, False))
            # Nothing carries it, and no identity was published: not empty, not
            # known.
            self.assertEqual(automation.host_group({"nonce": "m" * 32}, None), (None, False))
            self.assertEqual(
                automation.host_group({"nonce": "m" * 32}, None, directory), (None, False)
            )
            # The supervisor published its own.
            automation.write_json(
                automation.supervisor_identity_path(directory, "m" * 32),
                {"pid": 40, "pgid": 40, "nonce": "m" * 32},
            )
            self.assertEqual(
                automation.host_group({"nonce": "m" * 32}, None, directory), (40, True)
            )
        with mock.patch.object(automation, "process_table", return_value=None):
            self.assertEqual(automation.host_group({"nonce": "k" * 32}, None), (None, False))
            self.assertEqual(automation.end_host({"nonce": "k" * 32}), automation.UNKNOWN)
        with mock.patch.object(automation, "process_table", return_value=rows):
            self.assertEqual(automation.end_host({"nonce": "z" * 32}), automation.UNKNOWN)

    def test_a_record_naming_launchds_pid_names_no_host(self) -> None:
        # Only a record that has no pid at all can stand for a host spawned and
        # not yet recorded; pid 1 was never a started supervisor's.
        with mock.patch.object(automation, "process_table", return_value=[]):
            self.assertEqual(
                automation.host_group({"nonce": "n" * 32, "supervisor": 1}, None), (None, True)
            )
            self.assertEqual(
                automation.end_host({"nonce": "n" * 32, "supervisor": 1}), automation.ENDED
            )
            self.assertEqual(automation.end_host({"nonce": "n" * 32}), automation.UNKNOWN)

    def test_a_launch_keeps_the_identity_of_the_last_host_and_drops_older_ones(self) -> None:
        directory = self.device.state_dir / self.device.udid
        directory.mkdir(parents=True, exist_ok=True)
        for nonce in ("a" * 32, "b" * 32, "c" * 32):
            automation.write_json(
                automation.supervisor_identity_path(directory, nonce), {"pgid": 5, "nonce": nonce}
            )
        automation.write_json(directory / "host.json", {"nonce": "b" * 32, "supervisor": 5})
        launch = automation.launch_host(self.options("start", "--hours", "1", *self.reports()))
        self.launches.append(launch)
        self.device.wait(lambda: self.device.serving(launch.nonce), 30, "the host serves")
        names = sorted(path.name for path in directory.glob("supervisor-*.json"))
        self.assertEqual(
            names, sorted(f"supervisor-{nonce}.json" for nonce in ("b" * 32, launch.nonce))
        )

    def test_a_supervisor_publishes_its_identity_before_it_spawns_anything(self) -> None:
        host = self.start_host()
        published = automation.read_json(
            automation.supervisor_identity_path(
                self.device.state_dir / self.device.udid, host.nonce
            )
        )
        self.assertEqual(published["pid"], host.process.pid)
        self.assertEqual(published["pgid"], host.process.pid)
        self.assertEqual(published["nonce"], host.nonce)
        # Before the supervisor spawned xcodebuild.
        self.assertLessEqual(published["started"], self.device.invocations()[0]["time"])

    def test_a_group_that_cannot_be_listed_is_not_an_empty_one(self) -> None:
        # Rule (R5): a failed listing is not a group with nothing in it.
        record = {"supervisor": 123456, "nonce": "owned"}
        with (
            mock.patch.object(
                automation,
                "group_members",
                side_effect=[[(123456, "_supervise --nonce owned")], None],
            ),
            mock.patch.object(automation.os, "killpg") as kill,
        ):
            self.assertEqual(automation.end_host(record, wait=1), automation.UNKNOWN)
        self.assertEqual(kill.call_count, 1)
        with mock.patch.object(automation, "group_members", return_value=None):
            self.assertEqual(automation.end_host(record, wait=1), automation.UNKNOWN)
        with mock.patch.object(automation, "process_table", return_value=None):
            self.assertEqual(automation.end_host({"nonce": "owned"}), automation.UNKNOWN)


class CountingTests(WatchTestCase):
    def test_a_replacement_made_across_a_watch_crash_still_counts(self) -> None:
        # Rule (R7): the watch that launched the replacement ended before the
        # host served; the next watch adopts it, and it counts, once. With a
        # bound of one, the next end is a restart storm, not another host.
        self.tune(HEARTBEAT_STALE=2.0)
        host = automation.launch_host(
            self.options("start", "--hours", "1", *self.reports()),
            record=lambda nonce, path: automation.WatchRecord(self.options("status")).update(
                state=automation.RESTARTING,
                pending={
                    "nonce": nonce,
                    "log": str(path),
                    "time": time.time(),
                    "replacement": True,
                },
            ),
        )
        self.launches.append(host)
        self.device.wait(lambda: self.device.serving(host.nonce), 30, "it serves")
        watch = self.run_watch("--max-restarts", "1")
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], host.nonce)
        self.assertEqual(record["restarts"], 1)
        self.assertEqual(len(record["restart_times"]), 1)
        self.assertEqual(record["last_replacement"]["time"], record["restart_times"][0])
        self.assertIsNone(record["pending"])
        self.device.control(host.nonce, "die")
        self.assertEqual(watch.join(), automation.EXIT_WATCH_GAVE_UP)
        self.assertEqual(self.record()["state"], automation.RESTART_STORM)
        self.invoked(1)

    def test_the_replacement_is_recorded_before_its_host_starts(self) -> None:
        # Rule (R7): a watch killed after the launch but before the host serves
        # must leave the replacement on record: the watch's own record names
        # the nonce already when the supervisor is spawned.
        seen = []
        real = automation.subprocess.Popen

        def popen(arguments, *positional, **keywords):
            if "_supervise" in arguments:
                seen.append(
                    (arguments[arguments.index("--nonce") + 1], self.record().get("pending"))
                )
            return real(arguments, *positional, **keywords)

        first = self.watch_over_host()
        self.patch(automation.subprocess, "Popen", popen)
        self.device.control(first, "die")
        second = self.watching(restarts=1)
        self.assertEqual(len(seen), 1)
        self.assertEqual(seen[0][0], second)
        self.assertEqual(seen[0][1]["nonce"], second)
        self.assertEqual(seen[0][1]["replacement"], True)
        self.assertIsNone(self.record()["pending"])

    def test_the_pending_replacement_is_cleared_in_the_update_that_counts_it(self) -> None:
        # Rule (R5): a watch killed between two writes of its record must leave
        # a replacement that serves counted or still pending, never neither:
        # with the clearance written first, the next watch adopted the host
        # with nothing to count it from, and a bound of one was a second host
        # late. The record is read after each of the watch's writes.
        snapshots = []
        real = automation.WatchRecord.update

        def update(record, **fields):
            real(record, **fields)
            snapshots.append(automation.read_watch_record(self.options("status")))

        self.patch(automation.WatchRecord, "update", update)
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.watching(restarts=1)
        # The watch's thread takes its snapshot after the write that the line
        # above saw in the record's file.
        self.device.wait(
            lambda: any(item.get("restarts") == 1 for item in list(snapshots)),
            30,
            "the update that counts the replacement is read",
        )
        pending = None
        for snapshot in list(snapshots):
            if snapshot.get("pending"):
                pending = snapshot["pending"]
            elif pending is not None:
                self.assertIn(pending["time"], snapshot.get("restart_times", []), snapshot)
                self.assertEqual(snapshot.get("restarts"), 1)
                return
        self.fail("the pending replacement was never cleared")

    def test_a_pending_replacement_of_another_host_is_not_counted(self) -> None:
        self.tune(HEARTBEAT_STALE=30)
        automation.WatchRecord(self.options("status")).update(
            pending={"nonce": "c" * 32, "log": "x", "time": time.time(), "replacement": True}
        )
        host = self.start_host()
        self.run_watch()
        record = self.wait_record(state=automation.WATCHING)
        self.assertEqual(record["host"], host.nonce)
        self.assertEqual(record["restarts"], 0)
        self.assertIsNone(record["pending"])


class LockOwnerTests(WatchTestCase):
    """`stop` signals the process that holds this device's lock, as the lock
    file names it, and no other."""

    def hold(self, **identity) -> int:
        directory = self.device.state_dir / self.device.udid
        directory.mkdir(parents=True, exist_ok=True)
        fd = os.open(directory / "watch.lock", os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(fd, fcntl.LOCK_EX)
        self.addCleanup(os.close, fd)
        os.ftruncate(fd, 0)
        os.pwrite(fd, json.dumps(identity).encode(), 0)
        return fd

    def decoy(self) -> subprocess.Popen:
        # Looks like a watch of this script to a check of the command line.
        process = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)", "watch", "ipad-automation.py"],
            stdin=subprocess.DEVNULL,
        )
        self.addCleanup(lambda: (process.kill(), process.wait()))
        deadline = time.monotonic() + 10
        while True:
            instance = automation.process_instance(process.pid)
            if instance is not None and "time.sleep" in instance[1]:
                return process
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.01)

    def stop_with(self, signals: list) -> bool:
        self.tune(WATCH_END_WAIT=0.5)
        self.patch(automation, "signal_watcher", signals.append)
        return automation.end_watch(self.options("stop", "--force"))

    def identity(self, process, **changes) -> dict:
        identity = {
            "pid": process.pid,
            "start": automation.process_instance(process.pid)[0],
            "device": self.device.udid,
            "state": os.path.realpath(self.device.state_dir / self.device.udid),
        }
        identity.update(changes)
        return identity

    def test_a_pid_that_was_reused_is_not_signalled(self) -> None:
        # Rule (R6): the lock is held by a new watch that has not written its
        # pid yet; the file still names a watch that ended, whose pid is now
        # another process: a watch for another device here.
        process = self.decoy()
        self.hold(**self.identity(process, start="Mon Jan  1 00:00:00 2001"))
        signals: list = []
        self.assertFalse(self.stop_with(signals))
        self.assertEqual(signals, [])
        self.assertIsNone(process.poll())

    def test_a_watch_of_another_device_is_not_signalled(self) -> None:
        process = self.decoy()
        self.hold(**self.identity(process, device="another-device"))
        signals: list = []
        self.assertFalse(self.stop_with(signals))
        self.assertEqual(signals, [])

    def test_a_watch_of_another_state_directory_is_not_signalled(self) -> None:
        process = self.decoy()
        self.hold(**self.identity(process, state="/somewhere/else"))
        signals: list = []
        self.assertFalse(self.stop_with(signals))
        self.assertEqual(signals, [])

    def test_the_holder_the_file_names_is_signalled(self) -> None:
        process = self.decoy()
        self.hold(**self.identity(process))
        signals: list = []
        self.assertFalse(self.stop_with(signals))  # the lock stays held
        self.assertEqual(signals, [process.pid])


class StopTests(WatchTestCase):
    def end_by_event(self, watch: Running):
        """Stands for the SIGTERM `stop --force` sends: in this process the
        watch is a thread, so the signal sets its stop event."""
        self.patch(automation, "signal_watcher", lambda pid: watch.stop.set())
        self.patch(automation, "watcher_is_a_watch", lambda pid: True)

    def test_a_deliberate_stop_is_not_undone(self) -> None:
        # Rule: `stop --force` ends the watch before the host, so the watch
        # does not start the host again: the host is told to stop only once the
        # watch has been signalled and has ended.
        first = self.watch_over_host()
        watch = self.last_watch
        self.end_by_event(watch)
        order = []
        real = automation.send

        def send(options, command, timeout):
            order.append(
                (command["op"], watch.stop.is_set(), automation.watcher_pid(options) is None)
            )
            return real(options, command, timeout)

        self.patch(automation, "send", send)
        self.assertEqual(automation.command_stop(self.options("stop", "--force")), 0)
        self.assertEqual(order, [("stop", True, True)])
        self.assertEqual(watch.join(), 0)
        self.assertEqual(self.record()["state"], automation.STOPPED)
        self.device.wait(
            lambda: not self.device.alive(self.device.invocations()[0]["pid"]), 15, "the host ended"
        )
        self.assertFalse(self.device.serving())
        self.assertEqual(self.nonces(), [first])

    def test_a_stop_that_cannot_name_the_hosts_group_fails(self) -> None:
        # Rule (R5): a record that names no supervisor and a nonce nothing
        # carries does not show the host gone; `stop --force` says so, and
        # fails, rather than reporting a host stopped that may still run.
        directory = self.device.state_dir / self.device.udid
        directory.mkdir(parents=True, exist_ok=True)
        automation.write_json(
            directory / "host.json",
            {
                "supervisor": None,
                "nonce": "e" * 32,
                "log": str(directory / "x.log"),
                "started": time.time() - 60,
                "seconds": 3600,
                "wait": 20,
            },
        )
        self.patch(automation, "send", mock.Mock(side_effect=automation.NoHost("no host")))
        with mock.patch.object(automation, "process_table", return_value=[]):
            self.assertEqual(
                automation.command_stop(self.options("stop", "--force")), automation.EXIT_FAILED
            )
        self.assertTrue(any("could not be listed" in line for line in self.messages))

    def test_a_stop_without_force_is_refused_and_the_watch_runs_on(self) -> None:
        self.tune(HEARTBEAT_STALE=30)
        host = self.start_host()
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        self.assertEqual(automation.command_stop(self.options("stop")), automation.EXIT_FAILED)
        self.progress()
        self.assertTrue(self.device.serving(host.nonce))
        self.assertTrue(automation.watch_summary(self.options("status"))["running"])

    def test_a_watch_that_will_not_end_keeps_the_host(self) -> None:
        # Rule: if the watch cannot be ended the host stays, as stopping it
        # would only have the watch start it again.
        self.tune(WATCH_END_WAIT=1)
        host = self.start_host()
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        self.patch(automation, "signal_watcher", lambda pid: None)
        self.patch(automation, "watcher_is_a_watch", lambda pid: True)
        self.assertEqual(
            automation.command_stop(self.options("stop", "--force")), automation.EXIT_FAILED
        )
        self.assertTrue(self.device.serving(host.nonce))

    def test_start_is_refused_while_a_watch_runs(self) -> None:
        # Rule: a second host beside the watch's would ask for approval.
        self.tune(HEARTBEAT_STALE=30)
        self.start_host()
        self.run_watch()
        self.wait_record(state=automation.WATCHING)
        before = len(self.device.invocations())
        self.assertEqual(
            automation.command_start(self.options("start", *self.reports())), automation.EXIT_FAILED
        )
        self.assertEqual(len(self.device.invocations()), before)
        self.assertTrue(any("watch is running" in message for message in self.messages))


class StatusTests(WatchTestCase):
    def test_status_shows_the_watch_and_its_last_end(self) -> None:
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.watching(restarts=1)
        status = automation.watch_summary(self.options("status"))
        self.assertTrue(status["running"])
        self.assertEqual(status["pid"], os.getpid())
        self.assertEqual(status["state"], automation.WATCHING)
        self.assertEqual(status["restarts"], 1)
        self.assertIn("reason", status["last_end"])
        self.assertGreater(status["last_end"]["time"], 0)

    def test_a_watch_that_ended_without_a_word_is_shown_as_not_running(self) -> None:
        directory = self.device.state_dir / self.device.udid
        directory.mkdir(parents=True)
        (directory / "watch.json").write_text(
            json.dumps({"state": automation.WATCHING, "pid": 1, "restarts": 3})
        )
        status = automation.watch_summary(self.options("status"))
        self.assertFalse(status["running"])
        self.assertIn("without recording why", status["meaning"])


class KeepAwakeTests(WatchTestCase):
    """A running watch holds an idle-sleep assertion of its own, and nothing
    more of the Mac's power: `caffeinate -i -w <pid>` (the fake one records its
    arguments and holds until the process it is told to wait for ends)."""

    def held(self) -> dict:
        calls = self.device.caffeinated()
        self.assertEqual(len(calls), 1, calls)
        return calls[0]

    def test_a_running_watch_holds_an_idle_sleep_assertion_and_nothing_more(self) -> None:
        # Rule: idle sleep only, for this watch's own pid; never the display
        # (-d), the user's activity (-u), system sleep (-s) or a timeout.
        self.watch_over_host()
        call = self.held()
        self.assertEqual(call["argv"], ["-i", "-w", str(os.getpid())])
        self.assertTrue(self.device.alive(call["pid"]))
        self.assertEqual(self.last_watch.end(), 0)
        self.assertFalse(self.device.alive(call["pid"]))

    def test_the_assertion_ends_with_the_watch_however_it_ends(self) -> None:
        # Both park and exit release the assertion.
        def stopped():
            self.watch_over_host()
            self.assertEqual(self.last_watch.end(), 0)

        def needs_approval():
            self.device.scenarios([{"kind": "serve"}])
            first = self.watch_over_host()
            self.device.control(first, "relaunch-quiet")
            self.parked(self.last_watch)
            self.assertFalse(self.device.alive(self.held()["pid"]))
            self.assertEqual(self.last_watch.end(), 0)

        def cannot_observe():
            self.assertEqual(
                self.run_watch().join(), automation.EXIT_WATCH_CANNOT_OBSERVE, self.messages
            )

        def error():
            def fail(watch):
                # (the fake needs a moment to start and say it is holding)
                self.device.wait(lambda: self.device.caffeinated(), 15, "the assertion is held")
                raise RuntimeError("boom")

            with mock.patch.object(automation.Watch, "run", fail):
                self.assertEqual(self.run_watch().join(), automation.EXIT_FAILED)

        for ending in (stopped, needs_approval, cannot_observe, error):
            with self.subTest(ending.__name__):
                self.setUp()
                ending()
                self.assertFalse(self.device.alive(self.held()["pid"]))

    def test_a_watch_that_does_not_get_its_lock_holds_no_assertion(self) -> None:
        self.watch_over_host()
        held = self.held()
        self.assertEqual(self.run_watch().join(), automation.EXIT_WATCH_LOCKED)
        self.assertEqual(self.device.caffeinated(), [held])
        self.assertTrue(self.device.alive(held["pid"]))

    def test_a_watch_runs_on_where_the_assertion_cannot_be_held(self) -> None:
        # Rule: holding the assertion is not a condition of watching.
        for found, said in ((None, "no caffeinate"), ("/nonexistent/caffeinate", "cannot start")):
            with self.subTest(found):
                self.setUp()
                with mock.patch.object(automation.shutil, "which", return_value=found):
                    self.watch_over_host()
                self.assertEqual(self.device.caffeinated(), [])
                self.assertTrue(any(said in message for message in self.messages), self.messages)
                self.assertEqual(self.last_watch.end(), 0)


class LostConnectionTests(WatchTestCase):
    """xcodebuild reports the connection to the device lost, and some seconds
    later starts the runner again by itself, a runner that cannot initialize.
    The supervisor ends xcodebuild first, so the death is a plain one."""

    def test_a_lost_connection_ends_xcodebuild_before_it_starts_the_runner_again(self) -> None:
        # Rule: the host is replaced at once, with no latch and no word of an
        # approval: only one runner ever came up. Without the supervisor's
        # rule the fake xcodebuild starts a second runner 6 s later, which is
        # an unconfirmed relaunch and parks the watch in needs-approval.
        self.device.scenarios([{"kind": "serve"}, {"kind": "serve"}])
        host = self.start_host(hours=3)
        watch = self.run_watch()
        self.wait_record(state=automation.WATCHING)
        self.device.control(host.nonce, "connection-lost")
        second = self.watching(restarts=1)
        self.assertNotEqual(second, host.nonce)
        self.assertIsNone(watch.code, self.messages)
        self.invoked(2)
        text = host.log_path.read_text()
        self.assertEqual(text.count("Running tests..."), 1, text)
        self.assertIn("the device connection was lost at ", text)
        self.assertIn("ending xcodebuild before it starts the runner again", text)
        self.assertFalse(self.device.alive(self.device.invocations()[0]["pid"]))
        self.assertIsNone(automation.ApprovalLatch(self.options("status")).read())
        self.assertIn("the device connection was lost", self.record()["last_end"]["reason"])
        self.assertEqual(self.record()["last_end"]["classification"], "device connection lost")
        self.assertIsNone(self.record()["last_end"]["signal"])
        self.assertTrue(
            any("started no runner again" in message for message in self.messages), self.messages
        )
        self.assertTrue(self.device.serving(second))

    def test_another_launch_error_does_not_end_xcodebuild(self) -> None:
        # Rule: only CoreDevice error 3 is a lost connection. A failed launch
        # (code 10002) is xcodebuild's own, and it ends by itself.
        host = self.start_host(hours=3)
        self.device.control(host.nonce, "launch-failed")
        self.device.wait(
            lambda: "Code: 10002" in host.log_path.read_text(),
            15,
            "xcodebuild reports the failed launch",
        )
        time.sleep(1.5)
        self.assertIsNone(host.process.poll())
        self.assertTrue(self.device.serving(host.nonce))
        self.assertNotIn("ending xcodebuild", host.log_path.read_text())


class EndEvidenceTests(unittest.TestCase):
    """Replay the serving test, relaunch and result summary on a synthetic host."""

    SERVING_LOG = (
        "2030-01-02 12:00:00.000000+0000 "
        "KernariumAutomation-Runner[111:222] [Default] Running tests...\n"
        + automation.TEST_STARTED_LINE
        + "\n"
        "    t =     0.00s Start Test at 2030-01-02 12:00:01.730\n"
        "    t =     2.20s Find the test button\n"
        "    t =      nans Interface orientation changed\n"
    )
    RELAUNCH_LOG = (
        "2030-01-02 12:00:05.402000+0000 "
        "KernariumAutomation-Runner[333:444] [Default] Running tests...\n"
    )
    TIMEOUT = (
        "2030-01-02 12:01:05.438000+0000 KernariumAutomation-Runner[333:444] "
        "Failed to initialize for UI testing: Timed out while enabling automation mode.\n"
    )
    CANCELLED = (
        "Failed to initialize for UI testing: Error Domain=com.apple.LocalAuthentication Code=-4\n"
    )
    EXIT = "ipad-automation: xcodebuild exited with status 65\n"
    REASON = "the supervisor ended and the heartbeat did not advance"
    KILLED = "runner killed, relaunch needed approval"

    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.options = automation.parse(
            [
                "--state-dir",
                scratch.name,
                "--device",
                "00000000-0000000000000000",
                "watch",
                "--mac-diagnostic-reports-dir",
                scratch.name,
            ]
        )
        self.directory = automation.state_dir(self.options)
        self.clock = ManualClock()
        self.heartbeat = {"nonce": "synthetic-host", "thermal": 2, "time": self.clock.time() - 65}
        patcher = mock.patch.object(automation, "host_state", return_value=self.heartbeat)
        patcher.start()
        self.addCleanup(patcher.stop)
        patcher = mock.patch.object(automation, "log")
        patcher.start()
        self.addCleanup(patcher.stop)

    def fixture(self, relaunch, *, extra="", result=True, exited=True):
        log = self.directory / "host-example.log"
        log.write_text(
            self.SERVING_LOG + extra + self.RELAUNCH_LOG + relaunch + (self.EXIT if exited else "")
        )
        bundle = self.directory / "recorded.xcresult"
        if result:
            bundle.mkdir(exist_ok=True)
        nonce = self.heartbeat["nonce"]
        automation.write_json(
            self.directory / "host.json",
            {"nonce": nonce, "log": str(log), "result_bundle": str(bundle)},
        )
        watch = automation.Watch(self.options, clock=self.clock)
        watch.observer = automation.HostObserver(
            self.options, nonce, self.heartbeat, scan=automation.LogScan(log), clock=self.clock
        )
        watch.observer.verdict = {
            "nonce": nonce,
            "record_nonce": nonce,
            "beat": self.heartbeat["time"],
            "reason": self.REASON,
        }
        return watch, bundle

    def summary(
        self,
        bundle,
        failure="Test crashed with signal kill.",
        identifier="AutomationHost/testServe()",
    ):
        def xcresult(command, **kwargs):
            self.assertEqual(
                command,
                ["xcrun", "xcresulttool", "get", "test-results", "summary", "--path", str(bundle)],
            )
            self.assertGreater(kwargs["timeout"], 0)
            if isinstance(failure, Exception):
                raise failure
            if isinstance(failure, bytes):
                return subprocess.CompletedProcess(command, 0, stdout=failure)
            failures = [
                {
                    "targetName": "KernariumAutomation",
                    "testIdentifierString": "KernariumAutomation encountered an error",
                    "failureText": "Timed out while enabling automation mode.",
                },
                {
                    "targetName": "KernariumAutomation",
                    "testIdentifierString": identifier,
                    "failureText": failure,
                },
            ]
            return subprocess.CompletedProcess(
                command, 0, stdout=json.dumps({"testFailures": failures}).encode()
            )

        return xcresult

    def replace(
        self,
        watch,
        bundle,
        *,
        failure="Test crashed with signal kill.",
        identifier="AutomationHost/testServe()",
        status=automation.ENDED,
    ):
        with (
            mock.patch.object(watch, "end_all", return_value=status),
            mock.patch.object(watch, "start_attempt", return_value=0),
            mock.patch.object(
                automation.subprocess, "run", side_effect=self.summary(bundle, failure, identifier)
            ) as result,
        ):
            code = watch.replace(self.REASON)
        return code, watch.record.data["last_end"], result.call_count

    def test_killed_runner_and_relaunch_timeout_are_recorded(self):
        watch, bundle = self.fixture(self.TIMEOUT)
        code, end, calls = self.replace(watch, bundle)
        self.assertEqual(code, automation.EXIT_NEEDS_APPROVAL)
        self.assertEqual(calls, 1)
        self.assertEqual(
            end,
            {
                "reason": self.REASON,
                "time": self.clock.time(),
                "time_clock": "Mac wall clock",
                "thermal": 2,
                "heartbeat_time": self.heartbeat["time"],
                "heartbeat_time_clock": "device wall clock",
                "signal": "SIGKILL",
                "last_runner_time": "2030-01-02 12:00:03.930",
                "last_runner_time_clock": "XCTest log wall clock",
                "classification": self.KILLED,
                "approval_cause": "the approval prompt was not answered in time",
            },
        )
        with (
            mock.patch.object(automation, "watcher_pid", return_value=None),
            mock.patch.object(automation, "starting_watches", return_value=[]),
        ):
            summary = automation.watch_summary(self.options)
            self.assertIn("cannot show a thermal change", summary["last_end_thermal_note"])
            self.assertIn("last XCTest activity", summary["last_runner_time_note"])

    def test_killed_runner_and_system_cancel_are_recorded(self):
        watch, bundle = self.fixture(self.CANCELLED)
        code, end, _ = self.replace(watch, bundle)
        self.assertEqual(code, automation.EXIT_NEEDS_APPROVAL)
        self.assertEqual(end["classification"], self.KILLED)
        self.assertIn("system cancelled", end["approval_cause"])

    def test_the_last_activity_excludes_relaunch_lines_and_uses_startup_as_fallback(self):
        scan = automation.LogScan(None)
        for line in (
            self.SERVING_LOG + self.RELAUNCH_LOG + "    t =     40.00s Initialize a second runner\n"
        ).splitlines():
            scan.take(line)
        self.assertEqual(scan.last_runner_time, "2030-01-02 12:00:03.930")
        scan = automation.LogScan(None)
        scan.take(self.SERVING_LOG.splitlines()[0])
        self.assertEqual(scan.last_runner_time, "2030-01-02 12:00:00.000000+0000")

    def test_lost_connection_takes_precedence_over_kill_and_timeout(self):
        block = (
            "2030-01-02 12:00:04.100 xcodebuild[555:666] IDELaunchReport: "
            "Launch session: Finished with error: remote process unavailable\n"
            "Domain: com.apple.dt.CoreDeviceError\nCode: 3\n"
        )
        watch, bundle = self.fixture(self.TIMEOUT, extra=block)
        _, end, _ = self.replace(watch, bundle)
        self.assertEqual(end["signal"], "SIGKILL")
        self.assertEqual(end["classification"], "device connection lost")

    def test_unrepresentable_report_time_keeps_generic_end_and_replacement(self):
        report = self.options.mac_diagnostic_reports_dir / "CoreDeviceService-invalid.ips"
        report.write_text(
            '{"app_name":"CoreDeviceService"}\n{\n"captureTime":"0001-01-01 00:00:00 +0900",\n'
        )
        block = (
            "2030-01-02 12:00:04.100 xcodebuild[555:666] IDELaunchReport: "
            "Launch session: Finished with error: remote process unavailable\n"
            "Domain: com.apple.dt.CoreDeviceError\nCode: 3\n"
        )
        watch, bundle = self.fixture(
            "Restarting after unexpected exit\nExecuted 0 tests\n", extra=block
        )
        code, end, _ = self.replace(watch, bundle)
        self.assertEqual(code, 0)
        self.assertEqual(end["classification"], "device connection lost")

    def test_core_device_crash_is_correlated_by_capture_time_and_shown_in_status(self):
        error_at = datetime.datetime(2030, 1, 2, 0, 0, 4, 123456).astimezone()
        directory = self.options.mac_diagnostic_reports_dir
        offset_zone = datetime.timezone(datetime.timedelta(hours=-8))
        block = (
            "2030-01-02 00:00:04.123456 xcodebuild[555:666] IDELaunchReport: "
            "Launch session: Finished with error: remote process unavailable\n"
            "Domain: com.apple.dt.CoreDeviceError\nCode: 3\n"
        )
        cases = (
            ("nearest despite filename order", (-40, -9, -17), -9),
            ("prefer a preceding capture", (-59, 1), -59),
            ("before inclusive", (-60,), -60),
            ("after inclusive", (5,), 5),
            ("too early", (-60.000001,), None),
            ("too late", (5.000001,), None),
        )
        with (
            mock.patch.object(automation, "watcher_pid", return_value=None),
            mock.patch.object(automation, "starting_watches", return_value=[]),
        ):
            for name, offsets, matched in cases:
                with self.subTest(name):
                    for path in directory.glob("CoreDeviceService-*.ips"):
                        path.unlink()
                    for index, offset in enumerate(offsets):
                        capture = (
                            (error_at + datetime.timedelta(seconds=offset))
                            .astimezone(offset_zone)
                            .strftime("%Y-%m-%d %H:%M:%S.%f %z")
                        )
                        (directory / f"CoreDeviceService-{index}.ips").write_text(
                            '{"app_name":"CoreDeviceService","timestamp":'
                            '"2000-01-01 00:00:00"}\n'
                            '{\n  "captureTime" : ' + json.dumps(capture) + ",\n"
                            '  "threads" : ['
                        )
                    watch, bundle = self.fixture(self.TIMEOUT, extra=block)
                    watch.record.update(last_end=None, last_end_host=None)
                    _, end, _ = self.replace(watch, bundle)
                    self.assertEqual(automation.watch_summary(self.options)["last_end"], end)
                    if matched is None:
                        self.assertEqual(end["classification"], "device connection lost")
                        self.assertNotIn("core_device_crash_at", end)
                    else:
                        self.assertEqual(end["classification"], "Mac CoreDeviceService crashed")
                        self.assertEqual(
                            end["core_device_crash_at"],
                            (error_at + datetime.timedelta(seconds=matched)).timestamp(),
                        )

    def test_kill_without_approval_failure_is_unclassified(self):
        watch, bundle = self.fixture("Restarting after unexpected exit\nExecuted 0 tests\n")
        code, end, _ = self.replace(watch, bundle)
        self.assertEqual(code, 0)
        self.assertEqual(end["signal"], "SIGKILL")
        self.assertNotIn("classification", end)

    def test_timeout_and_non_kill_signal_are_unclassified(self):
        watch, bundle = self.fixture(self.TIMEOUT)
        _, end, _ = self.replace(watch, bundle, failure="Test crashed with signal term.")
        self.assertEqual(end["signal"], "SIGTERM")
        self.assertNotIn("classification", end)

    def test_timeout_without_a_result_bundle_is_unclassified(self):
        watch, bundle = self.fixture(self.TIMEOUT, result=False)
        code, end, calls = self.replace(watch, bundle)
        self.assertEqual(code, automation.EXIT_NEEDS_APPROVAL)
        self.assertEqual(calls, 0)
        self.assertIsNone(end["signal"])
        self.assertNotIn("classification", end)

    def test_xtest_result_must_name_the_serving_test(self):
        watch, bundle = self.fixture(self.TIMEOUT)
        _, end, _ = self.replace(watch, bundle, identifier="OtherTests/testOther()")
        self.assertIsNone(end["signal"])
        self.assertNotIn("classification", end)

    def test_crash_text_must_match_the_entire_message(self):
        watch, bundle = self.fixture(self.TIMEOUT)
        _, end, _ = self.replace(watch, bundle, failure="Quoted: Test crashed with signal kill.")
        self.assertIsNone(end["signal"])
        self.assertNotIn("classification", end)

    def test_xcresulttool_failure_or_timeout_does_not_supply_a_signal(self):
        for failure in (
            subprocess.CalledProcessError(1, "xcresulttool"),
            subprocess.TimeoutExpired("xcresulttool", 5),
            b"{not json",
        ):
            with self.subTest(failure=type(failure).__name__):
                watch, bundle = self.fixture(self.TIMEOUT)
                _, end, calls = self.replace(watch, bundle, failure=failure)
                self.assertEqual(calls, 1)
                self.assertIsNone(end["signal"])
                self.assertNotIn("classification", end)
                watch.latch.clear()

    def test_a_remainder_is_not_queried_for_a_signal(self):
        watch, bundle = self.fixture(self.TIMEOUT)
        code, end, calls = self.replace(watch, bundle, status=automation.STUCK)
        self.assertEqual(code, automation.EXIT_WATCH_REMAINDER)
        self.assertEqual(calls, 0)
        self.assertIsNone(end["signal"])

    def test_stop_during_relaunch_wait_keeps_the_confirmed_end(self):
        watch, _ = self.fixture("", exited=False)
        watch.record.update(last_end={"reason": "an earlier end"})
        self.clock.hooks.append(lambda _: watch.stop.set())
        with mock.patch.object(watch, "end_all") as end_all:
            self.assertEqual(watch.replace(self.REASON), 0)
            end_all.assert_not_called()
        self.assertEqual(watch.record.data["state"], automation.STOPPED)
        self.assertEqual(watch.record.data["last_end"]["reason"], self.REASON)
        self.assertEqual(watch.record.data["last_end"]["thermal"], 2)

    def test_latched_approval_keeps_the_confirmed_end_and_deduplicates(self):
        watch, _ = self.fixture("", exited=False)
        watch.latch.set("observed", "synthetic-host", watch.observer.scan.path, "already latched")
        before = watch.latch.read()
        with mock.patch.object(watch, "end_all") as end_all:
            self.assertEqual(watch.replace(self.REASON), automation.EXIT_NEEDS_APPROVAL)
            first = watch.record.data["last_end"]
            self.assertEqual(first["reason"], self.REASON)
            self.clock.advance(5)
            self.assertEqual(watch.replace(self.REASON), automation.EXIT_NEEDS_APPROVAL)
            self.assertEqual(watch.record.data["last_end"], first)
            end_all.assert_not_called()
        self.assertEqual(watch.latch.read(), before)

    def test_watch_started_after_the_death_records_the_host_despite_the_latch(self):
        watch, bundle = self.fixture(self.TIMEOUT)
        self.clock.hooks.append(
            lambda _: watch.stop.set() if watch.record.data.get("last_end") else None
        )
        with (
            mock.patch.object(automation, "recorded_supervisor", return_value=None),
            mock.patch.object(automation, "recent_reexecs", return_value=[]),
            mock.patch.object(watch, "end_all") as end_all,
            mock.patch.object(automation.subprocess, "run", side_effect=self.summary(bundle)),
        ):
            self.assertEqual(watch.run(), 0)
            end_all.assert_not_called()
        self.assertEqual(watch.record.data["last_end"]["classification"], self.KILLED)
        self.assertEqual(watch.record.data["last_end"]["heartbeat_time"], self.heartbeat["time"])

    def test_parked_restart_replaces_older_end_evidence_and_enriches_locally(self):
        watch, bundle = self.fixture(self.TIMEOUT, exited=False)
        watch.record.update(last_end_host="earlier", last_end={"reason": "earlier end"})
        observed_basic = []

        def finish_log(_clock):
            last = watch.record.data["last_end"]
            if watch.record.data["last_end_host"] != self.heartbeat["nonce"]:
                return
            if "signal" in last:
                watch.stop.set()
            elif not observed_basic:
                observed_basic.append(dict(last))
                with Path(watch.observer.scan.path).open("a") as stream:
                    stream.write(self.EXIT)

        deadline = self.clock.monotonic() + 95
        self.clock.hooks.extend(
            (finish_log, lambda clock: watch.stop.set() if clock.monotonic() >= deadline else None)
        )
        with (
            mock.patch.object(automation, "recorded_supervisor", return_value=None),
            mock.patch.object(automation.subprocess, "run", side_effect=self.summary(bundle)),
            mock.patch.object(automation, "host_state", return_value=self.heartbeat) as read,
            mock.patch.object(watch, "end_all") as end,
            mock.patch.object(watch, "start_attempt") as start,
        ):
            self.assertEqual(watch.run(), 0)
        self.assertEqual(len(observed_basic), 1)
        self.assertEqual(observed_basic[0]["heartbeat_time"], self.heartbeat["time"])
        self.assertEqual(watch.record.data["last_end"]["classification"], self.KILLED)
        self.assertEqual(watch.record.data["last_end"]["time"], observed_basic[0]["time"])
        self.assertEqual(read.call_count, 3)
        end.assert_not_called()
        start.assert_not_called()

    def test_recovery_during_relaunch_wait_invalidates_the_provisional_end(self):
        watch, bundle = self.fixture("", exited=False)
        initial_beat = self.heartbeat["time"]

        def recover(_):
            self.assertEqual(watch.record.data["last_end"]["heartbeat_time"], initial_beat)
            self.heartbeat.update(time=initial_beat + 1, thermal=3)

        self.clock.hooks.append(recover)
        self.assertIs(watch.replace(self.REASON), automation.AGAIN)
        self.clock.hooks.clear()
        self.assertIsNone(watch.record.data["last_end"])
        with watch.observer.scan.path.open("a") as log:
            log.write(self.TIMEOUT + self.EXIT)
        watch.observer.verdict["beat"] = self.heartbeat["time"]
        code, end, _ = self.replace(watch, bundle)
        self.assertEqual(code, automation.EXIT_NEEDS_APPROVAL)
        self.assertEqual(end["heartbeat_time"], initial_beat + 1)
        self.assertEqual(end["thermal"], 3)

    def test_restart_adoption_clears_only_its_own_provisional_end(self):
        old, _ = self.fixture("", exited=False)
        self.clock.hooks.append(lambda _: old.stop.set())
        self.assertEqual(old.replace(self.REASON), 0)
        self.clock.hooks.clear()
        self.assertIn("heartbeat_time", old.record.data["last_end"])
        new, bundle = self.fixture(self.TIMEOUT)
        self.heartbeat.update(time=self.heartbeat["time"] + 1, thermal=3)
        new.adopt()
        self.assertIsNone(new.record.data["last_end"])
        new.observer.verdict["beat"] = self.heartbeat["time"]
        _, end, _ = self.replace(new, bundle)
        self.assertEqual(end["heartbeat_time"], self.heartbeat["time"])
        self.assertEqual(end["thermal"], 3)

    def test_ordinary_progress_after_an_unreadable_recheck_refreshes_the_next_end(self):
        self.heartbeat.update(time=10000, thermal=0)
        watch, bundle = self.fixture("", exited=False)
        observer = watch.observer
        observer.on_progress = watch.progress
        watch.adopt()
        with (
            mock.patch.object(automation, "WATCH_RUNNER_WAIT", automation.WATCH_POLL),
            mock.patch.object(automation, "host_state", side_effect=[self.heartbeat, None]),
        ):
            self.assertIs(watch.replace(self.REASON), automation.AGAIN)
        self.assertEqual(watch.record.data["last_end"]["heartbeat_time"], 10000)
        self.assertEqual(watch.record.data["last_end"]["thermal"], 0)

        with (
            mock.patch.object(automation, "recorded_supervisor", return_value=None),
            mock.patch.object(automation, "host_state") as read,
        ):
            for beat in (10001, 10002, 10003):
                self.clock.advance(automation.WATCH_IDLE_HEARTBEAT_INTERVAL)
                read.return_value = dict(self.heartbeat, time=beat, thermal=3)
                self.assertIsNone(observer.check())
                if beat == 10001:
                    self.assertEqual(watch.record.data["last_end"]["heartbeat_time"], 10000)
            self.assertTrue(watch.adopted)
            self.assertFalse(observer.switched)

            with observer.scan.path.open("a") as log:
                log.write(self.TIMEOUT + self.EXIT)
            for _ in range(automation.WATCH_DEAD_PULLS):
                self.clock.advance(automation.WATCH_GONE_AGE)
                reason = observer.check()
            self.assertIsNotNone(reason)
            code, end, _ = self.replace(watch, bundle)
        self.assertEqual(code, automation.EXIT_NEEDS_APPROVAL)
        self.assertEqual((end["heartbeat_time"], end["thermal"]), (10003, 3))

    def test_an_unconfirmed_verdict_leaves_the_previous_end(self):
        watch, _ = self.fixture(self.TIMEOUT)
        watch.record.update(last_end={"reason": "an earlier end"})
        with mock.patch.object(automation, "host_state", return_value=None):
            self.assertIs(watch.replace(self.REASON), automation.AGAIN)
        self.assertEqual(watch.record.data["last_end"], {"reason": "an earlier end"})


class RecordTests(WatchTestCase):
    """The watch's record says why the owner is needed."""

    CASES = (
        (
            "quiet",
            (
                "xcodebuild started the runner again at ",
                "shows neither a restart notice nor a run of no tests",
                "so the device may have asked for an approval nobody gave",
            ),
        ),
        (
            "authentication",
            (
                "the system cancelled the approval prompt, as when the screen locks during it",
                'Code=-4 "UI canceled by system."',
            ),
        ),
        (
            "timeout",
            (
                "the approval prompt was not answered in time",
                "Timed out while enabling automation mode",
            ),
        ),
    )

    def test_the_record_says_why_the_owner_is_needed(self) -> None:
        # Rule: the record `status` shows names the cause: a runner xcodebuild
        # started again that the log does not show initialized, or the
        # failure text of a device that would not enable automation (a locked
        # screen cancels the prompt), and a later watch refuses with the same
        # words.
        for failure, expected in self.CASES:
            with self.subTest(failure):
                self.setUp()
                self.device.scenarios([{"kind": "serve"}])
                first = self.watch_over_host()
                self.device.control(first, f"relaunch-{failure}")
                self.parked(self.last_watch)
                detail = self.record()["detail"]
                latch = automation.ApprovalLatch(self.options("status")).read()
                for text in expected:
                    self.assertIn(text, detail)
                    self.assertIn(text, latch["detail"])
                self.assert_ended_for(detail)
                summary = automation.watch_summary(self.options("status"))
                self.assertEqual(summary["detail"], detail)
                self.assertEqual(self.last_watch.end(), 0)
                self.parked(self.run_watch())
                self.assertIn(expected[0], self.record()["detail"])

    GENERIC = "the host that ended: its heartbeat stopped"

    def assert_ended_for(self, detail: str) -> str:
        """The record ends with the reason the watch called the host dead, as it
        recorded it in `last_end`, which is not the generic fallback; returns
        that reason."""
        reason = self.record()["last_end"]["reason"]
        self.assertTrue(detail.endswith(f"(the host that ended: {reason})"), (detail, reason))
        self.assertNotIn(self.GENERIC, detail)
        self.assertNotEqual(reason, "its heartbeat stopped")
        return reason

    def test_the_record_gives_the_reason_the_host_was_called_dead_in_either_order(self) -> None:
        # Rule: the watch calls a host dead for one of two reasons when xcodebuild
        # started the runner again and the log says nothing of it: its
        # supervisor ended (xcodebuild exited), or the logged relaunch and the
        # stale heartbeat came first. Which it is depends on how soon xcodebuild
        # exits after the relaunch notice, which the test sets, and the record
        # carries that reason, not a generic one.
        orders = (
            (
                "the supervisor ended first",
                {"quiet_exit_after": 0},
                {"WATCH_GONE_AGE": 4.0},
                "the supervisor ended (xcodebuild exited with status 65)",
            ),
            (
                "the relaunch was seen first",
                {"quiet_exit_after": 60},
                {},
                "xcodebuild started the runner again, so the host's runner ended",
            ),
        )
        for what, scenario, constants, stem in orders:
            with self.subTest(what):
                self.setUp()
                self.tune(**constants)
                self.device.scenarios([dict(kind="serve", **scenario)])
                first = self.watch_over_host()
                self.device.control(first, "relaunch-quiet")
                self.parked(self.last_watch)
                reason = self.assert_ended_for(self.record()["detail"])
                self.assertTrue(reason.startswith(stem), reason)
                latch = automation.ApprovalLatch(self.options("status")).read()
                self.assertEqual(latch["kind"], "possible")
                self.invoked(1)

    def test_a_runner_that_never_served_is_named_with_its_time(self) -> None:
        self.tune(WATCH_RUNNER_WAIT=1.0)
        self.device.scenarios([{"kind": "serve"}, {"kind": "up-silent"}])
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.parked(self.last_watch)
        detail = self.record()["detail"]
        self.assertIn("a runner came up at ", detail)
        self.assertIn("that did not serve, and its log does not say why", detail)


class StuckWatchTests(unittest.TestCase):
    """What a command and `status` make of a watch whose loop stopped turning:
    the watch stamps `turn_at` in its record, and a running watch whose stamp
    is old is no watch."""

    def setUp(self) -> None:
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.clock = ManualClock()
        self.messages: list[str] = []
        patcher = mock.patch.object(automation, "log", self.messages.append)
        patcher.start()
        self.addCleanup(patcher.stop)

    def options(self, *command: str):
        return automation.parse(
            ["--device", "00000000-0000000000000000", "--state-dir", self.scratch.name, *command]
        )

    def record(self, **fields) -> None:
        directory = Path(self.scratch.name) / "00000000-0000000000000000"
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "watch.json").write_text(json.dumps(fields))

    def wait_for_replacement(self) -> float:
        """How long a command waits for the watch, on the manual clock."""
        began = self.clock.monotonic()
        with mock.patch.object(automation, "watcher_pid", lambda options: 1):
            automation.wait_for_replacement(self.options("ping"), self.clock)
        return self.clock.monotonic() - began

    def told(self) -> list[str]:
        return [message for message in self.messages if "has not turned its loop" in message]

    def test_a_command_does_not_wait_for_a_watch_whose_stamp_is_too_old(self) -> None:
        # Rule: a `watching` record not stamped for WATCH_STUCK_AGE is no watch:
        # the command goes to the host at once, with one line saying so. (It
        # waited WATCH_COMMAND_WAIT and failed, while the host answered, when the
        # watch froze in a system call.)
        now = self.clock.time()
        self.record(
            state=automation.WATCHING,
            alive_at=now - 300,
            turn_at=now - automation.WATCH_STUCK_AGE - 5,
        )
        self.assertEqual(self.wait_for_replacement(), 0)
        self.assertEqual(len(self.told()), 1, self.messages)
        self.assertIn("without it", self.told()[0])

    def test_a_watch_that_stamps_in_time_is_still_waited_for(self) -> None:
        # Rule: the short wait for a watch that is really replacing a host
        # stays: a fresh stamp with no fresh heartbeat waits for the heartbeat.
        def stamp(clock) -> None:
            self.record(state=automation.RESTARTING, alive_at=0, turn_at=clock.time())

        stamp(self.clock)
        self.clock.hooks.append(stamp)
        with self.assertRaises(automation.NoHost) as raised:
            self.wait_for_replacement()
        self.assertIn("still being replaced", str(raised.exception))
        self.assertEqual(self.told(), [])

    def test_a_watch_of_an_older_script_has_no_stamp_and_is_not_judged(self) -> None:
        # Rule: a record without `turn_at` is what a running watch of the
        # previous script writes; it keeps the wait it always had.
        self.record(state=automation.WATCHING, alive_at=0)
        with self.assertRaises(automation.NoHost):
            self.wait_for_replacement()
        self.assertEqual(self.told(), [])

    def test_a_step_that_said_it_would_be_quiet_is_not_stuck_until_it_overruns(self) -> None:
        # Rule: a bounded long step (the device's report preflight) states how
        # long the loop may not turn in `quiet_until`; the age counts from the
        # later of the stamp and that time.
        now = self.clock.time()
        self.record(
            state=automation.RESTARTING, alive_at=0, turn_at=now - 600, quiet_until=now + 1000
        )
        with self.assertRaises(automation.NoHost):
            self.wait_for_replacement()
        self.assertEqual(self.told(), [])
        self.record(
            state=automation.RESTARTING, alive_at=0, turn_at=now - 600, quiet_until=now - 500
        )
        self.assertEqual(self.wait_for_replacement(), 0)
        self.assertEqual(len(self.told()), 1)

    def test_a_stuck_replacement_is_not_waited_for_either(self) -> None:
        # Rule: a watch that began a replacement and stopped turning is as much
        # no watch as one that was watching.
        now = self.clock.time()
        self.record(
            state=automation.RESTARTING, alive_at=0, turn_at=now - automation.WATCH_STUCK_AGE - 1
        )
        self.assertEqual(self.wait_for_replacement(), 0)
        self.assertEqual(len(self.told()), 1)

    def test_status_says_stuck_with_the_age_and_a_plain_sentence(self) -> None:
        # Rule: `status` reports `stuck` for a running watch whose stamp is old
        # (the lock proves it runs), and names how long its loop did not turn.
        options = self.options("watch")
        lock = automation.WatchLock(options)
        self.assertTrue(lock.acquire())
        self.addCleanup(lock.release)
        now = time.time()
        self.record(state=automation.WATCHING, alive_at=now - 500, turn_at=now - 500)
        summary = automation.watch_summary(options)
        self.assertTrue(summary["running"])
        self.assertIn("has not turned for 5", summary["stuck"])
        self.assertIn("without it", summary["stuck"])
        self.assertGreater(summary["turn_age_s"], 499)
        # A watch that turned lately says nothing of it.
        self.record(state=automation.WATCHING, alive_at=now, turn_at=now - 20)
        summary = automation.watch_summary(options)
        self.assertNotIn("stuck", summary)
        self.assertLess(summary["turn_age_s"], 25)

    def test_a_stuck_stamp_of_a_watch_that_ended_is_not_reported(self) -> None:
        # Rule: only a running watch can be stuck; the lock says whether one runs.
        now = time.time()
        self.record(state=automation.STOPPED, alive_at=now - 500, turn_at=now - 500)
        summary = automation.watch_summary(self.options("watch"))
        self.assertFalse(summary["running"])
        self.assertNotIn("stuck", summary)

    def test_the_watch_stamps_its_record_at_least_every_thirty_seconds(self) -> None:
        # Rule: `turn_at` is never older than 30 s while the loop turns, and is
        # not written on every turn.
        options = self.options("watch")
        watch = automation.Watch(options, threading.Event(), self.clock)
        watch.record.update(state=automation.WATCHING)
        writes = set()
        for _ in range(300):
            self.clock.advance(1)
            watch.turn()
            stamp = automation.read_watch_record(options)["turn_at"]
            self.assertLessEqual(self.clock.time() - stamp, 30)
            writes.add(stamp)
        self.assertLess(len(writes), 60)
        self.assertGreater(len(writes), 10)

    def test_a_quiet_step_is_told_to_the_record_and_to_the_watchdog(self) -> None:
        options = self.options("watch")
        watch = automation.Watch(options, threading.Event(), self.clock)
        with watch.quiet(900):
            record = automation.read_watch_record(options)
            self.assertAlmostEqual(record["quiet_until"], self.clock.time() + 900, delta=1)
            self.clock.advance(800)
            self.assertEqual(watch.alive.idle(), 0)
            self.clock.advance(200)
            self.assertAlmostEqual(watch.alive.idle(), 100, delta=1)
        self.assertEqual(automation.read_watch_record(options)["quiet_until"], 0)
        self.assertEqual(watch.alive.idle(), 0)

    def test_the_report_preflight_of_a_launch_is_a_quiet_step(self) -> None:
        # Rule: the preflight can take as long as the device's reports need
        # (minutes); the launch says so, so that the loop that is inside it is
        # not a stuck one.
        events: list[str] = []

        @contextlib.contextmanager
        def quiet():
            events.append("enter")
            yield
            events.append("exit")

        device = FakeDevice()
        self.addCleanup(device.cleanup)
        options = automation.parse(
            [
                "--device",
                device.udid,
                "--state-dir",
                str(device.state_dir),
                "--derived-data",
                str(device.derived),
                "start",
            ]
        )
        with mock.patch.object(
            automation, "check_report_slots", lambda *args: events.append("preflight") or False
        ):
            with self.assertRaises(automation.LaunchRefused):
                automation.launch_host(options, quiet=quiet)
        self.assertEqual(events, ["enter", "preflight", "exit"])


class WatchdogTests(unittest.TestCase):
    """The watch's own watchdog: a thread that sees the loop from outside."""

    def setUp(self) -> None:
        self.clock = ManualClock()
        self.stamp = automation.LoopStamp(self.clock)
        self.stop = threading.Event()
        self.fired: list = []
        self.dog = automation.Watchdog(
            self.stamp,
            self.stop,
            lambda *what: self.fired.append(what),
            poll=0.05,
            limit=600,
            grace=60,
        )

    def test_a_loop_idle_for_the_limit_is_stuck(self) -> None:
        self.clock.advance(599)
        self.assertIsNone(self.dog.verdict())
        self.clock.advance(2)
        self.assertEqual(self.dog.verdict()[0], "stuck")
        self.stamp.touch()
        self.assertIsNone(self.dog.verdict())

    def test_a_quiet_step_is_given_its_time_and_no_more(self) -> None:
        self.stamp.quiet_for(1000)
        self.clock.advance(1500)
        self.assertIsNone(self.dog.verdict())
        self.clock.advance(150)
        self.assertEqual(self.dog.verdict()[0], "stuck")

    def test_a_watch_told_to_end_is_given_the_grace_not_the_limit(self) -> None:
        self.stop.set()
        self.assertIsNone(self.dog.verdict())  # the poll that sees the request
        self.clock.advance(59)
        self.assertIsNone(self.dog.verdict())
        self.clock.advance(2)
        self.assertEqual(self.dog.verdict()[0], "stop")

    def test_the_thread_acts_once_on_a_loop_that_stopped_and_not_on_one_that_turns(self) -> None:
        clock = automation.Clock()
        stamp = automation.LoopStamp(clock)
        dog = automation.Watchdog(
            stamp, self.stop, lambda *what: self.fired.append(what), poll=0.02, limit=0.4, grace=0.2
        )
        dog.start()
        self.addCleanup(dog.close)
        deadline = time.monotonic() + 1.0
        while time.monotonic() < deadline:
            stamp.touch()
            time.sleep(0.02)
        self.assertEqual(self.fired, [])
        deadline = time.monotonic() + 5
        while not self.fired and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertEqual(len(self.fired), 1)
        self.assertEqual(self.fired[0][0], "stuck")
        self.assertGreaterEqual(self.fired[0][1], 0.4)
        dog.join(2)
        self.assertFalse(dog.is_alive())

    def test_a_running_watchdog_polls_again_after_false(self) -> None:
        fired = []
        stamp = automation.LoopStamp(automation.Clock())

        def fire(kind, idle):
            fired.append((kind, idle))
            return False if len(fired) < 3 else None

        dog = automation.Watchdog(stamp, self.stop, fire, poll=0.02, limit=0)
        dog.start()
        self.addCleanup(dog.close)
        dog.join(5)
        self.assertFalse(dog.is_alive())
        self.assertEqual([kind for kind, _ in fired], ["stuck"] * 3)
        for (_, earlier), (_, later) in zip(fired, fired[1:]):
            self.assertGreaterEqual(later - earlier, 0.01)


class RestarterTests(unittest.TestCase):
    """What the watchdog does once it fired: stacks, record, start again."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.options = automation.parse(
            ["--device", "synthetic", "--state-dir", self.tmp.name, "watch", "--hours", "3"]
        )
        self.messages: list[str] = []
        self.calls: list = []
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        os.environ.pop(automation.REEXEC_VARIABLE, None)
        os.environ.pop(automation.REEXEC_BACKOFF_VARIABLE, None)
        os.environ.pop(automation.REEXEC_RETRY_COUNT_VARIABLE, None)
        self.real_log = automation.log
        for name, value in (
            ("log", self.messages.append),
            ("dump_stacks", lambda: self.messages.append("STACKS")),
        ):
            patcher = mock.patch.object(automation, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.clock = ManualClock()
        self.watch = automation.Watch(self.options, threading.Event(), clock=self.clock)
        self.watch.invocation = "fixture-watch"
        self.lock_path = self.watch.record.path.with_name("watch.lock")
        automation.write_json(
            self.lock_path, {"pid": os.getpid(), "invocation": self.watch.invocation}
        )
        self.exec_times: list[float] = []
        self.restarter = self.new_restarter()

    def new_restarter(self):
        def execute(*what):
            self.exec_times.append(self.clock.monotonic())
            self.calls.append(("exec", *what))

        return automation.Restarter(
            self.options,
            self.watch,
            before_exec=lambda: self.calls.append(("before",)),
            execute=execute,
            leave=lambda code: self.calls.append(("leave", code)),
            clock=self.clock,
            stop=self.watch.stop,
        )

    def seed_restarts(self, *ages):
        os.environ[automation.REEXEC_VARIABLE] = ",".join(
            str(self.clock.time() - age) for age in ages
        )

    def poll_watchdog(self, *steps):
        dog = automation.Watchdog(automation.LoopStamp(self.clock), self.watch.stop, self.restarter)
        polls = iter(steps)

        def wait(_):
            elapsed = next(polls, None)
            if elapsed is None:
                return True
            self.clock.advance(elapsed)
            return False

        with mock.patch.object(dog.done, "wait", side_effect=wait):
            dog.run()

    def record(self) -> dict:
        return automation.read_watch_record(self.options)

    def status(self, pid=os.getpid()):
        stdout = io.StringIO()
        with (
            contextlib.redirect_stdout(stdout),
            mock.patch.object(automation, "watcher_pid", return_value=pid),
            mock.patch.object(automation, "starting_watches", return_value=[]),
            mock.patch.object(automation.time, "monotonic", self.clock.monotonic),
            mock.patch.object(automation, "host_state", return_value=None),
        ):
            self.assertEqual(automation.command_status(self.options), automation.EXIT_NO_HOST)
        return json.loads(stdout.getvalue())["watch"]

    def test_a_stuck_loop_dumps_stacks_records_the_state_and_starts_again(self) -> None:
        self.restarter("stuck", 612)
        self.assertEqual([call[0] for call in self.calls], ["before", "exec"])
        _, program, arguments, environment = self.calls[1]
        self.assertEqual(program, sys.executable)
        self.assertEqual(arguments, [sys.executable, str(SCRIPT), *self.options.argv])
        self.assertIn("synthetic", arguments)
        self.assertEqual(len(environment[automation.REEXEC_VARIABLE].split(",")), 1)
        self.assertIn("STACKS", self.messages)
        self.assertTrue(
            any(
                "612 s" in message and "stacks of all threads" in message
                for message in self.messages
            ),
            self.messages,
        )
        record = self.record()
        self.assertEqual(record["state"], automation.WATCH_ERROR)
        self.assertTrue(record["detail"].startswith("stuck:"), record)
        self.assertEqual(record["last_stuck"]["action"], "restarted")
        self.assertEqual(record["reexecs"], 1)

    def test_t4_after_three_restarts_the_watch_retries_once_an_hour(self) -> None:
        self.seed_restarts(50, 40)
        self.restarter("stuck", 700)
        self.assertEqual(self.calls[-1][0], "exec")
        environment = self.calls[-1][3]
        self.assertEqual(len(environment[automation.REEXEC_VARIABLE].split(",")), 3)
        self.calls.clear()
        os.environ.update(environment)
        self.restarter = self.new_restarter()

        limit = automation.WATCH_LOOP_STUCK
        hour = 3600
        began = self.clock.monotonic()
        self.poll_watchdog(limit, hour - 1, 1)
        self.assertEqual([call[0] for call in self.calls], ["before", "exec"])
        self.assertEqual(self.exec_times[-1], began + limit + hour)

        for _ in range(2):
            previous = self.exec_times[-1]
            os.environ.update(self.calls[-1][3])
            self.calls.clear()
            self.restarter = self.new_restarter()
            self.poll_watchdog(limit, hour - limit - 1, 1)
            self.assertEqual([call[0] for call in self.calls], ["before", "exec"])
            self.assertEqual(self.exec_times[-1], previous + hour)

        degraded = [message for message in self.messages if "degraded:" in message]
        self.assertEqual(len(degraded), 6)
        self.assertIn(
            "degraded: 3 restarts in the last hour, last cause: the loop did not turn for 600 s",
            degraded[0],
        )
        for index, message in enumerate(degraded[1::2], 1):
            self.assertIn(f"degraded: retry {index} after back-off", message)
        self.assertIn("1 retry since back-off began", degraded[2])
        self.assertIn("2 retries since back-off began", degraded[4])

    def test_t6_degraded_reaches_stderr_even_while_the_record_write_is_held(self) -> None:
        self.seed_restarts(50, 40, 30)
        self.watch.record.update(state=automation.WATCHING, turn_at=self.clock.time())
        entered, release, saved = threading.Event(), threading.Event(), threading.Event()
        write_json = automation.write_json

        def held_write(path, data):
            entered.set()
            if release.wait(5):
                write_json(path, data)
                saved.set()

        job_log = io.StringIO()
        with (
            contextlib.redirect_stderr(job_log),
            mock.patch.object(automation, "log", self.real_log),
            mock.patch.object(automation, "write_json", side_effect=held_write),
            mock.patch.object(automation, "WATCH_DOG_WRITE_WAIT", 0.1),
        ):
            try:
                self.assertIs(self.restarter("stuck", 700), False)
                self.assertTrue(entered.wait(5))
                self.assertFalse(saved.is_set())
                self.assertNotIn("degraded", self.status())
                self.assertIn(
                    "degraded: 3 restarts in the last hour, last cause: "
                    "the loop did not turn for 700 s",
                    job_log.getvalue(),
                )
            finally:
                release.set()
                self.assertTrue(saved.wait(5))

        self.assertIn("3 restarts in the last hour", self.status()["degraded"])
        self.clock.advance(1)
        self.watch.turn()
        self.assertNotIn("degraded", self.status())

    def test_a_late_diagnostic_cannot_roll_back_a_published_turn(self) -> None:
        self.seed_restarts(50, 40, 30)
        self.watch.record.update(state=automation.WATCHING, turn_at=self.clock.time())
        self.clock.advance(automation.WATCH_LOOP_STUCK)
        serialized, release, published = (threading.Event() for _ in range(3))
        replace = os.replace

        def delayed_replace(source, destination):
            if threading.current_thread() is threading.main_thread():
                return replace(source, destination)
            serialized.set()
            if release.wait(5):
                replace(source, destination)
                published.set()

        with (
            mock.patch.object(os, "replace", side_effect=delayed_replace),
            mock.patch.object(automation, "WATCH_DOG_WRITE_WAIT", 0.1),
        ):
            try:
                self.assertIs(self.restarter("stuck", automation.WATCH_LOOP_STUCK), False)
                self.assertTrue(serialized.wait(5))
                self.clock.advance(1)
                self.watch.turn()
                self.watch.record.update(restarts=2, restart_times=[self.clock.time()])
                current = self.record()
                self.assertEqual(current["turn_mono"], self.clock.monotonic())
            finally:
                release.set()
                self.assertTrue(published.wait(5))
        self.assertEqual(self.record(), current)
        self.assertNotIn("degraded", self.status())

    def test_a_new_stall_inside_backoff_reports_once_and_keeps_the_deadline(self) -> None:
        limit = automation.WATCH_LOOP_STUCK
        self.watch.record.update(state=automation.WATCHING, turn_at=self.clock.time())
        self.clock.advance(limit)
        self.seed_restarts(50, 40, 30)
        self.assertIs(self.restarter("stuck", limit), False)
        deadline = self.clock.monotonic() + 3600

        self.clock.advance(10)
        self.watch.turn()
        self.assertNotIn("degraded", self.status())
        self.clock.advance(limit)
        self.messages.clear()
        self.assertIs(self.restarter("stuck", limit), False)
        self.assertIn("waiting for the first retry", self.status().get("degraded", ""))
        self.clock.advance(1)
        self.assertIs(self.restarter("stuck", limit + 1), False)
        self.assertEqual(self.messages.count("STACKS"), 1)
        self.assertEqual(sum("degraded:" in message for message in self.messages), 1)

        elapsed = deadline - self.clock.monotonic()
        self.clock.advance(elapsed)
        self.restarter("stuck", limit + 1 + elapsed)
        self.assertEqual(self.exec_times, [deadline])
        self.assertEqual(self.messages.count("STACKS"), 1)

    def test_a_new_stall_after_backoff_uses_normal_restart_accounting(self) -> None:
        limit = automation.WATCH_LOOP_STUCK
        self.seed_restarts(50, 40, 30)
        self.assertIs(self.restarter("stuck", limit), False)

        self.clock.advance(3601)
        self.watch.turn()
        self.clock.advance(limit)
        self.messages.clear()
        self.restarter("stuck", limit)
        self.assertEqual(self.exec_times, [self.clock.monotonic()])
        self.assertNotIn(automation.REEXEC_BACKOFF_VARIABLE, self.calls[-1][3])
        self.assertNotIn(automation.REEXEC_RETRY_COUNT_VARIABLE, self.calls[-1][3])
        self.assertEqual(self.messages.count("STACKS"), 1)
        self.assertFalse(any("degraded:" in message for message in self.messages))

    def test_an_inherited_backoff_reports_a_stalled_start_before_retrying(self) -> None:
        limit = automation.WATCH_LOOP_STUCK
        self.clock.advance(limit)
        self.seed_restarts(50, 40, 30)
        self.assertIs(self.restarter("stuck", limit), False)
        self.clock.advance(3600)
        self.restarter("stuck", limit + 3600)
        previous = self.exec_times[-1]
        os.environ.update(self.calls[-1][3])

        self.restarter = self.new_restarter()
        self.restarter.watch = None
        self.messages.clear()
        before = self.record()
        self.poll_watchdog(limit, 1, 3599 - limit)
        self.assertEqual(self.exec_times[-1], previous + 3600)
        self.assertEqual(self.record(), before)
        self.assertEqual(self.messages.count("STACKS"), 1)
        self.assertTrue(
            any(
                "1 retry since back-off began, last cause: the start "
                "of the watch did not finish" in message
                for message in self.messages
            )
        )
        self.assertNotIn("degraded", self.status(pid=None))

    def test_old_degradation_is_hidden_from_a_new_lock_holder(self) -> None:
        self.seed_restarts(50, 40, 30)
        self.assertIs(self.restarter("stuck", 700), False)
        self.assertIn("degraded", self.status())
        self.assertNotIn("degraded", self.status(pid=0))
        # Check the interval after lock acquisition and before the new turn,
        # including a reboot whose uptime now overlaps the old report.
        automation.write_json(
            self.lock_path, {"pid": os.getpid(), "invocation": "new-fixture-watch"}
        )
        self.assertNotIn("degraded", self.status())

    def test_backoff_deadline_must_be_finite_and_in_the_next_hour(self) -> None:
        now = self.clock.monotonic()
        for raw in ("bogus", "nan", "inf", "-inf", str(now), str(now - 1), str(now + 3601)):
            with self.subTest(raw=raw):
                os.environ[automation.REEXEC_BACKOFF_VARIABLE] = raw
                self.assertEqual(self.new_restarter().retry_at, 0)
        os.environ[automation.REEXEC_BACKOFF_VARIABLE] = str(now + 3600)
        self.assertEqual(self.new_restarter().retry_at, now + 3600)

    def test_a_stalled_log_is_reopened_for_a_new_stall_or_retry(self) -> None:
        for next_stall in (True, False):
            with self.subTest(next_stall=next_stall):
                self.messages.clear()
                self.seed_restarts(50, 40, 30)
                restarter = self.new_restarter()
                # The degraded notice times out. The sidecar remains writable.
                with mock.patch.object(
                    restarter, "bounded", side_effect=[False, True, True]
                ) as work:
                    self.assertIs(restarter("stuck", 600), False)
                    self.assertEqual(work.call_count, 2)
                self.assertTrue(restarter.silent)
                if next_stall:
                    self.clock.advance(610)
                    self.assertIs(restarter("stuck", 600), False)
                    self.assertIn("STACKS", self.messages)
                else:
                    self.clock.advance(3600)
                    restarter("stuck", 4200)
                    self.assertTrue(
                        any("degraded: retry 1" in message for message in self.messages)
                    )
                self.assertFalse(restarter.silent)

    def test_starts_older_than_the_window_do_not_count(self) -> None:
        self.seed_restarts(*(automation.WATCH_REEXEC_WINDOW + age for age in (10, 20, 30, 40)))
        self.restarter("stuck", 700)
        self.assertEqual(self.calls[-1][0], "exec")
        self.assertEqual(len(self.calls[-1][3][automation.REEXEC_VARIABLE].split(",")), 1)

    def test_a_watch_told_to_end_ends_and_is_not_started_again(self) -> None:
        self.seed_restarts(50, 40, 30)
        self.assertIs(self.restarter("stuck", 700), False)
        self.watch.stop.set()
        self.poll_watchdog(1, automation.WATCH_STOP_GRACE)
        self.assertEqual(self.calls, [("leave", automation.EXIT_WATCH_STUCK)])
        record = self.record()
        self.assertEqual(record["state"], automation.STOPPED)
        self.assertEqual(record["last_stuck"]["action"], "ended")

    def test_a_request_to_end_that_comes_before_the_start_ends_the_watch_instead(self) -> None:
        # Rule: a SIGTERM that arrives while the watchdog prepares the start
        # (what the watch releases) is not swallowed by the new image: the
        # watch ends.
        stop = threading.Event()
        restarter = automation.Restarter(
            self.options,
            self.watch,
            before_exec=stop.set,
            execute=lambda *what: self.calls.append(("exec", *what)),
            leave=lambda code: self.calls.append(("leave", code)),
            stop=stop,
        )
        restarter("stuck", 700)
        self.assertEqual(self.calls, [("leave", automation.EXIT_WATCH_STUCK)])
        self.assertEqual(self.record()["state"], automation.STOPPED)
        self.assertEqual(self.record()["last_stuck"]["action"], "ended")

    def test_a_start_that_cannot_be_made_ends_the_watch(self) -> None:
        def refuse(*what):
            raise OSError("no such interpreter")

        restarter = automation.Restarter(
            self.options,
            self.watch,
            execute=refuse,
            leave=lambda code: self.calls.append(("leave", code)),
        )
        restarter("stuck", 700)
        self.assertEqual(self.calls, [("leave", automation.EXIT_FAILED)])

    def test_the_dump_names_the_file_being_opened(self) -> None:
        # What a stack cannot say: the path the blocked thread was opening.
        entered, release = threading.Event(), threading.Event()

        def hold() -> None:
            with automation.opening("/state/host.json"):
                entered.set()
                release.wait(10)

        thread = threading.Thread(target=hold, daemon=True)
        thread.start()
        self.assertTrue(entered.wait(5))
        try:
            self.restarter("stuck", 700)
        finally:
            release.set()
            thread.join(5)
        self.assertTrue(
            any(
                "files being opened or read" in message and "/state/host.json" in message
                for message in self.messages
            ),
            self.messages,
        )
        self.assertEqual(automation.opening_text(), "")

    def test_a_start_that_stalled_before_the_watch_existed_starts_again_without_a_record(
        self,
    ) -> None:
        # Rule: taking the lock is the first file the watch opens, and a start
        # that stalls there is acted on as a loop is: the stacks, a start again
        # (the count carries over), and no record, which is the lock holder's.
        before = self.record()
        starting = automation.Restarter(
            self.options,
            None,
            execute=lambda *what: self.calls.append(("exec", *what)),
            leave=lambda code: self.calls.append(("leave", code)),
        )
        starting("stuck", 700)
        self.assertEqual([call[0] for call in self.calls], ["exec"])
        self.assertEqual(len(self.calls[0][3][automation.REEXEC_VARIABLE].split(",")), 1)
        self.assertIn("STACKS", self.messages)
        self.assertTrue(
            any(
                "the start of the watch has not finished for 700 s" in message
                for message in self.messages
            ),
            self.messages,
        )
        self.assertEqual(self.record(), before)
        self.calls.clear()
        os.environ[automation.REEXEC_VARIABLE] = ",".join(
            str(time.time() - age) for age in (50, 40, 30)
        )
        self.assertIs(starting("stuck", 700), False)
        self.assertEqual(self.calls, [])
        self.assertTrue(any("degraded: 3 restarts" in message for message in self.messages))
        starting("stop", 75)
        self.assertEqual(self.calls, [("leave", automation.EXIT_WATCH_STUCK)])
        self.assertEqual(self.record(), before)


class StartTests(unittest.TestCase):
    """`watch` starts its watchdog before it opens anything in the state
    directory."""

    def test_the_watchdog_runs_before_the_lock_is_made_and_taken(self) -> None:
        # Rule: a start that stalls opening the lock is as stuck as a loop, so
        # the watchdog is already there when the lock is made and taken, and
        # ends with the watch.
        def watching() -> bool:
            return any(
                thread.name == "watch-watchdog" and thread.is_alive()
                for thread in threading.enumerate()
            )

        seen: list = []

        class Lock:
            def __init__(self, options) -> None:
                seen.append(("made", watching()))

            def acquire(self) -> bool:
                seen.append(("taken", watching()))
                return False

            def release(self) -> None:
                seen.append(("released", None))

        with tempfile.TemporaryDirectory() as state:
            options = automation.parse(
                ["--device", "synthetic", "--state-dir", state, "watch", "--hours", "3"]
            )
            result: list = []
            with (
                mock.patch.object(automation, "WatchLock", Lock),
                mock.patch.object(automation, "log", lambda message: None),
            ):
                # A thread of its own: the signals are the main thread's.
                runner = threading.Thread(
                    target=lambda: result.append(
                        automation.command_watch(options, threading.Event())
                    )
                )
                runner.start()
                runner.join(30)
        self.assertEqual(result, [automation.EXIT_WATCH_LOCKED])
        self.assertEqual(seen, [("made", True), ("taken", True), ("released", None)])
        deadline = time.monotonic() + 5
        while watching() and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertFalse(watching())


class StartingWatchTests(unittest.TestCase):
    """The processes that run `watch` for a device and hold no lock."""

    def setUp(self) -> None:
        self.options = automation.parse(
            ["--device", "dev-1", "--state-dir", "/state", "watch", "--hours", "3"]
        )
        self.began = time.strftime("%a %b %d %H:%M:%S %Y", time.localtime(time.time() - 100))
        self.holder: int | None = None
        self.rows: list = []

    def scan(self) -> list:
        with (
            mock.patch.object(automation, "watcher_pid", lambda options: self.holder),
            mock.patch.object(automation, "process_table", lambda **kw: self.rows),
            mock.patch.object(automation, "process_instance", lambda pid: (self.began, "")),
        ):
            return automation.starting_watches(self.options)

    @staticmethod
    def row(pid: int, command: str, stat: str = "S") -> tuple:
        return (pid, pid, stat, command)

    def test_a_watch_process_for_this_device_and_state_directory_is_listed_with_its_age(
        self,
    ) -> None:
        script = f"/x/{SCRIPT.name}"
        self.rows = [
            self.row(11, f"python3 {script} --device dev-1 --state-dir /state watch --hours 3"),
            self.row(12, f"python3 {script} --device dev-1 --state-dir /state status"),
            self.row(13, f"python3 {script} --device dev-2 --state-dir /state watch"),
            self.row(14, f"python3 {script} --device dev-1 --state-dir /other watch"),
            self.row(15, "python3 /x/other.py --device dev-1 --state-dir /state watch"),
            self.row(16, f"python3 {script} --device dev-1 --state-dir /state watch", "Z"),
            self.row(17, f"python3 {script} --device dev-1 watch"),
            self.row(18, f"sh -c python3 {script} --device dev-1 --state-dir /state watch"),
            self.row(19, f"python3 {script} --device dev-1 --state-dir /state wait --label watch"),
            self.row(20, f"python3 {script} --device=dev-1 --state-dir=/state/ watch"),
            self.row(21, f"/bin/sh {script} --device dev-1 --state-dir /state watch"),
            # macOS `ps` prints a framework interpreter as Python.app's Python.
            self.row(
                22,
                "/x/Python.framework/Versions/3.9/Resources/Python.app/"
                f"Contents/MacOS/Python {script} --device dev-1 "
                "--state-dir /state watch",
            ),
            self.row(23, f"python3 {script} --device dev-1 --state-dir /state watch --detach"),
            self.row(
                24,
                f"python3 {script} --device dev-1 --state-dir /state "
                "watch --print-launchd-job org.example.watch",
            ),
        ]
        found = self.scan()
        # `--flag=value` and a trailing slash are the same watch, and so is one
        # that `ps` prints as a framework `Python`; a shell that holds the
        # command line, `wait --label watch`, and the commands that start a
        # watch or print its job and take no lock, are not one.
        self.assertEqual(sorted(item["pid"] for item in found), [11, 20, 22])
        self.assertAlmostEqual(found[0]["age_s"], 100, delta=5)

    def test_a_process_that_asks_for_help_is_no_watch_and_prints_nothing_here(self) -> None:
        # `status` prints one JSON document: the help another process asks for
        # (a test, or a person, running the script at that moment) is not part
        # of it.
        script = f"/x/{SCRIPT.name}"
        self.rows = [
            self.row(31, f"python3 {script} --device dev-1 --state-dir /state watch --help"),
            self.row(32, f"python3 {script} --help"),
            self.row(33, f"python3 {script} --device dev-1 --state-dir /state watch -h"),
            self.row(34, f"python3 {script} --device dev-1 --state-dir /state watch --hours"),
        ]
        shown, refused = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(shown), contextlib.redirect_stderr(refused):
            found = self.scan()
        self.assertEqual(found, [])
        self.assertEqual((shown.getvalue(), refused.getvalue()), ("", ""))

    def test_the_process_that_holds_the_lock_and_the_caller_are_not_starting(self) -> None:
        script = f"/x/{SCRIPT.name}"
        self.holder = 21
        self.rows = [
            self.row(21, f"python3 {script} --device dev-1 --state-dir /state watch"),
            self.row(os.getpid(), f"python3 {script} --device dev-1 --state-dir /state watch"),
        ]
        self.assertEqual(self.scan(), [])

    def test_a_start_is_called_late_after_a_minute_and_not_before(self) -> None:
        script = f"/x/{SCRIPT.name}"
        self.rows = [self.row(31, f"python3 {script} --device dev-1 --state-dir /state watch")]
        with tempfile.TemporaryDirectory() as state:
            options = automation.parse(
                ["--device", "dev-1", "--state-dir", state, "watch", "--hours", "3"]
            )
            self.rows = [self.row(31, f"python3 {script} --device dev-1 --state-dir {state} watch")]
            for age, late in ((30, False), (61, True)):
                self.began = time.strftime(
                    "%a %b %d %H:%M:%S %Y", time.localtime(time.time() - age)
                )
                with (
                    mock.patch.object(automation, "process_table", lambda **kw: self.rows),
                    mock.patch.object(automation, "process_instance", lambda pid: (self.began, "")),
                ):
                    summary = automation.watch_summary(options)
                self.assertEqual("starting" in summary, late, summary)
                self.assertEqual("not_started" in summary, late, summary)
                self.assertFalse(summary["running"])


class MonotonicStampTests(unittest.TestCase):
    """What a command and `status` judge a watch by: the monotonic stamps, so
    that a sleep of the Mac or a step of its clock is not a stuck watch."""

    def setUp(self) -> None:
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.clock = ManualClock()
        self.messages: list[str] = []
        patcher = mock.patch.object(automation, "log", self.messages.append)
        patcher.start()
        self.addCleanup(patcher.stop)

    def options(self, *command: str):
        return automation.parse(
            ["--device", "00000000-0000000000000000", "--state-dir", self.scratch.name, *command]
        )

    def record(self, **fields) -> None:
        directory = Path(self.scratch.name) / "00000000-0000000000000000"
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "watch.json").write_text(json.dumps(fields))

    def waited(self) -> float:
        began = self.clock.monotonic()
        with mock.patch.object(automation, "watcher_pid", lambda options: 1):
            automation.wait_for_replacement(self.options("ping"), self.clock)
        return self.clock.monotonic() - began

    def test_the_record_writes_a_monotonic_companion_of_each_time(self) -> None:
        options = self.options("watch")
        record = automation.WatchRecord(options, self.clock)
        now = self.clock.time()
        record.update(turn_at=now, quiet_until=now + 100)
        data = automation.read_watch_record(options)
        self.assertEqual(data["turn_mono"], self.clock.monotonic())
        self.assertEqual(data["quiet_mono"], self.clock.monotonic() + 100)
        record.update(turn_at=now, quiet_until=0)
        self.assertEqual(automation.read_watch_record(options)["quiet_mono"], 0)

    def test_a_sleep_of_the_mac_during_a_replacement_does_not_let_a_command_through(self) -> None:
        # Rule: the watch stamped its turn just before the Mac slept 130 s: the
        # wall clock moved, the monotonic one did not, so the loop did not stop
        # turning, and a command still waits for the replacement.
        options = self.options("watch")
        automation.WatchRecord(options, self.clock).update(
            state=automation.RESTARTING, alive_at=0, turn_at=self.clock.time()
        )
        self.clock.suspend(130)
        waited = self.waited()
        self.assertGreaterEqual(waited, automation.WATCH_STUCK_AGE - 5)
        self.assertEqual(len([m for m in self.messages if "without it" in m]), 1)

    def test_a_forward_step_of_the_clock_is_not_a_stuck_watch_for_status(self) -> None:
        options = self.options("watch")
        lock = automation.WatchLock(options)
        self.assertTrue(lock.acquire())
        self.addCleanup(lock.release)
        wall, mono = time.time(), time.monotonic()
        self.record(
            state=automation.WATCHING, alive_at=wall, turn_at=wall - 500, turn_mono=mono - 5
        )
        summary = automation.watch_summary(options)
        self.assertNotIn("stuck", summary)
        self.assertAlmostEqual(summary["turn_age_s"], 5, delta=2)
        self.record(
            state=automation.WATCHING, alive_at=wall, turn_at=wall - 5, turn_mono=mono - 500
        )
        self.assertIn("stuck", automation.watch_summary(options))

    def test_a_stamp_larger_than_the_clock_is_of_another_boot_and_wall_time_judges(self) -> None:
        now = self.clock.time()
        self.record(
            state=automation.RESTARTING,
            alive_at=0,
            turn_at=now - 130,
            turn_mono=self.clock.monotonic() + 100000,
        )
        self.assertEqual(self.waited(), 0)
        self.assertEqual(len([m for m in self.messages if "without it" in m]), 1)

    def test_the_age_of_a_stamp_is_the_monotonic_one_of_this_boot_and_the_wall_one_otherwise(
        self,
    ) -> None:
        # Rule: a stamp larger than the monotonic clock now was written before
        # the Mac restarted: wall time ages it. One of this boot is aged on
        # the monotonic clock, whatever the wall clock did meanwhile.
        options = self.options("watch")
        now, mono = self.clock.time(), self.clock.monotonic()
        directory = Path(self.scratch.name) / "00000000-0000000000000000"
        directory.mkdir(parents=True, exist_ok=True)
        answered = directory / "answered.json"
        answered.write_text(json.dumps({"time": now - 100, "mono": mono + 100000, "nonce": "h"}))
        self.assertAlmostEqual(automation.answer_age(options, "h", now, mono), 100, delta=1)
        answered.write_text(json.dumps({"time": now - 5000, "mono": mono - 30, "nonce": "h"}))
        self.assertAlmostEqual(automation.answer_age(options, "h", now, mono), 30, delta=1)
        self.assertIsNone(automation.answer_age(options, "other", now, mono))

    def test_a_quiet_time_is_kept_on_the_monotonic_clock_too(self) -> None:
        now = self.clock.time()
        mono = self.clock.monotonic()
        self.record(
            state=automation.RESTARTING,
            alive_at=0,
            turn_at=now - 600,
            turn_mono=mono - 600,
            quiet_until=now - 500,
            quiet_mono=mono + 500,
        )
        with self.assertRaises(automation.NoHost):
            self.waited()
        self.assertEqual([m for m in self.messages if "without it" in m], [])


class StopBoundTests(unittest.TestCase):
    """How long a watch told to end may take, and what is told launchd."""

    def test_the_job_gives_a_watch_the_time_it_needs_to_end(self) -> None:
        options = automation.parse(["--device", "synthetic", "--state-dir", "/state", "watch"])
        job = automation.launchd_job(options, "label")
        self.assertEqual(job["ExitTimeOut"], automation.WATCH_END_WAIT)
        self.assertGreaterEqual(job["ExitTimeOut"], automation.WATCH_STOP_BOUND)
        self.assertEqual(
            automation.WATCH_STOP_BOUND,
            2 * automation.WATCH_DOG_POLL
            + automation.WATCH_STOP_GRACE
            + 3 * automation.WATCH_DOG_WRITE_WAIT,
        )
        self.assertLess(automation.WATCH_STOP_BOUND, automation.WATCH_END_WAIT)

    def test_a_quiet_step_does_not_hold_off_the_end(self) -> None:
        # Rule: told to end during a step that said it would be quiet for an
        # hour, the watch has the grace from the request, not from the end of
        # the quiet time; a loop that turns keeps what it had.
        clock = ManualClock()
        stamp = automation.LoopStamp(clock)
        stop = threading.Event()
        dog = automation.Watchdog(stamp, stop, lambda *what: None, grace=60)
        stamp.quiet_for(automation.WATCH_PREFLIGHT_QUIET)
        stop.set()
        self.assertIsNone(dog.verdict())
        clock.advance(59)
        self.assertIsNone(dog.verdict())
        clock.advance(2)
        verdict = dog.verdict()
        self.assertIsNotNone(verdict)
        self.assertEqual(verdict[0], "stop")

    def test_a_turn_after_the_request_does_not_extend_the_grace(self) -> None:
        # Rule: the grace runs from the first poll that saw the request and
        # from nothing else. The loop was stuck in a 50 s read when the
        # request came; it returns, stamps its progress, and stalls again:
        # the stamp is not a new start of the grace.
        clock = ManualClock()
        stamp = automation.LoopStamp(clock)
        stop = threading.Event()
        dog = automation.Watchdog(stamp, stop, lambda *what: None, grace=60)
        stop.set()
        self.assertIsNone(dog.verdict())
        clock.advance(50)
        stamp.touch()
        self.assertIsNone(dog.verdict())
        clock.advance(9)
        self.assertIsNone(dog.verdict())
        clock.advance(2)
        verdict = dog.verdict()
        self.assertIsNotNone(verdict)
        self.assertEqual(verdict[0], "stop")
        self.assertEqual(verdict[1], 61)


class StopRaceTests(unittest.TestCase):
    """A stop that arrives while the watchdog restarts the watch, and the time
    a stop takes when nothing it touches returns."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.options = automation.parse(
            ["--device", "synthetic", "--state-dir", self.tmp.name, "watch", "--hours", "3"]
        )
        self.calls: list = []
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        os.environ.pop(automation.REEXEC_VARIABLE, None)
        for name, value in (("log", lambda message: None), ("dump_stacks", lambda: None)):
            patcher = mock.patch.object(automation, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.stop = threading.Event()
        self.watch = automation.Watch(self.options, self.stop)

    def test_a_request_during_the_flush_ends_the_watch_instead_of_the_start(self) -> None:
        # Rule: the request comes in the 2 s the flush may take, after the
        # check that follows the steps before it; the new image would never
        # see it, so the watch ends and does not exec.
        steps: list = []

        class Flushing(automation.Restarter):
            def bounded(inner, work, wait=None):
                steps.append(wait)
                if wait == 2:
                    self.stop.set()
                    return True
                return super().bounded(work, wait)

        restarter = Flushing(
            self.options,
            self.watch,
            execute=lambda *what: self.calls.append(("exec", *what)),
            leave=lambda code: self.calls.append(("leave", code)),
            stop=self.stop,
        )
        restarter("stuck", 700)
        self.assertIn(2, steps)
        self.assertEqual(self.calls, [("leave", automation.EXIT_WATCH_STUCK)])
        record = automation.read_watch_record(self.options)
        self.assertEqual(record["state"], automation.STOPPED)
        self.assertEqual(record["last_stuck"]["action"], "ended")

    def test_a_log_that_stalled_is_not_flushed_before_the_start(self) -> None:
        # Rule: the report did not return, so the log is silent: the flush
        # that follows would wait on the same file for its 2 s, and is not made.
        steps: list = []

        class Stalled(automation.Restarter):
            def bounded(inner, work, wait=None):
                steps.append(wait)
                if len(steps) == 1:  # the report
                    return False
                return super().bounded(work, wait)

        restarter = Stalled(
            self.options,
            self.watch,
            execute=lambda *what: self.calls.append(("exec", *what)),
            leave=lambda code: self.calls.append(("leave", code)),
        )
        restarter("stuck", 700)
        self.assertTrue(restarter.silent)
        self.assertNotIn(2, steps)
        self.assertEqual([call[0] for call in self.calls], ["exec"])

    def end_time(self, report_takes: float, stalled: bool) -> float:
        """Seconds from a request to end to the exit of a watch whose loop
        never turns again, whose log and record never answer, on a watchdog
        that polls a hair early (so that its second edge is the one the grace
        falls on); the report takes `report_takes` and does return when
        `stalled` is not set."""
        clock = ManualClock()
        stamp = automation.LoopStamp(clock)
        left: list[float] = []

        class Stalling(automation.Restarter):
            def bounded(inner, work, wait=None):
                budget = automation.WATCH_DOG_WRITE_WAIT if wait is None else wait
                if inner.steps == 0 and not stalled:
                    inner.steps += 1
                    clock.advance(report_takes)
                    return True
                inner.steps += 1
                clock.advance(budget)
                return False

        restarter = Stalling(
            self.options,
            self.watch,
            clock=clock,
            stop=self.stop,
            execute=lambda *what: self.calls.append(("exec", *what)),
            leave=lambda code: left.append(clock.monotonic()),
        )
        restarter.steps = 0
        dog = automation.Watchdog(stamp, self.stop, restarter)
        began = clock.monotonic()
        self.stop.set()
        while True:
            clock.advance(automation.WATCH_DOG_POLL - 0.001)
            verdict = dog.verdict()
            if verdict is not None:
                break
            self.assertLess(clock.monotonic() - began, 1000)
        restarter(*verdict)
        self.assertEqual(self.calls, [])
        self.assertEqual(len(left), 1)
        return left[0] - began

    def test_the_end_of_a_watch_whose_writes_all_stall_stays_under_the_job_bound(self) -> None:
        # Rule: from the request to the exit, with the log and the record
        # stalled for ever (and with a report that just returns and a notice
        # and a record that stall), the watch is gone before launchd's
        # ExitTimeOut and the wait of `stop --force`.
        for report_takes, stalled in ((0, True), (automation.WATCH_DOG_WRITE_WAIT - 0.01, False)):
            with self.subTest(stalled=stalled):
                taken = self.end_time(report_takes, stalled)
                self.assertLessEqual(taken, automation.WATCH_STOP_BOUND)
                self.assertLess(taken, automation.WATCH_END_WAIT)

    def end_time_in_report(self, report_takes: float, stalled: bool, arrives: str) -> float:
        """Seconds from a request to end to the exit of a watch whose loop has
        not turned for WATCH_LOOP_STUCK: the watchdog's verdict is `stuck`, and
        the request comes while its first report runs, as it begins or as it
        ends. The report takes `report_takes` and does return unless `stalled`;
        every other step (the notice, the record) never answers. The watch
        leaves with status 9: it ended on request."""
        clock = ManualClock()
        stamp = automation.LoopStamp(clock)
        arrived: list[float] = []
        left: list[float] = []
        codes: list[int] = []

        class Stalling(automation.Restarter):
            def bounded(inner, work, wait=None):
                budget = automation.WATCH_DOG_WRITE_WAIT if wait is None else wait
                first = inner.steps == 0
                inner.steps += 1
                if first and arrives == "begins":
                    arrived.append(clock.monotonic())
                    self.stop.set()
                if first and not stalled:
                    clock.advance(report_takes)
                    result = True
                else:
                    clock.advance(budget)
                    result = False
                if first and arrives == "ends":
                    arrived.append(clock.monotonic())
                    self.stop.set()
                return result

        restarter = Stalling(
            self.options,
            self.watch,
            clock=clock,
            stop=self.stop,
            execute=lambda *what: self.calls.append(("exec", *what)),
            leave=lambda code: (codes.append(code), left.append(clock.monotonic())),
        )
        restarter.steps = 0
        clock.advance(automation.WATCH_LOOP_STUCK + 1)
        verdict = automation.Watchdog(stamp, self.stop, restarter).verdict()
        self.assertEqual(verdict[0], "stuck")
        restarter(*verdict)
        self.assertEqual(self.calls, [])
        self.assertEqual(codes, [automation.EXIT_WATCH_STUCK])
        self.assertEqual(len(left), 1)
        return left[0] - arrived[0]

    def test_a_request_during_the_report_of_a_stuck_loop_ends_the_watch_within_the_bound(
        self,
    ) -> None:
        # Rule: a request to end that comes while the watchdog makes its first
        # report of a stuck loop (the log and the record stalled for ever) is
        # met by the end that replaces the start again: the watch is gone
        # within WATCH_STOP_BOUND of the request, whether it came as the
        # report began or as it ended, and nothing was started.
        for report_takes, stalled in ((0, True), (automation.WATCH_DOG_WRITE_WAIT - 0.01, False)):
            for arrives in ("begins", "ends"):
                with self.subTest(stalled=stalled, arrives=arrives):
                    self.stop.clear()
                    taken = self.end_time_in_report(report_takes, stalled, arrives)
                    self.assertLessEqual(taken, automation.WATCH_STOP_BOUND)
                    self.assertLess(taken, automation.WATCH_END_WAIT)


class PromptSignalTests(unittest.TestCase):
    """The pieces of the watch that a stalled start or a signal depends on."""

    def test_the_wakeup_descriptor_is_set_before_the_handlers_and_unset_after_them(self) -> None:
        # Rule: a signal that arrives once the handler is the empty one must
        # find the descriptor to write to.
        order: list = []
        stop = threading.Event()
        with (
            mock.patch.object(signal, "signal", lambda number, handler: order.append("handler")),
            mock.patch.object(
                signal, "set_wakeup_fd", lambda fd, **kw: order.append("descriptor") or -1
            ),
        ):
            interrupts = automation.Interrupts(stop)
            interrupts.install()
            interrupts.close()
        self.assertEqual(order[0], "descriptor")
        self.assertEqual(order[1:4], ["handler"] * 3)
        self.assertEqual(order[4:7], ["handler"] * 3)
        self.assertEqual(order[-1], "descriptor")

    def test_every_open_of_the_state_directory_names_its_path_for_the_dump(self) -> None:
        # Rule: the lock and the log of a launch show in the dump as the file
        # being opened.
        locks: list[str] = []
        logs: list[str] = []
        real_os, real_open = os.open, open

        def spy_os(path, *args, **kwargs):
            if str(path).endswith("watch.lock"):
                locks.append(automation.opening_text())
            return real_os(path, *args, **kwargs)

        def spy_open(path, *args, **kwargs):
            logs.append(automation.opening_text())
            return real_open(path, *args, **kwargs)

        with tempfile.TemporaryDirectory() as state:
            options = automation.parse(["--device", "d", "--state-dir", state, "watch"])
            lock = automation.WatchLock(options)
            with mock.patch.object(os, "open", spy_os):
                self.assertTrue(lock.acquire())
                lock.release()
            with mock.patch("builtins.open", spy_open):
                with automation.open_logged(Path(state) / "x.log", "w"):
                    pass
        self.assertEqual(len(locks), 1)
        self.assertIn("watch.lock", locks[0])
        self.assertEqual(len(logs), 1)
        self.assertIn("x.log", logs[0])
        self.assertEqual(automation.opening_text(), "")

    def test_a_breadcrumb_inside_a_breadcrumb_is_given_back(self) -> None:
        with automation.opening("/outer"):
            with automation.opening("/inner"):
                self.assertIn("/inner", automation.opening_text())
            self.assertIn("/outer", automation.opening_text())
        self.assertEqual(automation.opening_text(), "")


class SummaryTests(unittest.TestCase):
    """`watch_summary` and the scan for a watch that cannot take its lock."""

    def setUp(self) -> None:
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.options = automation.parse(
            ["--device", "dev-1", "--state-dir", self.scratch.name, "watch"]
        )

    def test_a_lock_holder_of_pid_zero_is_a_running_watch(self) -> None:
        # Rule: 0 is a watch that runs and cannot be named, not no watch: it
        # is neither "not started" nor spared the stuck check.
        now = time.time()
        automation.write_json(
            automation.state_dir(self.options) / "watch.json",
            {"state": automation.WATCHING, "turn_at": now - 500, "alive_at": now - 500},
        )
        rows = [
            (
                55555,
                55555,
                "S",
                f"python3 /x/{SCRIPT.name} --device dev-1 --state-dir {self.scratch.name} watch",
            )
        ]
        with (
            mock.patch.object(automation, "watcher_pid", lambda o: 0),
            mock.patch.object(automation, "process_table", lambda **kw: rows),
            mock.patch.object(
                automation,
                "process_instance",
                lambda pid: (
                    time.strftime("%a %b %d %H:%M:%S %Y", time.localtime(time.time() - 300)),
                    "",
                ),
            ),
        ):
            summary = automation.watch_summary(self.options)
        self.assertTrue(summary["running"])
        self.assertNotIn("not_started", summary)
        self.assertNotIn("starting", summary)
        self.assertIn("stuck", summary)

    def test_a_running_watch_reports_its_script_revision_against_the_checkout(self):
        script = Path(self.scratch.name) / "script.py"
        script.write_text("# original\n")
        with (
            mock.patch.object(automation, "SCRIPT", script),
            mock.patch.object(automation, "watcher_pid", return_value=123),
        ):
            record = automation.WatchRecord(self.options)
            record.update(state=automation.WATCHING)
            self.assertEqual(
                automation.watch_summary(self.options)["script_revision_status"], "unrecorded"
            )
            lock = automation.state_dir(self.options) / "watch.lock"
            automation.write_json(lock, {"invocation": "invocation-a"})
            stamp = {
                "digest": automation.script_revision(),
                "pid": 123,
                "started": 100,
                "path": str(script),
                "invocation": "invocation-a",
            }
            record.update(pid=123, started=100, script_revision=stamp)
            self.assertEqual(
                automation.watch_summary(self.options)["script_revision_status"], "current"
            )
            script.write_text("# updated\n")
            summary = automation.watch_summary(self.options)
            self.assertEqual(summary["script_revision"], stamp["digest"])
            self.assertEqual(summary["script_path"], str(script))
            self.assertEqual(summary["script_revision_status"], "differs")
            self.assertEqual(summary["script_revision_scope"], "script only")
            # A legacy successor can preserve the stamp even on same-PID exec.
            script.write_text("# original\n")
            automation.write_json(lock, {"pid": 123})
            self.assertEqual(
                automation.watch_summary(self.options)["script_revision_status"], "unrecorded"
            )

    def test_loaded_watch_revision_predates_a_checkout_edit_during_startup(self):
        script = Path(self.scratch.name) / "scratch-watch.py"
        body = SCRIPT.read_text().replace(
            "CHECKOUT = SCRIPT.parents[2]", f"CHECKOUT = pathlib.Path({str(SCRIPT.parents[2])!r})"
        )
        script.write_text(body)
        spec = importlib.util.spec_from_file_location("scratch_watch", script)
        loaded = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(loaded)
        revision = loaded.script_revision()
        script.write_text(body + "\n# Checkout edit during watch startup.\n")
        self.assertNotEqual(loaded.script_revision(), revision)
        self.assertEqual(loaded.Watch(self.options).script_revision, revision)

    def test_approval_age_survives_a_promptless_start_and_warns_at_three_hours(self):
        now = datetime.datetime(2030, 1, 2, 3, 0, 3, tzinfo=datetime.timezone.utc).timestamp()
        directory = automation.state_dir(self.options)

        def sample(nonce, end):
            automation.write_json(directory / "host.json", {"nonce": nonce})
            scan = automation.LogScan(None)
            scan.take(
                "2030-01-02 09:00:00.000000+0900 "
                "KernariumAutomation-Runner[123:456] [Default] Running tests..."
            )
            scan.take(automation.TEST_STARTED_LINE)
            if end:
                scan.take("    t = 0.00s Start Test at " + end)
            self.options.nonce = nonce
            automation.record_automation_enable(self.options, scan)

        def status(at):
            with (
                mock.patch.object(automation.time, "time", return_value=at),
                mock.patch.object(automation, "host_state", return_value=None),
                mock.patch.object(automation, "watch_summary", return_value={}),
                mock.patch.object(automation, "recorded_supervisor", return_value=None),
                contextlib.redirect_stdout(io.StringIO()) as output,
            ):
                self.assertEqual(automation.command_status(self.options), automation.EXIT_NO_HOST)
            return json.loads(output.getvalue())

        self.assertNotIn("last_human_approval_age_s", status(now))
        sample("human", "2030-01-02 09:00:03.000")
        before = status(now - 1)
        self.assertEqual(
            before["enable_automation"],
            {"classification": "human approval inferred", "duration_s": 3.0},
        )
        self.assertEqual(before["last_human_approval_age_s"], 10799)
        self.assertNotIn("approval_warning", before)
        sample("cached", "2030-01-02 09:00:00.010")
        after = status(now)
        self.assertEqual(
            after["enable_automation"],
            {"classification": "no prompt inferred", "duration_s": 0.010},
        )
        self.assertEqual(after["last_human_approval_age_s"], 10800)
        self.assertIn("unattended replacement is unlikely", after["approval_warning"])
        sample("unknown", None)
        self.assertEqual(status(now)["enable_automation"]["classification"], "unknown")
        self.assertEqual(status(now)["last_human_approval_age_s"], 10800)

    def test_only_this_users_processes_are_asked_for(self) -> None:
        asked: list[dict] = []

        def table(**keywords):
            asked.append(keywords)
            return []

        with mock.patch.object(automation, "process_table", table):
            automation.starting_watches(self.options)
        self.assertEqual(asked, [{"own_user": True}])

    def test_the_table_of_this_users_processes_is_asked_of_ps_by_user_id(self) -> None:
        commands: list = []

        def fake_run(command, **keywords):
            commands.append(command)
            return subprocess.CompletedProcess(command, 0, stdout="", stderr="")

        with mock.patch.object(subprocess, "run", fake_run):
            automation.process_table(own_user=True)
            automation.process_table()
        self.assertEqual(commands[0][1:3], ["-U", str(os.getuid())])
        self.assertEqual(commands[1][1], "-ax")


# The report of a stuck loop, made in a process whose log (stderr) is a pipe
# that nobody reads and that has room for the notice lines and not for the
# stacks of its many threads. The line printed to stdout is what the process
# knows when the report is over.
STACK_REPORTER = """
import importlib.util, os, sys, threading
spec = importlib.util.spec_from_file_location("ipad_automation", sys.argv[1])
a = importlib.util.module_from_spec(spec)
spec.loader.exec_module(a)
a.WATCH_DOG_WRITE_WAIT = 0.3
ready, hold = threading.Barrier(41), threading.Event()
def deep(depth):
    if depth:
        return deep(depth - 1)
    ready.wait()
    hold.wait(60)
for _ in range(40):
    threading.Thread(target=deep, args=(60,), daemon=True).start()
ready.wait()
restarter = a.Restarter(None, None, execute=lambda *what: None,
                        leave=lambda code: None)
restarter.report(700, "stuck")
os.write(1, b"report over, silent=%d\\n" % restarter.silent)
os._exit(0)
"""


class SafeLogTests(unittest.TestCase):
    """A log on the volume that is stuck does not hold back the watchdog."""

    def test_the_stacks_of_a_stuck_loop_cannot_hold_the_whole_process(self) -> None:
        # Rule: the stacks are written like any line of the log, which lets
        # the other threads run while the write waits: a log that takes the
        # notice and not the stacks leaves the watchdog its bounded step, and
        # with it the end of the watch. (faulthandler's dump holds the whole
        # process while its write waits.)
        reader, writer = os.pipe()
        self.addCleanup(os.close, reader)
        os.set_blocking(writer, False)
        try:
            while True:
                os.write(writer, b"x" * 4096)
        except BlockingIOError:
            pass
        os.read(reader, 8192)  # room for the notice lines, not for the stacks
        os.set_blocking(writer, True)
        child = subprocess.Popen(
            [sys.executable, "-c", STACK_REPORTER, str(SCRIPT)],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=writer,
        )
        os.close(writer)
        try:
            output, _ = child.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            child.kill()
            child.communicate()
            self.fail(
                "the report of a stuck loop held the whole process while "
                "its log did not take the stacks"
            )
        self.assertEqual(output, b"report over, silent=1\n")

    def test_nothing_a_stalled_log_does_holds_back_the_end_or_the_start(self) -> None:
        # Rule: the notice, the stacks and the flush go to the log in a helper
        # that is left behind: a log that blocks (a full pipe, a stalled
        # volume) does not stop the watchdog from leaving or starting again.
        release = threading.Event()
        calls: list = []
        done = threading.Event()

        def blocked(*arguments, **keywords):
            release.wait(30)

        with (
            tempfile.TemporaryDirectory() as state,
            mock.patch.object(automation, "log", blocked),
            mock.patch.object(automation, "dump_stacks", blocked),
            mock.patch.object(automation, "WATCH_DOG_WRITE_WAIT", 0.3),
        ):
            options = automation.parse(["--device", "synthetic", "--state-dir", state, "watch"])
            for kind in ("stop", "stuck"):
                done.clear()
                calls.clear()
                restarter = automation.Restarter(
                    options,
                    None,
                    before_exec=blocked,
                    execute=lambda *what: (calls.append("exec"), done.set()),
                    leave=lambda code: (calls.append(("leave", code)), done.set()),
                )
                runner = threading.Thread(target=restarter, args=(kind, 700), daemon=True)
                runner.start()
                self.assertTrue(done.wait(10), f"{kind} is held back by the log")
                expected = [("leave", automation.EXIT_WATCH_STUCK)] if kind == "stop" else ["exec"]
                self.assertEqual(calls, expected)
            release.set()
            time.sleep(0.3)  # the helpers left behind finish while the patches hold


class SafeOpenTests(unittest.TestCase):
    """An open that cannot wait for ever: a path another process replaced with
    a FIFO or a link is not opened."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.directory = Path(self.tmp.name)

    def finishes(self, work, seconds: float = 5):
        """The value `work` returns, or fails when it is still blocked after
        `seconds` (the thread is a daemon that a FIFO's writer releases)."""
        result: list = []
        errors: list = []

        def run() -> None:
            try:
                result.append(work())
            except BaseException as error:  # the test says what went wrong
                errors.append(error)

        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        thread.join(seconds)
        self.assertFalse(thread.is_alive(), "blocked in an open")
        if errors:
            raise errors[0]
        return result[0] if result else None

    def release(self, path: Path) -> None:
        """Opens the FIFO's other end so that a reader blocked on it ends."""
        try:
            descriptor = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        except OSError:
            return
        os.close(descriptor)

    def test_a_record_that_is_a_fifo_is_not_waited_on(self) -> None:
        path = self.directory / "host.json"
        os.mkfifo(path)
        self.addCleanup(self.release, path)
        self.assertEqual(self.finishes(lambda: automation.read_json(path)), {})

    def test_a_log_that_is_a_fifo_is_not_waited_on(self) -> None:
        path = self.directory / "host.log"
        os.mkfifo(path)
        self.addCleanup(self.release, path)
        scan = automation.LogScan(str(path))
        self.finishes(scan.read)
        self.assertEqual(scan.offset, 0)

    def test_a_link_is_not_followed(self) -> None:
        target = self.directory / "target.json"
        target.write_text(json.dumps({"nonce": "n"}))
        link = self.directory / "host.json"
        link.symlink_to(target)
        self.assertEqual(automation.read_json(link), {})
        self.assertEqual(automation.read_json(target), {"nonce": "n"})

    def test_a_lock_file_that_is_a_fifo_is_not_waited_on(self) -> None:
        options = automation.parse(["--device", "d", "--state-dir", str(self.directory), "status"])
        directory = automation.state_dir(options)
        os.mkfifo(directory / "watch.lock")
        self.addCleanup(self.release, directory / "watch.lock")
        self.assertIsNone(self.finishes(lambda: automation.watcher_pid(options)))

    def test_a_record_is_written_over_what_is_in_the_way_of_its_temporary_file(self) -> None:
        path = self.directory / "watch.json"

        def write() -> bool:
            name = f"{path.name}.{os.getpid()}.{threading.get_ident()}"
            os.mkfifo(self.directory / name)
            automation.write_json(path, {"state": "watching"})
            return True

        self.assertTrue(self.finishes(write))
        self.assertEqual(json.loads(path.read_text()), {"state": "watching"})
        self.assertEqual(list(self.directory.glob("watch.json.*")), [])

    def test_a_reply_is_read_whole_and_a_log_from_where_it_was_left(self) -> None:
        path = self.directory / "x.log"
        path.write_bytes(b"abc\ndef\n")
        self.assertEqual(automation.read_file(path), b"abc\ndef\n")
        self.assertEqual(automation.read_file(path, 4), b"def\n")
        with self.assertRaises(FileNotFoundError):
            automation.read_file(self.directory / "missing")

    def test_what_is_being_read_is_named_for_the_dump(self) -> None:
        seen: list[str] = []
        path = self.directory / "x.json"
        path.write_text("{}")
        real = automation.open_regular

        def spy(*args, **kwargs):
            seen.append(automation.opening_text())
            return real(*args, **kwargs)

        with mock.patch.object(automation, "open_regular", spy):
            automation.read_json(path)
        self.assertIn(str(path), seen[0])
        self.assertEqual(automation.opening_text(), "")


class AnswerTests(WatchTestCase):
    """`status` says `serving` by the heartbeat, as without a watch, and shows
    when a command was last answered as a plain fact."""

    def status(self) -> tuple[int, dict]:
        shown = io.StringIO()
        with contextlib.redirect_stdout(shown):
            code = automation.command_status(self.options("status"))
        return code, json.loads(shown.getvalue())

    def test_status_reports_thermal_state_with_or_without_the_field(self) -> None:
        state = {"nonce": "synthetic", "time": time.time(), "deadline": time.time() + 60}
        heartbeat = self.device.channel / "state.json"
        heartbeat.parent.mkdir(parents=True)
        for fields, expected in (({}, None), ({"thermal": 0}, 0), ({"thermal": 2}, 2)):
            with self.subTest(fields=fields):
                heartbeat.write_text(json.dumps(state | fields))
                code, summary = self.status()
                self.assertEqual(code, 0, summary)
                self.assertEqual(summary["thermal"], expected)

    def follow(self, nonce: str, turned: float | None = None) -> None:
        """A running watch (it holds the lock) that follows `nonce`, whose
        loop last turned at `turned` (now by default)."""
        options = self.options("watch")
        lock = automation.WatchLock(options)
        self.assertTrue(lock.acquire())
        self.addCleanup(lock.release)
        now = time.time()
        turned = now if turned is None else turned
        automation.WatchRecord(options).update(
            state=automation.WATCHING,
            host=nonce,
            alive_at=now,
            turn_at=turned,
            turn_mono=time.monotonic() - (now - turned),
        )

    def test_an_idle_healthy_pair_is_serving_however_long_ago_a_command_was_answered(self) -> None:
        # Rule: nothing asks a host that no command asks: four hours without
        # an answer, with a watch that follows the host and a heartbeat that
        # beats, is serving, and `status` says how long ago the last command
        # was answered, which is a fact and no verdict.
        host = self.start_host()
        self.follow(host.nonce)
        code, summary = self.status()
        self.assertEqual(code, 0, summary)
        self.assertTrue(summary["serving"])
        self.assertNotIn("last_answer_age_s", summary)
        automation.record_answer(
            self.options("status"), host.nonce, time.time() - 4 * 3600, time.monotonic() - 4 * 3600
        )
        code, summary = self.status()
        self.assertEqual(code, 0, summary)
        self.assertTrue(summary["serving"])
        self.assertAlmostEqual(summary["last_answer_age_s"], 4 * 3600, delta=10)
        self.assertNotIn("stuck", summary["watch"])

    def test_a_stuck_watch_is_reported_stuck_and_the_heartbeat_still_says_serving(self) -> None:
        host = self.start_host()
        self.follow(host.nonce, turned=time.time() - 500)
        code, summary = self.status()
        self.assertEqual(code, 0, summary)
        self.assertTrue(summary["serving"])
        self.assertIn("has not turned for", summary["watch"]["stuck"])
        self.assertGreater(summary["watch"]["turn_age_s"], 400)

    def test_a_dead_heartbeat_is_not_serving(self) -> None:
        self.tune(HEARTBEAT_STALE=3)
        host = self.start_host()
        self.follow(host.nonce)
        automation.record_answer(self.options("status"), host.nonce)
        self.device.control(host.nonce, "die")
        self.device.wait(lambda: host.process.poll() is not None, 15, "the host ended")
        self.device.wait(
            lambda: self.status()[0] == automation.EXIT_NO_HOST, 20, "the heartbeat is dead"
        )
        code, summary = self.status()
        self.assertFalse(summary["serving"])
        self.assertIn("reason", summary)

    def test_the_answer_of_another_host_says_nothing_of_this_one(self) -> None:
        host = self.start_host()
        automation.record_answer(self.options("status"), "another-host")
        code, summary = self.status()
        self.assertEqual(code, 0, summary)
        self.assertNotIn("last_answer_age_s", summary)

    def test_every_reply_records_its_time_and_the_host_that_gave_it(self) -> None:
        host = self.start_host()
        before = time.time()
        automation.send(self.options("ping"), {"op": "ping"}, 20)
        answer = automation.read_json(automation.answered_path(self.options("status")))
        self.assertEqual(answer["nonce"], host.nonce)
        self.assertGreaterEqual(answer["time"], before)
        self.assertLess(answer["time"], time.time() + 1)
        code, summary = self.status()
        self.assertLess(summary["last_answer_age_s"], 10)

    def test_a_command_that_got_no_reply_records_no_answer(self) -> None:
        host = self.start_host()
        self.device.control(host.nonce, "mute")
        self.device.wait(
            lambda: self.device.heartbeat()["time"] > time.time() - 1, 5, "the host beats"
        )
        with self.assertRaises(automation.NoHost):
            # A wait of 1 s and the 30 s that every send has on top, on a
            # clock that costs no time.
            automation.send(self.options("ping"), {"op": "ping"}, 1, FastClock())
        self.assertFalse(automation.answered_path(self.options("status")).exists())


class LookAgainTests(WatchTestCase):
    """A replacement whose verdict does not stand leaves the record saying so
    only while it runs."""

    def test_a_replacement_that_looks_again_leaves_the_record_watching(self) -> None:
        # Rule: a replacement whose verdict did not stand ends in AGAIN on a
        # host the watch still follows: the record goes back to `watching`
        # (it said `restarting`, and a command waits for a replacement that
        # does not run), and nothing is started or ended.
        self.tune(HEARTBEAT_STALE=30)
        first = self.watch_over_host()
        turned_down: list[int] = []
        forced: list[int] = []
        real_recheck = automation.Watch.recheck
        real_check = automation.HostObserver.check

        def recheck(watch, verdict):
            if not turned_down:
                turned_down.append(1)
                return "the heartbeat advanced"
            return real_recheck(watch, verdict)

        def check(observer):
            reason = real_check(observer)
            if reason is None and not forced:
                forced.append(1)
                return "forced for the test"
            return reason

        self.patch(automation.Watch, "recheck", recheck)
        self.patch(automation.HostObserver, "check", check)
        self.device.wait(lambda: turned_down, 30, "the replacement looked again")
        self.wait_record(state=automation.WATCHING)
        self.progress(3)
        self.assertEqual(self.record()["state"], automation.WATCHING)
        self.assertEqual(self.record()["host"], first)
        self.invoked(1)

    def test_the_record_never_stays_restarting_in_a_turn_where_nothing_is_replaced(self) -> None:
        # Rule: at the top of a turn no replacement runs; a record that still
        # says `restarting` for a host the watch follows says `watching`.
        watch = automation.Watch(self.options("watch"), threading.Event())
        watch.adopted = True
        watch.record.update(state=automation.RESTARTING, detail="x")
        watch.settle_record()
        self.assertEqual(watch.record.data["state"], automation.WATCHING)
        self.assertEqual(
            automation.read_watch_record(self.options("status"))["state"], automation.WATCHING
        )
        watch.adopted = False
        watch.record.update(state=automation.RESTARTING)
        watch.settle_record()
        self.assertEqual(watch.record.data["state"], automation.RESTARTING)


class StampTests(WatchTestCase):
    """The watch's record is stamped through the waits of a replacement too, so
    that a watch that waits is told from one that stopped."""

    def stamps(self, count: int, seconds: float = 30) -> list[float]:
        """Waits until the record's stamp has moved `count` times; returns them."""
        seen: list[float] = []

        def moved() -> bool:
            stamp = self.record().get("turn_at")
            if stamp is not None and (not seen or stamp != seen[-1]):
                seen.append(stamp)
            return len(seen) > count

        self.device.wait(moved, seconds, "the watch stamps its record")
        return seen

    def test_a_watch_that_waits_for_a_host_another_start_is_bringing_up_keeps_stamping(
        self,
    ) -> None:
        # Rule: the wait for a host a `start` is still bringing up is a wait of
        # the loop, and stamps the record.
        self.tune(HEARTBEAT_STALE=30, WATCH_TURN_EVERY=0.2)
        self.device.scenarios([{"kind": "serve", "hold": True}])
        launch = automation.launch_host(self.options("start", "--hours", "1", *self.reports()))
        self.launches.append(launch)
        self.device.wait(lambda: self.device.invocations(), 30, "the host starts")
        self.run_watch()
        self.wait_record(state=automation.STARTING)
        self.stamps(3)
        self.assertEqual(self.record()["state"], automation.STARTING)

    def test_a_watch_that_waits_for_its_replacement_keeps_stamping(self) -> None:
        # Rule: the wait for the replacement to serve stamps the record, and
        # the watch is not taken for a stuck one while it waits.
        self.tune(WATCH_TURN_EVERY=0.2, WATCH_RUNNER_WAIT=60)
        self.device.scenarios([{"kind": "serve"}, {"kind": "serve", "hold": True}])
        first = self.watch_over_host()
        self.device.control(first, "die")
        self.wait_record(state=automation.RESTARTING)
        self.device.wait(lambda: len(self.device.invocations()) == 2, 15, "the replacement starts")
        self.stamps(3)
        self.assertEqual(self.record()["state"], automation.RESTARTING)
        self.assertIsNone(automation.watch_stuck(self.record(), time.time()))


def log_holds(data: bytes):
    """A log that holds `data`, whatever file the scan names."""
    return mock.patch.object(automation, "read_file", lambda path, offset=0: data[offset:])


class LogSignalTests(unittest.TestCase):
    """The lines of xcodebuild's own log the watch reads, as it prints them."""

    PROMPT = PROMPT
    RUNNER = (
        "2026-11-13 22:04:30.522108+0900 KernariumAutomation-Runner[11111:"
        "2222222] [Default] Running tests..."
    )

    def scan(self, *lines: str, pid: int | None = None):
        """What the watch reads of a log; with `pid`, what the supervisor of the
        xcodebuild that has it reads."""
        with log_holds(("\n".join(lines) + "\n").encode()):
            scan = automation.LogScan("log", xcodebuild_pid=pid)
            scan.read()
        return scan

    def test_the_prompt_timeout_is_told_from_other_initialization_failures(self) -> None:
        self.assertTrue(self.scan(self.RUNNER, self.PROMPT).approval_failure)
        other = self.PROMPT.replace(
            "Timed out while enabling automation mode", "Timed out while loading Accessibility"
        )
        scan = self.scan(self.RUNNER, other)
        self.assertFalse(scan.approval_failure)
        self.assertIn("Failed to initialize for UI testing", scan.init_failure)
        self.assertFalse(self.scan(self.RUNNER, "Test Suite started").approval_failure)

    def test_a_cancelled_authentication_is_an_approval_signal(self) -> None:
        # The device's failure when the owner's authentication was cancelled:
        # Domain and Code are what is matched, the description is localized.
        template = (
            "2026-11-14 00:05:00.059296+0900 KernariumAutomation-Runner[11111:"
            "2222222] [Default] Failed to initialize for UI testing: Error Domain="
            '{domain} Code={code} "{text}" UserInfo={{NSLocalizedDescription={text}}}'
        )
        for text in ("UI canceled by system.", "认证已取消。", "Authentication was cancelled."):
            for code in ("-4", "-2"):
                with self.subTest(text=text, code=code):
                    scan = self.scan(
                        self.RUNNER,
                        template.format(
                            domain="com.apple.LocalAuthentication", code=code, text=text
                        ),
                    )
                    self.assertTrue(scan.approval_failure)
                    self.assertIn("LocalAuthentication", scan.describe())
        for domain, code in (
            ("com.apple.LocalAuthentication", "-1"),
            ("com.apple.LocalAuthentication", "-44"),
            ("com.apple.dt.XCTest.XCTFuture", "-4"),
            ("com.example.LocalAuthentication", "-4"),
        ):
            with self.subTest(domain=domain, code=code):
                scan = self.scan(
                    self.RUNNER, template.format(domain=domain, code=code, text="Something else.")
                )
                self.assertFalse(scan.approval_failure)
                self.assertIn("Failed to initialize", scan.init_failure)
        # The same words outside the initialization failure are not it.
        self.assertFalse(
            self.scan("Error Domain=com.apple.LocalAuthentication Code=-4").approval_failure
        )

    def test_a_runner_started_again_is_counted(self) -> None:
        self.assertEqual(self.scan(self.RUNNER).runner_up, 1)
        self.assertEqual(self.scan(self.RUNNER, "x", self.RUNNER).runner_up, 2)

    TEST_STARTED = "Test Case '-[KernariumAutomation.AutomationHost testServe]' started."

    def test_the_test_that_serves_starting_is_told_for_the_first_runner_only(self) -> None:
        # Rule: xcodebuild prints the line when the test that serves starts,
        # which happens after the runner initialized. Only the line itself
        # counts, and only for the first runner: a runner started again never
        # runs that test, so the line after the second runner says nothing.
        self.assertFalse(self.scan(self.RUNNER).test_started)
        self.assertTrue(self.scan(self.RUNNER, self.TEST_STARTED).test_started)
        self.assertFalse(self.scan(self.TEST_STARTED).test_started)
        self.assertFalse(self.scan(self.RUNNER, self.RUNNER, self.TEST_STARTED).test_started)
        self.assertFalse(self.scan(self.RUNNER, "x " + self.TEST_STARTED).test_started)
        self.assertFalse(
            self.scan(
                self.RUNNER, "Test Case '-[KernariumAutomation.AutomationHost testOther]' started."
            ).test_started
        )

    def test_a_launch_whose_test_started_is_no_approval_risk(self) -> None:
        # Rule: its runner initialized, so it asked the device for nothing
        # that nobody gave; a launch whose runner is silent still may have.
        scan = self.scan(self.RUNNER, self.TEST_STARTED)
        self.assertIsNone(self.risk(scan, served=False))
        self.assertEqual(self.risk(self.scan(self.RUNNER), served=False)[0], "possible")

    def test_a_runner_started_again_after_the_test_started_is_still_a_risk(self) -> None:
        # Rule: what the first runner did says nothing of the next one: it is
        # an approval risk unless its log shows it initialized.
        scan = self.scan(self.RUNNER, self.TEST_STARTED, self.RUNNER)
        self.assertEqual(self.risk(scan, served=False)[0], "possible")
        self.assertIn("started the runner again", self.risk(scan, served=False)[2])
        scan = self.scan(self.RUNNER, self.TEST_STARTED, self.RUNNER, *self.INITIALIZED[3:8])
        self.assertIsNone(self.risk(scan, served=False))

    INITIALIZED = (
        "2026-11-13 23:38:22.997307+0900 KernariumAutomation-Runner[11111:2222222] "
        "[UIKit App Config] Update the Info.plist: Launch screens will soon be required.",
        "    t =      nans Interface orientation changed to Landscape Right",
        "",
        "Restarting after unexpected exit, crash, or test timeout; summary will "
        "include totals from previous launches.",
        "",
        "Test Suite 'Selected tests' started at 2026-11-13 23:38:23.798.",
        "Test Suite 'KernariumAutomation.xctest' passed at 2026-11-13 23:38:23.801.",
        "\t Executed 0 tests, with 0 failures (0 unexpected) in 0.000 (0.000) seconds",
        "Test Suite 'Selected tests' passed at 2026-11-13 23:38:23.801.",
        "\t Executed 0 tests, with 0 failures (0 unexpected) in 0.000 (0.003) seconds",
        "** TEST EXECUTE FAILED **",
    )

    def risk(self, scan, served=True):
        return automation.Watch.approval_risk([("n" * 32, scan, served)])

    def test_a_relaunched_runner_that_initialized_is_no_approval_risk(self) -> None:
        # Rule (round 4): the restart notice and then the totals of a run of no
        # tests, as xcodebuild prints them after the second "Running tests...".
        scan = self.scan(self.RUNNER, "Test Case started", self.RUNNER, *self.INITIALIZED)
        self.assertEqual(scan.runner_up, 2)
        self.assertEqual(scan.relaunches, ["initialized"])
        self.assertEqual(scan.unconfirmed_relaunches(), 0)
        self.assertIsNone(self.risk(scan))

    def test_a_relaunched_runner_that_failed_is_an_approval_risk(self) -> None:
        # Rule: the failure line (here as the device's timeout prints it, and
        # as an initialization failure that is not the approval's) is the owner's.
        failed = self.scan(self.RUNNER, self.RUNNER, self.PROMPT)
        self.assertEqual(failed.relaunches, ["failed"])
        self.assertEqual(self.risk(failed)[0], "observed")
        other = self.scan(
            self.RUNNER,
            self.RUNNER,
            self.PROMPT.replace(
                "Timed out while enabling automation mode", "Timed out while loading"
            ),
        )
        self.assertEqual(other.relaunches, ["failed"])
        self.assertEqual(self.risk(other)[0], "possible")

    def test_a_relaunch_that_initialized_then_one_that_failed_is_an_approval_risk(self) -> None:
        scan = self.scan(self.RUNNER, self.RUNNER, *self.INITIALIZED[3:8], self.RUNNER, self.PROMPT)
        self.assertEqual(scan.relaunches, ["initialized", "failed"])
        self.assertEqual(self.risk(scan)[0], "observed")
        # And the other way round: the failure stands whatever else the log shows.
        scan = self.scan(self.RUNNER, self.RUNNER, self.PROMPT, self.RUNNER, *self.INITIALIZED[3:8])
        self.assertEqual(scan.relaunches, ["failed", "initialized"])
        self.assertEqual(self.risk(scan)[0], "observed")

    def test_a_log_cut_inside_the_relaunch_pattern_is_not_taken_for_safe(self) -> None:
        # Rule (round 4): only the whole pattern shows the runner initialized.
        # Each prefix of it, and a runner that said nothing, is a possible
        # approval risk, as it was before the pattern was told.
        for cut in range(0, 8):
            with self.subTest(cut=cut):
                lines = self.INITIALIZED[3 : 3 + cut]
                scan = self.scan(self.RUNNER, self.RUNNER, *lines)
                whole = "Executed 0 tests" in "".join(lines)
                self.assertEqual(scan.unconfirmed_relaunches(), 0 if whole else 1)
                self.assertEqual(self.risk(scan) is None, whole)
        # The same lines before the restart notice, or of a first runner, do
        # not make a relaunch that initialized.
        scan = self.scan(self.RUNNER, self.INITIALIZED[7])
        self.assertEqual(scan.relaunches, [])
        scan = self.scan(self.RUNNER, self.RUNNER, self.INITIALIZED[7])
        self.assertEqual(scan.relaunches, ["pending"])
        self.assertIsNotNone(self.risk(scan))
        # Totals that are not those of a run of no tests are not the pattern.
        scan = self.scan(
            self.RUNNER,
            self.RUNNER,
            self.INITIALIZED[3],
            "\t Executed 10 tests, with 0 failures (0 unexpected)",
        )
        self.assertEqual(scan.relaunches, ["restarted"])
        # A line that is not yet complete is not taken.
        with log_holds(
            (
                "\n".join((self.RUNNER, self.RUNNER, *self.INITIALIZED[3:7])) + "\n\t Executed 0 te"
            ).encode()
        ):
            scan = automation.LogScan("log")
            scan.read()
        self.assertEqual(scan.relaunches, ["restarted"])
        self.assertIsNotNone(self.risk(scan))

    def test_only_a_runner_that_followed_a_serving_one_can_be_cleared_by_its_pattern(self) -> None:
        # Rule: the first runner of a launch that never served is a risk
        # whatever the log shows after it, as it was.
        scan = self.scan(self.RUNNER, *self.INITIALIZED[3:])
        self.assertIsNotNone(self.risk(scan, served=False))
        scan = self.scan(self.RUNNER, self.RUNNER, *self.INITIALIZED)
        self.assertIsNotNone(self.risk(scan, served=False))
        self.assertIsNone(self.risk(self.scan("Test Case started")))

    # What xcodebuild printed when the connection to the device was lost, and
    # when it could not launch a runner, in two logs of real hosts; the launch
    # report ids and the device are left out.
    XCODEBUILD = 4242
    LOST = [
        line.replace("{stamp}", "2026-11-15 10:34:52.158").replace("{pid}", "4242")
        for line in LOST_BLOCK
    ]
    LAUNCH_FAILED = [
        line.replace("{stamp}", "2026-11-13 18:20:17.544").replace("{pid}", "4242")
        for line in LAUNCH_FAILED_BLOCK
    ]
    # Lines of runs that were healthy, from the same logs.
    HEALTHY = (
        "ipad-automation: device reports (cap 25 per kind, 5 free needed): "
        "JetsamEvent 9 -> 9, Kernarium crash 0 -> 0; nothing to move",
        "Command line invocation:",
        "Writing result bundle at path:",
        RUNNER,
        "2026-11-14 13:17:44.428640+0900 KernariumAutomation-Runner[11111:2222222] "
        "[UIKit App Config] Update the Info.plist: Launch screens will soon be required.",
        "    t =      nans Interface orientation changed to Landscape Right",
        "Test Case '-[KernariumAutomation.AutomationHost testServe]' started.",
        "    t = 14549.77s     Requesting snapshot of accessibility hierarchy for app with pid 37",
        "AutomationHost: tap 01794554535041827000-ffb77e35 failed: no such element",
        "AutomationHost: tap 01794554535041827000-ffb77e35 failed: Failed to get "
        "matching snapshot: No matches found for first query match sequence: "
        "`Descendants matching type Any` -> `Elements matching predicate "
        "'label == \"x\"'`, given input label: ' '",
        "2026-11-15 10:35:31.982 xcodebuild[1:2]  IDETestOperationsObserverDebug: "
        "Failure collecting diagnostics from devices: Process exited with error 1:",
        "2026-11-15 10:35:31.999 xcodebuild[1:2] [MT] IDETestOperationsObserverDebug: "
        "76672.496 elapsed -- Testing started completed.",
        "Testing failed:",
        "Failing tests:",
        "** TEST EXECUTE FAILED **",
        *INITIALIZED,
    )

    def test_a_lost_connection_is_told_from_xcodebuilds_block(self) -> None:
        # Rule: the connection to the device is lost when xcodebuild's launch
        # report ends in CoreDevice error 3, whose block is replayed as it was
        # printed. It is told once, at the time of the first header.
        scan = self.scan(self.RUNNER, *self.LOST)
        self.assertEqual(scan.connection_lost, "10:34:52")
        self.assertIn(
            "the device connection was lost at 10:34:52 (CoreDevice error 3)", scan.describe()
        )
        self.assertEqual(scan.runner_up, 1)
        self.assertEqual(self.scan(self.RUNNER).connection_lost, None)

    def test_a_lost_connection_is_told_by_domain_and_code_not_by_description(self) -> None:
        # The description is localized like any other; the domain and the code
        # are not. The header is xcodebuild's own line in either spelling.
        for header in (
            self.LOST[0].replace(
                "An error occurred while communicating with a remote process.", "Ein Fehler."
            ),
            self.LOST[0].replace("xcodebuild[4242:2] [MT] ", "xcodebuild[4242:2]  "),
        ):
            with self.subTest(header):
                self.assertEqual(
                    self.scan(header, *self.LOST[1:], pid=self.XCODEBUILD).connection_lost,
                    "10:34:52",
                )

    def test_nothing_but_the_whole_block_in_order_is_a_lost_connection(self) -> None:
        # Rule: no line of a healthy run, and no other CoreDevice error, ends
        # xcodebuild. The block of a failed launch (error 10002) is
        # xcodebuild's own end; its lines are consecutive too.
        header, domain, code = self.LOST[:3]
        variants = {
            "a failed launch": self.LAUNCH_FAILED,
            "no header": [line for line in self.LOST if "IDELaunchReport" not in line],
            "the code without the domain": [header, code],
            "the domain without the code": [header, domain],
            "a blank line between": [header, "", domain, code],
            "another code": [header, domain, "Code: 30"],
            "another code, 13": [header, domain, "Code: 13"],
            "a code of another word": [header, domain, "Code: 3x"],
            "another domain": [header, "Domain: com.apple.Mercury.error", code],
            "an indented domain": [header, "  " + domain, code],
            "an indented code": [header, domain, "  " + code],
            "the order reversed": [code, domain, header],
            "an error of the runner": [
                "2026-11-15 10:34:52.158 KernariumAutomation-Runner[1:2] "
                "IDELaunchReport: x Finished with error: y",
                domain,
                code,
            ],
            "the words in the host's own report": [
                "AutomationHost: tap x failed: 2026-11-15 10:34:52.158 "
                "xcodebuild[4242:2] [MT] IDELaunchReport: x Finished with error: y",
                domain,
                code,
            ],
            "healthy lines": list(self.HEALTHY),
            # The host prints a failure's text with a prefix on its first
            # line only, so a sender's words with line breaks in them put whole
            # lines in the log: a modifier "\n" + the three lines.
            "a command's diagnostic with the lines of another xcodebuild": [
                "AutomationHost: key x failed: unknown modifier ",
                *[line.replace("[4242:", "[1:") for line in self.LOST[:3]],
            ],
            "the block of another process, whole": [
                line.replace("[4242:", "[4243:") for line in self.LOST
            ],
        }
        for what, lines in variants.items():
            with self.subTest(what):
                self.assertIsNone(
                    self.scan(self.RUNNER, *lines, pid=self.XCODEBUILD).connection_lost
                )
        # A block cut after its header, with the rest read later, is the block.
        with __import__("tempfile").TemporaryDirectory() as scratch:
            path = Path(scratch) / "log"
            path.write_text("\n".join(self.LOST[:2]) + "\n")
            scan = automation.LogScan(str(path))
            scan.read()
            self.assertIsNone(scan.connection_lost)
            with open(path, "a") as handle:
                handle.write("\n".join(self.LOST[2:]) + "\n")
            scan.read()
            self.assertEqual(scan.connection_lost, "10:34:52")

    def test_only_the_xcodebuild_a_supervisor_started_can_report_the_loss(self) -> None:
        # Rule: the supervisor ends the xcodebuild it started, so the header's
        # pid must be that one's. The watch's own reading only words the record
        # and takes the block of any xcodebuild.
        for pid, told in (
            (self.XCODEBUILD, "10:34:52"),
            (self.XCODEBUILD + 1, None),
            (1, None),
            (None, "10:34:52"),
        ):
            with self.subTest(pid=pid):
                self.assertEqual(self.scan(self.RUNNER, *self.LOST, pid=pid).connection_lost, told)

    def test_a_line_ends_only_at_a_newline(self) -> None:
        # Rule: the log's lines are those ending in a newline. A sender's
        # words that carry another line separator (a carriage return, a form
        # feed, Unicode's line and paragraph separators, ...) do not start a
        # line of their own, so they cannot put a header at the start of one,
        # even with the right pid.
        header, rest = self.LOST[0], self.LOST[1:3]
        for separator in ("\r", "\x0b", "\x0c", "\x1c", "\x1d", "\x1e", "\x85", "\u2028", "\u2029"):
            with self.subTest(separator=separator.encode("unicode_escape")):
                text = "AutomationHost: key x failed: unknown modifier " + separator
                scan = self.scan(text + header, *rest, pid=self.XCODEBUILD)
                self.assertIsNone(scan.connection_lost)
        # A carriage return that ends a line, as a terminal's does, is a newline's.
        with log_holds(("\r\n".join(self.LOST) + "\r\n").encode()):
            scan = automation.LogScan("log", xcodebuild_pid=self.XCODEBUILD)
            scan.read()
        self.assertEqual(scan.connection_lost, "10:34:52")

    def test_the_record_of_a_runner_started_again_after_a_lost_connection(self) -> None:
        # Rule: what xcodebuild did by itself (older supervisors, or one that
        # was not scheduled) is told in the record: the connection lost, the
        # time of the runner started again, and what its log does not show.
        second = (
            "2026-11-15 10:35:10.779641+0900 KernariumAutomation-Runner"
            "[11111:2222222] [Default] Running tests..."
        )
        scan = self.scan(self.RUNNER, *self.LOST, second)
        risk = self.risk(scan)
        self.assertEqual(risk[0], "possible")
        self.assertIn(
            "the device connection was lost at 10:34:52 (CoreDevice error 3); "
            "xcodebuild started the runner again at 10:35:10 after the host's "
            "runner ended; its log shows neither a restart notice nor a run of "
            "no tests, so the device may have asked for an approval nobody gave",
            risk[2],
        )
        # Cut at the restart notice, and failed for another reason.
        scan = self.scan(self.RUNNER, second, self.INITIALIZED[3])
        self.assertIn(
            "shows the restart notice and not the run of no tests that follows", self.risk(scan)[2]
        )
        other = self.PROMPT.replace(
            "Timed out while enabling automation mode", "Timed out while loading"
        )
        scan = self.scan(self.RUNNER, second, other)
        self.assertIn(
            "shows an initialization failure (Failed to initialize for UI testing: ",
            self.risk(scan)[2],
        )

    def test_a_launch_that_never_served_is_named_with_the_time_its_runner_came_up(self) -> None:
        scan = self.scan(self.RUNNER)
        risk = self.risk(scan, served=False)
        self.assertEqual(
            risk[2],
            "a runner came up at 22:04:30 that did not "
            "serve, and its log does not say why, so the "
            "device may have asked for an approval nobody "
            "gave",
        )

    def test_the_failure_of_the_approval_is_told_with_its_cause(self) -> None:
        # Rule: the record names what went wrong with the approval (a locked
        # screen cancels the prompt: code -4), not only the device's text.
        template = (
            "2026-11-14 00:05:00.059296+0900 KernariumAutomation-Runner[11111:"
            "2222222] [Default] Failed to initialize for UI testing: Error Domain="
            'com.apple.LocalAuthentication Code={code} "{text}" UserInfo={{}}'
        )
        for code, cause in (
            ("-4", "the system cancelled the approval prompt, as when the screen locks during it"),
            ("-2", "the owner cancelled the approval prompt"),
        ):
            with self.subTest(code):
                description = self.scan(
                    self.RUNNER, template.format(code=code, text="UI canceled by system.")
                ).describe()
                self.assertIn(
                    f"{cause}: Failed to initialize for UI testing: "
                    f"Error Domain=com.apple.LocalAuthentication "
                    f"Code={code}",
                    description,
                )
        self.assertIn(
            "the approval prompt was not answered in time: Failed to initialize",
            self.scan(self.RUNNER, self.PROMPT).describe(),
        )

    def test_the_supervisors_exit_line_is_read(self) -> None:
        scan = self.scan("ipad-automation: xcodebuild exited with status 65")
        self.assertIn("status 65", scan.describe())

    def test_a_line_is_taken_once_it_is_complete(self) -> None:
        with log_holds((self.RUNNER + "\n" + self.RUNNER[:30]).encode()):
            scan = automation.LogScan("log")
            scan.read()
        self.assertEqual(scan.runner_up, 1)

    def test_a_line_that_is_completed_by_a_later_read_is_taken_then(self) -> None:
        # The prompt's line arrives in two pieces, as a log written while it is
        # read can show it: the first read keeps the piece, the second has it.
        with __import__("tempfile").TemporaryDirectory() as scratch:
            path = Path(scratch) / "log"
            path.write_text(self.PROMPT[:80])
            scan = automation.LogScan(str(path))
            scan.read()
            self.assertFalse(scan.approval_failure)
            with open(path, "a") as handle:
                handle.write(self.PROMPT[80:] + "\n")
            scan.read()
            self.assertTrue(scan.approval_failure)


class UnreadableHostRecordTests(WatchTestCase):
    """A `host.json` that is there and cannot be read is not "no host": every
    command that would act on it fails with status 66 and names the file."""

    def record_path(self) -> Path:
        directory = self.device.state_dir / self.device.udid
        directory.mkdir(parents=True, exist_ok=True)
        return directory / "host.json"

    def main(self, *command: str) -> int:
        with contextlib.redirect_stdout(io.StringIO()):
            return automation.main(
                [
                    "--device",
                    self.device.udid,
                    "--state-dir",
                    str(self.device.state_dir),
                    "--derived-data",
                    str(self.device.derived),
                    *command,
                ]
            )

    def refused(self, *command: str) -> None:
        del self.messages[:]
        self.assertEqual(self.main(*command), 66, (command, self.messages))
        self.assertIn(str(self.record_path()), "\n".join(self.messages))

    def test_only_a_missing_record_is_no_record(self) -> None:
        options = self.options("status")
        self.assertEqual(automation.local_record(options), {})
        path = self.record_path()
        for what, make, remove in (
            ("cut short", lambda: path.write_bytes(b'{"nonce": "a'), path.unlink),
            ("not an object", lambda: path.write_text("[]"), path.unlink),
            ("a directory", path.mkdir, path.rmdir),
            ("a link", lambda: path.symlink_to("elsewhere.json"), path.unlink),
        ):
            with self.subTest(what):
                make()
                try:
                    with self.assertRaisesRegex(Exception, "host.json"):
                        automation.local_record(options)
                finally:
                    remove()

    def test_each_command_refuses_an_unreadable_record(self) -> None:
        path = self.record_path()
        path.write_bytes(b"{")
        for command in (("status",), ("start", "--hours", "1"), ("stop", "--force")):
            with self.subTest(command):
                self.refused(*command)
        self.assertEqual(self.device.invocations(), [])
        self.assertEqual(path.read_bytes(), b"{")

    def test_an_acting_command_sends_nothing_past_an_unreadable_record(self) -> None:
        host = self.start_host()
        saved = self.record_path().read_bytes()
        self.record_path().write_bytes(b"{")
        self.addCleanup(self.record_path().write_bytes, saved)
        served = automation.host_state(self.options("status"))["served"]
        self.refused("tap", "--id", "button")
        self.assertEqual(automation.host_state(self.options("status"))["served"], served)
        self.assertIsNone(host.process.poll())

    def test_a_watch_ends_and_says_why(self) -> None:
        path = self.record_path()
        path.write_bytes(b"{")
        watch = self.run_watch()
        self.assertEqual(watch.join(), 66, self.messages)
        record = self.record()
        self.assertEqual(record["state"], automation.WATCH_ERROR)
        self.assertIn(str(path), record["detail"])
        self.assertEqual(self.device.invocations(), [])
        self.assertEqual(path.read_bytes(), b"{")


if __name__ == "__main__":
    with guard_device_tools():
        automation_shards.main()
