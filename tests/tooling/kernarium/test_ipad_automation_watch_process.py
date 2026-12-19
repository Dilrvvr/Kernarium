#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""`ipad-automation.py watch` as a process: signals, exit statuses, launchd.

The same `watch` runs in a terminal, detached by the script, or as a job
manager's job, and must behave the same in each: it ends on SIGTERM and leaves
a serving host running, `stop --force` ends it through a real signal before
the host, and the job description the script prints is all a job manager needs
(no login shell, and no `KeepAlive`: a watch that ended is not brought back by
launchd). A watch waiting for approval keeps its lock. Each test runs the real
script as a subprocess against `automation_fakes.FakeDevice`, files that stand
in for the device and Xcode.
The watch runs with its real bounds here; the logic tests scale them.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import json
import os
from pathlib import Path
import plistlib
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import automation_shards  # noqa: E402
from automation_fakes import FakeDevice, guard_device_tools  # noqa: E402

SCRIPT = Path(__file__).resolve().parents[3] / "Kernarium/scripts/ipad-automation.py"
LABEL = "org.example.automation-watch"


class ProcessTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.enterContext(guard_device_tools())
        self.device = FakeDevice()
        self.addCleanup(self.device.cleanup)
        self.children: list[subprocess.Popen] = []
        self.addCleanup(self.reap)

    def reap(self) -> None:
        """Ends the watches this test started, then everything the fake
        device ran (device.cleanup, which runs after this)."""
        for child in self.children:
            if child.poll() is None:
                child.kill()
            child.wait(timeout=30)
        pid = self.watcher()
        if pid:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

    def base(self, device: FakeDevice | None = None) -> list[str]:
        device = device or self.device
        return [
            sys.executable,
            str(SCRIPT),
            "--device",
            device.udid,
            "--state-dir",
            str(device.state_dir),
            "--derived-data",
            str(device.derived),
        ]

    def reports(self) -> list[str]:
        return ["--device-reports-dir", str(self.device.reports), "--leave-device-reports"]

    def run_script(
        self,
        *arguments: str,
        timeout: float = 120,
        device: FakeDevice | None = None,
        variables: dict[str, str] | None = None,
    ):
        device = device or self.device
        return subprocess.run(
            [*self.base(device), *arguments],
            env={**device.environment, **(variables or {})},
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
        )

    def spawn(self, *arguments: str, environment=None) -> subprocess.Popen:
        output = tempfile.TemporaryFile()
        self.addCleanup(output.close)
        child = subprocess.Popen(
            [*self.base(), *arguments],
            env=environment or self.device.environment,
            stdin=subprocess.DEVNULL,
            stdout=output,
            stderr=subprocess.STDOUT,
        )
        child.output = output  # type: ignore[attr-defined]
        self.children.append(child)
        return child

    @staticmethod
    def text(child: subprocess.Popen) -> str:
        child.output.seek(0)  # type: ignore[attr-defined]
        return child.output.read().decode(errors="replace")  # type: ignore[attr-defined]

    def record(self) -> dict:
        try:
            return json.loads((self.device.state_dir / self.device.udid / "watch.json").read_text())
        except (OSError, ValueError):
            return {}

    def watcher(self) -> int | None:
        """The pid the lock file names while a process holds the lock."""
        import fcntl

        path = self.device.state_dir / self.device.udid / "watch.lock"
        try:
            fd = os.open(path, os.O_RDONLY)
        except OSError:
            return None
        try:
            try:
                fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                try:
                    return int(json.loads(os.pread(fd, 512, 0).decode())["pid"])
                except (ValueError, KeyError, TypeError):
                    return 0
            return None
        finally:
            os.close(fd)

    def wait_state(self, state: str, seconds: float = 90) -> dict:
        return self.device.wait(
            lambda: self.record() if self.record().get("state") == state else None,
            seconds,
            f"the watch record says {state}",
        )

    def status(self) -> tuple[int, dict]:
        done = self.run_script("status")
        return done.returncode, json.loads(done.stdout)


