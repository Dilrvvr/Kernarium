#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The boot-home runner without a guest: its readings of the event log and of `ps`, and the judgement of its steps.

run_android_boot_home.py boots a release on a fresh data disk and reads what the guest's event log, `ps`, properties
and log say about the 32-bit zygote. Here the readings run on text of the shapes the
guest prints, and the two steps that judge a boot run against a scripted guest that differs from the good one a
single way at a time.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import importlib.util
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

TESTS = Path(__file__).resolve().parents[2]
SCRIPT = TESTS / "integration/android/run_android_boot_home.py"
SPEC = importlib.util.spec_from_file_location("run_android_boot_home", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)

RELRO_ERROR = "     9.005   866   866 E WebViewLibraryLoader: can't create relro file; address space not reserved\n"
RELRO_FAILED = "     9.054   866   866 E WebViewLibraryLoader: failed to create relro file\n"
RELRO_VERBOSE = "     8.745   867   867 V WebViewLibraryLoader: RelroFileCreator (64bit = true), package: com.android.webview\n"


class FakeGuest:
    """The part of the runner's Guest that the two steps use, scripted."""

    def __init__(
        self,
        *,
        events: str = "",
        properties: dict[str, str] | None = None,
        zygotes: list[str] | None = None,
        log: str = "",
        ps_text: str = "",
    ) -> None:
        self.ps_text = ps_text
        self.connects = 0
        self._events = events
        self._properties = {
            "sys.zygote_secondary.on_demand": "1",
            "init.svc.zygote_secondary": "stopped",
            **(properties or {}),
        }
        self._zygotes = ["zygote64"] if zygotes is None else zygotes
        self._log = log
        self.boots = ["boot-1"]
        self.system_servers = ["604"]
        self.sent: list[tuple[str, ...]] = []
        #: The replies of `stat` on the 32-bit relro file, one per call; the last one repeats.
        self.stat_replies = [done("2961408\n")]

    def boot_id(self) -> str:
        return self.boots[0]

    def shell(self, command: str, timeout: int = 0) -> str:
        if command.startswith("ps -A"):
            return self.ps_text
        return self.system_servers[0] + "\n" if command.startswith("pidof system_server") else ""

    def connect(self) -> None:
        self.connects += 1

    def prop(self, name: str) -> str:
        return self._properties.get(name, "")

    def events(self) -> str:
        return self._events

    def log_text(self) -> str:
        return self._log

    def processes(self) -> list[str]:
        return self._zygotes

    def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
        self.sent.append(arguments)
        return self.stat_replies.pop(0) if len(self.stat_replies) > 1 else self.stat_replies[0]


class ReadingTests(unittest.TestCase):
    def test_the_relro_errors_are_the_loaders_error_lines_and_not_its_verbose_ones(self) -> None:
        self.assertTrue(runner.RELRO_ERRORS.search(RELRO_ERROR))
        self.assertTrue(runner.RELRO_ERRORS.search(RELRO_FAILED))
        self.assertTrue(
            runner.RELRO_ERRORS.search(
                "W WebViewUpdateServiceImpl2: Timed out waiting for relro creation, relros started 2"
            )
        )
        self.assertFalse(runner.RELRO_ERRORS.search(RELRO_VERBOSE))

    def test_an_illegal_instruction_is_found_in_either_of_its_spellings(self) -> None:
        self.assertTrue(
            runner.ILLEGAL.search("F libc: Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC)")
        )
        self.assertTrue(runner.ILLEGAL.search("kernel: Illegal instruction"))
        self.assertFalse(
            runner.ILLEGAL.search("I ActivityManager: Start proc 866:WebViewLoader-arm64-v8a")
        )


class NoSecondaryZygoteTests(unittest.TestCase):
    def test_the_good_boot_passes(self) -> None:
        self.assertIn(
            "only zygote64 runs", runner.no_secondary_zygote(FakeGuest(log=RELRO_VERBOSE))
        )

    def test_each_deviation_fails_by_itself(self) -> None:
        cases = {
            "init does not hold": FakeGuest(properties={"sys.zygote_secondary.on_demand": ""}),
            "is running": FakeGuest(properties={"init.svc.zygote_secondary": "running"}),
            "not the 64-bit one alone": FakeGuest(zygotes=["zygote", "zygote64"]),
            "WebView relro errors": FakeGuest(log=RELRO_ERROR + RELRO_FAILED),
            "32-bit WebView relro process": FakeGuest(
                log="I ActivityManager: Start proc 866:WebViewLoader-armeabi-v7a/1037 for"
            ),
            "illegal instruction": FakeGuest(
                log="F libc: Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC)"
            ),
        }
        for what, guest in cases.items():
            with self.subTest(what=what), self.assertRaisesRegex(runner.Failure, what):
                runner.no_secondary_zygote(guest)


