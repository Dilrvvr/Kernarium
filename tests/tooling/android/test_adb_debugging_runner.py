#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The adb debugging runner's reading of persist.sys.usb.config and of `adb root`.

A fresh data partition of a user build holds `none`, which init's property
service writes into an empty value at boot, and a debugging toggle leaves the
empty string that AdbService writes. Both mean off, by adbd's rule: `adb` is
not one of the comma-separated functions.

`adb root` on a user build is answered as AOSP answers it. The runner requires
that answer, and the adb route's series (p0011) is checked to test the build
before it asks LineageOS's adb_root service.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import importlib.util
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

SCRIPT = Path(__file__).resolve().parents[2] / "integration/android/run_android_adb_debugging.py"
ADB_SERIES = (
    Path(__file__).resolve().parents[3] / "android/lineage-24/patches/projects/p0011/series"
)
SPEC = importlib.util.spec_from_file_location("run_android_adb_debugging", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(runner)


class FakeDevice:
    def __init__(
        self,
        usb_config: str,
        adb_enabled: str = "0",
        developer: str = "null",
        adbd: str = "running",
    ) -> None:
        self.properties = {runner.USB_CONFIG: usb_config, "init.svc.adbd": adbd}
        self.settings = {"adb_enabled": adb_enabled, "development_settings_enabled": developer}

    def getprop(self, name: str) -> str:
        return self.properties[name]

    def setting(self, name: str) -> str:
        return self.settings[name]


class UsbDebuggingRecordedTests(unittest.TestCase):
    def test_adb_is_a_comma_separated_function(self) -> None:
        recorded = {
            "": False,
            "none": False,
            "mtp": False,
            "adbx": False,
            "xadb": False,
            "adb": True,
            "adb,mtp": True,
            "mtp,adb": True,
            "none,adb": True,
        }
        for value, expected in recorded.items():
            with self.subTest(value=value):
                self.assertEqual(runner.usb_debugging_recorded(value), expected)


class FreshPartitionTests(unittest.TestCase):
    def test_empty_and_none_are_a_fresh_user_build(self) -> None:
        for value in ("", "none"):
            with self.subTest(value=value):
                runner.check_fresh(FakeDevice(value))

    def test_adb_on_a_fresh_partition_fails(self) -> None:
        for value in ("adb", "mtp,adb"):
            with self.subTest(value=value), self.assertRaises(runner.Failure) as raised:
                runner.check_fresh(FakeDevice(value))
            self.assertIn(value, str(raised.exception))

    def test_the_other_fresh_state_checks_still_fail(self) -> None:
        for device in (
            FakeDevice("none", adb_enabled="1"),
            FakeDevice("none", developer="1"),
            FakeDevice("none", adbd="stopped"),
        ):
            with self.assertRaises(runner.Failure):
                runner.check_fresh(device)


class RootDevice:
    """A guest as `check_root_refused` sees it: `adb root`'s answer and what follows it."""

    serial = "127.0.0.1:1"

    def __init__(
        self,
        answer: str = "adbd cannot run as root in production builds",
        *,
        debuggable: str = "0",
        hang: bool = False,
        state: str = "device",
        uid: str = "2000",
        pids: tuple[str, str] = ("500", "500"),
    ) -> None:
        self.answer, self.debuggable, self.hang, self.state, self.uid = (
            answer,
            debuggable,
            hang,
            state,
            uid,
        )
        self.pids = list(pids)

    def getprop(self, name: str) -> str:
        return {"ro.debuggable": self.debuggable, "ro.build.type": "user"}[name]

    def run(self, *arguments: str, timeout: int = 30):
        assert arguments[-1] == "root"
        if self.hang:
            raise runner.subprocess.TimeoutExpired(arguments, timeout)
        return runner.subprocess.CompletedProcess(arguments, 1, stdout=self.answer + "\n")

    def devices_line(self) -> str:
        return self.state

    def shell(self, command: str) -> str:
        assert command == "id -u"
        return self.uid

    def adbd_pid(self) -> str:
        return self.pids.pop(0)


class RootRefusedTests(unittest.TestCase):
    def test_the_production_build_refusal_that_keeps_the_connection_passes(self) -> None:
        runner.check_root_refused(RootDevice("adbd cannot run as root in production builds"))

    def test_another_answer_fails_and_the_failure_names_it(self) -> None:
        # LineageOS's message for a switch that is off points at a Settings page a user build lacks.
        for answer in (
            "ADB Root access is disabled by system setting - "
            "enable in Settings -> System -> Developer options",
            "",
        ):
            with self.subTest(answer=answer), self.assertRaises(runner.Failure) as raised:
                runner.check_root_refused(RootDevice(answer))
            self.assertIn(runner.ROOT_REFUSAL_LINE, str(raised.exception))
            self.assertIn(answer, str(raised.exception))

    def test_an_announced_restart_that_never_comes_fails(self) -> None:
        for device in (RootDevice("restarting adbd as root"), RootDevice(hang=True)):
            with self.assertRaises(runner.Failure) as raised:
                runner.check_root_refused(device)
            self.assertIn("root", str(raised.exception))

    def test_a_lost_connection_or_a_changed_adbd_fails(self) -> None:
        for device in (
            RootDevice(state="offline"),
            RootDevice(uid="0"),
            RootDevice(pids=("500", "501")),
        ):
            with self.assertRaises(runner.Failure):
                runner.check_root_refused(device)

    def test_a_debuggable_build_is_not_asked(self) -> None:
        runner.check_root_refused(RootDevice("restarting adbd as root", debuggable="1"))


FAKE_ADB = """\
#!/bin/sh
printf '%s\\n' "$ANDROID_ADB_SERVER_PORT|$ADB_USB|$ADB_MDNS|$ADB_SERVER_SOCKET|$*" >> "$FAKE_ADB_LOG"
"""


class PrivateServerTests(unittest.TestCase):
    """The key rule's one private adb server: never the shared one, always stopped."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.adb = self.root / "adb"
        self.adb.write_text(FAKE_ADB)
        self.adb.chmod(0o755)
        self.log = self.root / "adb.log"
        self.addCleanup(runner.PrivateServer.running.clear)

    def calls(self) -> list[list[str]]:
        if not self.log.exists():
            return []
        return [line.split("|") for line in self.log.read_text().splitlines()]

    def environment(self, **extra: str) -> dict[str, str]:
        return {"FAKE_ADB_LOG": str(self.log), "PATH": os.environ["PATH"], **extra}

    def test_the_shared_servers_port_is_refused(self) -> None:
        with self.assertRaises(ValueError):
            runner.PrivateServer(str(self.adb), runner.SHARED_SERVER_PORT, self.root / "key")
        self.assertEqual(runner.PrivateServer.running, [])

    def test_the_server_serves_no_usb_or_mdns_and_stop_names_its_port(self) -> None:
        with mock.patch.dict(
            os.environ,
            self.environment(ADB_SERVER_SOCKET="tcp:5037", ANDROID_ADB_SERVER_PORT="5037"),
        ):
            server = runner.PrivateServer(str(self.adb), 21050, self.root / "key")
            self.assertEqual(runner.PrivateServer.running, [server])
            server.stop()
        # ADB_SERVER_SOCKET would override the port, so the child never inherits it.
        self.assertEqual(self.calls(), [["21050", "0", "0", "", "kill-server"]])
        self.assertEqual(runner.PrivateServer.running, [])

    def test_stop_private_servers_stops_every_registered_server(self) -> None:
        with mock.patch.dict(os.environ, self.environment()):
            first = runner.PrivateServer(str(self.adb), 21050, self.root / "key")
            runner.PrivateServer(str(self.adb), 21051, self.root / "key")
            first.stop()
            runner.stop_private_servers()
        self.assertEqual([call[0] for call in self.calls()], ["21050", "21051"])
        self.assertEqual(runner.PrivateServer.running, [])

    def test_a_slot_holder_gets_a_free_port_inside_its_range(self) -> None:
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            probe.listen(1)
            taken = probe.getsockname()[1]
            base = taken - runner.slot_ports.SLOT_PORTS + 1
            # The top of the range is taken; the answer is below it, in the upper half.
            with mock.patch.dict(os.environ, {"GUEST_SLOT_PORT_BASE": str(base)}):
                port = runner.private_server_port()
        self.assertGreaterEqual(port, base + runner.slot_ports.PRIVATE_SERVER_FLOOR)
        self.assertLess(port, taken)

    def test_without_a_slot_any_free_port_does(self) -> None:
        with mock.patch.dict(os.environ):
            os.environ.pop("GUEST_SLOT_PORT_BASE", None)
            port = runner.private_server_port()
        self.assertNotEqual(port, runner.SHARED_SERVER_PORT)
        self.assertTrue(runner.port_is_free(port))

    def test_a_termination_signal_still_stops_the_server(self) -> None:
        driver = self.root / "driver.py"
        driver.write_text(
            "import signal, sys, time\n"
            f"sys.path.insert(0, {str(SCRIPT.parent)!r})\n"
            "import run_android_adb_debugging as runner\n"
            "for name in runner.TERMINATION_SIGNALS:\n"
            "    signal.signal(name, runner.terminate_on_signal)\n"
            f"runner.PrivateServer({str(self.adb)!r}, 21052, {str(self.root / 'key')!r})\n"
            "try:\n"
            "    print('ready', flush=True)\n"
            "    time.sleep(60)\n"
            "finally:\n"
            "    runner.ignore_termination()\n"
            "    runner.stop_private_servers()\n"
        )
        for number in (signal.SIGTERM, signal.SIGINT):
            with self.subTest(signal=number.name):
                self.log.unlink(missing_ok=True)
                child = subprocess.Popen(
                    [sys.executable, "-B", str(driver)],
                    stdout=subprocess.PIPE,
                    env={**os.environ, **self.environment()},
                    text=True,
                )
                try:
                    self.assertEqual(child.stdout.readline().strip(), "ready")
                    child.send_signal(number)
                    status = child.wait(timeout=30)
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait(timeout=10)
                    child.stdout.close()
                self.assertEqual(status, 128 + number)
                self.assertEqual([call[0] for call in self.calls()], ["21052"])
                self.assertEqual(self.calls()[0][-1], "kill-server")


class RootAnswerTopicTests(unittest.TestCase):
    """The adb route's topic that answers `adb root` on a build that is not debuggable.

    The answer is a string AOSP's adbd already holds, so the built binary cannot show the topic:
    the series does. After the topic, restart_root_service tests the build before LineageOS's
    part of it, which begins with the line below and looks up adbroot_service. LineageOS's own
    later test of the build, for a failed service call, stays as it is.
    """

    ANSWER = "adbd cannot run as root in production builds"
    LINEAGE_PART = "bool check_debuggable = true;"

    def topic_hunks(self) -> list[list[str]]:
        listed = [
            line.split("\t")[1]
            for line in (ADB_SERIES / "series.tsv").read_text().splitlines()
            if line.startswith("patch\t")
        ]
        patches = [
            name
            for name in listed
            if "diff --git a/daemon/restart_service.cpp " in (ADB_SERIES / name).read_text()
        ]
        self.assertEqual(len(patches), 1, f"restart_service.cpp is changed by {patches}")
        hunks: list[list[str]] = []
        for line in (ADB_SERIES / patches[0]).read_text().splitlines():
            if line.startswith("@@"):
                hunks.append([])
            elif hunks and line[:1] in (" ", "+", "-"):
                hunks[-1].append(line)
        return hunks

    def test_the_build_is_tested_before_lineage_asks_adbroot_service(self) -> None:
        after = [
            line[1:] for hunk in self.topic_hunks() for line in hunk if not line.startswith("-")
        ]
        answers = [index for index, line in enumerate(after) if self.ANSWER in line]
        parts = [index for index, line in enumerate(after) if self.LINEAGE_PART in line]
        self.assertEqual(len(answers), 1, "the production build answer is given once")
        self.assertEqual(len(parts), 1, "the hunks show where LineageOS's part begins")
        self.assertLess(answers[0], parts[0])

    def test_the_topic_only_adds_the_early_answer(self) -> None:
        lines = [line for hunk in self.topic_hunks() for line in hunk]
        added = [line for line in lines if line.startswith("+")]
        self.assertEqual([line for line in lines if line.startswith("-")], [])
        self.assertEqual(sum(self.ANSWER in line for line in added), 1, added)
        self.assertEqual(
            sum("!ANDROID_DEBUGGABLE && !__android_log_is_debuggable()" in line for line in added),
            1,
            added,
        )


class OwnedLauncherDeadlineTests(unittest.TestCase):
    def test_late_first_adb_stops_the_child_at_the_wrapper_deadline(self) -> None:
        self.check_launch(replacement_boot=False)

    def test_late_replacement_adb_samples_the_live_child_before_cleanup(self) -> None:
        self.check_launch(replacement_boot=True)

    def test_boot_just_inside_the_row_budget_passes(self) -> None:
        self.check_launch(replacement_boot=False, boot_within_budget=True)

    def test_a_launch_beside_a_stuck_emulator_exit_starts_nothing(self) -> None:
        support = runner.android_test_launcher
        stuck = [(4242, 1, "?E", "(uml-darwin-android17)")]
        # The refusal remembers the process id, and a real process may have it.
        self.addCleanup(support.guest.STUCK_EXIT_PIDS.clear)
        with (
            mock.patch.object(support.guest, "process_states", return_value=stuck),
            mock.patch.object(support.guest, "EXIT_STUCK_SECONDS", 0.2),
            mock.patch.object(support.boot_android.subprocess, "Popen") as started,
            mock.patch.object(support.boot_android, "parse_arguments") as parsed,
        ):
            with self.assertRaises(support.guest.EmulatorExitStuck):
                support.launch(["--instance", "unused"], Path("unused.log"), mock.Mock())
        started.assert_not_called()
        parsed.assert_not_called()

    def check_launch(self, replacement_boot: bool, *, boot_within_budget: bool = False) -> None:
        support = runner.android_test_launcher
        boot = support.boot_android
        now = 0

        def sleep(seconds):
            nonlocal now
            now += seconds

        def adb(command, **_):
            state = "device" if boot_within_budget or now >= 400 else "offline"
            return subprocess.CompletedProcess(command, 0, state)

        def plan(*_):
            if boot_within_budget:
                sleep(0.6)
            return mock.Mock(action="create")

        def sample(process, report):
            self.assertIsNone(process.poll())
            self.assertEqual(report, log.with_suffix(".sample.txt"))
            events.append("sample")

        def stop(process):
            self.assertIs(process, child)
            events.append("stop")

        clock = mock.Mock(monotonic=lambda: now, sleep=sleep)
        child = mock.Mock()
        child.poll.return_value = None
        events = []
        device = mock.Mock()
        device.getprop.side_effect = lambda _: "1" if now >= 899 else ""
        wait_booted = mock.Mock(
            side_effect=(lambda seconds, process: runner.wait_booted(device, seconds, process))
            if boot_within_budget
            else None
        )
        # What the host holds is not under test.
        processes = mock.patch.object(support.guest, "process_states", return_value=[])
        processes.start()
        self.addCleanup(processes.stop)
        with tempfile.TemporaryDirectory() as scratch:
            instance = Path(scratch) / "instance"
            log = Path(scratch) / "launcher.log"
            with (
                mock.patch.object(support, "time", clock),
                mock.patch.object(boot, "time", clock),
                mock.patch.object(runner, "time", clock),
                mock.patch.object(boot, "release_path"),
                mock.patch.object(boot.android_instance, "read_release"),
                mock.patch.object(boot.android_instance, "apply"),
                mock.patch.object(boot.android_instance, "booted") as booted,
                mock.patch.object(boot, "resolve_executable", return_value=Path("fake")),
                mock.patch.object(boot, "plan_start", side_effect=plan),
                mock.patch.object(boot, "data_capacity"),
                mock.patch.object(boot, "emulator_command", return_value=["fake"]),
                mock.patch.object(boot, "ensure_loopback_port_available"),
                mock.patch.object(
                    boot, "disconnect_adb", side_effect=lambda *_: events.append("disconnect")
                ),
                mock.patch.object(boot, "stop_guest", side_effect=stop),
                mock.patch.object(support, "sample_launcher", side_effect=sample),
                mock.patch.object(boot.subprocess, "Popen", return_value=child),
                mock.patch.object(boot.subprocess, "run", side_effect=adb),
            ):
                try:
                    support.launch(
                        ["--instance", str(instance)],
                        log,
                        wait_booted,
                        replacement_boot=replacement_boot,
                    )
                except boot.LauncherError as error:
                    if boot_within_budget:
                        raise
                    self.assertRegex(str(error), "ADB did not become ready within 300 seconds")
                else:
                    self.assertTrue(boot_within_budget, "expected first-ADB timeout")
            self.assertIn(f"Instance {instance}: create.", log.read_text())
        if boot_within_budget:
            self.assertAlmostEqual(now, 899.6)
            booted.assert_called_once()
            self.assertEqual(events, ["disconnect"])
            return
        self.assertEqual(now, 300)
        booted.assert_not_called()
        wait_booted.assert_not_called()
        self.assertEqual(
            events, ["disconnect", *(["sample"] if replacement_boot else []), "stop", "disconnect"]
        )


if __name__ == "__main__":
    unittest.main()