class WatchProcessTests(ProcessTestCase):
    def test_detach_runs_the_watch_and_stop_force_ends_it_before_the_host(self) -> None:
        # Rules: `watch --detach` runs the same watch in a session of its own;
        # one watch per device; `start` and a plain `stop` are refused while it
        # runs; `stop --force` ends the watch (a real SIGTERM) before the host,
        # so that the watch does not start the host again.
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        done = self.run_script("watch", "--detach", "--hours", "3", "--wait", "30", *self.reports())
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("watching under pid", done.stderr)
        self.wait_state("watching")
        code, status = self.status()
        self.assertEqual(code, 0)
        self.assertTrue(status["watch"]["running"])
        pid = status["watch"]["pid"]
        self.assertEqual(status["watch"]["state"], "watching")
        self.assertEqual(status["watch"]["restarts"], 0)
        # A session of its own: not this process's group.
        self.assertNotEqual(os.getpgid(pid), os.getpgrp())
        again = self.run_script("watch", "--hours", "3", *self.reports())
        self.assertEqual(again.returncode, 6, again.stderr)
        detached = self.run_script("watch", "--detach", *self.reports())
        self.assertEqual(detached.returncode, 6, detached.stderr)
        self.assertEqual(self.run_script("start", *self.reports()).returncode, 1)
        self.assertEqual(self.run_script("stop").returncode, 1)
        self.assertEqual(len(self.device.invocations()), 1)
        self.assertTrue(self.device.serving())
        stopped = self.run_script("stop", "--force", timeout=180)
        self.assertEqual(stopped.returncode, 0, stopped.stderr)
        self.assertIn("ending the watch", stopped.stderr)
        self.assertIsNone(self.watcher())
        self.device.wait(lambda: not self.device.alive(pid), 30, "the watch is gone")
        self.assertEqual(self.record()["state"], "stopped")
        self.assertFalse(self.device.serving())
        host = self.device.invocations()[0]
        self.device.wait(lambda: not self.device.alive(host["pid"]), 30, "the host ended")
        # The watch ended first and the host after it: nothing starts it again.
        self.assertEqual(len(self.device.invocations()), 1)

    def test_sigterm_ends_the_watch_and_leaves_a_serving_host(self) -> None:
        # Rule: ending the watch alone (SIGTERM, a job manager's stop) never
        # ends the host it was watching.
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        nonce = self.device.invocations()[0]["nonce"]
        child = self.spawn("watch", "--hours", "3", *self.reports())
        record = self.wait_state("watching")
        self.assertEqual(record["host"], nonce)
        child.send_signal(signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 0, self.text(child))
        self.assertEqual(self.record()["state"], "stopped")
        self.assertIn("a serving host is left as it is", self.text(child))
        self.assertTrue(self.device.serving(nonce))
        supervisor = self.device.invocations()[0]["ppid"]
        self.assertTrue(self.device.alive(supervisor))
        self.assertEqual(len(self.device.invocations()), 1)

    def test_approval_parks_the_watch_and_survives_a_process_exit(self) -> None:
        self.device.scenarios([{"kind": "serve"}, {"kind": "approval"}])
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        child = self.spawn("watch", "--hours", "3", *self.reports())
        record = self.wait_state("watching")
        self.device.control(record["host"], "die")
        self.wait_state("needs-approval")
        self.assertIsNone(child.poll())
        self.assertIn("needs approval at the device", self.text(child))
        self.assertEqual(len(self.device.invocations()), 2)
        # (The dead host's last beat still counts as serving for 20 s.)
        _, status = self.status()
        self.assertEqual(status["watch"]["state"], "needs-approval")
        self.assertEqual(status["watch"]["meaning"], "needs approval at the device")
        self.assertTrue(status["watch"]["running"])
        self.assertEqual(
            status["watch"]["script_revision"], hashlib.sha256(SCRIPT.read_bytes()).hexdigest()
        )
        self.assertEqual(status["watch"]["script_revision_status"], "current")
        self.assertIn("since", status["watch"])
        self.assertIn("observed", status["watch"]["approval"])
        # `status` says why: the cause and the device's own words.
        self.assertIn("the approval prompt was not answered in time", status["watch"]["detail"])
        self.assertIn("Timed out while enabling automation mode", status["watch"]["detail"])
        again = self.run_script("watch", "--hours", "3", *self.reports())
        self.assertEqual(again.returncode, 6, again.stderr)
        self.assertEqual(len(self.device.invocations()), 2)
        # The refusal is a file of its own: a watch killed at once, before it
        # has read anything, leaves it (R2).
        latch = self.device.state_dir / self.device.udid / "approval.json"
        self.assertTrue(latch.exists())
        child.kill()
        child.wait(timeout=30)
        self.assertTrue(latch.exists())
        third = self.spawn("watch", "--hours", "3", *self.reports())
        self.device.wait(lambda: self.watcher() == third.pid, 30, "the next watch holds its lock")

        def successor():
            record = self.record()
            if record.get("pid") == third.pid and record.get("state") == "needs-approval":
                return record
            return None

        first = self.device.wait(successor, 30, "the successor publishes its parked state")
        self.device.wait(
            lambda: (record := successor()) and record["turn_at"] > first["turn_at"],
            30,
            "the successor turns while parked",
        )
        self.assertIsNone(third.poll())
        self.assertEqual(len(self.device.invocations()), 2)

    def test_sigterm_to_the_supervisor_ends_an_xcodebuild_that_ignores_it(self) -> None:
        # Rule (R5): the supervisor stays responsible until its children are
        # gone. Only SIGTERM is sent, to the group, as ending a host does; the
        # xcodebuild ignores it, and the supervisor ends it with SIGKILL before
        # it exits itself. The supervisor's wait is shortened with its own
        # hidden option, which `start` sets from CHILD_TERM_WAIT.
        self.device.scenarios([{"kind": "serve", "stubborn": True, "child": True}])
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        host = self.device.invocations()[0]
        self.assertTrue(self.device.alive(host["pid"]))
        self.assertTrue(self.device.alive(host["child"]))
        os.killpg(host["ppid"], signal.SIGTERM)
        self.device.wait(
            lambda: (
                not any(
                    self.device.alive(pid) for pid in (host["pid"], host["ppid"], host["child"])
                )
            ),
            60,
            "the whole host ended, helper included",
        )
        log = (self.device.state_dir / self.device.udid).glob("host-*.log")
        self.assertIn("xcodebuild exited with status", next(iter(log)).read_text())

    def test_a_failed_start_has_a_status_of_its_own(self) -> None:
        # A host that served and died, and a replacement whose xcodebuild ends
        # before any runner comes up: one try, its own status, and no latch.
        self.device.scenarios([{"kind": "serve"}, {"kind": "exit", "status": 70}])
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        child = self.spawn("watch", "--hours", "3", *self.reports())
        record = self.wait_state("watching")
        self.device.control(record["host"], "die")
        self.assertEqual(child.wait(timeout=150), 5, self.text(child))
        self.assertEqual(len(self.device.invocations()), 2)
        self.assertEqual(self.record()["state"], "start-failed")
        self.assertIn("could not start a host", self.text(child))
        self.assertFalse((self.device.state_dir / self.device.udid / "approval.json").exists())