PS_BOOTED = (
    "  PID  PPID NAME\n"
    "  431     1 zygote64\n"
    " 1618   431 zygote64\n"
    " 1700   431 webview_zygote\n"
    "  900     1 system_server_like\n"
)


class LateInstallTests(unittest.TestCase):
    def good_guest(self) -> FakeGuest:
        return FakeGuest()

    def run_late(
        self, guest: FakeGuest, *, spawn_secondary: bool = True, restart: bool = False
    ) -> str:
        def install() -> float:
            return 0.7

        def launch() -> str:
            if spawn_secondary:
                guest._zygotes = ["zygote", "zygote64"]
            if restart:
                guest.system_servers[0] = "2222"
            return "pointer_bytes=4"

        return runner.late_launch(guest, install, launch)

    def test_the_zygote_listing_counts_init_children_only(self) -> None:
        self.assertEqual(runner.zygotes_of(PS_BOOTED), ["zygote64"])
        self.assertEqual(
            runner.zygotes_of(PS_BOOTED + "  436     1 zygote\n"), ["zygote", "zygote64"]
        )
        self.assertEqual(runner.zygotes_of(""), [])

    def test_a_late_install_that_starts_the_secondary_without_a_restart_passes(self) -> None:
        self.assertIn("no restart of Android", self.run_late(self.good_guest()))

    def test_a_secondary_that_ran_before_the_install_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "not the 64-bit one alone|before the install"):
            self.run_late(FakeGuest(zygotes=["zygote", "zygote64"]))

    def test_a_launch_that_needs_a_restart_of_android_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "Android restarted"):
            self.run_late(self.good_guest(), restart=True)

    def test_a_launch_that_leaves_no_secondary_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "32-bit zygote is not running"):
            self.run_late(self.good_guest(), spawn_secondary=False)


BOOT_LOG = "   16.100   604   604 I SystemServiceManager: Starting phase 1000\n"
BOOT_EVENTS = (
    "   15.900   604   604 I ssm_user_unlocking: 0\n"
    "   16.050   604   604 I boot_progress_enable_screen: 16050\n"
    "   16.200   604   604 I ssm_user_unlocked: 0\n"
)


def done(output: str = "", returncode: int = 0) -> subprocess.CompletedProcess:
    return subprocess.CompletedProcess([], returncode, stdout=output)


class BootCompletesOnceTests(unittest.TestCase):
    def test_one_phase_one_unlock_one_screen_passes(self) -> None:
        self.assertIn(
            "once", runner.boot_completes_once(FakeGuest(events=BOOT_EVENTS, log=BOOT_LOG))
        )

    def test_each_deviation_fails_by_itself(self) -> None:
        cases = {
            "2 lines of boot phase 1000": FakeGuest(events=BOOT_EVENTS, log=BOOT_LOG * 2),
            "0 lines of boot phase 1000": FakeGuest(events=BOOT_EVENTS, log=""),
            "boot phase errors": FakeGuest(
                events=BOOT_EVENTS,
                log=BOOT_LOG + "E AndroidRuntime: Next phase must be larger than previous\n",
            ),
            "unlocking 2 times": FakeGuest(
                events=BOOT_EVENTS + "   17.0   604   604 I ssm_user_unlocking: 0\n", log=BOOT_LOG
            ),
            "unlocked 0 times": FakeGuest(
                events=BOOT_EVENTS.replace("ssm_user_unlocked", "ssm_user_other"), log=BOOT_LOG
            ),
            "enabled 2 times": FakeGuest(
                events=BOOT_EVENTS + "   17.0   604   604 I boot_progress_enable_screen: 17000\n",
                log=BOOT_LOG,
            ),
        }
        for what, guest in cases.items():
            with self.subTest(what=what), self.assertRaisesRegex(runner.Failure, what):
                runner.boot_completes_once(guest)


