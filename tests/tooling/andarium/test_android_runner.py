#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""run_ios_device_android.py drives an iOS device only through its tools.

A fake ``xcrun devicectl``, ``iproxy``, ``adb`` and ``codesign`` on PATH
(fake_device_tools.py, wrapped by scripts this test writes into its scratch
directory) model the application's container, the console of Andarium and the
guest. The runner is run against them for the happy path and for the ways a
device run goes wrong: adb that never gets ready, a console that never reports
the end, an alert nobody answers, and what a run leaves in the container
(nothing).
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import io
import json
import os
import pathlib
import plistlib  # noqa: E402
import random
import re
import shlex  # noqa: E402
import signal  # noqa: E402
import socket
import stat
import subprocess
import sys
import tempfile
import time  # noqa: E402
import unittest
from collections.abc import Callable, Iterator  # noqa: E402
from unittest import mock

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(REPOSITORY / "tests" / "perf"))
sys.path.append(str(REPOSITORY / "tests" / "tooling" / "kernarium"))
import automation_shards  # noqa: E402
import run_ios_device_android as runner  # noqa: E402

DEVICE = "fake-device"
# The runner asks this host for a system alert, in place of the repository's
# automation script (which would reach the fake devicectl).
AUTOMATION = shlex.join([sys.executable, "-B", str(HERE / "fake_automation_host.py")])
# The test guest every run of these tests names, as every caller must.
INSTANCE = ["--setting", "ANDARIUM_GUEST_INSTANCE=runner-test"]
EXISTING = {"keep.txt": b"the owner's file", "rootfs.erofs": b"x" * 64}
DEVICECTL_ALLOWED = (
    ["device", "info", "lockState"],
    ["device", "info", "files"],
    ["device", "info", "details"],
    ["device", "copy", "from"],
    ["device", "install", "app"],
    ["device", "process", "launch"],
)
SCENARIO = {
    "app": "settings",
    "steps": [{"sleep": 0}, {"tap": [10, 20]}],
    "done": "SCENARIO DONE",
    "limit_seconds": 5,
    "values": {"score": "score=(\\d+)"},
}


@contextlib.contextmanager
def reserve_port() -> Iterator[int]:
    """Selects an unused loopback port and holds a per-port lock until exit.

    Two concurrent shards cannot both pick the same port before either fake
    iproxy binds it.
    """
    import fcntl

    lock_dir = pathlib.Path(tempfile.gettempdir()) / "uml-andarium-runner-ports"
    lock_dir.mkdir(exist_ok=True)
    while True:
        port = random.randrange(30000, 40000)
        lock_path = lock_dir / f"{port}.lock"
        fd = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)
        held = False
        try:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                continue
            try:
                current = os.stat(lock_path)
            except FileNotFoundError:
                continue
            if current.st_ino != os.fstat(fd).st_ino:
                continue
            with socket.socket() as probe:
                try:
                    probe.bind(("127.0.0.1", port))
                except OSError:
                    continue
            with socket.socket() as probe:
                if probe.connect_ex(("127.0.0.1", port)) == 0:
                    continue
            held = True
        finally:
            if not held:
                os.close(fd)
        try:
            yield port
        finally:
            try:
                with contextlib.suppress(FileNotFoundError):
                    if os.stat(lock_path).st_ino == os.fstat(fd).st_ino:
                        lock_path.unlink()
            finally:
                os.close(fd)
        return


class Outcome:
    def __init__(
        self,
        status: int,
        out: str,
        err: str,
        scratch: "Scratch",
        artifacts: pathlib.Path,
        host_port: int,
    ) -> None:
        self.status = status
        self.out = out
        self.err = err
        self.scratch = scratch
        self.artifacts = artifacts
        self.host_port = host_port

    @property
    def commands(self) -> list[dict]:
        log = self.scratch.state / "commands.jsonl"
        if not log.exists():
            return []
        return [json.loads(line) for line in log.read_text().splitlines()]

    def tool(self, name: str) -> list[dict]:
        return [c for c in self.commands if c["tool"] == name]

    def devicectl(self, *prefix: str) -> list[dict]:
        return [c for c in self.tool("devicectl") if c["args"][: len(prefix)] == list(prefix)]

    @property
    def summary(self) -> dict:
        (path,) = list(self.artifacts.glob("*/summary.json"))
        return json.loads(path.read_text())

    @property
    def documents(self) -> dict[str, bytes]:
        return {p.name: p.read_bytes() for p in sorted(self.scratch.documents.iterdir())}


class Scratch:
    """The fake tools, the fake container and the files a run reads."""

    def __init__(self, root: pathlib.Path) -> None:
        self.root = root
        self.state = root / "state"
        self.documents = self.state / "documents"
        self.documents.mkdir(parents=True)
        for name, contents in EXISTING.items():
            (self.documents / name).write_bytes(contents)
        bin_dir = root / "bin"
        bin_dir.mkdir()
        for tool in ("xcrun", "iproxy", "adb", "codesign", "idevicecrashreport"):
            wrapper = bin_dir / tool
            wrapper.write_text(
                f"#!/bin/sh\nexec {sys.executable} -S -B "
                f'{HERE / "fake_device_tools.py"} {tool} "$@"\n'
            )
            wrapper.chmod(wrapper.stat().st_mode | stat.S_IXUSR)
        self.bin = bin_dir
        self.script = root / "workload.sh"
        self.script.write_text("#!/bin/sh\necho hello\n")
        self.package = root / "Cts.apk"
        self.package.write_bytes(b"PK apk bytes")
        self.scenario = root / "scenario.json"
        self.scenario.write_text(json.dumps(SCENARIO))
        self.runs = 0

    def app(self, *, automation: bool, identifier: str = "com.imxieyi.andarium") -> pathlib.Path:
        binary = (
            self.root
            / "Andarium.app"
            / "Frameworks"
            / "KRuntime_Android_6_18_4K.framework"
            / "KRuntime_Android_6_18_4K"
        )
        binary.parent.mkdir(parents=True, exist_ok=True)
        binary.write_bytes(
            b"x\0KERNARIUM_ANDROID_ADB_AUTH\0y" if automation else b"release runtime"
        )
        with (binary.parents[2] / "Info.plist").open("wb") as stream:
            plistlib.dump({"CFBundleIdentifier": identifier}, stream)
        return binary.parents[2]

    def run(
        self,
        *arguments: str,
        environment: dict[str, str] | None = None,
        port: bool = True,
        instance: list[str] = INSTANCE,
    ) -> Outcome:
        self.runs += 1
        artifacts = self.root / f"artifacts-{self.runs}"
        (self.root / "home").mkdir(exist_ok=True)
        variables = {
            # The fakes first, then only the system tools their wrappers
            # need: nothing of the ambient PATH, so the fake idevicecrashreport
            # is the one the run finds.
            "PATH": os.pathsep.join([str(self.bin), "/usr/bin", "/bin"]),
            "FAKE_STATE": str(self.state),
            "FAKE_ARTIFACT_ROOT": str(artifacts),
            # Reports a run moves go under the user's home.
            "HOME": str(self.root / "home"),
            **(environment or {}),
        }
        argv = [
            "--device",
            DEVICE,
            "--automation",
            AUTOMATION,
            "--poll-interval",
            "0.05",
            "--launch-settle",
            "0",
            "--artifact-root",
            str(artifacts),
            *instance,
            *arguments,
        ]
        with reserve_port() as host_port:
            if port:
                variables["GUEST_SLOT_PORT_BASE"] = str(host_port)
            out, err = io.StringIO(), io.StringIO()
            with (
                mock.patch.dict(os.environ, variables),
                contextlib.redirect_stdout(out),
                contextlib.redirect_stderr(err),
            ):
                if not port:
                    os.environ.pop("GUEST_SLOT_PORT_BASE", None)
                # Whatever the runner's adb sees of the server selection is the
                # runner's own doing, not the developer's shell.
                os.environ.pop("ANDROID_ADB_SERVER_PORT", None)
                status = runner.main(argv)
        return Outcome(status, out.getvalue(), err.getvalue(), self, artifacts, host_port)