class BeforeCommandProcessTests(ProcessTestCase):
    """The command a caller names to run before each device command of a
    one-shot command is no business of the commands that live on their own:
    `start`, `watch` and the supervisor make the device commands they always
    made, whatever the variable says, and hand it to nothing they start."""

    VARIABLE = "KERNARIUM_AUTOMATION_BEFORE_DEVICE_COMMAND"

    def setUp(self) -> None:
        super().setUp()
        # A command that says no (a lease that was lost) and counts its runs.
        self.refusal = self.device.root / "refusal"
        self.refusal.write_text(f'#!/bin/sh\necho run >> "{self.device.root}/hook.calls"\nexit 1\n')
        self.refusal.chmod(0o755)
        self.named = {self.VARIABLE: shlex.join([str(self.refusal)])}

    def hook_runs(self) -> int:
        path = self.device.root / "hook.calls"
        return len(path.read_text().splitlines()) if path.exists() else 0

    def after_more_device_calls(self, count: int, seconds: float = 60) -> None:
        """Waits until the script has made `count` more device commands."""
        wanted = len(self.device.device_calls()) + count
        self.device.wait(
            lambda: len(self.device.device_calls()) >= wanted or None,
            seconds,
            f"{count} more device commands",
        )

    def test_start_makes_the_device_commands_it_always_made(self) -> None:
        other = FakeDevice()
        self.addCleanup(other.cleanup)
        arguments = ("start", "--hours", "3", "--wait", "60")
        reports = ("--device-reports-dir", str(other.reports), "--leave-device-reports")
        plain = self.run_script(*arguments, *self.reports())
        named = self.run_script(*arguments, *reports, device=other, variables=self.named)
        self.assertEqual((plain.returncode, named.returncode), (0, 0), named.stderr)
        self.assertEqual(self.hook_runs(), 0)
        self.assertEqual(other.root.joinpath("hook.calls").exists(), False)
        # The same device commands (the polls make as many as they need), and
        # the host and its supervisor were not handed the variable.
        self.assertEqual(set(other.device_calls()), set(self.device.device_calls()))
        self.assertTrue(other.device_calls())
        for device in (self.device, other):
            (host,) = device.invocations()
            self.assertIsNone(host["before_command"])

    def test_a_watch_keeps_watching_whatever_the_variable_says(self) -> None:
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        child = self.spawn(
            "watch",
            "--hours",
            "3",
            *self.reports(),
            environment={**self.device.environment, **self.named},
        )
        self.wait_state("watching")
        # Its polls go on, and none of them asked the command.
        self.after_more_device_calls(3)
        self.assertEqual(self.hook_runs(), 0)
        self.assertEqual(self.record()["state"], "watching")
        self.assertIsNone(child.poll(), self.text(child))
        child.send_signal(signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 0, self.text(child))

    def test_a_detached_watch_and_the_host_it_starts_are_not_handed_the_variable(self) -> None:
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        done = self.run_script(
            "watch",
            "--detach",
            "--hours",
            "3",
            "--wait",
            "60",
            *self.reports(),
            variables=self.named,
        )
        self.assertEqual(done.returncode, 0, done.stderr)
        self.wait_state("watching")
        # The host dies: the detached watch starts another, through its own
        # supervisor, from the environment it was started with.
        self.device.control(self.device.invocations()[0]["nonce"], "die")
        self.device.wait(
            lambda: len(self.device.invocations()) == 2 or None, 120, "the watch replaced the host"
        )
        self.assertEqual(self.hook_runs(), 0)
        self.assertIsNone(self.device.invocations()[1]["before_command"])
        stopped = self.run_script("stop", "--force", timeout=180)
        self.assertEqual(stopped.returncode, 0, stopped.stderr)

    def test_a_one_shot_command_runs_it(self) -> None:
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        calls = len(self.device.device_calls())
        done = self.run_script("status", variables=self.named)
        self.assertEqual(done.returncode, 11, done.stderr)
        self.assertEqual(self.hook_runs(), 1)
        self.assertEqual(len(self.device.device_calls()), calls)


class KeepAwakeProcessTests(ProcessTestCase):
    def test_the_watch_holds_an_idle_sleep_assertion_until_it_ends(self) -> None:
        # Rule: a watch process holds `caffeinate -i -w <its pid>` (idle sleep
        # only, never the display) and releases it when it ends: on SIGTERM
        # itself, and on SIGKILL by `-w`, which the real tool honours (the
        # fake holds until the process it is told to wait for is gone).
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        for kind in (signal.SIGTERM, signal.SIGKILL):
            with self.subTest(kind.name):
                before = len(self.device.caffeinated())
                child = self.spawn("watch", "--hours", "3", *self.reports())
                self.wait_state("watching")
                calls = self.device.caffeinated()
                self.assertEqual(len(calls), before + 1, calls)
                self.assertEqual(calls[-1]["argv"], ["-i", "-w", str(child.pid)])
                self.assertEqual(self.watcher(), child.pid)
                self.assertTrue(self.device.alive(calls[-1]["pid"]))
                child.send_signal(kind)
                child.wait(timeout=30)
                self.device.wait(
                    lambda: not self.device.alive(calls[-1]["pid"]),
                    30,
                    f"the assertion ends with the watch ({kind.name})",
                )

    def test_a_refused_watch_holds_none(self) -> None:
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        self.spawn("watch", "--hours", "3", *self.reports())
        self.wait_state("watching")
        again = self.run_script("watch", "--hours", "3", *self.reports())
        self.assertEqual(again.returncode, 6, again.stderr)
        self.assertEqual(len(self.device.caffeinated()), 1)
        # Printing the job holds nothing either.
        self.run_script("watch", "--print-launchd-job", LABEL)
        self.assertEqual(len(self.device.caffeinated()), 1)


class LostConnectionProcessTests(ProcessTestCase):
    def test_a_lost_connection_is_a_plain_death_the_watch_replaces(self) -> None:
        # Rule: xcodebuild reports the connection lost; the supervisor ends it
        # before its relaunch of the runner (6 s later in the fake), and the
        # watch process replaces the host and says why in its record.
        self.device.scenarios(
            [{"kind": "serve", "enable_duration": 2.0}, {"kind": "serve", "enable_duration": 0.010}]
        )
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        child = self.spawn(
            "watch",
            "--hours",
            "3",
            *self.reports(),
            "--mac-diagnostic-reports-dir",
            str(self.device.root / "mac-reports"),
        )
        first = self.wait_state("watching")["host"]
        self.device.control(first, "connection-lost")
        record = self.device.wait(
            lambda: (
                self.record()
                if self.record().get("restarts") == 1 and self.record().get("state") == "watching"
                else None
            ),
            90,
            "the watch replaced the host",
        )
        self.assertNotEqual(record["host"], first)
        self.assertIn("the device connection was lost at ", record["last_end"]["reason"])
        self.assertIn("started no runner again", self.text(child))
        self.assertFalse((self.device.state_dir / self.device.udid / "approval.json").exists())
        code, status = self.status()
        self.assertEqual(code, 0)
        self.assertTrue(status["serving"])
        replacement = status["watch"]["last_replacement"]
        self.assertEqual(replacement["outcome"], "serving")
        self.assertEqual(replacement["time"], record["restart_times"][-1])
        self.assertEqual(replacement["reason"], record["last_end"]["reason"])
        self.assertEqual(status["enable_automation"]["classification"], "no prompt inferred")
        self.assertIn("last_human_approval_age_s", status)
        self.assertIsNone(child.poll())