class SecondaryStateTests(unittest.TestCase):
    def test_a_secondary_that_init_is_restarting_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "init.svc.zygote_secondary is restarting"):
            runner.no_secondary_zygote(
                FakeGuest(properties={"init.svc.zygote_secondary": "restarting"})
            )

    def test_a_start_request_at_a_boot_with_no_package_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "start of the secondary zygote was requested"):
            runner.no_secondary_zygote(FakeGuest(properties={"sys.zygote_secondary.start": "1"}))

    def test_a_property_init_never_set_passes(self) -> None:
        self.assertIn(
            "stopped",
            runner.no_secondary_zygote(FakeGuest(properties={"init.svc.zygote_secondary": ""})),
        )


def log_line(stamp: float, tag: str, message: str, *, pid: int = 604, level: str = "I") -> str:
    """One line of `logcat -v monotonic`, with the tag padded as the tool pads it."""
    return f"{stamp:10.3f} {pid:5d} {pid:5d} {level} {tag}: {message}\n"


def late_start_log(*, fork: float, request: float = 101.2, ended: float | None) -> str:
    """The lines a late start of the 32-bit zygote and a 64-bit cold start beside it leave, out of order as the
    buffers may give them."""
    lines = [
        log_line(100.0, "ZygoteProcess", "Starting the secondary zygote"),
        log_line(100.5, "Zygote  ", "begin preload", pid=2044, level="D"),
        log_line(
            fork,
            "ActivityManager",
            "Start proc 2101:com.android.settings/1000 for next-top-activity "
            "{com.android.settings/com.android.settings.Settings}",
        ),
        log_line(
            request,
            "ActivityTaskManager",
            "START u0 {flg=0x10000000 cmp=com.android.settings/.Settings} with LAUNCH_MULTIPLE "
            "from uid 2000 result code=0",
        ),
    ]
    if ended is not None:
        lines.append(log_line(ended, "Zygote  ", "end preload", pid=2044, level="D"))
    return "".join(lines)


