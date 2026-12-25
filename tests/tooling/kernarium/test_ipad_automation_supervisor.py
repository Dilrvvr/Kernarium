#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The iPad automation script signals only the supervisor it started, and the
supervisor ends xcodebuild when its log reports the device connection lost.

`start` records the supervisor's pid, and nothing clears that record when the
host ends. By the time `stop --force` or `status` reads it, the pid can name
any process: another agent's process-group leader, another user's process, or
nothing at all. The script must treat such a record as stale rather than
signal an unrelated process group or end in a traceback. Nothing here talks to
a device: the device channel is replaced with one that has no host.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
from automation_fakes import FakeDevice, guard_device_tools  # noqa: E402
import system_processes  # noqa: E402


SCRIPT = Path(__file__).resolve().parents[3] / "Kernarium/scripts/ipad-automation.py"
SPEC = importlib.util.spec_from_file_location("ipad_automation", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
automation = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(automation)

DEVICE = "00000000-0000000000000000"
NONCE = "0123456789abcdef0123456789abcdef"
FAILED_ENABLE_PROBE = """
import importlib.util, sys
spec = importlib.util.spec_from_file_location("ipad_automation", sys.argv[1])
automation = importlib.util.module_from_spec(spec)
spec.loader.exec_module(automation)
def fail(*args):
    raise ValueError("synthetic timing error")
automation.record_automation_enable = fail
raise SystemExit(automation.main(sys.argv[2:]))
"""

# A test that starts a host with `start` and a watch with `watch --detach`, as
# the watch tests do, and then waits to be killed with no chance to run its
# cleanup. Its tool guard is gone by then, as when an interrupt unwinds a test
# before its fixture's pipe closes. It ends when its stdin does, so that it
# does not outlive the test that runs it.
ABANDONING_OWNER = """
import os, shutil, subprocess, sys, tempfile
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import automation_fakes
tempfile.tempdir = sys.argv[3]
guard = tempfile.mkdtemp(prefix="automation-tool-guard-")
automation_fakes.populate_tool_guard(Path(guard), os.environ["PATH"])
os.environ["PATH"] = guard
device = automation_fakes.FakeDevice()
for words in (["start", "--hours", "1", "--wait", "60"],
              ["watch", "--detach", "--hours", "1", "--wait", "30"]):
    subprocess.run([sys.executable, sys.argv[2], "--device", device.udid,
                    "--state-dir", str(device.state_dir), "--derived-data", str(device.derived),
                    *words, "--device-reports-dir", str(device.reports), "--leave-device-reports"],
                   env=device.environment, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, check=True, timeout=40)
shutil.rmtree(guard)
print(device.root, flush=True)
sys.stdin.read()
"""
# Below the registered timeout of the test, so that an owner that never serves
# fails the test and is not what the timeout kills.
OWNER_READY_SECONDS = 50


def no_host_send(options, command, timeout):
    raise automation.NoHost("the host is not running: test channel")


class SupervisorRecordTests(unittest.TestCase):
    def setUp(self) -> None:
        self.scratch = tempfile.TemporaryDirectory()
        self.addCleanup(self.scratch.cleanup)
        self.processes: list[subprocess.Popen] = []
        self.addCleanup(self.reap)
        self.saved = (automation.host_state, automation.send, automation.SUPERVISOR_EXIT_WAIT)
        automation.host_state = lambda options: None
        automation.send = no_host_send
        automation.SUPERVISOR_EXIT_WAIT = 1
        self.addCleanup(self.restore)

    def restore(self) -> None:
        (automation.host_state, automation.send, automation.SUPERVISOR_EXIT_WAIT) = self.saved

    def reap(self) -> None:
        for process in self.processes:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)

    def spawn(self, *arguments: str) -> subprocess.Popen:
        """A process-group leader of this test's own, as `start` makes one.

        Returns once `ps` shows its arguments. A framework Python's launcher
        re-execs the interpreter, and until that exec completes `ps` shows
        only "(python3.14)". `start` returns only after the host serves, so
        `stop` and `status` never meet a supervisor that young."""
        process = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(60)", *arguments],
            stdin=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.processes.append(process)
        expected = ["time.sleep(60)", *arguments]
        deadline = time.monotonic() + 10
        while True:
            shown = subprocess.run(
                ["ps", "-o", "command=", "-p", str(process.pid)],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=10,
            ).stdout
            if shown.split()[-len(expected) :] == expected:
                return process
            if time.monotonic() > deadline:
                self.fail(f"ps never showed the arguments of {process.pid}: {shown!r}")
            time.sleep(0.01)

    def options(self, *command: str):
        return automation.parse(["--device", DEVICE, "--state-dir", self.scratch.name, *command])

    def record(self, pid: int) -> None:
        directory = Path(self.scratch.name) / DEVICE
        directory.mkdir(parents=True, exist_ok=True)
        (directory / "host.json").write_text(
            json.dumps(
                {
                    "supervisor": pid,
                    "log": str(directory / "host.log"),
                    "nonce": NONCE,
                    "started": 0,
                    "seconds": 3600,
                }
            )
        )

    def status(self) -> dict:
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(
                automation.command_status(self.options("status")), automation.EXIT_NO_HOST
            )
        return json.loads(output.getvalue())

    def stop(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(automation.command_stop(self.options("stop", "--force")), 0)

    def test_a_reused_pid_leading_another_group_is_left_alone(self) -> None:
        unrelated = self.spawn()
        self.record(unrelated.pid)
        self.assertFalse(self.status()["supervisor_running"])
        self.stop()
        self.assertIsNone(unrelated.poll())

    def test_a_supervisor_of_another_host_is_left_alone(self) -> None:
        other = self.spawn("_supervise", "--nonce", "f" * 32)
        self.record(other.pid)
        self.assertFalse(self.status()["supervisor_running"])
        self.stop()
        self.assertIsNone(other.poll())

    def test_another_users_process_is_not_signalled(self) -> None:
        # launchd: signalling it raises PermissionError.
        self.record(1)
        self.assertFalse(self.status()["supervisor_running"])
        self.stop()

    def test_an_exited_supervisor_is_stale(self) -> None:
        gone = subprocess.Popen([sys.executable, "-c", "pass"], stdin=subprocess.DEVNULL)
        gone.wait(timeout=30)
        self.record(gone.pid)
        self.assertFalse(self.status()["supervisor_running"])
        self.stop()

    def test_the_recorded_supervisor_is_stopped(self) -> None:
        supervisor = self.spawn("_supervise", "--nonce", NONCE)
        self.record(supervisor.pid)
        self.assertTrue(self.status()["supervisor_running"])
        self.stop()
        self.assertEqual(supervisor.wait(timeout=30), -15)


class LostConnectionTests(unittest.TestCase):
    """The supervisor runs the real script against the fake xcodebuild, whose
    `connection-lost` control prints xcodebuild's block for CoreDevice error 3
    and starts the runner again by itself some seconds later (6 by default)."""

    def setUp(self) -> None:
        self.device = FakeDevice()
        self.addCleanup(self.device.cleanup)
        self.processes: list[subprocess.Popen] = []
        self.addCleanup(self.reap)
        self.directory = self.device.state_dir / self.device.udid
        self.directory.mkdir(parents=True)

    def reap(self) -> None:
        for process in self.processes:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=30)

    def supervise(self, named: bool, fail_timing=False) -> tuple[subprocess.Popen, str, Path]:
        """A supervisor started the way `start` starts one, with its output in
        the host log (named to it with `--log` when `named`); returns it, its
        nonce and the log."""
        nonce = uuid.uuid4().hex
        log = self.directory / f"host-{nonce}.log"
        run = next((self.device.derived / "Build/Products").glob("*.xctestrun"))
        automation.write_json(self.directory / "host.json", {"nonce": nonce, "log": str(log)})
        wrapper = ["-c", FAILED_ENABLE_PROBE] if fail_timing else []
        with open(log, "w") as output:
            process = subprocess.Popen(
                [
                    sys.executable,
                    *wrapper,
                    str(SCRIPT),
                    "--device",
                    self.device.udid,
                    "--state-dir",
                    str(self.device.state_dir),
                    "_supervise",
                    "--xctestrun",
                    str(run),
                    "--result-bundle",
                    str(self.directory / f"host-{nonce}.xcresult"),
                    "--seconds",
                    "3600",
                    "--nonce",
                    nonce,
                    "--term-wait",
                    "2",
                    "--device-reports-dir",
                    str(self.device.reports),
                    "--leave-device-reports",
                    *(["--log", str(log)] if named else []),
                ],
                env=self.device.environment,
                stdin=subprocess.DEVNULL,
                stdout=output,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
        self.processes.append(process)
        self.device.wait(lambda: self.device.serving(nonce), 30, "the host serves")
        return process, nonce, log

    def test_fake_device_waits_for_the_signalled_host_before_removing_files(self) -> None:
        # The kernel can return from kill before the process stops. Hold the
        # signal to the fake writer until cleanup starts polling for its exit.
        self.supervise(named=True)
        pid = self.device.invocations()[0]["pid"]
        kill = os.kill
        pending = []

        def signal_process(target, number):
            if target == pid:
                self.assertEqual(number, signal.SIGKILL)
                pending.append(number)
            else:
                kill(target, number)

        def poll_delay(seconds):
            if pending:
                kill(pid, pending.pop())
            time.sleep(seconds)

        with (
            mock.patch("automation_fakes.os.kill", side_effect=signal_process),
            mock.patch("automation_fakes.time", wraps=time) as clock,
        ):
            clock.sleep.side_effect = poll_delay
            self.device.cleanup()
        self.assertFalse(self.device.alive(pid))
        self.assertFalse(self.device.root.exists())

    def test_a_failed_census_still_ends_the_known_supervisor_and_children(self):
        self.device.scenarios([{"kind": "serve", "child": True}])
        process, _, _ = self.supervise(named=True)
        invoked = self.device.invocations()[0]
        failing = OSError("no process list")
        with (
            mock.patch.object(self.device, "live_processes", side_effect=failing) as census,
            self.assertRaisesRegex(OSError, "no process list"),
        ):
            self.device.cleanup()
        census.assert_called_once()
        self.assertEqual(process.wait(timeout=10), -signal.SIGKILL)
        for pid in (invoked["pid"], invoked["child"]):
            self.device.wait(lambda: not self.device.alive(pid), 10, "fake child exited")

    def test_imported_fixture_denies_the_outer_device_tool(self):
        outer = self.directory / "outer"
        outer.mkdir()
        tool = outer / "devicectl"
        tool.write_text("#!/bin/sh\nexit 42\n")
        tool.chmod(0o755)
        with mock.patch.dict(os.environ, PATH=f"{outer}{os.pathsep}{os.environ['PATH']}"):
            fixture = FakeDevice()
        self.addCleanup(fixture.cleanup)
        result = subprocess.run(
            ["devicectl"], env=fixture.environment, stdin=subprocess.DEVNULL, timeout=10
        )
        self.assertEqual(result.returncode, 125)
        with self.assertRaisesRegex(AssertionError, "unmocked device tools: devicectl"):
            fixture.cleanup()

    def test_xcodebuild_is_ended_before_it_starts_the_runner_again(self) -> None:
        # Rule: with its log named, the supervisor ends xcodebuild (SIGTERM) as
        # soon as the log reports the connection lost, says so before its own
        # exit line, and only the one runner ever came up. The test below is
        # the control: the same host, not told its log.
        process, nonce, log = self.supervise(named=True)
        xcodebuild = self.device.invocations()[0]["pid"]
        self.device.control(nonce, "connection-lost")
        process.wait(timeout=60)
        self.assertFalse(self.device.alive(xcodebuild))
        text = log.read_text()
        self.assertEqual(text.count("Running tests..."), 1, text)
        lost = text.index("ipad-automation: the device connection was lost at ")
        self.assertIn(
            "(CoreDevice error 3): ending xcodebuild before it starts the runner again", text[lost:]
        )
        self.assertLess(lost, text.index("ipad-automation: xcodebuild exited with status -15"))

    def test_a_diagnostic_that_carries_the_block_leaves_a_healthy_host_alone(self) -> None:
        # Rule: a command's failure text with line breaks puts whole lines in
        # the log, the lost-connection lines of another process among them
        # (a key modifier "\n" and the three lines). That is not xcodebuild
        # reporting its own connection lost: the host keeps serving and the
        # supervisor ends nothing.
        process, nonce, log = self.supervise(named=True)
        self.device.control(nonce, "forged-diagnostic")
        self.device.wait(lambda: "Code: 3" in log.read_text(), 15, "the diagnostic is in the log")
        time.sleep(1.5)
        self.assertIsNone(process.poll())
        self.assertTrue(self.device.serving(nonce))
        text = log.read_text()
        self.assertNotIn("ending xcodebuild", text)
        self.assertNotIn("exited with status", text)

    def test_a_supervisor_that_is_not_told_its_log_does_not_read_it(self) -> None:
        # The control for the test above: the fake xcodebuild does what the
        # real one did, and ends by itself with status 65.
        self.device.scenarios([{"kind": "serve", "lost_relaunch_after": 1}])
        process, nonce, log = self.supervise(named=False)
        self.device.control(nonce, "connection-lost")
        process.wait(timeout=60)
        text = log.read_text()
        self.assertEqual(text.count("Running tests..."), 2, text)
        self.assertIn("ipad-automation: xcodebuild exited with status 65", text)
        self.assertNotIn("ending xcodebuild", text)

    def test_invalid_enable_banner_keeps_xcodebuild_managed_and_records_unknown(self):
        self.device.scenarios(
            [
                {
                    "kind": "serve",
                    "enable_duration": 0.01,
                    "enable_banner": "2030-02-30 13:01:04.325123+0900",
                }
            ]
        )
        process, nonce, log = self.supervise(named=True)
        timing = self.directory / "automation-enable.json"
        self.device.wait(timing.exists, 10, "the invalid timing is recorded")
        self.assertEqual(automation.read_json(timing)["classification"], "unknown")
        self.assertIsNone(process.poll())
        self.device.control(nonce, "die")
        self.assertEqual(process.wait(timeout=30), 1)
        self.assertIn("ipad-automation: xcodebuild exited with status 1", log.read_text())

    def test_enable_probe_exception_cannot_end_supervision(self):
        self.device.scenarios([{"kind": "serve", "enable_duration": 0.01}])
        process, nonce, log = self.supervise(named=True, fail_timing=True)
        self.device.wait(
            lambda: "could not record inferred automation enable timing" in log.read_text(),
            10,
            "supervisor handled the timing exception",
        )
        self.assertIsNone(process.poll())
        self.device.control(nonce, "die")
        self.assertEqual(process.wait(timeout=30), 1)
        self.assertIn("ipad-automation: xcodebuild exited with status 1", log.read_text())


class AbandonedFixtureTests(unittest.TestCase):
    """CTest's timeout and a stopped gate kill a test, and nothing it started
    ends with it: the supervisor of a host has a session of its own."""

    def test_the_processes_of_a_test_that_is_killed_are_ended(self) -> None:
        for number in (signal.SIGKILL, signal.SIGTERM):
            with self.subTest(signal=signal.Signals(number).name):
                self.killed(number)

    def killed(self, number: int) -> None:
        scratch = self.enterContext(tempfile.TemporaryDirectory())
        # The owner holds the fixture's pipe and ends when its stdin, which
        # this test holds, closes: killing this test ends it too.
        owner = subprocess.Popen(
            [
                sys.executable,
                "-c",
                ABANDONING_OWNER,
                str(Path(__file__).resolve().parent),
                str(SCRIPT),
                scratch,
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )
        self.addCleanup(owner.wait)
        self.addCleanup(owner.kill)
        self.addCleanup(owner.stdout.close)
        self.addCleanup(owner.stdin.close)
        import select

        ready, _, _ = select.select([owner.stdout], [], [], OWNER_READY_SECONDS)
        root = owner.stdout.readline().strip() if ready else ""
        self.assertTrue(root, f"the owner serves a host and a watch within {OWNER_READY_SECONDS} s")
        fixture = FakeDevice.of(root)
        self.addCleanup(fixture.reap)
        # What the fixture recorded, whether or not a census sees it.
        recorded = {int(path.name) for path in (fixture.root / "processes").glob("*")}
        for path in fixture.root.rglob("watch.lock"):
            recorded.add(json.loads(path.read_text().splitlines()[0])["pid"])
        for path in fixture.root.rglob("supervisor-*.json"):
            recorded.add(json.loads(path.read_text())["pid"])
        running = {pid for pid in recorded if fixture.alive(pid)}
        self.assertTrue(fixture.live_processes(set(), {}), "the host runs")
        self.assertGreaterEqual(len(running), 3, "a supervisor, a host and a watch run")
        os.kill(owner.pid, number)
        owner.wait(timeout=30)
        fixture.wait(
            lambda: (
                not any(fixture.alive(pid) for pid in running)
                and not fixture.live_processes(set(), {})
            ),
            60,
            "the fixture's processes end with their owner",
        )


class RecordedProcessTests(unittest.TestCase):
    """What the reaper ends when its owner is gone: the processes of the
    fixture, and no other."""

    def setUp(self) -> None:
        self.device = FakeDevice()
        self.addCleanup(self.device.cleanup)
        self.processes: list[subprocess.Popen] = []
        self.addCleanup(self.end_processes)
        self.directory = self.device.state_dir / self.device.udid
        self.directory.mkdir(parents=True)

    def end_processes(self) -> None:
        for process in self.processes:
            process.kill()
            process.wait(timeout=10)

    def lead_a_session(self, *arguments: str) -> subprocess.Popen:
        process = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(600)", *arguments],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        self.processes.append(process)
        return process

    def watch(self) -> subprocess.Popen:
        """A watch of the fixture's: it works in the fixture's state directory.
        Returns once the census sees that, which a framework Python's launcher
        delays until it has re-executed the interpreter."""
        watch = self.lead_a_session(
            "ipad-automation.py",
            "--device",
            self.device.udid,
            "--state-dir",
            str(self.device.state_dir),
            "watch",
        )
        self.device.wait(
            lambda: watch.pid in self.device.live_processes(set(), {}),
            10,
            "the census sees the watch's arguments",
        )
        return watch

    def test_a_recorded_pid_that_another_process_holds_now_is_left_alone(self) -> None:
        # A gate runs many tests, and a pid is given again once its process is
        # gone: this one leads a session, as a supervisor does, and is not the
        # fixture's.
        other = self.lead_a_session()
        (self.directory / f"supervisor-{NONCE}.json").write_text(
            json.dumps(
                {"pid": other.pid, "pgid": other.pid, "nonce": NONCE, "started": time.time()}
            )
        )
        failing = OSError("no process list")
        with mock.patch.object(self.device, "live_processes", side_effect=failing):
            self.device.reap()
        with self.assertRaises(subprocess.TimeoutExpired):
            other.wait(timeout=2)

    def test_a_watch_that_was_detached_is_ended_when_the_census_fails(self) -> None:
        watch = self.watch()
        (self.directory / "watch.lock").write_text(
            json.dumps({"pid": watch.pid, "start": "", "device": self.device.udid}) + "\n"
        )
        failing = OSError("no process list")
        with mock.patch.object(self.device, "live_processes", side_effect=failing):
            self.device.reap()
        self.assertEqual(watch.wait(timeout=10), -signal.SIGKILL)

    def test_a_record_of_another_layout_is_refused_and_nothing_is_signalled(self) -> None:
        # On another layout the pids, parents and groups read are other fields,
        # and the cleanup signals by them.
        watch = self.watch()
        (self.directory / "watch.lock").write_text(
            json.dumps({"pid": watch.pid, "start": "", "device": self.device.udid}) + "\n"
        )
        size = system_processes._RECORD
        other = (
            ("_RECORD", size - 8, f"one record is {size} bytes, not {size - 8}"),
            ("_RECORD", size + 8, f"one record is {size} bytes, not {size + 8}"),
            ("_PID", 44, "its pid is"),
            ("_PPID", 556, "its parent is"),
            ("_PGID", 568, "its group is"),
            ("_STAT", 37, "its status is"),
            ("_STARTTIME", 8, "its start time is"),
            ("_COMM", 244, "its name is"),
        )
        self.addCleanup(system_processes._check_layout.cache_clear)
        for constant, value, named in other:
            system_processes._check_layout.cache_clear()
            with (
                self.subTest(constant=constant, value=value),
                mock.patch.object(system_processes, constant, value),
                mock.patch("os.kill") as kill,
                mock.patch("os.killpg") as killpg,
            ):
                with self.assertRaisesRegex(system_processes.LayoutError, named):
                    self.device.cleanup()
                # The recorded pids, after a census that failed otherwise.
                with (
                    mock.patch.object(self.device, "live_processes", side_effect=OSError),
                    self.assertRaisesRegex(system_processes.LayoutError, named),
                ):
                    self.device.reap()
                kill.assert_not_called()
                killpg.assert_not_called()
        self.assertIsNone(watch.poll())

    def test_a_listing_that_ends_inside_a_record_is_refused(self) -> None:
        watch = self.watch()  # its census has made the check of one record
        read = system_processes._read

        def short(name, buffer, size):
            done = read(name, buffer, size)
            if done and buffer is not None:
                size.value -= 1
            return done

        with (
            mock.patch.object(system_processes, "_read", short),
            mock.patch("os.kill") as kill,
        ):
            with self.assertRaisesRegex(system_processes.LayoutError, "not a whole number"):
                self.device.cleanup()
            kill.assert_not_called()
        self.assertIsNone(watch.poll())

    def test_the_census_starts_no_program(self) -> None:
        # A listing program that has to be started and given a bound does not
        # come back within it on a loaded host.
        watch = self.watch()
        refused = AssertionError("the census started a program")
        with mock.patch("subprocess.Popen", side_effect=refused):
            self.assertTrue(self.device.is_a_live_process_of_the_fixture(watch.pid))
            self.device.census_cleanup()
        self.assertEqual(watch.wait(timeout=10), -signal.SIGKILL)

    def test_a_slow_listing_does_not_use_up_the_wait_for_the_killed(self) -> None:
        # Every listing here takes a minute of the census's clock.
        watch = self.watch()
        listing = system_processes.live
        now = [0.0]

        def slow(only=None):
            now[0] += 60
            return listing(only)

        clock = mock.Mock(monotonic=lambda: now[0], sleep=time.sleep)
        with (
            mock.patch.object(system_processes, "live", slow),
            mock.patch("automation_fakes.time", clock),
        ):
            self.device.census_cleanup()
        self.assertEqual(watch.wait(timeout=10), -signal.SIGKILL)

    def test_a_reaper_with_no_path_ends_the_fixtures_processes(self) -> None:
        # The reaper's PATH is the tool guard of a test, which is gone when an
        # interrupt has unwound the test.
        watch = self.watch()
        subprocess.run(
            [
                sys.executable,
                "-S",
                "-E",
                "-B",
                "-c",
                "import sys; sys.path.insert(0, sys.argv[1]); import automation_fakes; "
                "automation_fakes.FakeDevice.of(sys.argv[2]).reap()",
                str(Path(__file__).resolve().parent),
                str(self.device.root),
            ],
            env={"PATH": str(self.device.root / "no-such-directory")},
            check=True,
            timeout=30,
        )
        self.assertEqual(watch.wait(timeout=10), -signal.SIGKILL)


if __name__ == "__main__":
    with guard_device_tools():
        unittest.main()