class LaunchdJobTests(ProcessTestCase):
    def job(self, *extra: str) -> dict:
        done = self.run_script(
            "watch",
            "--hours",
            "5",
            "--wait",
            "100",
            "--max-restarts",
            "3",
            *self.reports(),
            *extra,
            "--print-launchd-job",
            LABEL,
        )
        self.assertEqual(done.returncode, 0, done.stderr)
        return plistlib.loads(done.stdout.encode())

    def test_the_job_keeps_the_report_mode_it_was_given(self) -> None:
        # The default only counts and refuses a short store; the job carries
        # moving as an explicit option, and the two options exclude each other.
        def arguments(*mode: str):
            done = self.run_script(
                "watch",
                "--hours",
                "5",
                "--wait",
                "100",
                "--max-restarts",
                "3",
                "--device-reports-dir",
                str(self.device.reports),
                *mode,
                "--print-launchd-job",
                LABEL,
            )
            return done, (
                plistlib.loads(done.stdout.encode())["ProgramArguments"]
                if done.returncode == 0
                else []
            )

        done, counting = arguments()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertNotIn("--leave-device-reports", counting)
        self.assertNotIn("--move-device-reports", counting)
        done, moving = arguments("--move-device-reports")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertIn("--move-device-reports", moving)
        self.assertNotIn("--leave-device-reports", moving)
        done, _ = arguments("--leave-device-reports", "--move-device-reports")
        self.assertEqual(done.returncode, 2)
        self.assertFalse(self.device.state_dir.exists())

    def test_the_job_description_stands_on_its_own(self) -> None:
        # Rule: a job manager's job has no login shell, so the interpreter, the
        # script, the state directory, the derived data and a PATH with the
        # device tools are all in the description; printing it creates nothing.
        job = self.job()
        self.assertFalse(self.device.state_dir.exists())
        self.assertEqual(job["Label"], LABEL)
        arguments = job["ProgramArguments"]
        self.assertEqual(arguments[:2], [sys.executable, str(SCRIPT)])
        self.assertEqual(arguments[arguments.index("--device") + 1], self.device.udid)
        self.assertEqual(arguments[arguments.index("--state-dir") + 1], str(self.device.state_dir))
        self.assertEqual(arguments[arguments.index("--derived-data") + 1], str(self.device.derived))
        watch = arguments[arguments.index("watch") :]
        self.assertEqual(
            watch[:7], ["watch", "--hours", "5", "--wait", "100", "--max-restarts", "3"]
        )
        self.assertIn("--leave-device-reports", watch)
        self.assertEqual(watch[watch.index("--device-reports-dir") + 1], str(self.device.reports))
        for word in ("--detach", "--print-launchd-job", LABEL):
            self.assertNotIn(word, arguments)
        path = job["EnvironmentVariables"]["PATH"].split(":")
        self.assertIn(str(self.device.bin), path)
        self.assertIn("/usr/bin", path)
        self.assertTrue(all(entry.startswith("/") for entry in path))
        self.assertEqual(job["StandardOutPath"], job["StandardErrorPath"])
        self.assertTrue(job["StandardOutPath"].startswith(str(self.device.state_dir)))
        self.assertNotIn("LaunchAgents", json.dumps(job))

    def test_every_path_in_the_job_is_absolute(self) -> None:
        # Rule (R10): a relative path would resolve against launchd's working
        # directory, not the one the job was printed in: the report directory,
        # the state and derived-data directories, the PATH entries of the
        # device tools and DEVELOPER_DIR are all made absolute.
        with tempfile.TemporaryDirectory() as scratch:
            work = Path(scratch).resolve() / "work"
            (work / "rel-bin").mkdir(parents=True)
            for name in ("xcrun", "xcodebuild"):
                tool = work / "rel-bin" / name
                tool.write_text("#!/bin/sh\nexit 0\n")
                tool.chmod(0o755)
            environment = dict(
                os.environ, PATH=f"rel-bin:{os.environ['PATH']}", DEVELOPER_DIR="rel-developer"
            )
            done = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--device",
                    self.device.udid,
                    "--state-dir",
                    "rel-state",
                    "--derived-data",
                    "rel-derived",
                    "watch",
                    "--device-reports-dir",
                    "../rel-reports",
                    "--print-launchd-job",
                    LABEL,
                ],
                cwd=work,
                env=environment,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=60,
            )
            self.assertEqual(done.returncode, 0, done.stderr)
            job = plistlib.loads(done.stdout.encode())
            arguments = job["ProgramArguments"]
            for option in ("--state-dir", "--derived-data", "--device-reports-dir"):
                value = arguments[arguments.index(option) + 1]
                self.assertTrue(value.startswith("/"), (option, value))
            self.assertEqual(
                os.path.normpath(arguments[arguments.index("--device-reports-dir") + 1]),
                str(work.parent / "rel-reports"),
            )
            path = job["EnvironmentVariables"]["PATH"].split(":")
            self.assertIn(str(work / "rel-bin"), path)
            self.assertTrue(all(entry.startswith("/") for entry in path), path)
            self.assertTrue(job["EnvironmentVariables"]["DEVELOPER_DIR"].startswith("/"))
            self.assertTrue(job["StandardOutPath"].startswith("/"))
            self.assertFalse((work / "rel-state").exists())

    def test_the_job_logs_to_the_state_directory_unless_told_otherwise(self) -> None:
        # Rule: the default log is STATE_DIR/UDID/watch-launchd.log, for both
        # streams.
        job = self.job()
        expected = str(self.device.state_dir.resolve() / self.device.udid / "watch-launchd.log")
        self.assertEqual(job["StandardOutPath"], expected)
        self.assertEqual(job["StandardErrorPath"], expected)

    def test_the_log_option_moves_both_streams_and_nothing_else(self) -> None:
        # Rule: `--launchd-log` names the file both streams go to, wherever the
        # state directory is; the watch the job runs is the same one, and
        # printing creates nothing.
        log_file = self.device.root / "job logs" / "watch.log"
        with_option = self.job("--launchd-log", str(log_file))
        self.assertEqual(with_option["StandardOutPath"], str(log_file))
        self.assertEqual(with_option["StandardErrorPath"], str(log_file))
        self.assertFalse(log_file.parent.exists())
        self.assertFalse(self.device.state_dir.exists())
        default = self.job()
        for key in (
            "ProgramArguments",
            "EnvironmentVariables",
            "RunAtLoad",
            "AbandonProcessGroup",
            "LimitLoadToSessionType",
            "Label",
        ):
            self.assertEqual(with_option[key], default[key], key)
        self.assertNotIn("--launchd-log", with_option["ProgramArguments"])
        self.assertNotIn(str(log_file), with_option["ProgramArguments"])

    def test_the_directory_hint_follows_the_log_option(self) -> None:
        # Rule: the printed `mkdir -p` names the directory of the log that is
        # used, quoted for the shell.
        log_file = self.device.root / "job logs" / "watch.log"
        done = self.run_script(
            "watch", "--launchd-log", str(log_file), "--print-launchd-job", LABEL
        )
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(
            shlex.split(done.stderr.split("`")[1]), ["mkdir", "-p", str(log_file.parent)]
        )
        self.assertNotIn(str(self.device.state_dir), done.stderr)

    def test_a_relative_log_path_is_made_absolute(self) -> None:
        # Rule (R10): launchd's working directory is not the one the job was
        # printed in, so a relative log path is made absolute against it, and
        # printing creates nothing.
        with tempfile.TemporaryDirectory() as scratch:
            work = Path(scratch).resolve() / "work"
            work.mkdir()
            done = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--device",
                    self.device.udid,
                    "--state-dir",
                    str(self.device.state_dir),
                    "watch",
                    "--launchd-log",
                    "../rel-logs/watch.log",
                    "--print-launchd-job",
                    LABEL,
                ],
                cwd=work,
                env=self.device.environment,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=60,
            )
            self.assertEqual(done.returncode, 0, done.stderr)
            job = plistlib.loads(done.stdout.encode())
            expected = str(work.parent / "rel-logs" / "watch.log")
            self.assertEqual(job["StandardOutPath"], expected)
            self.assertEqual(job["StandardErrorPath"], expected)
            self.assertEqual(
                shlex.split(done.stderr.split("`")[1]),
                ["mkdir", "-p", str(work.parent / "rel-logs")],
            )
            self.assertFalse((work.parent / "rel-logs").exists())

    def test_the_log_option_without_a_job_to_print_is_refused(self) -> None:
        # Rule: the option belongs to the printed job; a watch that would
        # silently ignore it is refused.
        done = self.run_script(
            "watch", "--launchd-log", str(self.device.root / "x.log"), timeout=30
        )
        self.assertEqual(done.returncode, 2, done.stderr)
        self.assertIn("--launchd-log goes with --print-launchd-job", done.stderr)

    def test_the_usage_says_where_the_job_file_and_its_log_belong(self) -> None:
        # Rule: launchd must be able to open the job file and the log itself.
        helped = " ".join(
            subprocess.run(
                [sys.executable, str(SCRIPT), "--device", "X", "watch", "--help"],
                stdout=subprocess.PIPE,
                text=True,
                timeout=60,
            ).stdout.split()
        )
        self.assertIn(
            "launchd must be able to open the job file and the log itself, "
            "so both belong on a volume with ownership enabled",
            helped,
        )
        header = " ".join(
            subprocess.run(
                [sys.executable, str(SCRIPT), "--help"],
                stdout=subprocess.PIPE,
                text=True,
                timeout=60,
            ).stdout.split()
        )
        self.assertIn(
            "launchd must be able to open the job file and the log itself, "
            "so both belong on a volume with ownership enabled",
            header,
        )
        self.assertIn("--launchd-log", header)

    def test_printing_the_job_creates_nothing_and_names_the_directory_to_make(self) -> None:
        # Rule (E): launchd will not make the directory the job logs to, and
        # printing makes none: the usage text names the one `mkdir`.
        done = self.run_script("watch", "--print-launchd-job", LABEL)
        self.assertEqual(done.returncode, 0, done.stderr)
        job = plistlib.loads(done.stdout.encode())
        directory = Path(job["StandardOutPath"]).parent
        self.assertEqual(directory, self.device.state_dir / self.device.udid)
        self.assertFalse(self.device.state_dir.exists())
        self.assertIn(f"mkdir -p {directory}", done.stderr)
        # A state directory with a space in its name: the printed command makes
        # that directory, not two.
        spaced = subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "--device",
                self.device.udid,
                "--state-dir",
                str(self.device.root / "state with spaces"),
                "watch",
                "--print-launchd-job",
                LABEL,
            ],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=60,
        )
        self.assertEqual(spaced.returncode, 0, spaced.stderr)
        command = spaced.stderr.split("`")[1]
        self.assertEqual(
            shlex.split(command),
            ["mkdir", "-p", str(self.device.root / "state with spaces" / self.device.udid)],
        )
        helped = subprocess.run(
            [sys.executable, str(SCRIPT), "--device", "X", "watch", "--help"],
            stdout=subprocess.PIPE,
            text=True,
            timeout=60,
        ).stdout
        self.assertIn("mkdir -p", helped.replace("\n", " ").replace("  ", " "))

    def test_the_job_asks_for_interactive_scheduling_and_nothing_else_of_the_system(self) -> None:
        # Rule: launchd.plist(5): ProcessType Interactive lifts the light
        # resource limits a job gets by default (throttled CPU and I/O), and
        # LegacyTimers keeps the job's timers out of the coalescing. A watch of
        # the default kind was once not run for over an hour while the Mac
        # idled with its display off. Nothing else is asked: no Nice, no
        # priority, no power assertion (the watch holds its own).
        job = self.job()
        self.assertEqual(job["ProcessType"], "Interactive")
        self.assertIs(job["LegacyTimers"], True)
        for key in (
            "Nice",
            "LowPriorityIO",
            "LowPriorityBackgroundIO",
            "HardResourceLimits",
            "SoftResourceLimits",
            "KeepAlive",
            "StartInterval",
            "StartCalendarInterval",
            "ThrottleInterval",
        ):
            self.assertNotIn(key, job)

    def test_the_usage_names_what_the_job_and_the_watch_hold(self) -> None:
        header = " ".join(
            subprocess.run(
                [sys.executable, str(SCRIPT), "--help"],
                stdout=subprocess.PIPE,
                text=True,
                timeout=60,
            ).stdout.split()
        )
        self.assertIn("interactive scheduling (ProcessType Interactive, LegacyTimers)", header)
        self.assertIn("idle-sleep assertion (`caffeinate -i -w PID`: never the display)", header)
        self.assertIn(
            "whenever a turn of its loop starts more than 15 s after the one before it", header
        )

    def test_the_job_is_not_brought_back_after_the_watch_ends(self) -> None:
        # Rule (E): no KeepAlive. launchd starts the watch once and never
        # again, so that no end the watch reports (approval, giving up, not
        # being able to tell) can be undone by a restart that puts another
        # prompt on the device. A watch that crashes stays gone, and `status`
        # shows it; the usage text says so.
        helped = subprocess.run(
            [sys.executable, str(SCRIPT), "--device", "X", "watch", "--help"],
            stdout=subprocess.PIPE,
            text=True,
            timeout=60,
        ).stdout
        self.assertIn("never restarts the job", " ".join(helped.split()))
        job = self.job()
        self.assertTrue(job["RunAtLoad"])
        self.assertNotIn("KeepAlive", job)
        self.assertNotIn("ThrottleInterval", job)
        # What the watch started stays up when the watch ends.
        self.assertTrue(job["AbandonProcessGroup"])

    def test_the_job_file_is_a_valid_property_list(self) -> None:
        plutil = shutil.which("plutil")
        if plutil is None:
            self.skipTest("plutil is a macOS tool")
        done = self.run_script("watch", "--print-launchd-job", LABEL)
        with tempfile.NamedTemporaryFile(suffix=".plist") as handle:
            handle.write(done.stdout.encode())
            handle.flush()
            checked = subprocess.run(
                [plutil, "-lint", handle.name],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
        self.assertEqual(checked.returncode, 0, checked.stdout)

    def test_the_job_runs_without_the_shell_environment(self) -> None:
        # Use the job's arguments without the login shell environment. Keep
        # the test's tool guard in front of system fallback directories.
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        job = self.job()
        environment = dict(
            job["EnvironmentVariables"],
            FAKE_ROOT=str(self.device.root),
            HOME=os.environ.get("HOME", "/"),
        )
        safe_dirs = self.device.environment["PATH"].split(os.pathsep)
        environment["PATH"] = os.pathsep.join(
            part for part in environment["PATH"].split(os.pathsep) if part in safe_dirs
        )
        self.assertNotIn("PYTHONPATH", environment)
        output = tempfile.TemporaryFile()
        self.addCleanup(output.close)
        child = subprocess.Popen(
            job["ProgramArguments"],
            env=environment,
            stdin=subprocess.DEVNULL,
            stdout=output,
            stderr=subprocess.STDOUT,
        )
        self.children.append(child)
        record = self.wait_state("watching")
        self.assertEqual(record["host"], self.device.invocations()[0]["nonce"])
        child.send_signal(signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 0)
        self.assertEqual(len(self.device.invocations()), 1)


# The script's own `main`, run with the bounds a test needs and, while a flag
# file exists, one call that blocks in a system call the way an open on a
# stalled volume does: reading the heartbeat opens a FIFO nobody writes (and
# says so, by a file next to the flag), and taking the lock does the same while
# its own flag exists. What the script starts again, with the same arguments,
# is the plain script.
WRAPPER = """
import importlib.util, json, os, sys
spec = importlib.util.spec_from_file_location("ipad_automation", sys.argv[1])
automation = importlib.util.module_from_spec(spec)
spec.loader.exec_module(automation)
for name, value in json.loads(os.environ["WATCH_LIMITS"]).items():
    setattr(automation, name, value)
real = automation.host_state


def host_state(options, timeout=60):
    flag = os.environ.get("WATCH_BLOCK")
    if flag and os.path.exists(flag):
        open(flag + ".reached", "w").close()
        os.close(os.open(os.environ["WATCH_FIFO"], os.O_RDONLY))
    return real(options, timeout)


automation.host_state = host_state
real_acquire = automation.WatchLock.acquire


def acquire(self):
    flag = os.environ.get("WATCH_BLOCK_START")
    if flag and os.path.exists(flag):
        open(flag + ".reached", "w").close()
        os.close(os.open(os.environ["WATCH_FIFO"], os.O_RDONLY))
    return real_acquire(self)


automation.WatchLock.acquire = acquire
sys.exit(automation.main(sys.argv[2:]))
"""

# The Event a signal handler sets, with the lock held that `Event.wait` holds
# between taking it and waiting: where a signal can land on the main thread.
HAZARD = """
import importlib.util, os, signal, sys, threading, time
spec = importlib.util.spec_from_file_location("ipad_automation", sys.argv[1])
automation = importlib.util.module_from_spec(spec)
spec.loader.exec_module(automation)
stop = threading.Event()
if sys.argv[2] == "interrupts":
    interrupts = automation.Interrupts(stop)
    interrupts.install()
else:
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
with stop._cond:
    os.kill(os.getpid(), signal.SIGTERM)
    time.sleep(0.3)
print("set" if stop.wait(5) else "not set", flush=True)
"""


class StuckWatchProcessTests(ProcessTestCase):
    """A watch whose loop is blocked in a system call, as a process."""

    def setUp(self) -> None:
        super().setUp()
        self.helpers = tempfile.TemporaryDirectory()
        self.addCleanup(self.helpers.cleanup)
        self.wrapper = Path(self.helpers.name) / "wrapper.py"
        self.wrapper.write_text(WRAPPER)
        self.block = Path(self.helpers.name) / "block"
        self.fifo = Path(self.helpers.name) / "fifo"
        os.mkfifo(self.fifo)

    def blocked(self) -> bool:
        """Whether the watch's loop is inside the call that never returns."""
        return Path(f"{self.block}.reached").exists()

    def wrapped_command(self, *arguments: str) -> list[str]:
        return [
            sys.executable,
            str(self.wrapper),
            str(SCRIPT),
            "--device",
            self.device.udid,
            "--state-dir",
            str(self.device.state_dir),
            "--derived-data",
            str(self.device.derived),
            *arguments,
        ]

    def environment(self, limits: dict, blocking: bool = False, **extra) -> dict:
        environment = dict(self.device.environment, WATCH_LIMITS=json.dumps(limits), **extra)
        if blocking:
            environment.update(WATCH_BLOCK=str(self.block), WATCH_FIFO=str(self.fifo))
        return environment

    def spawn_wrapped(self, limits: dict, *arguments: str, **extra) -> subprocess.Popen:
        output = tempfile.TemporaryFile()
        self.addCleanup(output.close)
        child = subprocess.Popen(
            self.wrapped_command(*arguments),
            env=self.environment(limits, True, **extra),
            stdin=subprocess.DEVNULL,
            stdout=output,
            stderr=subprocess.STDOUT,
        )
        child.output = output  # type: ignore[attr-defined]
        self.children.append(child)
        return child

    def run_wrapped(self, limits: dict, *arguments: str, timeout: float = 60):
        return subprocess.run(
            self.wrapped_command(*arguments),
            env=self.environment(limits),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
        )

    def serving_watch(self, limits: dict, **extra):
        """A host `start` made, and a watch (run through the wrapper) that
        follows it; returns (watch, host nonce, the watch's record)."""
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        nonce = self.device.invocations()[0]["nonce"]
        child = self.spawn_wrapped(limits, "watch", "--hours", "3", *self.reports(), **extra)
        record = self.wait_state("watching")
        self.assertEqual(record["host"], nonce)
        return child, nonce, record

    def restarted(self, first: dict):
        """The record of a watch that started again and follows the host."""
        record = self.record()
        if (
            record.get("reexecs") == 1
            and record.get("state") == "watching"
            and record.get("started", 0) > first["started"]
        ):
            return record
        return None

    def test_a_loop_blocked_in_a_system_call_dumps_its_stacks_and_starts_again_adopting_the_host(
        self,
    ) -> None:
        # Rule: the watchdog works with the main thread blocked in a system
        # call: it dumps the stacks of all threads to the watch's log, records
        # that the watch was stuck, and starts the same watch again (exec: the
        # same pid; the lock descriptor closes on exec, so the new one takes
        # it). The new watch adopts the host that serves, and starts and ends
        # nothing.
        child, nonce, first = self.serving_watch({"WATCH_LOOP_STUCK": 3, "WATCH_DOG_POLL": 0.2})
        self.assertEqual(self.watcher(), child.pid)
        supervisor = self.device.invocations()[0]["ppid"]
        self.block.write_text("")
        self.device.wait(self.blocked, 30, "the loop is blocked")
        again = self.device.wait(
            lambda: self.restarted(first), 60, "the watch started again and follows the host"
        )
        self.assertEqual(self.watcher(), child.pid)
        self.assertEqual(again["pid"], child.pid)
        self.assertEqual(again["host"], nonce)
        self.assertEqual(again["restarts"], 0)
        self.assertEqual(again["last_stuck"]["action"], "restarted")
        self.assertEqual(len(self.device.invocations()), 1)
        self.assertTrue(self.device.serving(nonce))
        self.assertTrue(self.device.alive(supervisor))
        text = self.text(child)
        self.assertIn("the stacks of all threads follow", text)
        self.assertIn("most recent call first", text)
        self.assertIn("in host_state", text)
        self.assertIn("starting the watch again; the host that serves is not touched", text)
        self.assertEqual(text.count("following the host that serves"), 2, text)
        self.assertIsNone(child.poll())
        child.send_signal(signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 0, self.text(child))
        self.assertEqual(self.record()["state"], "stopped")
        self.assertTrue(self.device.serving(nonce))

    def test_a_start_blocked_taking_the_lock_dumps_its_stacks_and_starts_again_adopting_the_host(
        self,
    ) -> None:
        # Rule: the watchdog is there before the lock is opened. A start that
        # blocks in a system call taking it (a stalled volume, a permission
        # check that never answers) holds no lock and writes no record; after
        # the limit it dumps the stacks, starts itself again (the same pid),
        # and the new one takes the lock and adopts the host that serves.
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        nonce = self.device.invocations()[0]["nonce"]
        supervisor = self.device.invocations()[0]["ppid"]
        flag = Path(self.helpers.name) / "startblock"
        flag.write_text("")
        child = self.spawn_wrapped(
            {"WATCH_LOOP_STUCK": 3, "WATCH_DOG_POLL": 0.2},
            "watch",
            "--hours",
            "3",
            *self.reports(),
            WATCH_BLOCK_START=str(flag),
        )
        self.device.wait(
            lambda: Path(f"{flag}.reached").exists(), 30, "the start is blocked taking the lock"
        )
        self.assertIsNone(self.watcher())
        self.assertEqual(self.record(), {})
        record = self.wait_state("watching")
        self.assertEqual(record["host"], nonce)
        self.assertEqual(record["pid"], child.pid)
        self.assertEqual(self.watcher(), child.pid)
        self.assertEqual(len(self.device.invocations()), 1)
        self.assertTrue(self.device.serving(nonce))
        self.assertTrue(self.device.alive(supervisor))
        text = self.text(child)
        self.assertIn("the start of the watch has not finished for", text)
        self.assertIn("most recent call first", text)
        self.assertIn("in acquire", text)
        self.assertIn("starting the watch again; the host that serves is not touched", text)
        self.assertEqual(text.count("following the host that serves"), 1, text)
        self.assertIsNone(child.poll())
        child.send_signal(signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 0, self.text(child))
        self.assertTrue(self.device.serving(nonce))

    def test_a_start_blocked_taking_the_lock_is_seen_in_status(self) -> None:
        # Rule: a watch that cannot take its lock leaves no file, only a
        # process: `status` names it, with its age, once it has held no lock
        # for a minute, and says that commands go on without a watch.
        started = self.run_script("start", "--hours", "3", "--wait", "60", *self.reports())
        self.assertEqual(started.returncode, 0, started.stderr)
        flag = Path(self.helpers.name) / "startblock"
        flag.write_text("")
        child = self.spawn_wrapped(
            {"WATCH_LOOP_STUCK": 600, "WATCH_DOG_POLL": 0.2},
            "watch",
            "--hours",
            "3",
            *self.reports(),
            WATCH_BLOCK_START=str(flag),
        )
        self.device.wait(
            lambda: Path(f"{flag}.reached").exists(), 30, "the start is blocked taking the lock"
        )
        _, plain = self.status()
        self.assertFalse(plain["watch"]["running"])
        self.assertNotIn("starting", plain["watch"])
        done = self.run_wrapped({"WATCH_START_LATE": 0}, "status")
        self.assertEqual(done.returncode, 0, done.stderr)
        summary = json.loads(done.stdout)["watch"]
        self.assertFalse(summary["running"])
        self.assertEqual([item["pid"] for item in summary["starting"]], [child.pid])
        self.assertGreaterEqual(summary["starting"][0]["age_s"], 0)
        self.assertIn(f"pid {child.pid}", summary["not_started"])
        self.assertIn("commands go to the host without one", summary["not_started"])
        child.kill()
        child.wait(timeout=30)
        gone = json.loads(self.run_wrapped({"WATCH_START_LATE": 0}, "status").stdout)
        self.assertNotIn("starting", gone["watch"])

    def test_the_fourth_stuck_loop_in_an_hour_backs_off(self) -> None:
        # The degraded watch keeps its lock and leaves the serving host alone.
        now = time.time()
        seeded = ",".join(str(now - age) for age in (300, 200, 100))
        child, nonce, _ = self.serving_watch(
            {"WATCH_LOOP_STUCK": 3, "WATCH_DOG_POLL": 0.2},
            KERNARIUM_AUTOMATION_WATCH_REEXECS=seeded,
        )
        self.block.write_text("")
        degraded = self.device.state_dir / self.device.udid / "watch-degraded.json"
        self.device.wait(degraded.is_file, 30, "the watch backs off")
        self.assertIsNone(child.poll(), self.text(child))
        self.assertEqual(self.watcher(), child.pid)
        _, status = self.status()
        self.assertIn("degraded: 3 restarts in the last hour", status["watch"]["degraded"])
        self.assertEqual(len(self.device.invocations()), 1)
        self.assertTrue(self.device.serving(nonce))

    def test_a_watch_told_to_end_whose_loop_is_blocked_ends_at_once(self) -> None:
        # Rule: SIGTERM sets the stop even with the main thread blocked (a
        # thread of its own reads the signal), and a watch that was told to end
        # and whose loop does not turn for the grace exits, with a status of
        # its own, and does not start again.
        child, nonce, _ = self.serving_watch(
            {"WATCH_LOOP_STUCK": 600, "WATCH_STOP_GRACE": 1.5, "WATCH_DOG_POLL": 0.2}
        )
        self.block.write_text("")
        self.device.wait(self.blocked, 30, "the loop is blocked")
        time.sleep(3)
        self.assertIsNone(child.poll())
        child.send_signal(signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 9, self.text(child))
        record = self.record()
        self.assertEqual(record["state"], "stopped")
        self.assertEqual(record["last_stuck"]["action"], "ended")
        self.assertIsNone(self.watcher())
        self.assertEqual(len(self.device.invocations()), 1)
        self.assertTrue(self.device.serving(nonce))

    def test_a_stuck_watch_does_not_gate_commands_and_status_says_so(self) -> None:
        # Rule: the watch froze in a system call while the host served, and
        # every command waited for it (WATCH_COMMAND_WAIT) and failed. A running
        # watch whose stamp is older than WATCH_STUCK_AGE is no watch: the
        # command goes to the host and is answered, with one line saying why,
        # and `status` shows `stuck` with a plain sentence.
        limits = {"WATCH_LOOP_STUCK": 600, "WATCH_STUCK_AGE": 2, "WATCH_COMMAND_WAIT": 20}
        child, nonce, _ = self.serving_watch(limits)
        self.block.write_text("")
        self.device.wait(self.blocked, 30, "the loop is blocked")
        self.device.wait(
            lambda: time.time() - self.record().get("turn_at", time.time()) > 4,
            30,
            "the watch's stamp is old",
        )
        began = time.monotonic()
        done = self.run_wrapped(limits, "ping")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertLess(time.monotonic() - began, 15)
        self.assertIn("has not turned its loop", done.stderr)
        self.assertEqual(done.stderr.count("has not turned its loop"), 1)
        self.assertNotIn("still being replaced", done.stderr)
        status = self.run_wrapped(limits, "status")
        summary = json.loads(status.stdout)
        self.assertTrue(summary["watch"]["running"])
        self.assertIn("has not turned for", summary["watch"]["stuck"])
        self.assertGreater(summary["watch"]["turn_age_s"], 2)
        self.assertTrue(summary["serving"])
        self.assertLess(summary["last_answer_age_s"], 30)
        self.assertIsNone(child.poll())

    def test_a_watch_whose_loop_turns_says_nothing_of_it(self) -> None:
        # Rule: the same commands, with the loop turning, wait for nothing and
        # say nothing; `status` has the age of the stamp and no `stuck`.
        limits = {"WATCH_STUCK_AGE": 60}
        self.serving_watch(limits)
        done = self.run_wrapped(limits, "ping")
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertNotIn("has not turned its loop", done.stderr)
        summary = json.loads(self.run_wrapped(limits, "status").stdout)
        self.assertNotIn("stuck", summary["watch"])
        self.assertLess(summary["watch"]["turn_age_s"], 30)

    def test_sigusr1_dumps_the_stacks_of_a_watch_that_runs_on(self) -> None:
        # Rule: a stack without a debugger: SIGUSR1 writes the stacks of all
        # threads to the watch's log, whatever it is doing, and it goes on.
        child, nonce, _ = self.serving_watch({})
        self.assertNotIn("most recent call first", self.text(child))
        child.send_signal(signal.SIGUSR1)
        self.device.wait(
            lambda: "most recent call first" in self.text(child), 30, "the stacks are in the log"
        )
        self.assertIn("ipad-automation.py", self.text(child))
        self.assertIsNone(child.poll())
        self.assertEqual(self.record()["state"], "watching")
        self.assertTrue(self.device.serving(nonce))

    def test_a_burst_of_sigterms_still_ends_the_watch_within_its_bound(self) -> None:
        # Rule: a burst of signals ends the watch with its own status, not
        # hung and not killed, and leaves a serving host running.
        child, nonce, _ = self.serving_watch({"WATCH_POLL": 0.001})
        for _ in range(200):
            os.kill(child.pid, signal.SIGTERM)
        self.assertEqual(child.wait(timeout=30), 0, self.text(child))
        self.assertEqual(self.record()["state"], "stopped")
        self.assertIsNone(self.watcher())
        self.assertTrue(self.device.serving(nonce))


class SignalHazardTests(unittest.TestCase):
    """Why a signal sets the stop through a thread of its own."""

    def run_hazard(self, kind: str, timeout: float):
        return subprocess.run(
            [sys.executable, "-c", HAZARD, str(SCRIPT), kind],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
        )

    def test_a_handler_that_sets_the_event_deadlocks_when_the_signal_lands_in_its_wait(
        self,
    ) -> None:
        # The hazard: a signal runs its handler on the main thread between the
        # two bytecodes of `Event.wait` that hold the Event's lock, and `set`
        # waits for the lock its own thread holds.
        with self.assertRaises(subprocess.TimeoutExpired):
            self.run_hazard("plain", 4)

    def test_the_watchs_signal_handling_sets_the_event_whatever_the_main_thread_holds(self) -> None:
        # The same signal, at the same place: the stop is set once the lock is
        # free again, and nothing deadlocks.
        done = self.run_hazard("interrupts", 30)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(done.stdout.strip(), "set")


if __name__ == "__main__":
    with guard_device_tools():
        automation_shards.main()