class LateStartTimingTests(unittest.TestCase):
    def test_a_settled_launch_over_its_limit_fails_and_one_under_it_passes(self) -> None:
        guest = FakeGuest()

        def launch() -> str:
            guest._zygotes = ["zygote", "zygote64"]
            return "pointer_bytes=4"

        with mock.patch.object(runner.time, "sleep") as sleep:
            note = runner.late_launch(guest, lambda: 0.5, launch, settle=5, limit=60)
            sleep.assert_called_with(5)
        self.assertIn("first launch", note)
        guest._zygotes = ["zygote64"]
        with (
            mock.patch.object(runner.time, "sleep"),
            self.assertRaisesRegex(runner.Failure, "first launch took"),
        ):
            runner.late_launch(guest, lambda: 0.5, launch, settle=5, limit=-1)

    def test_the_cold_start_reads_the_systems_total_time(self) -> None:
        guest = FakeGuest()
        with mock.patch.object(
            guest,
            "adb_run",
            create=True,
            side_effect=[done(), done("Status: ok\nTotalTime: 812\nWaitTime: 830\nComplete\n")],
        ):
            self.assertAlmostEqual(runner.cold_start_seconds(guest), 0.812)

    def test_a_cold_start_that_fails_names_what_the_system_said(self) -> None:
        guest = FakeGuest()
        with mock.patch.object(
            guest, "adb_run", create=True, side_effect=[done(), done("Error type 3")]
        ):
            with self.assertRaisesRegex(runner.Failure, "a 64-bit cold start said: Error type 3"):
                runner.cold_start_seconds(guest)

    def run_beside(
        self, *logs: str, seconds: float = 1.0, clock: list[float] | None = None
    ) -> tuple[str, mock.Mock]:
        """cold_start_beside_late_start against a guest whose log reads as `logs`, one per attempt; the note and
        the reset between the attempts."""
        guest = FakeGuest()
        apps = runner.Apps(Path("a.apk"), Path("d.apk"), Path("w.apk"))
        reads = iter(logs)
        last = [logs[0]]

        def read() -> str:
            last[0] = next(reads, last[0])
            return last[0]

        ticks = iter(clock or [])
        ticks_end = clock[-1] if clock else 0.0
        with (
            mock.patch.object(guest, "log_text", read),
            mock.patch.object(runner, "cold_start_seconds", return_value=seconds),
            mock.patch.object(runner, "install_package", return_value=1.0),
            mock.patch.object(runner, "reset_without_secondary", return_value="") as reset,
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(
                runner.time, "monotonic", lambda: next(ticks, ticks_end) if clock else 0.0
            ),
            mock.patch.object(runner.getdents, "run_probe", return_value="pointer_bytes=4"),
        ):
            return runner.cold_start_beside_late_start(guest, apps, 60), reset

    def test_a_cold_start_that_forks_before_the_preload_ends_passes_however_long_it_took(
        self,
    ) -> None:
        note, reset = self.run_beside(late_start_log(fork=101.5, ended=104.0), seconds=19.0)
        self.assertIn("forked 2.50 s before the secondary zygote's preload ended", note)
        reset.assert_not_called()

    def test_a_cold_start_that_waits_for_the_late_start_fails_however_quick_it_was(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "forked 0.01 s after it"):
            self.run_beside(late_start_log(fork=104.01, ended=104.0), seconds=0.6)

    def test_a_miss_is_tried_again_on_a_new_boot(self) -> None:
        note, reset = self.run_beside(
            late_start_log(request=104.5, fork=104.7, ended=104.0),
            late_start_log(fork=101.5, ended=104.0),
        )
        self.assertIn("attempt 2", note)
        reset.assert_called_once()

    def test_a_cold_start_never_asked_for_during_the_preload_fails_after_the_attempts(
        self,
    ) -> None:
        with self.assertRaisesRegex(runner.Failure, "asked for after the preload ended"):
            self.run_beside(late_start_log(request=104.5, fork=104.7, ended=104.0))

    def test_no_late_start_in_the_log_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "did not start the secondary zygote"):
            self.run_beside(
                log_line(100.0, "ActivityManager", "Start proc 1:com.android.settings/1000"),
                clock=[0.0, 1000.0],
            )

    def test_a_preload_that_never_ends_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "preload did not end"):
            self.run_beside(late_start_log(fork=101.5, ended=None), clock=[0.0, 1000.0])

    def test_the_end_of_another_processs_preload_does_not_end_the_late_start(self) -> None:
        log = late_start_log(fork=101.5, ended=104.0)
        other = log_line(101.0, "Zygote  ", "end preload", pid=999, level="D")
        stamps = runner.late_start(log + other, "com.android.settings")
        self.assertEqual(stamps.ended, 104.0)


PS_APP = (
    "  PID  PPID NAME\n"
    "  431     1 zygote64\n"
    "  436     1 zygote\n"
    " 2100   436 org.example.andarium.getdentsprobe\n"
    " 2200   431 com.android.settings\n"
)


class ProcessParentTests(unittest.TestCase):
    def test_a_32_bit_application_descends_from_the_secondary_zygote(self) -> None:
        self.assertEqual(
            runner.process_parent(FakeGuest(ps_text=PS_APP), "org.example.andarium.getdentsprobe"),
            ("2100", "zygote"),
        )
        self.assertEqual(
            runner.process_parent(FakeGuest(ps_text=PS_APP), "com.android.settings"),
            ("2200", "zygote64"),
        )

    def test_a_package_with_no_process_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "no process of"):
            runner.process_parent(FakeGuest(ps_text=PS_APP), "org.example.none")