class AndroidRunnerTests(unittest.TestCase):
    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        # Resolved: a report directory's path may hold no symlink, and the
        # system temporary directory is one on macOS.
        self.scratch = Scratch(pathlib.Path(directory.name).resolve())

    def run_android(self, *arguments: str, **keywords: object) -> Outcome:
        return self.scratch.run(*arguments, **keywords)

    def assert_container_untouched(self, outcome: Outcome) -> None:
        self.assertEqual(outcome.documents, EXISTING)

    def assert_only_allowed_devicectl(self, outcome: Outcome) -> None:
        for command in outcome.tool("devicectl"):
            self.assertIn(command["args"][:3], DEVICECTL_ALLOWED)
            self.assertNotIn("--remove-existing-content", command["args"])
            self.assertNotIn("uninstall", command["args"])

    def assert_adb_follows_launch_and_tunnel(self, outcome: Outcome) -> None:
        """No adb call is recorded before the launch and the tunnel are.

        The runner starts the launch and the tunnel back to back and neither
        needs the other to have started, so their order in the log is the
        scheduler's and is not asserted. It holds adb back until the console
        shows the guest (the launch) and the tunnel listens.
        """
        order = [c["tool"] for c in outcome.commands]
        first_adb = order.index("adb")
        self.assertIn("launch", order[:first_adb])
        self.assertIn("iproxy", order[:first_adb])

    def hold_reports(self, count: int) -> None:
        """The device holds this many (invented) JetsamEvent reports."""
        names = [f"JetsamEvent-2026-01-{day + 1:02d}-0{day:05d}.ips" for day in range(count)]
        (self.scratch.state / "crash-logs.txt").write_text("\n".join(names) + "\n")

    def test_a_short_report_store_stops_the_run_and_moves_nothing(self) -> None:
        # The default only counts: the owner of the device's reports decides
        # about moving them, so a run that finds the store short refuses.
        self.hold_reports(23)
        outcome = self.run_android(
            "--app", str(self.scratch.app(automation=True)), "--script", str(self.scratch.script)
        )
        self.assertEqual(outcome.status, runner.ios_device_reports.EXIT_REPORTS_SHORT)
        self.assertIn("short of 5 free slots (JetsamEvent 2 free)", outcome.err)
        self.assertIn("nothing was moved", outcome.err)
        self.assertIn("(exit status 10)", outcome.err)
        self.assertNotIn("Traceback", outcome.err)
        # Nothing was written before the count: no artifact directory.
        self.assertFalse(outcome.artifacts.exists())
        self.assertEqual(outcome.tool("idevicecrashreport"), [])
        self.assertEqual(outcome.devicectl("device", "copy"), [])
        self.assertEqual(outcome.devicectl("device", "install"), [])
        self.assertEqual(outcome.tool("launch"), [])
        self.assertEqual(outcome.tool("adb"), [])
        self.assertEqual(len((self.scratch.state / "crash-logs.txt").read_text().split()), 23)

    def test_a_short_report_store_is_moved_before_anything_is_installed_when_asked(self) -> None:
        self.hold_reports(23)
        outcome = self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
            "--move-device-reports",
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assert_only_allowed_devicectl(outcome)
        steps = [
            "devicectl " + " ".join(c["args"][:3]) if c["tool"] == "devicectl" else c["tool"]
            for c in outcome.commands
        ]
        copied = [i for i, step in enumerate(steps) if step == "devicectl device copy from"]
        self.assertEqual(len(copied), 23)
        self.assertLess(copied[-1], steps.index("idevicecrashreport"))
        self.assertLess(
            steps.index("idevicecrashreport"), steps.index("devicectl device install app")
        )
        self.assertLess(steps.index("idevicecrashreport"), steps.index("launch"))
        (move,) = outcome.tool("idevicecrashreport")
        self.assertEqual(move["args"][:2], ["-u", "0000AAAA-0123456789ABCDEF"])
        self.assertNotIn("-f", move["args"])
        (folder,) = (
            self.scratch.root / "home" / "Library" / "Logs" / "Kernarium" / "device-reports"
        ).iterdir()
        self.assertEqual(len(list((folder / "copy").iterdir())), 23)
        self.assertEqual((self.scratch.state / "crash-logs.txt").read_text().strip(), "")
        self.assertIn("JetsamEvent 23 -> 0", outcome.out)

    def test_a_store_that_cannot_be_freed_stops_the_run_untouched(self) -> None:
        self.hold_reports(25)
        outcome = self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
            "--move-device-reports",
            environment={"FAKE_REPORT_MOVE": "keep"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("still short of 5 free slots", outcome.err)
        self.assertEqual(outcome.devicectl("device", "install"), [])
        self.assertEqual(outcome.tool("launch"), [])
        self.assertEqual(outcome.tool("adb"), [])

    def test_a_failing_listing_stops_the_run_and_repeats_no_name(self) -> None:
        self.hold_reports(25)
        outcome = self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
            environment={"FAKE_REPORT_LIST": "fail"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("cannot list the device's diagnostic reports", outcome.err)
        self.assertEqual(outcome.devicectl("device", "install"), [])
        self.assertEqual(outcome.tool("launch"), [])
        written = (
            outcome.out
            + outcome.err
            + "".join(path.read_text() for path in outcome.artifacts.rglob("*.json"))
        )
        self.assertNotIn("Leaky", written)

    def test_a_caller_may_leave_the_old_reports_in_place(self) -> None:
        self.hold_reports(25)
        outcome = self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
            "--leave-device-reports",
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(outcome.tool("idevicecrashreport"), [])
        self.assertEqual(len((self.scratch.state / "crash-logs.txt").read_text().split()), 25)
        self.assertIn("left in place", outcome.out)

    def test_a_run_that_tests_haptics_leaves_the_switch_to_the_person(self) -> None:
        scratch = self.scratch
        # Not even an inherited statement silences it.
        outcome = self.run_android(
            "--app",
            str(scratch.app(automation=True)),
            "--script",
            str(scratch.script),
            "--haptics",
            environment={"DEVICECTL_CHILD_ANDARIUM_HAPTICS": "0"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        (launch,) = outcome.tool("launch")
        self.assertNotIn("ANDARIUM_HAPTICS", launch["environment"])
        self.assertIs(outcome.summary["haptics"], True)

    def test_the_haptics_setting_is_not_a_free_setting(self) -> None:
        # One name for it: --haptics, never --setting.
        outcome = self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
            "--setting",
            "ANDARIUM_HAPTICS=1",
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("ANDARIUM_HAPTICS", outcome.err)
        self.assertEqual(outcome.tool("launch"), [])

    def test_a_failed_name_lookup_writes_only_the_summary(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            environment={"FAKE_DEVICE_NAME": ""},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("cannot resolve the device's display name", outcome.summary["problems"])
        self.assertEqual(outcome.tool("launch"), [])
        self.assertEqual([path.name for path in outcome.artifacts.glob("*/*")], ["summary.json"])
        # The summary exists and there is no console log: the closing line names
        # no console.
        self.assertNotIn("console:", outcome.out)
        self.assertIn("no console log was written", outcome.out)

    def test_run_artifacts_omit_device_identifiers_and_display_names(self) -> None:
        hardware = "-".join(("1234ABCD", "1011121314151617"))
        coredevice = "-".join(("ABCDEF12", "3456", "7890", "ABCD", "1234567890AB"))
        name = "Synthetic Display Name"
        diagnostic = f"diagnostic for {name} ({hardware}, {coredevice})"
        for index, selector in enumerate((hardware, coredevice)):
            with self.subTest(selector=selector):
                scratch = Scratch(self.scratch.root / f"privacy-{index}")
                package = scratch.root / f"{name}.apk"
                package.write_bytes(scratch.package.read_bytes())
                manifest = scratch.root / "apps.tsv"
                manifest.write_text(
                    "name\tcomponent\tdone\tlimit_seconds\n"
                    f"{hardware}\tcom.android.settings/.Settings\tDisplayed\t2\n"
                )
                outcome = scratch.run(
                    "--device",
                    selector,
                    "--script",
                    str(scratch.script),
                    "--push",
                    f"{package}:/data/local/tmp/probe.apk",
                    "--apps-manifest",
                    str(manifest),
                    "--launch-app",
                    hardware,
                    environment={
                        "FAKE_DEVICE_NAME": name,
                        "FAKE_DEVICE_DIAGNOSTIC": diagnostic,
                        "FAKE_LAUNCH_STATES": "WARM",
                    },
                )
                self.assertEqual(outcome.status, 1, outcome.err)
                self.assertNotIn("device", outcome.summary)
                workload = outcome.summary["workload"]
                self.assertEqual(workload["pushes"][0]["file"], "<device>.apk")
                self.assertEqual(workload["script"]["exit_status"], 0)
                self.assertEqual(workload["launches"][0]["app"], "<device>")
                files = [path for path in outcome.artifacts.rglob("*") if path.is_file()]
                self.assertCountEqual(
                    [path.name for path in files],
                    [
                        "summary.json",
                        "console.log",
                        "iproxy.log",
                        "script.out",
                        "launch-1-start.txt",
                        "launch-1-logcat.txt",
                        "launch-1-logcat-g.txt",
                    ],
                )
                for path in files:
                    data = path.read_bytes()
                    for private in (hardware, coredevice, name):
                        self.assertNotIn(private.encode(), data)
                        self.assertNotIn(private, str(path.relative_to(outcome.artifacts)))
                    if path.name != "iproxy.log":
                        self.assertIn(b"<device>", data)

    def test_scenario_metric_names_are_redacted_without_collisions(self) -> None:
        name = "Fixture Display"
        self.scratch.scenario.write_text(
            json.dumps(
                {
                    **SCENARIO,
                    "values": {
                        "score": r"score=(42)",
                        name: r"score=(4)2",
                        name.upper(): r"score=4(2)",
                        "<device>": r"score=(42)",
                        "<device>-2": r"score=(42)",
                    },
                }
            )
        )
        outcome = self.run_android(
            "--launch-app",
            "settings",
            "--scenario",
            str(self.scratch.scenario),
            environment={"FAKE_DEVICE_NAME": name},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        (scenario,) = outcome.summary["workload"]["scenarios"]
        self.assertEqual(
            scenario["values"],
            {
                "score": 42.0,
                "<device>-3": 4.0,
                "<device>-4": 2.0,
                "<device>": 42.0,
                "<device>-2": 42.0,
            },
        )

    def test_app_named_device_keeps_original_runtime_result(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            environment={"FAKE_DEVICE_NAME": "Andarium"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(outcome.summary["runtime_result"], 0)
        (log,) = outcome.artifacts.glob("*/console.log")
        self.assertIn("<device>: runtime returned 0", log.read_text())

    def test_a_run_boots_works_powers_off_and_leaves_nothing(self) -> None:
        scratch = self.scratch
        app = scratch.app(automation=True)
        leaked = {"DEVICECTL_CHILD_KERNARIUM_ROOTFS": "leak", "DEVICECTL_CHILD_ANDARIUM_ERASE": "1"}
        outcome = self.run_android(
            "--app",
            str(app),
            "--script",
            str(scratch.script),
            "--push",
            f"{scratch.package}:/data/local/tmp/Cts.apk",
            "--launch-app",
            "settings",
            "--scenario",
            str(scratch.scenario),
            "--memory-mib",
            "1536",
            "--cpus",
            "2",
            environment=leaked,
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assert_only_allowed_devicectl(outcome)
        self.assert_container_untouched(outcome)
        # The closing line names the console log, and it is there.
        (console,) = outcome.artifacts.glob("*/console.log")
        self.assertIn(f"console: {console.resolve()}", outcome.out)

        (launch,) = outcome.tool("launch")
        port = outcome.host_port
        environment = launch["environment"]
        self.assertEqual(environment["ANDARIUM_START"], "normal")
        self.assertNotIn("ANDARIUM_SYSTEM_IMAGE", environment)
        self.assertEqual(environment["KERNARIUM_VCPU_COUNT"], "2")
        self.assertEqual(environment["KERNARIUM_GUEST_MEMORY_MIB"], "1536")
        self.assertEqual(environment["KERNARIUM_ANDROID_ADB_AUTH"], "0")
        self.assertEqual(environment["KERNARIUM_HOST_FORWARD"], f"tcp:127.0.0.1:{port}-5555")
        self.assertNotIn("KERNARIUM_ROOTFS", environment)
        self.assertNotIn("ANDARIUM_ERASE", environment)
        # The guest's haptics are off for the run.
        self.assertEqual(environment["ANDARIUM_HAPTICS"], "0")
        self.assertIs(outcome.summary["haptics"], False)
        self.assertEqual(launch["args"][-1], "com.imxieyi.andarium")

        (proxy,) = outcome.tool("iproxy")
        self.assertEqual(proxy["args"], ["-u", DEVICE, f"{port}:{port}"])
        adb_calls = outcome.tool("adb")
        self.assertTrue(adb_calls)
        # The shared adb server: the runner selects no server, never stops
        # one, names the guest with -s, and ends by dropping its own transport.
        serial = f"127.0.0.1:{port}"
        for call in adb_calls:
            self.assertIsNone(call["server"])
            self.assertNotIn("-P", call["args"])
            self.assertNotIn("kill-server", call["args"])
            if call["args"][0] not in ("connect", "disconnect"):
                self.assertEqual(call["args"][:2], ["-s", serial])
        self.assertEqual(adb_calls[0]["args"], ["connect", serial])
        self.assertEqual(adb_calls[-1]["args"], ["disconnect", serial])
        self.assert_adb_follows_launch_and_tunnel(outcome)
        self.assertEqual(outcome.devicectl("device", "copy"), [])
        self.assertEqual(len(outcome.devicectl("device", "install", "app")), 1)
        self.assertEqual(len(outcome.tool("codesign")), 1)
        shells = [c["args"][-1] for c in adb_calls if "shell" in c["args"]]
        self.assertEqual(shells.count("reboot -p"), 1)
        self.assertLess(
            max(i for i, s in enumerate(shells) if s.startswith("am start -S -W")),
            shells.index("reboot -p"),
        )

        summary = outcome.summary
        self.assertEqual(summary["status"], "ok")
        self.assertEqual(summary["runtime_result"], 0)
        self.assertEqual(summary["host_port"], port)
        self.assertNotIn("system_image", summary)
        self.assertNotIn("cleanup", summary)
        self.assertEqual(summary["thermal"]["start"]["state"], "nominal")
        self.assertEqual(summary["thermal"]["finish"]["state"], "fair")
        self.assertTrue(summary["thermal"]["complete"])
        self.assertEqual(summary["workload"]["script"]["exit_status"], 0)
        (pushed,) = summary["workload"]["pushes"]
        self.assertEqual(pushed["file"], "Cts.apk")
        self.assertEqual(pushed["guest"], "/data/local/tmp/Cts.apk")
        self.assertEqual(pushed["bytes"], len(b"PK apk bytes"))
        (launched,) = summary["workload"]["launches"]
        self.assertEqual(launched["total_time_ms"], 321)
        self.assertEqual(launched["seconds"], 0.8)
        (followed,) = summary["workload"]["scenarios"]
        self.assertEqual(followed["seconds"], 100.0)
        self.assertEqual(followed["values"], {"score": 42.0})
        (artifact,) = outcome.artifacts.iterdir()
        console = (artifact / "console.log").read_text()
        self.assertIn("Andarium: runtime returned 0", console)
        self.assertIn("workload ran", (artifact / "script.out").read_text())
        pushed_files = scratch.state / "pushed"
        self.assertEqual(
            (pushed_files / "andarium-harness-script.sh").read_text(), scratch.script.read_text()
        )
        self.assertEqual((pushed_files / "Cts.apk").read_bytes(), scratch.package.read_bytes())
        calls = [c["args"] for c in adb_calls if "push" in c["args"]]
        self.assertLess(
            next(i for i, c in enumerate(calls) if c[-1].endswith("Cts.apk")),
            next(i for i, c in enumerate(calls) if c[-1].endswith(".sh")),
        )

    def assert_run_with_start_order(self, first: str, second: str) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            environment={"FAKE_START_AFTER": f"{second}:{first}"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        order = [c["tool"] for c in outcome.commands]
        self.assertLess(order.index(first), order.index(second))
        self.assert_adb_follows_launch_and_tunnel(outcome)
        self.assert_container_untouched(outcome)

    def test_a_run_does_not_need_the_launch_to_start_before_the_tunnel(
        self,
    ) -> None:
        self.assert_run_with_start_order("iproxy", "launch")

    def test_a_run_does_not_need_the_tunnel_to_start_before_the_launch(
        self,
    ) -> None:
        self.assert_run_with_start_order("launch", "iproxy")

    def provisioning_commands(self, outcome: Outcome) -> list[str]:
        return [
            call["args"][-1]
            for call in outcome.tool("adb")
            if "shell" in call["args"]
            and call["args"][-1].startswith(
                ("settings put", "pm disable-user", "am force-stop org.lineageos.setupwizard")
            )
        ]

    def test_an_erased_guest_is_provisioned_before_the_workload(self) -> None:
        outcome = self.run_android(
            "--erase",
            "--script",
            str(self.scratch.script),
            "--launch-app",
            "settings",
            environment={"FAKE_FRESH_GUEST": "1"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertTrue(outcome.summary["provisioned"])
        commands = self.provisioning_commands(outcome)
        self.assertEqual(
            commands[:2],
            [
                "settings put global device_provisioned 1",
                "settings put secure user_setup_complete 1",
            ],
        )
        # The disabled wizard's process holds the status bar, so the helper stops it too.
        self.assertEqual(
            commands[2:],
            [
                "pm disable-user --user 0 org.lineageos.setupwizard",
                "am force-stop org.lineageos.setupwizard",
            ],
        )
        shells = [c["args"][-1] for c in outcome.tool("adb") if "shell" in c["args"]]
        first_work = min(
            i
            for i, s in enumerate(shells)
            if s.startswith(("sh /data/local/tmp/", "am start -S -W"))
        )
        self.assertLess(shells.index(commands[-1]), first_work)
        # The helper changes nothing until user 0 is unlocked and the wizard has bound.
        self.assertLess(shells.index("am get-started-user-state 0"), shells.index(commands[0]))

    def test_an_erased_guest_that_stays_in_the_wizard_fails_the_run(self) -> None:
        outcome = self.run_android(
            "--erase",
            "--script",
            str(self.scratch.script),
            environment={"FAKE_FRESH_GUEST": "1", "FAKE_PROVISION": "ignored"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("not provisioned", outcome.err)
        self.assertIsNone(outcome.summary["workload"])

    def test_the_wizard_can_be_kept_to_measure_the_first_boot(self) -> None:
        outcome = self.run_android(
            "--erase",
            "--keep-setup-wizard",
            "--script",
            str(self.scratch.script),
            environment={"FAKE_FRESH_GUEST": "1"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertNotIn("provisioned", outcome.summary)
        self.assertEqual(self.provisioning_commands(outcome), [])

    def test_a_guest_that_is_not_erased_is_not_provisioned(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            environment={"FAKE_FRESH_GUEST": "1"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertNotIn("provisioned", outcome.summary)
        self.assertEqual(self.provisioning_commands(outcome), [])

    def test_a_push_that_fails_ends_the_workload_not_the_poweroff(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            "--push",
            f"{self.scratch.package}:/data/local/tmp/Cts.apk",
            environment={"FAKE_ADB_PUSH": "fail"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("could not push", outcome.err + outcome.out)
        self.assertEqual(outcome.summary["runtime_result"], 0)
        self.assertNotIn(
            "andarium-harness-script.sh",
            "".join(c["args"][-1] for c in outcome.tool("adb") if "shell" in c["args"]),
        )

    def test_adb_that_never_gets_ready_records_no_run(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            "--boot-timeout",
            "1",
            environment={"FAKE_ADB": "never-ready"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("adb never became ready", outcome.err)
        self.assertIsNone(outcome.summary["workload"])
        self.assertEqual(outcome.summary["status"], "failed")
        for call in outcome.tool("adb"):
            self.assertNotIn("push", call["args"])
        self.assertTrue((self.scratch.state / "terminated").exists())
        self.assertFalse((self.scratch.state / "poweroff").exists())
        self.assert_container_untouched(outcome)
        self.assert_only_allowed_devicectl(outcome)

    def test_an_explicit_size_refusal_reports_the_app_line(self) -> None:
        refusal = (
            "Andarium: cannot start the guest: 9 GiB of memory is more than this "
            "device can give the virtual machine (at most 8.94 GiB)"
        )
        outcome = self.run_android(
            "--memory-mib",
            "9216",
            "--launch-timeout",
            "2",
            "--script",
            str(self.scratch.script),
            environment={"FAKE_GUEST_REFUSAL": refusal},
        )
        self.assertEqual(outcome.status, 1)
        self.assertEqual(outcome.summary["problems"], [refusal])
        self.assertNotIn("boot_seconds", outcome.summary)
        self.assertEqual(outcome.summary["guest"]["memory_mib"], 9216)

    def test_a_console_that_never_reports_the_end_fails_the_run(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            "--poweroff-timeout",
            "1",
            environment={"FAKE_CONSOLE": "silent"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("did not report the runtime returning", outcome.err)
        self.assertIsNone(outcome.summary["runtime_result"])
        # The workload ran and the guest was asked to power off.
        self.assertEqual(outcome.summary["workload"]["script"]["exit_status"], 0)
        self.assertTrue((self.scratch.state / "poweroff").exists())
        self.assertTrue((self.scratch.state / "terminated").exists())
        self.assert_container_untouched(outcome)

    def test_the_run_waits_for_an_alert_to_be_answered(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            "--wait-active",
            "30",
            environment={"FAKE_FOCUS": "alert"},
        )
        self.assertEqual(outcome.status, 0)
        self.assertIn("waited_for_active_seconds", outcome.summary)
        self.assertEqual(outcome.summary["workload"]["script"]["exit_status"], 0)

    def test_an_alert_nobody_answers_ends_the_run_before_its_workload(
        self,
    ) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            "--wait-active",
            "2",
            environment={"FAKE_FOCUS": "stuck"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("still inactive after 2 seconds", outcome.err)
        self.assertIsNone(outcome.summary["workload"])
        self.assertEqual(outcome.summary["status"], "failed")
        self.assert_container_untouched(outcome)

    def aot_run(self, setting: str | None, **environment: str) -> Outcome:
        arguments = [
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
        ]
        if setting is not None:
            arguments += ["--setting", f"ANDARIUM_AOT={setting}"]
        return self.run_android(*arguments, environment=environment)

    def fresh_aot_run(self, setting: str | None, **environment: str) -> Outcome:
        """A run on a fake device of its own: what a run leaves of the device's state (that
        the guest was powered off) is not the next run's."""
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.scratch = Scratch(pathlib.Path(directory.name).resolve())
        return self.aot_run(setting, **environment)

    def test_a_run_that_asks_for_the_translated_libraries_and_enters_them_passes(self) -> None:
        outcome = self.aot_run("1")
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(
            outcome.summary["aot"],
            {
                "asked": True,
                "entered": True,
                "release": "20261121-los24-r29",
                "blob_bytes": 391176192,
                "libraries": 60,
                "not_entered": None,
                "not_entered_start": None,
                "starts": 1,
                "restarts": 0,
                "expected_starts": 1,
                "undecided_start": None,
                "cut_off": 0,
                "cancelled_restarts": 0,
            },
        )
        self.assertIsNotNone(outcome.summary["workload"]["script"])

    def test_a_run_that_asks_for_them_and_does_not_enter_them_fails_with_the_reason(self) -> None:
        outcome = self.aot_run("1", FAKE_AOT="other-release")
        self.assertEqual(outcome.status, 1)
        message = (
            "ANDARIUM_AOT=1 asked for the translated libraries, and the guest ran "
            "without them: manifest digest differs (blob 0123456789ab, booted ba9876543210)"
        )
        self.assertIn(message, outcome.err)
        self.assertIn(message, outcome.summary["problems"])
        self.assertEqual(outcome.summary["status"], "failed")
        self.assertIs(outcome.summary["aot"]["entered"], False)
        self.assertEqual(
            outcome.summary["aot"]["not_entered"],
            "manifest digest differs (blob 0123456789ab, booted ba9876543210)",
        )
        # It measures nothing, so nothing runs: the workload is not started, the
        # guest is still powered off and the application's container is as it was.
        self.assertIsNone(outcome.summary["workload"])
        self.assertEqual(outcome.summary["runtime_result"], 0)
        self.assert_container_untouched(outcome)

    def test_a_run_that_asks_for_them_and_hears_nothing_of_them_fails(self) -> None:
        outcome = self.aot_run("1", FAKE_AOT="silent")
        self.assertEqual(outcome.status, 1)
        self.assertIn('the console has no "Darwin AOT:" line', outcome.err)
        self.assertIsNone(outcome.summary["workload"])
        self.assertEqual(outcome.summary["aot"]["starts"], 0)

    def test_a_run_that_asks_for_none_is_not_judged_by_the_line(self) -> None:
        outcome = self.aot_run("0")
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertIs(outcome.summary["aot"]["asked"], False)
        self.assertIs(outcome.summary["aot"]["entered"], False)
        self.assertIsNotNone(outcome.summary["workload"]["script"])

    def test_a_run_that_asks_for_none_and_hears_nothing_still_passes(self) -> None:
        outcome = self.aot_run("0", FAKE_AOT="silent")
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(outcome.summary["aot"]["starts"], 0)

    def test_a_restart_inside_the_measured_work_that_does_not_enter_them_fails_the_run(
        self,
    ) -> None:
        # The boot entered the blob and the check after it passed; the guest then
        # restarted and its start did not enter it: the work after it measured
        # the engine, so the run fails, with the start named.
        outcome = self.aot_run("1", FAKE_AOT="restart-refused")
        self.assertEqual(outcome.status, 1)
        message = (
            "ANDARIUM_AOT=1 asked for the translated libraries, and start 2 of 2 ran "
            "without them: the launch states no release"
        )
        self.assertIn(message, outcome.err)
        self.assertEqual(
            [problem for problem in outcome.summary["problems"] if "AOT" in problem], [message]
        )
        self.assertIsNotNone(outcome.summary["workload"]["script"])
        self.assertIs(outcome.summary["aot"]["entered"], False)
        self.assertEqual(outcome.summary["aot"]["not_entered_start"], 2)
        self.assertEqual(outcome.summary["status"], "failed")
        self.assertEqual(outcome.summary["runtime_result"], 0)

    def test_the_same_restart_of_a_run_that_asks_for_none_passes(self) -> None:
        outcome = self.aot_run("0", FAKE_AOT="restart-refused")
        self.assertEqual(outcome.status, 0, outcome.err)

    def test_the_same_restart_of_a_run_that_leaves_it_to_the_application_passes(self) -> None:
        outcome = self.aot_run(None, FAKE_AOT="restart-refused")
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertIsNone(outcome.summary["aot"]["asked"])
        self.assertIs(outcome.summary["aot"]["entered"], False)

    def test_a_guest_line_that_carries_the_words_does_not_stand_for_a_refusal(self) -> None:
        # The guest's console is relayed into the same file: behind the kernel's
        # timestamp, "Darwin AOT: entered ..." is the guest's, and decides nothing.
        outcome = self.aot_run("1", FAKE_AOT="other-release", FAKE_GUEST_LINE="1")
        self.assertEqual(outcome.status, 1)
        self.assertIn("ran without them: manifest digest differs", outcome.err)
        self.assertIs(outcome.summary["aot"]["entered"], False)
        self.assertEqual(outcome.summary["aot"]["starts"], 1)

    def test_a_guest_line_that_carries_the_words_does_not_stand_for_the_emulators_line(
        self,
    ) -> None:
        outcome = self.aot_run("1", FAKE_AOT="silent", FAKE_GUEST_LINE="1")
        self.assertEqual(outcome.status, 1)
        self.assertIn('the console has no "Darwin AOT:" line', outcome.err)
        self.assertEqual(outcome.summary["aot"]["starts"], 0)

    def test_a_device_console_ends_its_lines_with_a_carriage_return(self) -> None:
        outcome = self.aot_run("1", FAKE_CONSOLE_EOL="crlf")
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertIs(outcome.summary["aot"]["entered"], True)
        self.assertEqual(outcome.summary["aot"]["libraries"], 60)

    def test_a_refusal_on_a_device_console_is_read_to_its_reason(self) -> None:
        outcome = self.aot_run("1", FAKE_CONSOLE_EOL="crlf", FAKE_AOT="other-release")
        self.assertEqual(outcome.status, 1)
        self.assertEqual(
            outcome.summary["aot"]["not_entered"],
            "manifest digest differs (blob 0123456789ab, booted ba9876543210)",
        )

    def test_every_start_the_console_shows_needs_its_own_line(self) -> None:
        for aot, passes, message in (
            (
                "restart-nothing",
                False,
                "start 2 of 2 (a restart or a boot the console shows) has no "
                'complete "Darwin AOT:" line',
            ),
            ("restart-half", False, 'a "Darwin AOT:" line of the console is cut off'),
            ("restart-entered", True, None),
        ):
            for eol in ("lf", "crlf"):
                with self.subTest(aot=aot, eol=eol):
                    outcome = self.fresh_aot_run("1", FAKE_AOT=aot, FAKE_CONSOLE_EOL=eol)
                    if passes:
                        self.assertEqual(outcome.status, 0, outcome.err)
                        self.assertEqual(outcome.summary["aot"]["starts"], 2)
                        self.assertEqual(outcome.summary["aot"]["restarts"], 1)
                        self.assertIs(outcome.summary["aot"]["entered"], True)
                    else:
                        self.assertEqual(outcome.status, 1)
                        self.assertIn(message, outcome.err)
                        self.assertIs(outcome.summary["aot"]["entered"], False)
                        self.assertEqual(outcome.summary["status"], "failed")

    def test_the_same_consoles_of_a_run_that_asks_for_none_are_only_recorded(self) -> None:
        for setting in ("0", None):
            for aot in ("restart-nothing", "restart-half"):
                with self.subTest(setting=setting, aot=aot):
                    outcome = self.fresh_aot_run(setting, FAKE_AOT=aot)
                    self.assertEqual(outcome.status, 0, outcome.err)

    def test_a_console_cut_after_the_boot_check_fails_a_run_that_asked(self) -> None:
        # The restart's refusal is cut out of the console file once it has been written.
        outcome = self.fresh_aot_run(
            "1", FAKE_AOT="restart-refused", FAKE_CONSOLE_MEDDLE="truncate"
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("the run cannot show it entered the blob", outcome.err)
        self.assertRegex(outcome.err, "hole|truncated")
        # Only the cut console: no restart, no refusal, still a console that is not what was written.
        outcome = self.fresh_aot_run("1", FAKE_CONSOLE_MEDDLE="truncate")
        self.assertEqual(outcome.status, 0, outcome.err)

    def test_a_console_replaced_after_the_boot_check_fails_a_run_that_asked(self) -> None:
        # The path is rotated away and a file that holds the console as it was at the boot check is left.
        outcome = self.fresh_aot_run("1", FAKE_AOT="restart-refused", FAKE_CONSOLE_MEDDLE="replace")
        self.assertEqual(outcome.status, 1)
        self.assertIn("replaced by another file", outcome.err)
        # A run that entered at every start and whose file is replaced: the verdict of what it
        # captured stands, and the run says the artifact is not what it judged.
        outcome = self.fresh_aot_run("1", FAKE_AOT="restart-entered", FAKE_CONSOLE_MEDDLE="replace")
        self.assertEqual(outcome.status, 1)
        self.assertIn("replaced by another file", outcome.err)
        self.assertEqual(outcome.summary["aot"]["starts"], 2)

    def test_a_console_another_process_appends_to_fails_a_run_that_asked(self) -> None:
        # A line another process writes is not the emulator's, whatever it says.
        outcome = self.fresh_aot_run("1", FAKE_CONSOLE_MEDDLE="append")
        self.assertEqual(outcome.status, 1)
        self.assertIn("appended to", outcome.err)

    def test_a_boot_after_the_one_the_run_waited_for_needs_its_own_line(self) -> None:
        # The first boot's console has its line and no banner; a banner in the work is a boot.
        outcome = self.fresh_aot_run("1", FAKE_AOT="second-boot")
        self.assertEqual(outcome.status, 1)
        self.assertIn("start 2 of 2", outcome.err)
        # The reversed order: that boot's line comes first, and its banner after it.
        outcome = self.fresh_aot_run("1", FAKE_AOT="second-boot-entered")
        self.assertEqual(outcome.status, 0, outcome.err)
        # A run that asked for none, or left it to the application, is only recorded.
        for setting in ("0", None):
            outcome = self.fresh_aot_run(setting, FAKE_AOT="second-boot")
            self.assertEqual(outcome.status, 0, outcome.err)

    def test_a_restart_that_was_held_and_ended_while_held_needs_no_line_and_no_other_does(
        self,
    ) -> None:
        outcome = self.fresh_aot_run("1", FAKE_AOT="restart-held")
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(outcome.summary["aot"]["cancelled_restarts"], 1)
        # Released, and so on its way to the guest: it needs its line.
        for mode in (
            "restart-released",
            "restart-answered",
            "restart-answered-half",
            "restart-nothing",
        ):
            with self.subTest(mode=mode):
                outcome = self.fresh_aot_run("1", FAKE_AOT=mode)
                self.assertEqual(outcome.status, 1, outcome.err)
                self.assertIn("start 2 of 2", outcome.err)
        outcome = self.fresh_aot_run("1", FAKE_AOT="restart-half")
        self.assertEqual(outcome.status, 1)
        self.assertIn("is cut off", outcome.err)

    def test_an_equal_length_rewrite_of_what_the_run_had_read_fails_a_run_that_asked(self) -> None:
        # A refusal is read, and ordinary text of the same length is written over it.
        outcome = self.fresh_aot_run("1", FAKE_AOT="restart-refused")
        self.assertEqual(outcome.status, 1)
        outcome = self.fresh_aot_run("1", FAKE_AOT="restart-refused", FAKE_CONSOLE_MEDDLE="rewrite")
        self.assertEqual(outcome.status, 1)
        self.assertIn("were rewritten", outcome.err)
        # A run that asked for none is not failed by it.
        for setting in ("0", None):
            outcome = self.fresh_aot_run(
                setting, FAKE_AOT="restart-refused", FAKE_CONSOLE_MEDDLE="rewrite"
            )
            self.assertEqual(outcome.status, 0, outcome.err)

    def test_a_run_that_asked_for_none_is_not_failed_by_what_happens_to_its_console(self) -> None:
        for meddle in ("truncate", "replace", "append"):
            for setting in ("0", None):
                with self.subTest(meddle=meddle, setting=setting):
                    outcome = self.fresh_aot_run(
                        setting, FAKE_AOT="restart-refused", FAKE_CONSOLE_MEDDLE=meddle
                    )
                    self.assertEqual(outcome.status, 0, outcome.err)

    def test_a_judgement_that_cannot_be_made_fails_a_run_that_asked_and_only_notes_one_that_did_not(
        self,
    ) -> None:
        real = runner.andarium.aot_record

        def failing(settings, transcript, final=True, booted=""):
            if final:
                raise OSError("injected")
            return real(settings, transcript, final, booted)

        with mock.patch.object(runner.andarium, "aot_record", failing):
            asked = self.fresh_aot_run("1")
            none = self.fresh_aot_run("0")
            unstated = self.fresh_aot_run(None)
        self.assertEqual(asked.status, 1)
        self.assertIn("could not be judged: injected", asked.err)
        self.assertEqual(none.status, 0, none.err)
        self.assertEqual(unstated.status, 0, unstated.err)

    def test_the_support_reads_a_console_as_starts_with_their_lines(self) -> None:
        from andarium import aot_problem, aot_record

        settings = {"ANDARIUM_AOT": "1"}
        entered = "Darwin AOT: entered release r1 (blob 10 bytes, 2 libraries)\n"
        marker = "guest restarting (command 'shell', restart 1)\n"
        banner = "[    1.000000][    T0] Linux version 6.18.1 (kernarium@host) #1 SMP\n"
        decisive = [
            (entered + banner + marker + entered + banner, True),
            ("Kernarium: " + marker, False),
            (entered + marker, False),
            (entered + marker + "Darwin AOT: entered release r1 (bl", False),
            (entered + banner + banner, False),
            (entered + banner + banner.replace("1.000000", "9.000000") + "x\n" + entered, True),
            (entered + "[   9.000000][    T1] init: " + marker, True),
            (entered + marker.replace("restart 1", "restart one"), True),
            (entered + marker + "  Darwin AOT: entered", False),
        ]
        for text, passes in decisive:
            with self.subTest(text=text):
                self.assertEqual(
                    aot_problem(aot_record(settings, text)) is None,
                    passes,
                    aot_problem(aot_record(settings, text)),
                )
        # While the run goes on, a start under way is reported and not judged.
        record = aot_record(settings, entered + marker, final=False)
        self.assertIs(record["entered"], True)
        self.assertEqual((record["restarts"], record["undecided_start"]), (1, 2))

    def test_the_support_judges_every_start_and_reads_whole_lines_only(self) -> None:
        from andarium import aot_problem, aot_record

        settings = {"ANDARIUM_AOT": "1"}
        entered = "Darwin AOT: entered release r1 (blob 10 bytes, 2 libraries)\n"
        refused = "Darwin AOT: not entered: the launch states no release\n"
        # A refusal at any start fails the run, whichever start it is.
        self.assertIn(
            "start 1 of 2 ran without them: the launch states no release",
            aot_problem(aot_record(settings, refused + entered)),
        )
        self.assertIn(
            "start 2 of 2 ran without them: the launch states no release",
            aot_problem(aot_record(settings, entered + refused)),
        )
        self.assertIn(
            "the guest ran without them: the launch states no release",
            aot_problem(aot_record(settings, refused)),
        )
        self.assertIsNone(aot_problem(aot_record(settings, entered + entered)))
        self.assertIsNone(aot_problem(aot_record(settings, entered.replace("\n", "\r\n"))))
        # Runs that asked for none, or left it to the application, are not judged.
        self.assertIsNone(aot_problem(aot_record({"ANDARIUM_AOT": "0"}, refused)))
        self.assertIsNone(aot_problem(aot_record({}, refused)))
        self.assertIsNone(aot_problem(aot_record({"ANDARIUM_AOT": "yes"}, "")))
        # Only a whole line counts: a line another word starts or ends is not the emulator's.
        for text in (
            "[   1.000000][    T1] init: " + entered,
            "init: " + refused,
            entered.rstrip("\n") + " (and more)\n",
            " " + entered,
        ):
            with self.subTest(text=text):
                self.assertEqual(aot_record(settings, text)["starts"], 0)

    def test_a_guest_that_ends_on_its_own_is_not_a_run(self) -> None:
        outcome = self.run_android(
            "--script",
            str(self.scratch.script),
            environment={"FAKE_GUEST": "dies"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("the guest ended on its own", outcome.err)
        self.assertIsNone(outcome.summary["workload"])

    def test_the_forward_port_must_come_from_somewhere(self) -> None:
        outcome = self.run_android(port=False)
        self.assertEqual(outcome.status, 1)
        self.assertIn("GUEST_SLOT_PORT_BASE is not set", outcome.err)
        self.assertIn("--host-port", outcome.err)
        self.assertEqual(outcome.commands, [])
        self.assertFalse(outcome.artifacts.exists())
        with reserve_port() as explicit:
            outcome = self.run_android("--host-port", str(explicit), port=False)
            self.assertEqual(outcome.status, 0, outcome.err)
            (launch,) = outcome.tool("launch")
            self.assertEqual(
                launch["environment"]["KERNARIUM_HOST_FORWARD"], f"tcp:127.0.0.1:{explicit}-5555"
            )

    def test_a_release_runtime_is_refused_before_anything_boots(self) -> None:
        outcome = self.run_android("--app", str(self.scratch.app(automation=False)))
        self.assertEqual(outcome.status, 1)
        self.assertIn("release runtime", outcome.err)
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        outcome = self.run_android("--launch-timeout", "1", environment={"FAKE_AUTH": "missing"})
        self.assertEqual(outcome.status, 1)
        self.assertIn("did not report ADB authorization off", outcome.err)
        # No guest is addressed and no server is stopped: the run only drops
        # its own transport from the shared server.
        self.assertEqual(
            [c["args"] for c in outcome.tool("adb")],
            [["disconnect", f"127.0.0.1:{outcome.host_port}"]],
        )

    def test_an_authorized_adb_run_drives_a_release_runtime(self) -> None:
        # The guest's data already trusts the adb server's key: the build may
        # be a release runtime, the launch states no authorization setting and
        # the run does not wait for the automation runtime's line.
        outcome = self.run_android(
            "--authorized-adb",
            "--app",
            str(self.scratch.app(automation=False)),
            "--script",
            str(self.scratch.script),
            environment={"FAKE_AUTH": "missing"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertIs(outcome.summary["authorized_adb"], True)
        self.assertEqual(len(outcome.devicectl("device", "install", "app")), 1)
        (launch,) = outcome.tool("launch")
        environment = launch["environment"]
        self.assertNotIn("KERNARIUM_ANDROID_ADB_AUTH", environment)
        self.assertEqual(
            environment["KERNARIUM_HOST_FORWARD"], f"tcp:127.0.0.1:{outcome.host_port}-5555"
        )
        self.assertEqual(environment["ANDARIUM_GUEST_INSTANCE"], "runner-test")
        self.assertEqual(outcome.summary["runtime_result"], 0)

    def test_the_authorization_setting_stays_off_without_the_option(self) -> None:
        outcome = self.run_android("--app", str(self.scratch.app(automation=True)))
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertIs(outcome.summary["authorized_adb"], False)
        (launch,) = outcome.tool("launch")
        self.assertEqual(launch["environment"]["KERNARIUM_ANDROID_ADB_AUTH"], "0")

    def test_an_app_of_another_identifier_is_refused_before_anything_is_touched(self) -> None:
        # It would install beside the application the runner launches, and the
        # run would measure that one.
        for arguments, automation in (([], True), (["--authorized-adb"], False)):
            with self.subTest(arguments=arguments):
                app = self.scratch.app(automation=automation, identifier="com.imxieyi.andarium.pal")
                outcome = self.run_android(*arguments, "--app", str(app))
                self.assertEqual(outcome.status, 1)
                self.assertIn("'com.imxieyi.andarium.pal'", outcome.err)
                self.assertIn("launches 'com.imxieyi.andarium'", outcome.err)
                self.assertEqual(outcome.commands, [])
                self.assertFalse(outcome.artifacts.exists())

    def test_an_authorized_adb_run_waits_for_its_own_start_before_adb(self) -> None:
        # A guest of an earlier launch may still hold the forwarded port and
        # answers adb until the new launch has ended it.
        outcome = self.run_android(
            "--authorized-adb",
            "--script",
            str(self.scratch.script),
            environment={"FAKE_AUTH": "missing", "FAKE_START_DELAY": "1.5"},
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        order = [c["tool"] for c in outcome.commands]
        self.assertLess(order.index("start-line"), order.index("adb"))

    def test_an_authorized_adb_run_that_never_starts_addresses_no_guest(self) -> None:
        outcome = self.run_android(
            "--authorized-adb",
            "--launch-timeout",
            "1",
            environment={"FAKE_AUTH": "missing", "FAKE_START_LINE": "missing"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("did not report the start of its run within 1 seconds", outcome.err)
        self.assertEqual(
            [c["args"] for c in outcome.tool("adb")],
            [["disconnect", f"127.0.0.1:{outcome.host_port}"]],
        )

    def test_an_authorized_adb_run_refuses_an_erased_guest(self) -> None:
        # The erase would remove the trust the run relies on.
        for erase in (["--erase"], ["--setting", "ANDARIUM_ERASE=1"]):
            with self.subTest(erase=erase):
                outcome = self.run_android("--authorized-adb", *erase)
                self.assertEqual(outcome.status, 1)
                self.assertIn("erase", outcome.err)
                self.assertEqual(outcome.commands, [])
                self.assertFalse(outcome.artifacts.exists())

    def test_a_signature_check_that_does_not_end_is_bounded(self) -> None:
        outcome = self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--install-timeout",
            "1",
            environment={"FAKE_CODESIGN_SECONDS": "4"},
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("timed out after 1 seconds", outcome.err)
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        self.assertEqual(outcome.tool("launch"), [])

    def run_with_app(self, *arguments: str, **keywords: object) -> Outcome:
        return self.run_android(
            "--app",
            str(self.scratch.app(automation=True)),
            "--script",
            str(self.scratch.script),
            *arguments,
            **keywords,
        )

    def another_device(self, name: str) -> None:
        """Fresh fakes and container, for the next case of a test."""
        self.scratch = Scratch(self.scratch.root / name)

    def assert_nothing_installed_or_started(self, outcome: Outcome) -> None:
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        self.assertEqual(outcome.devicectl("device", "copy"), [])
        for tool in ("launch", "iproxy", "adb", "idevicecrashreport", "codesign"):
            self.assertEqual(outcome.tool(tool), [], tool)
        self.assertFalse(outcome.artifacts.exists())
        self.assertIn("no summary was written", outcome.out)

    def test_a_system_alert_that_is_up_stops_the_run_before_the_install(self) -> None:
        for mode, kind in (
            ("trust", "trust prompt"),
            ("local-network", "local network prompt"),
            ("unknown", "unknown system alert"),
        ):
            with self.subTest(mode=mode):
                self.another_device(mode)
                outcome = self.run_with_app(environment={"FAKE_ALERT": mode})
                self.assertEqual(outcome.status, 1)
                self.assertIn(f"a system alert is up: {kind}", outcome.err)
                self.assertNotIn("Traceback", outcome.err)
                # The alert's own words are never repeated, and it is left alone.
                for word in ("Invented", "invented", "Secret"):
                    self.assertNotIn(word, outcome.err + outcome.out)
                (asked,) = outcome.tool("automation")
                self.assertEqual(asked["args"][-1], "tree")
                self.assert_nothing_installed_or_started(outcome)

    def test_a_run_with_no_system_alert_asks_before_the_install_and_before_the_launch(
        self,
    ) -> None:
        outcome = self.run_with_app()
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(outcome.out.count("system alert check: no system alert is up"), 2)
        steps = [
            "devicectl " + " ".join(c["args"][:3]) if c["tool"] == "devicectl" else c["tool"]
            for c in outcome.commands
        ]
        first, second = [i for i, step in enumerate(steps) if step == "automation"]
        self.assertLess(first, steps.index("devicectl device install app"))
        self.assertLess(steps.index("devicectl device install app"), second)
        self.assertLess(second, steps.index("launch"))

    def test_a_run_that_installs_nothing_asks_once(self) -> None:
        # With no install the count's question is the last one before the
        # launch: asking again would follow nothing that takes time.
        outcome = self.run_android("--script", str(self.scratch.script))
        self.assertEqual(outcome.status, 0, outcome.err)
        self.assertEqual(outcome.out.count("system alert check: no system alert is up"), 1)
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        self.assertEqual(len(outcome.tool("launch")), 1)
        self.assertEqual(len(outcome.tool("automation")), 1)

    def test_an_alert_that_comes_up_during_the_install_stops_the_run_before_the_launch(
        self,
    ) -> None:
        outcome = self.run_with_app(environment={"FAKE_ALERT_AFTER_INSTALL": "trust"})
        self.assertEqual(outcome.status, 1)
        self.assertIn("a system alert is up: trust prompt", outcome.err)
        self.assertEqual(len(outcome.devicectl("device", "install", "app")), 1)
        self.assertEqual(len(outcome.tool("automation")), 2)
        for tool in ("launch", "iproxy", "adb"):
            self.assertEqual(outcome.tool(tool), [], tool)

    def test_an_alert_that_comes_up_while_the_reports_are_moved_stops_the_run_before_the_install(
        self,
    ) -> None:
        # The move copies every report and takes minutes on a real store: the
        # alert is asked for after it, right before the install.
        self.hold_reports(23)
        outcome = self.run_with_app(
            "--move-device-reports", environment={"FAKE_ALERT_AFTER_MOVE": "trust"}
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("a system alert is up: trust prompt", outcome.err)
        self.assertEqual(len(outcome.tool("idevicecrashreport")), 1)
        steps = [
            "devicectl " + " ".join(c["args"][:3]) if c["tool"] == "devicectl" else c["tool"]
            for c in outcome.commands
        ]
        self.assertEqual(steps.count("automation"), 1)
        self.assertLess(steps.index("idevicecrashreport"), steps.index("automation"))
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        for tool in ("launch", "iproxy", "adb"):
            self.assertEqual(outcome.tool(tool), [], tool)

    def test_a_cable_that_goes_while_the_reports_are_copied_stops_the_run_before_the_mover(
        self,
    ) -> None:
        self.hold_reports(23)
        outcome = self.run_with_app(
            "--move-device-reports", environment={"FAKE_TRANSPORT_AFTER_COPY": "localNetwork"}
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn(
            "idevicecrashreport reaches a device only over this Mac's USB cable", outcome.err
        )
        self.assertEqual(outcome.tool("idevicecrashreport"), [])
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        self.assertEqual(len((self.scratch.state / "crash-logs.txt").read_text().split()), 23)

    def test_a_host_that_cannot_be_asked_does_not_stop_the_run(self) -> None:
        for mode, reason in (
            ("nohost", "no automation host is serving the device"),
            ("fail", "the automation host could not read SpringBoard"),
            ("garbage", "the automation host's answer was not an element tree"),
        ):
            with self.subTest(mode=mode):
                self.another_device(mode)
                outcome = self.run_with_app(environment={"FAKE_ALERT": mode})
                self.assertEqual(outcome.status, 0, outcome.err)
                line = f"system alert check: not made ({reason}); the run goes on without it"
                self.assertEqual(outcome.out.count(line), 2)
                self.assertEqual(len(outcome.devicectl("device", "install", "app")), 1)
                self.assertEqual(len(outcome.tool("launch")), 1)

    def test_a_device_reached_over_the_network_is_refused_before_the_install(self) -> None:
        outcome = self.run_with_app(environment={"FAKE_TRANSPORT": "localNetwork"})
        self.assertEqual(outcome.status, 1)
        self.assertIn(
            "iproxy reaches a device only over this Mac's USB cable, and this device is "
            "reached over the network; iproxy was not started",
            outcome.err,
        )
        self.assertNotIn(DEVICE, outcome.err)
        self.assert_nothing_installed_or_started(outcome)

    def test_a_device_whose_transport_is_not_read_is_refused_before_the_install(self) -> None:
        outcome = self.run_with_app(environment={"FAKE_TRANSPORT": "none"})
        self.assertEqual(outcome.status, 1)
        self.assertIn("the device's transport could not be read", outcome.err)
        self.assert_nothing_installed_or_started(outcome)

    def test_a_device_on_this_macs_cable_is_asked_for_its_transport_and_gets_its_tunnel(
        self,
    ) -> None:
        outcome = self.run_with_app(environment={"FAKE_TRANSPORT": "wired"})
        self.assertEqual(outcome.status, 0, outcome.err)
        steps = [
            "devicectl " + " ".join(c["args"][:3]) if c["tool"] == "devicectl" else c["tool"]
            for c in outcome.commands
        ]
        self.assertLess(
            steps.index("devicectl device info details"),
            steps.index("devicectl device install app"),
        )
        self.assertEqual(len(outcome.tool("iproxy")), 1)

    def test_the_tunnel_is_not_started_for_a_device_reached_over_the_network(self) -> None:
        scratch = self.scratch
        log = scratch.root / "iproxy.log"
        environment = {
            "PATH": os.pathsep.join([str(scratch.bin), "/usr/bin", "/bin"]),
            "FAKE_STATE": str(scratch.state),
            "FAKE_TRANSPORT": "localNetwork",
        }
        with reserve_port() as port, mock.patch.dict(os.environ, environment):
            tunnel = runner.Iproxy(
                "iproxy", DEVICE, port, log, runner.ios_device.device_pattern(DEVICE)
            )
            with self.assertRaises(runner.ios_device.DeviceError) as caught:
                tunnel.__enter__()
        self.assertIn("iproxy was not started", str(caught.exception))
        self.assertFalse(log.exists())
        # Only the transport was asked for.
        recorded = [
            json.loads(line) for line in (scratch.state / "commands.jsonl").read_text().splitlines()
        ]
        self.assertEqual([c["args"][:3] for c in recorded], [["device", "info", "details"]])

    def test_a_locked_device_is_not_touched(self) -> None:
        outcome = self.run_android(
            "--app", str(self.scratch.app(automation=True)), environment={"FAKE_LOCKED": "1"}
        )
        self.assertEqual(outcome.status, 1)
        self.assertIn("passcode-locked", outcome.err)
        self.assertEqual(outcome.devicectl("device", "install", "app"), [])
        self.assertEqual(outcome.tool("launch"), [])
        # It ended before the count: no directory was made, and the closing line
        # says so instead of naming a console log that is not there.
        self.assertFalse(outcome.artifacts.exists())
        self.assertIn("no summary was written", outcome.out)
        self.assertNotIn("console:", outcome.out)
        self.assertNotIn("runtime returned", outcome.out)

    def test_a_bad_input_costs_no_boot(self) -> None:
        for arguments, message in (
            (("--launch-app", "nothing"), "no application 'nothing'"),
            (("--scenario", str(self.scratch.scenario)), "not a --launch-app"),
            (("--adb", "/nonexistent/adb"), "adb is unavailable"),
            (("--push", "/nonexistent/Cts.apk:/data/local/tmp/Cts.apk"), "no file to push"),
            (("--push", f"{self.scratch.package}:relative/Cts.apk"), "absolute guest path"),
            (("--push", str(self.scratch.package)), "absolute guest path"),
        ):
            outcome = self.run_android(*arguments)
            self.assertEqual(outcome.status, 1, arguments)
            self.assertIn(message, outcome.err)
            self.assertEqual(outcome.commands, [])

    def test_the_stand_in_debugger_serves_the_jit_unless_told_otherwise(self) -> None:
        for arguments, debugger in (
            (["--engine", "jit"], "stand-in"),
            (["--engine", "jit", "--jit-debugger", "none"], "none"),
            ([], "none"),
            (["--engine", "gadgets", "--jit-debugger", "stand-in"], "stand-in"),
        ):
            options = runner.parse_arguments(["--device", DEVICE, *arguments])
            self.assertEqual(options.jit_debugger, debugger, arguments)

    def test_the_stand_in_debugger_blesses_as_told(self) -> None:
        for arguments, mode in (
            ([], "packet"),
            (["--jit-bless-mode", "sbwrite"], "sbwrite"),
            (["--jit-bless-mode", "chunk:8"], "chunk:8"),
        ):
            options = runner.parse_arguments(["--device", DEVICE, *arguments])
            self.assertEqual(str(options.jit_bless_mode), mode, arguments)
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            runner.parse_arguments(["--device", DEVICE, "--jit-bless-mode", "chunk:0"])

    def test_the_stand_in_debugger_is_told_to_a_debug_build_by_default(self) -> None:
        def settings(*arguments: str) -> dict[str, str]:
            options = runner.parse_arguments(["--device", DEVICE, *INSTANCE, *arguments])
            return runner.run_settings(options, 21100)

        # A Debug build asks a debugger only when told it serves the request.
        for arguments in (
            ["--engine", "jit"],
            ["--engine", "gadgets", "--jit-debugger", "stand-in"],
        ):
            self.assertEqual(settings(*arguments)["ANDARIUM_JIT_DEBUGGER"], "1", arguments)
        # No stand-in: nothing is stated, and a caller's own setting wins.
        self.assertNotIn("ANDARIUM_JIT_DEBUGGER", settings())
        self.assertNotIn(
            "ANDARIUM_JIT_DEBUGGER", settings("--engine", "jit", "--jit-debugger", "none")
        )
        self.assertEqual(
            settings("--engine", "jit", "--setting", "ANDARIUM_JIT_DEBUGGER=0")[
                "ANDARIUM_JIT_DEBUGGER"
            ],
            "0",
        )

    def test_a_launch_names_its_test_guest(self) -> None:
        outcome = self.run_android(
            "--app", str(self.scratch.app(automation=True)), "--script", str(self.scratch.script)
        )
        self.assertEqual(outcome.status, 0, outcome.err)
        (launch,) = outcome.tool("launch")
        self.assertEqual(launch["environment"]["ANDARIUM_GUEST_INSTANCE"], "runner-test")

    def test_a_run_that_names_no_test_guest_touches_no_device(self) -> None:
        # Without the setting, or with a name the application would not take,
        # the launch would open the ordinary virtual machine.
        for instance in (
            [],
            ["--setting", "ANDARIUM_GUEST_INSTANCE="],
            ["--setting", "ANDARIUM_GUEST_INSTANCE=not valid!"],
            ["--setting", "ANDARIUM_GUEST_INSTANCE=" + "n" * 65],
        ):
            with self.subTest(instance=instance):
                outcome = self.run_android(
                    "--app",
                    str(self.scratch.app(automation=True)),
                    "--script",
                    str(self.scratch.script),
                    instance=instance,
                )
                self.assertEqual(outcome.status, 1)
                self.assertIn("ANDARIUM_GUEST_INSTANCE=NAME", outcome.err)
                self.assertEqual(outcome.commands, [])

    def stand_in_run(
        self, *arguments: str, prepared: int = 0, console: str = ""
    ) -> tuple[Outcome, mock.Mock]:
        """A JIT run on a fake device of its own whose stand-in debugger is
        replaced by one that logs a preparation of ``prepared`` pages, and
        what the runner handed it."""
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.scratch = Scratch(pathlib.Path(directory.name).resolve())
        line = (
            f"10:00:41 prepared 0x10400000000+0x{prepared * 16384:x}: {prepared} pages in 4.0 s"
            if prepared
            else ""
        )

        def serve(_device, _pid, _log, *, capture, **_keywords):
            process = capture.start([sys.executable, "-S", "-c", f"print({line!r})"])
            process.wait(timeout=30)
            return process

        with (
            mock.patch.object(runner.ios_jit_debugger, "application_pids", return_value=set()),
            mock.patch.object(runner.ios_jit_debugger, "launched_pid", return_value=77),
            mock.patch.object(
                runner.ios_jit_debugger, "start_serving", side_effect=serve
            ) as serving,
        ):
            outcome = self.run_android(
                "--app",
                str(self.scratch.app(automation=True)),
                "--script",
                str(self.scratch.script),
                "--engine",
                "jit",
                *arguments,
                environment={"FAKE_DEVICE_DIAGNOSTIC": console},
            )
        return outcome, serving

    def test_the_chosen_blessing_reaches_the_stand_in_debugger(self) -> None:
        mode = runner.ios_jit_debugger.BlessMode
        for arguments, expected in (
            ([], mode()),
            (["--jit-bless-mode", "sbwrite"], mode("sbwrite")),
            (["--jit-bless-mode", "chunk:8"], mode("chunk", 8)),
        ):
            with self.subTest(arguments=arguments):
                _outcome, serving = self.stand_in_run(*arguments)
                self.assertEqual(serving.call_args.kwargs["bless_mode"], expected)

    def test_another_blessing_passes_only_with_every_page_run(self) -> None:
        def every(pages: int) -> str:
            return f"JITMEAS region ran code in every one of {pages} pages"

        for mode in ("sbwrite", "chunk:8"):
            with self.subTest(mode=mode, console="every page"):
                outcome, _ = self.stand_in_run(
                    "--jit-bless-mode", mode, prepared=19, console=every(19)
                )
                self.assertEqual(outcome.status, 0, outcome.err)
                self.assertEqual(outcome.summary["jit"]["every_page_pages"], 19)
            for case, prepared, console in (
                ("no line", 19, ""),
                ("another count", 19, every(18)),
                ("nothing prepared", 0, every(19)),
            ):
                with self.subTest(mode=mode, console=case):
                    outcome, _ = self.stand_in_run(
                        "--jit-bless-mode", mode, prepared=prepared, console=console
                    )
                    self.assertEqual(outcome.status, 1)
                    self.assertIn("every page of the region ran code", outcome.err)
                    self.assertEqual(outcome.summary["status"], "failed")
        # The packet is what an ordinary build is served with.
        outcome, _ = self.stand_in_run(prepared=19)
        self.assertEqual(outcome.status, 0, outcome.err)

    def short_apps(self, limit: int = 2) -> str:
        """A manifest whose only application waits `limit` s for its marker."""
        manifest = self.scratch.root / "apps.tsv"
        manifest.write_text(
            "name\tcomponent\tdone\tlimit_seconds\n"
            "settings\tcom.android.settings/.Settings\t"
            f"Displayed com\\.android\\.settings/\t{limit}\n"
        )
        return str(manifest)

    def run_launches(self, rounds: int, states: str) -> Outcome:
        return self.run_android(
            "--apps-manifest",
            self.short_apps(),
            "--launch-app",
            "settings",
            "--cold-launches",
            str(rounds),
            environment={"FAKE_LAUNCH_STATES": states},
        )

    def adb_commands(self, outcome: Outcome) -> list[str]:
        return [c["args"][-1] for c in outcome.tool("adb")]

    def test_a_launch_stops_the_application_inside_its_own_start(self) -> None:
        outcome = self.run_launches(2, "")
        self.assertEqual(outcome.status, 0, outcome.err)
        starts = [c for c in self.adb_commands(outcome) if c.startswith("am start")]
        # A process something respawned after the force-stop is not the one
        # a cold launch measures, so the start stops it again.
        self.assertEqual(starts, ["am start -S -W -n com.android.settings/.Settings"] * 2)
        launches = outcome.summary["workload"]["launches"]
        self.assertEqual([x["launch_state"] for x in launches], ["COLD", "COLD"])

    def kept_files(self, number: int) -> list[str]:
        return [f"launch-{number}-{name}.txt" for name in ("start", "logcat", "logcat-g")]

    def assert_evidence_kept(
        self, outcome: Outcome, problem: str, number: int, state: str
    ) -> dict[str, str]:
        """The failed launch's own files are named in its problem."""
        self.assertEqual(outcome.status, 1)
        summary = outcome.summary
        self.assertEqual(summary["status"], "failed")
        files = self.kept_files(number)
        self.assertEqual(summary["problems"], [f"{problem}; kept {', '.join(files)}"])
        (artifact,) = outcome.artifacts.iterdir()
        self.assertEqual(sorted(p.name for p in artifact.glob("launch-*")), sorted(files))
        kept = {name: (artifact / name).read_text() for name in files}
        start, logcat, sizes = (kept[name] for name in files)
        # What the guest answered to the start, what its log showed, and the
        # size of its buffers: nothing of the run's own host or device.
        self.assertIn("TotalTime: 321", start)
        self.assertEqual("LaunchState:" in start, state != "NONE")
        self.assertIn("START u0 {cmp=com.android.settings/.Settings}", logcat)
        self.assertIn("main: ring buffer is 256 KiB", sizes)
        return kept

    def assert_launch_ends_boot(self, outcome: Outcome, state: str, problem: str) -> None:
        number = 1 if state == "NONE" else 2
        kept = self.assert_evidence_kept(outcome, problem, number, state)
        self.assertIn(
            f"LaunchState: {state}" if state != "NONE" else "Status: ok",
            kept[self.kept_files(number)[0]],
        )
        launches = outcome.summary["workload"]["launches"]
        # The launch is recorded, the workload ends there, and the guest is
        # not left to idle for the marker of a launch that has none.
        self.assertEqual(len(launches), number)
        self.assertEqual(launches[-1]["launch_state"], None if state == "NONE" else state)
        self.assertIsNone(launches[-1]["seconds"])
        adb = outcome.tool("adb")
        last_start = max(i for i, c in enumerate(adb) if c["args"][-1].startswith("am start"))
        # One read of the log for the evidence and one of its buffer sizes,
        # no poll.
        self.assertEqual(
            [c["args"][2:] for c in adb[last_start + 1 :] if "logcat" in c["args"]],
            [["logcat", "-d", "-v", "epoch"], ["logcat", "-g"]],
        )
        self.assertEqual(
            len([c for c in adb if c["args"][-1].startswith("am start")]), len(launches)
        )

    def test_a_hot_launch_ends_the_boot_at_once(self) -> None:
        outcome = self.run_launches(3, "COLD,HOT")
        self.assert_launch_ends_boot(outcome, "HOT", "launch 2 of settings was HOT, not COLD")

    def test_a_warm_launch_is_not_cold_even_when_it_displays(self) -> None:
        outcome = self.run_launches(3, "COLD,WARM")
        self.assert_launch_ends_boot(outcome, "WARM", "launch 2 of settings was WARM, not COLD")

    def test_a_launch_that_states_nothing_is_not_known_to_be_cold(self) -> None:
        outcome = self.run_launches(2, "NONE")
        self.assert_launch_ends_boot(
            outcome, "NONE", "launch 1 of settings reported no launch state"
        )

    def test_a_cold_launch_without_its_marker_keeps_the_log_it_polled(self) -> None:
        outcome = self.run_launches(3, "COLD,NOMARK")
        kept = self.assert_evidence_kept(
            outcome, "launch 2 of settings gave no complete time", 2, "COLD"
        )
        start, logcat, _ = (kept[name] for name in self.kept_files(2))
        self.assertIn("LaunchState: COLD", start)
        # The last poll: the START line is there and the marker is not.
        self.assertNotIn("Displayed", logcat.split("START u0")[-1])
        self.assertEqual(len(outcome.summary["workload"]["launches"]), 2)

    def test_a_run_with_complete_launches_keeps_no_launch_files(self) -> None:
        outcome = self.run_launches(2, "")
        self.assertEqual(outcome.status, 0, outcome.err)
        (artifact,) = outcome.artifacts.iterdir()
        self.assertEqual(list(artifact.glob("launch-*")), [])

    def test_the_kept_log_is_bounded_and_named_by_launch_index(self) -> None:
        class Guest:
            def run(self, *arguments: str, **_: object):
                text = "x" * (3 * runner.LAUNCH_LOGCAT_TAIL)
                return subprocess.CompletedProcess(
                    arguments, 0, text if "-d" in arguments else "buffers\n", ""
                )

        with tempfile.TemporaryDirectory() as directory:
            kept = runner.keep_launch_evidence(
                Guest(),
                pathlib.Path(directory),
                4,
                {"start": "Status: ok\n"},
                runner.ios_device.device_pattern(),
            )
            self.assertEqual(
                kept, ["launch-4-start.txt", "launch-4-logcat.txt", "launch-4-logcat-g.txt"]
            )
            sizes = {name: len((pathlib.Path(directory) / name).read_bytes()) for name in kept}
        self.assertEqual(sizes["launch-4-logcat.txt"], runner.LAUNCH_LOGCAT_TAIL)
        self.assertEqual(sizes["launch-4-logcat-g.txt"], len("buffers\n"))


class FakeToolsEndWithTheirParent(unittest.TestCase):
    """A test the system ends (a timeout's SIGTERM, a SIGKILL) runs no cleanup,
    and the console or the tunnel its runner started would wait for ever: the
    fakes end when their parent does."""

    # A stand-in for the runner: it starts the fake as the runner does, says
    # its pid, and waits.
    PARENT = (
        "import subprocess, sys; "
        "child = subprocess.Popen([sys.executable, '-S', '-B', *sys.argv[1:]], "
        "stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); "
        "print(child.pid, flush=True); child.wait()"
    )

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.state = pathlib.Path(directory.name).resolve()
        patcher = mock.patch.dict(os.environ, {"FAKE_STATE": str(self.state)})
        patcher.start()
        self.addCleanup(patcher.stop)

    def end_of_the_parent(
        self,
        *arguments: str,
        started: str,
        ready: Callable[[], bool] = lambda: True,
        **environment: str,
    ) -> bool:
        """Whether the fake ends within a few seconds of the death of its
        parent, once it has `started` (a tool name its record shows) and
        `ready` says it waits."""
        parent = subprocess.Popen(
            [
                sys.executable,
                "-S",
                "-B",
                "-c",
                self.PARENT,
                str(HERE / "fake_device_tools.py"),
                *arguments,
            ],
            stdout=subprocess.PIPE,
            text=True,
            env={**os.environ, **environment},
        )
        assert parent.stdout is not None
        # Whatever the test does, neither process outlives it.
        self.addCleanup(parent.stdout.close)
        self.addCleanup(parent.wait)
        self.addCleanup(parent.kill)
        pid = int(parent.stdout.readline())
        self.addCleanup(self.end_process, pid)
        deadline = time.monotonic() + 10
        record = self.state / "commands.jsonl"
        while not (record.exists() and started in record.read_text() and ready()):
            self.assertLess(time.monotonic(), deadline, "the fake did not start")
            time.sleep(0.02)
        # A fake that ended on its own (a port that was taken) proves nothing.
        self.assertTrue(self.alive(pid), "the fake ended before its parent did")
        # What the system does to a test that is out of time.
        parent.kill()
        parent.wait(timeout=10)
        deadline = time.monotonic() + 10
        while self.alive(pid) and time.monotonic() < deadline:
            time.sleep(0.05)
        return not self.alive(pid)

    @staticmethod
    def alive(pid: int) -> bool:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        return True

    @classmethod
    def end_process(cls, pid: int) -> None:
        """Ends the process of a pid this test recorded, once."""
        with contextlib.suppress(ProcessLookupError):
            os.kill(pid, signal.SIGKILL)

    def test_reserve_port_skips_a_port_held_by_another_caller(self) -> None:
        with tempfile.TemporaryDirectory(prefix="reserve-port-test-") as tmp:
            fake_sock = mock.MagicMock()
            fake_sock.__enter__.return_value = fake_sock
            fake_sock.connect_ex.return_value = 1
            with (
                mock.patch.object(tempfile, "gettempdir", return_value=tmp),
                mock.patch.object(socket, "socket", return_value=fake_sock),
                mock.patch.object(random, "randrange", side_effect=[39123, 39123, 39124]),
            ):
                with reserve_port() as first:
                    self.assertEqual(first, 39123)
                    with reserve_port() as second:
                        self.assertEqual(second, 39124)
            lock_dir = pathlib.Path(tmp) / "uml-andarium-runner-ports"
            self.assertFalse((lock_dir / "39123.lock").exists())
            self.assertFalse((lock_dir / "39124.lock").exists())

    def test_a_tunnel_ends_when_its_parent_does(self) -> None:
        with reserve_port() as port:

            def listening() -> bool:
                # The tunnel records its command before it binds the port.
                try:
                    socket.create_connection(("127.0.0.1", port), timeout=1).close()
                except OSError:
                    return False
                return True

            self.assertTrue(
                self.end_of_the_parent(
                    "iproxy", "-u", DEVICE, f"{port}:{port}", started="iproxy", ready=listening
                )
            )

    def test_a_fake_whose_parent_was_gone_before_it_started_ends_too(self) -> None:
        # The stand-in parent ends at once; its shell starts the fake half a
        # second later, so that the fake's parent is init when it reads it.
        with reserve_port() as port:
            parent = subprocess.run(
                [
                    sys.executable,
                    "-S",
                    "-B",
                    "-c",
                    "import subprocess, sys; "
                    "child = subprocess.Popen(['/bin/sh', '-c', 'sleep 0.5; exec \"$0\" \"$@\"', "
                    "sys.executable, '-S', '-B', *sys.argv[1:]], stdin=subprocess.DEVNULL, "
                    "stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); print(child.pid)",
                    str(HERE / "fake_device_tools.py"),
                    "iproxy",
                    "-u",
                    DEVICE,
                    f"{port}:{port}",
                ],
                stdout=subprocess.PIPE,
                text=True,
                timeout=30,
                check=True,
            )
            pid = int(parent.stdout)
            self.addCleanup(self.end_process, pid)
            record = self.state / "commands.jsonl"
            deadline = time.monotonic() + 10
            while not (record.exists() and "iproxy" in record.read_text()):
                self.assertLess(time.monotonic(), deadline, "the fake did not start")
                time.sleep(0.02)
            deadline = time.monotonic() + 10
            while self.alive(pid) and time.monotonic() < deadline:
                time.sleep(0.05)
            self.assertFalse(self.alive(pid))

    def test_a_console_ends_when_its_parent_does(self) -> None:
        self.assertTrue(
            self.end_of_the_parent(
                "xcrun", "devicectl", "device", "process", "launch", started="launch"
            )
        )

    def test_a_console_that_stays_silent_ends_when_its_parent_does(self) -> None:
        (self.state / "poweroff").write_text("")
        self.assertTrue(
            self.end_of_the_parent(
                "xcrun",
                "devicectl",
                "device",
                "process",
                "launch",
                started="launch",
                FAKE_CONSOLE="silent",
            )
        )

    def test_a_console_that_refuses_ends_when_its_parent_does(self) -> None:
        self.assertTrue(
            self.end_of_the_parent(
                "xcrun",
                "devicectl",
                "device",
                "process",
                "launch",
                started="launch",
                FAKE_GUEST_REFUSAL="refused",
            )
        )


if __name__ == "__main__":
    automation_shards.main()