class LateRelroTests(unittest.TestCase):
    ABSENT = (
        "stat: '/data/misc/shared_relro/libwebviewchromium32.relro': No such file or directory\n"
    )

    def run_relro(self, replies: list[subprocess.CompletedProcess], log: str = "") -> str:
        guest = FakeGuest(log=log)
        guest.stat_replies = replies
        with mock.patch.object(runner.time, "sleep"):
            return runner.late_relro_ran(guest)

    def test_a_relro_file_with_no_error_passes(self) -> None:
        self.assertIn("2961408 bytes", self.run_relro([done("2961408\n")]))

    def test_the_file_is_stat_ed_by_name_and_not_counted_from_the_log(self) -> None:
        guest = FakeGuest(
            log="I ActivityManager: Start proc 866:WebViewLoader-armeabi-v7a/1037 for service"
        )
        guest.stat_replies = [done(self.ABSENT, 1)]
        with (
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(runner.time, "monotonic", side_effect=[0.0, 1.0, 100.0]),
            self.assertRaisesRegex(runner.Failure, "no 32-bit WebView relro file"),
        ):
            runner.late_relro_ran(guest)
        self.assertEqual(guest.sent[0], ("shell", f"stat -c %s {runner.RELRO_FILE_32}"))

    def test_a_file_that_appears_while_polling_passes(self) -> None:
        self.assertIn(
            "1024 bytes",
            self.run_relro([done(self.ABSENT, 1), done(self.ABSENT, 1), done("1024\n")]),
        )

    def test_an_empty_file_does_not_count(self) -> None:
        guest = FakeGuest()
        guest.stat_replies = [done("0\n")]
        with (
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(runner.time, "monotonic", side_effect=[0.0, 1.0, 100.0]),
            self.assertRaisesRegex(runner.Failure, "no 32-bit WebView relro file"),
        ):
            runner.late_relro_ran(guest)

    def test_a_stat_that_failed_for_another_reason_is_not_an_absent_file(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "could not stat"):
            self.run_relro(
                [
                    done(
                        "stat: '/data/misc/shared_relro/libwebviewchromium32.relro': Permission denied\n",
                        1,
                    )
                ]
            )
        with self.assertRaisesRegex(runner.Failure, "could not stat"):
            self.run_relro([done("error: no devices/emulators found\n", 1)])

    def test_a_relro_error_fails_even_with_the_file(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "relro errors after the late start"):
            self.run_relro(
                [done("2961408\n")], log="Start proc WebViewLoader-armeabi-v7a\n" + RELRO_FAILED
            )


class FrameworkRestartTests(unittest.TestCase):
    def run_after_restart(self, state: str, *, zygotes: list[str]) -> str:
        guest = FakeGuest(properties={"init.svc.zygote_secondary": state}, zygotes=zygotes)
        apps = runner.Apps(Path("a.apk"), Path("d.apk"), Path("w.apk"))
        with (
            mock.patch.object(runner, "reset_without_secondary", return_value=""),
            mock.patch.object(runner, "framework_restart", return_value="system_server restarted"),
            mock.patch.object(runner, "install_package", return_value=1.0),
            mock.patch.object(runner.getdents, "run_probe", return_value="pointer_bytes=4"),
        ):
            return runner.after_restart_without_package(guest, apps, 60)

    def test_a_secondary_that_runs_after_the_restart_is_reported_and_may_stay(self) -> None:
        self.assertIn(
            "runs after the restart",
            self.run_after_restart("running", zygotes=["zygote", "zygote64"]),
        )

    def test_a_secondary_that_stays_stopped_is_reported_too(self) -> None:
        self.assertIn(
            "does not run after the restart",
            self.run_after_restart("stopped", zygotes=["zygote", "zygote64"]),
        )

    def test_a_secondary_that_init_is_restarting_fails(self) -> None:
        with self.assertRaisesRegex(runner.Failure, "is restarting after the restart"):
            self.run_after_restart("restarting", zygotes=["zygote64"])

    def test_a_launch_that_leaves_no_secondary_fails(self) -> None:
        with self.assertRaisesRegex(
            runner.Failure, "32-bit zygote is not running after the launch"
        ):
            self.run_after_restart("stopped", zygotes=["zygote64"])


class FrameworkRestartWaitTests(unittest.TestCase):
    """The wait for the new system_server ends when user 0 is unlocked, though sys.boot_completed still reads 1."""

    class Guest:
        adb = "adb"
        serial = "127.0.0.1:21100"

        def __init__(self, states: list[str]) -> None:
            self.states = states
            self.polls = 0

        def shell(self, command: str, timeout: float = 0) -> str:
            return "604\n"

        def alive(self) -> None:
            pass

        def connect(self) -> None:
            pass

        def processes(self) -> list[str]:
            return ["zygote", "zygote64"]

        def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
            command = arguments[-1]
            if command == "stop":
                return done("Must be root\n", 1)
            if command == "pidof system_server":
                return done("2486\n")
            if command == "getprop sys.boot_completed":
                return done("1\n")
            self.polls += 1
            return done(self.states.pop(0) if len(self.states) > 1 else self.states[0])

    def test_the_wait_ends_when_the_user_is_unlocked(self) -> None:
        guest = self.Guest(
            [
                "BOOTING\n",
                "Can't find service: activity\n",
                "RUNNING_LOCKED\n",
                "RUNNING_UNLOCKED\n",
            ]
        )
        with mock.patch.object(runner.time, "sleep"), mock.patch.object(runner.subprocess, "Popen"):
            note = runner.framework_restart(guest, 600)
        self.assertEqual(guest.polls, 4)
        self.assertIn("604 -> 2486", note)

    def test_a_system_server_that_never_unlocks_the_user_fails_at_the_deadline(self) -> None:
        guest = self.Guest(["BOOTING\n"])
        clock = iter([0.0, 1.0, 2.0, 3.0, 1000.0, 1001.0])
        with (
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(runner.subprocess, "Popen"),
            mock.patch.object(runner.time, "monotonic", lambda: next(clock)),
            self.assertRaisesRegex(runner.Failure, "did not come back"),
        ):
            runner.framework_restart(guest, 600)
        self.assertGreaterEqual(guest.polls, 2)


class RebootTransportTests(unittest.TestCase):
    """A real reboot drops the adb transport: the runner connects it again while it waits."""

    class Guest:
        def __init__(self) -> None:
            self.connects = 0
            self.process = None
            self.log = Path("launcher.log")
            self.replies = [done(""), done(""), done("boot-2\n"), done("1\n")]
            self.sent: list[tuple[str, ...]] = []

        def boot_id(self) -> str:
            return "boot-1"

        def alive(self) -> None:
            pass

        def connect(self) -> None:
            self.connects += 1

        def adb_run(self, *arguments: str, timeout: float = 0) -> subprocess.CompletedProcess:
            self.sent.append(arguments)
            if arguments[0] == "reboot":
                return done("")
            return self.replies.pop(0) if self.replies else done("boot-2\n")

    def test_the_transport_is_connected_again_until_the_new_boot_answers(self) -> None:
        guest = self.Guest()
        with mock.patch.object(runner.time, "sleep"):
            runner.reboot(guest, 600)
        self.assertGreaterEqual(guest.connects, 2)

    def test_an_adb_error_with_a_failed_exit_is_not_a_new_boot_id(self) -> None:
        guest = self.Guest()
        guest.replies = [
            done("error: closed\n", 1),
            done("error: closed\n", 1),
            done("boot-2\n"),
            done("1\n"),
        ]
        with mock.patch.object(runner.time, "sleep"):
            runner.reboot(guest, 600)
        shells = [a for a in guest.sent if a[0] == "shell"]
        self.assertEqual(len(shells), 4)

    def test_a_guest_that_never_boots_again_fails_at_the_deadline(self) -> None:
        guest = self.Guest()
        guest.replies = []
        guest.adb_run = lambda *arguments, timeout=0: done(
            "boot-1\n" if arguments[0] == "shell" else ""
        )  # type: ignore
        clock = iter([0.0, 1.0, 2.0, 1000.0, 1001.0])
        guest.process = mock.Mock()
        with (
            mock.patch.object(runner.time, "sleep"),
            mock.patch.object(runner.time, "monotonic", lambda: next(clock)),
            mock.patch.object(runner, "sample_launcher") as sample,
            self.assertRaisesRegex(runner.Failure, "did not boot again"),
        ):
            runner.reboot(guest, 600)
        sample.assert_called_once_with(guest.process, guest.log.with_suffix(".sample.txt"))


class RegistrationTests(unittest.TestCase):
    def test_the_runner_and_its_tooling_test_are_registered(self) -> None:
        integration = (TESTS / "integration/android/CMakeLists.txt").read_text()
        self.assertIn("NAME android-boot-home", integration)
        self.assertIn("UML_ANDROID_BOOT_HOME_RELEASE", integration)
        self.assertIn("run_android_boot_home.py", integration)
        tooling = (TESTS / "tooling/android/ToolingTests.cmake").read_text()
        self.assertIn("NAME android17-boot-home-runner", tooling)
        self.assertIn("test_boot_home_runner.py", tooling)


if __name__ == "__main__":
    unittest.main()
