#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Contract tests for the Android launch suite, without a guest.

A launch time is only as good as its end marker and the arithmetic around it:
the checked-in application manifest must parse, a launch must be timed from
the activity manager's START line to its marker by logcat's own timestamps
and never from a line older than the launch, CPU time
must convert from every `ps` spelling, thread priorities must be read from
`ps -M` (a napped emulator is several times slower), and a failed launch must stay out of
the medians while still being counted. Checked-in scenarios must parse, and a
scenario's values come only from its completion line after its steps ended.
Powering off must kill a launcher that ignores SIGTERM and its emulator too.
The guest defaults to 4 vCPUs. A run that asks for the translated libraries
(DARWIN_UML_AOT=1) fails when a start of its guest did not enter them, judged
by its own segment of the console and not an earlier run's.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import contextlib
import errno
import importlib.util
import io
import json
import os
import pathlib
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
from unittest import mock

SUITE = pathlib.Path(__file__).resolve().parents[2] / "perf" / "android_launch_suite.py"


def load_suite():
    spec = importlib.util.spec_from_file_location("android_launch_suite", SUITE)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    # Dataclasses resolve their annotations through sys.modules.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def check(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def test_manifest(suite) -> None:
    apps = suite.read_manifest(suite.MANIFEST)
    check(len(apps) >= 2, "the suite needs more than one application")
    for app in apps.values():
        check(app.package and "/" in app.component, f"{app.name}: component")
        check(app.limit > 0, f"{app.name}: limit")
    with tempfile.TemporaryDirectory() as directory:
        broken = pathlib.Path(directory) / "apps.tsv"
        broken.write_text("name\tcomponent\tdone\tlimit_seconds\nx\tno-slash\ty\t1\n")
        try:
            suite.read_manifest(broken)
        except ValueError:
            pass
        else:
            raise AssertionError("a component without an activity must be rejected")


def test_first_match(suite) -> None:
    pattern = re.compile(r"Scene loaded: \(Main\)")
    logcat = "\n".join(
        [
            "--------- beginning of main",
            "  1000.500  1234  1250 I Unity   : Scene loaded: (Main)",
            "  1002.250  1234  1250 I Unity   : Scene loaded: (Loading)",
            "  1003.125  1234  1250 I Unity   : Scene loaded: (Main)",
            "  1004.000  1234  1250 I Unity   : Scene loaded: (Main)",
        ]
    )
    check(
        suite.first_match(logcat, pattern, 1001.0) == 1003.125,
        "a marker older than the launch was taken",
    )
    check(suite.first_match(logcat, pattern, 1005.0) is None, "a missing marker must not match")


def test_launch_seconds(suite) -> None:
    app = suite.read_manifest(suite.MANIFEST)["settings"]
    start = (
        "  1790365599.999   544  1609 I ActivityTaskManager: START u0 "
        "{flg=0x10000000 xflg=0x5 cmp=com.android.settings/.Settings} "
        "with LAUNCH_MULTIPLE from uid 2000 (com.android.shell) result code=0"
    )
    shown = (
        "  1790365602.570   544   569 I ActivityTaskManager: Displayed "
        "com.android.settings/.Settings for user 0: +2s633ms"
    )
    stale = (
        "  1790365590.000   544   569 I ActivityTaskManager: Displayed "
        "com.android.settings/.Settings for user 0: +1s000ms"
    )
    check(
        suite.launch_seconds("\n".join([stale, start, shown]), app) == 2.571,
        "a launch is timed from its START line to the next marker",
    )
    check(
        suite.launch_seconds(shown, app) is None,
        "a marker without its START line must not be timed",
    )
    check(
        suite.launch_seconds("\n".join([start, stale]), app) is None,
        "a marker older than its START line must not be timed",
    )


def test_cpu_seconds(suite) -> None:
    check(suite.cpu_seconds("0:01.50\n") == 1.5, "mm:ss")
    check(suite.cpu_seconds("2:03:04.25") == 7384.25, "hh:mm:ss")
    check(suite.cpu_seconds("1-00:00:01.00") == 86401.0, "dd-hh:mm:ss")


def test_thread_priorities(suite) -> None:
    ps_threads = "\n".join(
        [
            "USER    PID   TT   %CPU STAT PRI     STIME     UTIME COMMAND",
            "alice 31478   ??    0.0 S    47T   0:00.09   0:00.35 /x/uml-darwin-android17 --a",
            "      31478        25.7 R    31T   0:00.17   0:01.32 ",
            "      31478         0.0 S     4    1:02.01  10:00.01 ",
            "      31478         0.0 S    31T   0:00.00   0:00.00 ",
        ]
    )
    check(
        suite.thread_priorities(ps_threads) == {"47": 1, "31": 2, "4": 1},
        f"unexpected priorities {suite.thread_priorities(ps_threads)}",
    )


def records() -> list[dict]:
    return [
        {"label": "A", "app": "x", "round": 0, "seconds": 10.0, "emulator_cpu": 50.0},
        {"label": "A", "app": "x", "round": 1, "seconds": 12.0, "emulator_cpu": 54.0},
        {"label": "A", "app": "x", "round": 2, "seconds": None, "emulator_cpu": 90.0},
        {"label": "B", "app": "x", "round": 0, "seconds": None, "missing": True},
    ]


def test_summary(suite) -> None:
    summary = suite.summarize(records())
    check(
        summary["A"]["x"]
        == {"launches": 3, "completed": 2, "median_seconds": 11.0, "median_emulator_cpu": 52.0},
        f"unexpected summary {summary['A']['x']}",
    )
    check(
        summary["B"]["x"] == {"launches": 1, "completed": 0},
        "an arm with no completed launch has no median",
    )
    with tempfile.TemporaryDirectory() as directory:
        path = pathlib.Path(directory) / "runs.jsonl"
        path.write_text("".join(json.dumps(record) + "\n" for record in records()))
        result = subprocess.run(
            [sys.executable, str(SUITE), "--summary", str(path)],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=30,
        )
        check(result.returncode == 0, result.stderr)
        check(json.loads(result.stdout) == summary, "--summary disagrees")


def test_scenarios(suite) -> None:
    directory = SUITE.parent / "android_scenarios"
    apps = suite.read_manifest(suite.MANIFEST)
    paths = sorted(directory.glob("*.json"))
    check(paths, "no checked-in scenario")
    for path in paths:
        scenario = suite.read_scenario(path)
        check(scenario.app in apps, f"{path.name}: unknown app {scenario.app}")
        check(scenario.limit > 0 and scenario.values, f"{path.name}: limits")
    wle = suite.read_scenario(directory / "3dmark-wild-life-extreme.json")
    result = (
        '{"events": [{"eventType": "INITIALIZATION_COMPLETED", '
        '"msSinceStart": 37426}, {"eventType": "WORKLOAD_COMPLETED", '
        '"msSinceStart": 97577}], "outputs": [{"outputType": '
        '"TYPED_RESULT", "resultType": "WILD_LIFE_GT1_X", '
        '"value": 35.44}]}'
    )
    logcat = (
        '  100.000  1  1 D x.AttanWorkloadActivity: Result: {"events": []}\n'
        f"  200.500  1  1 D x.AttanWorkloadActivity: Result: {result}\n"
    )
    found = suite.scenario_values(logcat, wle, 150.0)
    check(
        found
        == {
            "done_at": 200.5,
            "values": {
                "initialization_ms": 37426.0,
                "workload_completed_ms": 97577.0,
                "fps": 35.44,
            },
        },
        f"unexpected scenario values {found}",
    )
    check(
        suite.scenario_values(logcat, wle, 300.0) is None,
        "a result older than the steps must not complete the scenario",
    )
    with tempfile.TemporaryDirectory() as temporary:
        broken = pathlib.Path(temporary) / "broken.json"
        broken.write_text(
            json.dumps({"app": "x", "steps": [{"tap": [1]}], "done": "y", "limit_seconds": 1})
        )
        try:
            suite.read_scenario(broken)
        except ValueError:
            pass
        else:
            raise AssertionError("a tap without two coordinates must be rejected")


def test_default_cpus(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        output = pathlib.Path(directory) / "launches.jsonl"
        arguments = [
            str(SUITE),
            "--emulator",
            "emulator",
            "--release",
            "release",
            "--source-instance",
            "source",
            "--work-instance",
            "work",
            "--output",
            str(output),
        ]
        seen = []
        with (
            mock.patch.object(sys, "argv", arguments),
            mock.patch.object(suite, "run", side_effect=lambda a: seen.append(a) or 0),
        ):
            check(suite.main() == 0, "the suite did not run")
    check(seen[0].cpus == 4, f"the suite boots {seen[0].cpus} vCPUs by default, not 4")
    check(
        seen[0].engine == "gadgets",
        f"the suite boots the {seen[0].engine} engine by default, not gadgets",
    )


def test_guest_is_provisioned_unless_the_wizard_is_kept(suite) -> None:
    """The launcher provisions the guest after its boot (--provision), and
    gets the memory asked for."""
    for extra, provisioned in (([], True), (["--keep-setup-wizard"], False)):
        with tempfile.TemporaryDirectory() as directory:
            output = pathlib.Path(directory) / "launches.jsonl"
            arguments = [
                str(SUITE),
                "--emulator",
                "emulator",
                "--release",
                "release",
                "--source-instance",
                "source",
                "--work-instance",
                "work",
                "--output",
                str(output),
                "--memory",
                "6G",
                *extra,
            ]
            seen = []
            with (
                mock.patch.object(sys, "argv", arguments),
                mock.patch.object(suite, "run", side_effect=lambda a: seen.append(a) or 0),
            ):
                check(suite.main() == 0, "the suite did not run")
            console = pathlib.Path(directory) / "console.log"
            with mock.patch.object(suite.subprocess, "Popen") as popen:
                seen[0].console = console
                suite.Guest(seen[0], {})
            command = popen.call_args.args[0]
            check(
                ("--provision" in command) == provisioned,
                f"{command} with {extra}: --provision should be "
                f"{'present' if provisioned else 'absent'}",
            )
            check(
                command[command.index("--memory") + 1] == "6G",
                f"{command}: the guest memory asked for was not passed on",
            )


ENTERED = "Darwin AOT: entered release r1 (blob 100 bytes, 3 libraries)\n"
REFUSED = (
    "Darwin AOT: not entered: manifest digest differs (blob 0123456789ab, booted ba9876543210)\n"
)
RESTARTED = "Darwin AOT: not entered: the launch states no release\n"
RESTART_MARKER = "guest restarting (command 'shell', restart 1)\n"
BANNER = "[    5.000000][    T0] Linux version 6.18.1 (kernarium@host) #1 SMP\n"
HELD = (
    "Kernarium: the restarted guest waits until the application releases its GPU requests "
    "or resumes the guest\n"
)
RELEASED = "Kernarium: the restarted guest may boot\n"
ANSWERED = "Kernarium: restart 1: the new guest's console answers\n"
LAUNCHED = {
    "seconds": 1.0,
    "displayed_ms": 1000,
    "emulator_cpu": 0.5,
    "thread_priorities": {},
    "load": 0.1,
}


def write_to(guest, text: str) -> None:
    """What the launcher writes: to the capture the run holds, which the copy in the
    console file follows."""
    guest.capture.file.write(text.encode())
    guest.capture.file.flush()
    guest.sync_console()


def test_the_console_is_read_from_the_capture_the_run_holds(suite) -> None:
    """The console file is opened for append and holds the runs before, and anyone may
    write to it: what the run is judged by is its own capture, which the file only
    receives a copy of."""
    with tempfile.TemporaryDirectory() as directory:
        console = pathlib.Path(directory) / "console.log"
        console.write_text(REFUSED)
        arguments = suite.build_parser().parse_args(["--console", str(console)])
        with mock.patch.object(suite.subprocess, "Popen"):
            guest = suite.Guest(arguments, {})
        check(guest.console_text() == "", "an earlier run's line was read as this run's")
        with open(console, "a") as handle:
            handle.write(ENTERED)
        check(guest.console_text() == "", "another process's line was read as this run's")
        write_to(guest, RESTARTED)
        check(guest.console_text() == RESTARTED, "this run's own line was not read")
        check(
            console.read_text() == REFUSED + ENTERED + RESTARTED,
            "the console file did not receive a copy of what the run captured, appended",
        )
        guest.finish_console()
        check(
            guest.console_lost is None and guest.final == (RESTARTED, None),
            f"the capture of an undisturbed run was lost: {guest.final} {guest.console_lost}",
        )


def test_the_guest_has_4_gib_unless_asked_otherwise(suite) -> None:
    arguments = suite.build_parser().parse_args(["--console", "console.log"])
    check(arguments.memory == "4G", f"the default guest memory is {arguments.memory}")


def run_launch_suite(
    suite,
    directory: str,
    env: list[str],
    *,
    earlier: str = "",
    at_boot: str = "",
    after_launch: tuple[str, ...] = (),
    at_power_off: str = "",
    environ: dict | None = None,
    meddle: dict | None = None,
    console_path: pathlib.Path | None = None,
    boot_raises: Exception | None = None,
):
    """The suite's run() on a stand-in guest: the console file already holds `earlier`,
    the boot writes `at_boot` to the launcher's output, launch number n writes
    `after_launch[n]` and the power-off writes `at_power_off`. `meddle` maps a
    stage ("boot", "launch0", "launch1", "power_off") to what another process does
    to the console file then, given its path. The launcher's output is the
    capture the run holds; the console file is the copy it keeps.
    Returns (status, the records written, stderr, the launches that ran)."""
    root = pathlib.Path(directory)
    release, source, work = root / "release", root / "source", root / "work"
    for path in (release, source):
        path.mkdir()
    (release / "release-manifest.json").write_text(json.dumps({"release_id": "r1"}))
    (source / "instance.json").write_text(json.dumps({"release_id": "r1", "pending_update": False}))
    (source / "data.img").write_bytes(b"disk")
    console, output = console_path or root / "console.log", root / "launches.jsonl"
    if console_path is None:
        console.write_text(earlier)
    arguments = suite.build_parser().parse_args(
        [
            "--emulator",
            "emulator",
            "--release",
            str(release),
            "--source-instance",
            str(source),
            "--work-instance",
            str(work),
            "--output",
            str(output),
            "--console",
            str(console),
            "--apps",
            "settings",
            "--launches",
            "2",
            "--settle",
            "0",
            "--keep-setup-wizard",
            *[item for value in env for item in ("--env", value)],
        ]
    )
    ran: list[int] = []

    def stage(name: str) -> None:
        if meddle and name in meddle:
            meddle[name](console)

    def boot(self, deadline):
        if boot_raises is not None:
            raise boot_raises
        write_to(self, at_boot)
        stage("boot")
        return True

    def launch(guest, app, emulator_pid, scenario):
        number = len(ran)
        ran.append(number)
        if number < len(after_launch):
            write_to(guest, after_launch[number])
        stage(f"launch{number}")
        return dict(LAUNCHED)

    def shell(self, command, timeout=60):
        return "package:com.android.settings\n" if command == "pm list packages" else ""

    def power_off(self):
        write_to(self, at_power_off)
        stage("power_off")
        self.finish_console()
        return 0

    real_init = suite.Guest.__init__

    def init(self, arguments, environment):
        # Only the launcher is a stand-in; the console it writes to is real.
        with mock.patch.object(suite.subprocess, "Popen"):
            real_init(self, arguments, environment)

    errors = io.StringIO()
    with (
        mock.patch.object(suite.Guest, "__init__", init),
        mock.patch.object(suite.Guest, "wait_booted", boot),
        mock.patch.object(suite.Guest, "emulator_pid", lambda self: os.getpid()),
        mock.patch.object(suite.Guest, "shell", shell),
        mock.patch.object(suite.Guest, "power_off", power_off),
        mock.patch.object(suite, "launch", launch),
        mock.patch.dict(os.environ, environ or {}),
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(errors),
    ):
        status = suite.run(arguments)
    records = (
        [json.loads(line) for line in output.read_text().splitlines()] if output.exists() else []
    )
    return status, records, errors.getvalue(), ran


def test_a_run_that_asks_for_the_translated_libraries_and_enters_them_passes(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED
        )
    check(status == 0, f"a run that entered the libraries failed: {errors}")
    check(
        len(records) == 2
        and all(
            record["aot"]["entered"] is True and record["aot"]["asked"] is True
            for record in records
        ),
        f"the records do not say it: {records}",
    )


def test_a_run_that_asks_and_boots_without_them_fails_before_any_launch(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=REFUSED
        )
    check(status == 1, "a run that asked for the libraries and had none passed")
    check(
        "DARWIN_UML_AOT=1 asked for the translated libraries, and the guest ran without them: "
        "manifest digest differs (blob 0123456789ab, booted ba9876543210)" in errors,
        errors,
    )
    check(ran == [] and records == [], "a launch was measured on a guest that had no libraries")


def test_a_run_that_asks_and_hears_nothing_fails(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(suite, directory, ["DARWIN_UML_AOT=1"])
    check(status == 1 and 'no "Darwin AOT:" line' in errors, errors)
    check(ran == [] and records == [], "a launch was measured")


def test_a_restart_that_does_not_enter_them_stops_the_records(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, after_launch=(RESTARTED,)
        )
    check(status == 1, "a restart without the libraries passed")
    check("start 2 of 2 ran without them: the launch states no release" in errors, errors)
    check(records == [], "the launch that followed a refused start was recorded as having them")


def test_a_restart_during_the_last_launch_fails_the_run(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, after_launch=("", "")
        )
        check(status == 0, errors)
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, after_launch=("", RESTARTED)
        )
    check(status == 1 and "start 2 of 2" in errors, errors)
    check(
        len(records) == 1,
        "the launch that ended on a refused start was recorded as having the libraries",
    )


def test_a_restart_after_the_last_launch_fails_the_run(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, at_power_off=RESTARTED
        )
    check(status == 1 and "start 2 of 2" in errors, errors)
    check(len(records) == 2, "the launches before the restart were not kept")


def test_a_run_that_asks_for_none_or_states_nothing_only_records_the_state(suite) -> None:
    for env, environ, asked in (
        (["DARWIN_UML_AOT=0"], None, False),
        ([], {"DARWIN_UML_AOT": "0"}, False),
        ([], {}, None),
    ):
        with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
            os.environ.pop("DARWIN_UML_AOT", None)
            status, records, errors, ran = run_launch_suite(
                suite, directory, env, at_boot=REFUSED, after_launch=(RESTARTED,), environ=environ
            )
        check(status == 0, f"{env} {environ}: a run that asked for none failed: {errors}")
        check(
            len(records) == 2
            and all(
                record["aot"]["asked"] is asked and record["aot"]["entered"] is False
                for record in records
            ),
            f"{records}",
        )


def test_an_explicit_setting_in_the_environment_asks_as_well(suite) -> None:
    with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
        status, records, errors, ran = run_launch_suite(
            suite, directory, [], at_boot=REFUSED, environ={"DARWIN_UML_AOT": "1"}
        )
    check(status == 1 and ran == [], "a run that asked through the environment passed")


def test_an_earlier_runs_refusal_does_not_fail_this_run(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], earlier=REFUSED + RESTARTED, at_boot=ENTERED
        )
    check(status == 0, f"a line from before this run failed it: {errors}")
    check(all(record["aot"]["starts"] == 1 for record in records), f"{records}")
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], earlier=ENTERED, at_boot=REFUSED
        )
    check(status == 1 and ran == [], "an earlier run's line stood for this run's")


# A launcher that ignores SIGTERM, with an emulator stand-in that leads its own
# session, as boot_android.py starts the real one.
STUBBORN_LAUNCHER = """
import os, signal, subprocess, sys, time
signal.signal(signal.SIGTERM, signal.SIG_IGN)
emulator = subprocess.Popen(
    [sys.executable, "-c", "import time; time.sleep(60)"],
    start_new_session=True)
print(os.getpid(), emulator.pid, flush=True)
time.sleep(60)
"""


def test_power_off_kills_a_stubborn_launcher(suite) -> None:
    graces = (suite.POWER_OFF_SECONDS, suite.LAUNCHER_STOP_SECONDS)
    emulator = None
    launcher = subprocess.Popen(
        [sys.executable, "-c", STUBBORN_LAUNCHER], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE
    )
    assert launcher.stdout is not None
    try:
        _, emulator = map(int, launcher.stdout.readline().split())
        with tempfile.TemporaryDirectory() as directory:
            guest = suite.Guest.__new__(suite.Guest)
            guest.process = launcher
            guest.arguments = argparse.Namespace(console=pathlib.Path(directory) / "console.log")
            guest.capture = suite.aot_start.Capture()
            guest.console = open(guest.arguments.console, "ab", buffering=0)
            os.set_blocking(guest.console.fileno(), False)
            guest.console_start = 0
            guest.console_lost = None
            guest.mirror_error = None
            guest.final = None
            guest._copied = 0
            guest._captured = 0
            guest._copy_lock = suite.threading.Lock()
            guest._copy_stop = suite.threading.Event()
            guest._copier = suite.threading.Thread(target=guest._copy_until_stopped, daemon=True)
            guest._copier.start()

            def unreachable_shell(command: str, timeout: int = 60) -> str:
                raise subprocess.TimeoutExpired(command, timeout)

            guest.shell = unreachable_shell
            suite.POWER_OFF_SECONDS = suite.LAUNCHER_STOP_SECONDS = 1
            status = guest.power_off()
        check(
            status == -signal.SIGKILL,
            f"a launcher that ignores SIGTERM must be killed, not {status}",
        )
        check(not suite.process_exists(emulator), "the emulator outlived its launcher")
    finally:
        suite.POWER_OFF_SECONDS, suite.LAUNCHER_STOP_SECONDS = graces
        # While the launcher lives, the emulator's PID is still its child's.
        if launcher.poll() is None:
            if emulator is not None:
                try:
                    os.killpg(emulator, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            launcher.kill()
        launcher.wait(timeout=10)
        launcher.stdout.close()


def rotate_to(text: str):
    """Another process rotates the console file away and leaves a file with `text`."""

    def meddle(console: pathlib.Path) -> None:
        os.rename(console, console.with_suffix(".rotated"))
        console.write_text(text)

    return meddle


def truncate(console: pathlib.Path) -> None:
    os.truncate(console, 0)


def appender(text: str):
    """Another process appends `text` to the console file."""

    def meddle(console: pathlib.Path) -> None:
        with open(console, "a") as handle:
            handle.write(text)

    return meddle


def remove(console: pathlib.Path) -> None:
    console.unlink()


def test_a_console_that_is_rotated_to_another_capture_does_not_change_the_verdict(suite) -> None:
    # A refused boot whose log is replaced by a successful earlier capture still fails.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite,
            directory,
            ["DARWIN_UML_AOT=1"],
            at_boot=REFUSED,
            meddle={"boot": rotate_to(ENTERED)},
        )
    check(
        status == 1 and ran == [] and records == [],
        f"a rotated console stood for the run's own: {status} {errors}",
    )
    check("ran without them" in errors, errors)
    # An entered run whose console is rotated away afterwards: its verdict stands, the copy it kept is
    # no longer the file, and a run that asked says so.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite,
            directory,
            ["DARWIN_UML_AOT=1"],
            at_boot=ENTERED,
            meddle={"launch0": rotate_to(REFUSED)},
        )
    check(status == 1 and "was replaced by another file" in errors, f"{status} {errors}")
    check(
        len(records) == 2 and all(record["aot"]["entered"] is True for record in records),
        f"the verdict of the capture was changed by the rotated file: {records}",
    )
    with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
        os.environ.pop("DARWIN_UML_AOT", None)
        status, records, errors, ran = run_launch_suite(
            suite, directory, [], at_boot=ENTERED, meddle={"launch0": rotate_to(REFUSED)}
        )
    check(
        status == 0 and len(records) == 2,
        f"a run that asked for nothing was failed by a rotated console: {errors}",
    )


def test_a_console_that_is_truncated_does_not_hide_a_refusal(suite) -> None:
    # The restart's refusal is cut out of the console file; the run still sees it.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite,
            directory,
            ["DARWIN_UML_AOT=1"],
            at_boot=ENTERED,
            after_launch=(RESTARTED,),
            meddle={"launch0": truncate},
        )
    check(
        status == 1 and "start 2 of 2 ran without them: the launch states no release" in errors,
        errors,
    )
    check(records == [], "the launch that followed a refused start was recorded")
    # Cut out of an entered run's console, the copy it kept is no longer what it wrote.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, meddle={"boot": truncate}
        )
    check(status == 1 and "was cut" in errors and len(records) == 2, f"{status} {errors}")
    with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
        os.environ.pop("DARWIN_UML_AOT", None)
        status, records, errors, ran = run_launch_suite(
            suite, directory, [], at_boot=ENTERED, meddle={"boot": truncate}
        )
    check(
        status == 0 and len(records) == 2,
        f"a run that asked for nothing was failed by a truncated console: {errors}",
    )


def test_a_foreign_appender_does_not_decide_the_run(suite) -> None:
    # A silent guest and another process that writes a good line into the console file.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], meddle={"boot": appender(ENTERED)}
        )
    check(status == 1 and 'no "Darwin AOT:" line' in errors and ran == [], f"{status} {errors}")
    with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
        os.environ.pop("DARWIN_UML_AOT", None)
        status, records, errors, ran = run_launch_suite(
            suite, directory, [], meddle={"boot": appender(ENTERED)}
        )
    check(
        status == 0
        and all(
            record["aot"]["starts"] == 0 and record["aot"]["entered"] is False for record in records
        ),
        f"{status} {errors} {records}",
    )
    # Reversed: the guest enters the libraries and another process writes a refusal.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite,
            directory,
            ["DARWIN_UML_AOT=1"],
            at_boot=ENTERED,
            meddle={"boot": appender(REFUSED)},
        )
    check(
        status == 0
        and len(records) == 2
        and all(record["aot"]["starts"] == 1 for record in records),
        f"a line another process wrote failed a good run: {status} {errors}",
    )


def test_a_console_that_is_gone_fails_a_run_that_asked_and_raises_for_none(suite) -> None:
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, meddle={"power_off": remove}
        )
    check(status == 1 and "was removed" in errors, f"{status} {errors}")
    check("Traceback" not in errors and len(records) == 2, errors)
    for env, environ in (([], {}), (["DARWIN_UML_AOT=0"], None)):
        with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
            os.environ.pop("DARWIN_UML_AOT", None)
            status, records, errors, ran = run_launch_suite(
                suite,
                directory,
                env,
                at_boot=ENTERED,
                meddle={"power_off": remove},
                environ=environ,
            )
        check(
            status == 0 and len(records) == 2 and "Traceback" not in errors,
            f"{env}: a run that asked for none was failed by a missing console: {status} {errors}",
        )


def test_every_start_the_console_shows_needs_its_own_line(suite) -> None:
    for name, after, ok in (
        ("a restart marker and nothing", RESTART_MARKER, False),
        ("a restart marker and half a line", RESTART_MARKER + "Darwin AOT: entered rel", False),
        ("a restart marker and the line", RESTART_MARKER + ENTERED, True),
        ("a restart marker and a refusal", RESTART_MARKER + RESTARTED, False),
        ("a line and then half of another", "Darwin AOT: entered rel", False),
        ("a second boot and nothing", BANNER, False),
        ("a second boot and a line", ENTERED + BANNER, True),
        ("the Kernarium launcher's marker and nothing", "Kernarium: " + RESTART_MARKER, False),
    ):
        with tempfile.TemporaryDirectory() as directory:
            status, records, errors, ran = run_launch_suite(
                suite,
                directory,
                ["DARWIN_UML_AOT=1"],
                at_boot=ENTERED + (BANNER if "boot" in name else ""),
                at_power_off=after,
            )
        check((status == 0) == ok, f"{name}: status {status}: {errors}")
        if not ok and "refusal" not in name:
            check("start 2 of 2" in errors or "cut off" in errors, f"{name}: {errors}")
        if "half of another" in name:
            check("cut off" in errors, f"{name}: a cut-off line was not named: {errors}")
    # The same console, for a run that asked for none, is only recorded.
    with tempfile.TemporaryDirectory() as directory, mock.patch.dict(os.environ):
        os.environ.pop("DARWIN_UML_AOT", None)
        status, records, errors, ran = run_launch_suite(
            suite, directory, [], at_boot=ENTERED, at_power_off=RESTART_MARKER
        )
    check(status == 0, errors)
    # A guest line that only contains the words is not a restart.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite,
            directory,
            ["DARWIN_UML_AOT=1"],
            at_boot=ENTERED,
            at_power_off="[   9.000000][    T1] init: guest restarting (command 'shell', restart 1)\n",
        )
    check(status == 0, f"a guest line stood for a restart: {errors}")


def test_a_boot_belongs_to_its_own_evidence_and_a_decision_to_a_boot(suite) -> None:
    """A banner after the boot the run waited for is another boot, whatever the first
    boot's console showed, and needs its own line; a restart held and ended while it was
    held was cancelled before the guest entered and needs none."""
    for name, boot, work, end, ok in (
        # A first boot with a line and no banner, and a banner in the work with no line.
        ("a second boot with no line", ENTERED, BANNER, "", False),
        (
            "a second boot with no line, after a first with its banner",
            ENTERED + BANNER,
            BANNER,
            "",
            False,
        ),
        ("a second boot with its line", ENTERED + BANNER, ENTERED + BANNER, "", True),
        ("a second boot whose line follows its banner", ENTERED, BANNER + ENTERED, "", True),
        ("a banner with no line at the end", ENTERED, "", BANNER, False),
        # A restart held while the run ended is cancelled.
        ("a restart that was held and cancelled", ENTERED, "", RESTART_MARKER + HELD, True),
        ("the Kernarium marker of one", ENTERED, "", "Kernarium: " + RESTART_MARKER + HELD, True),
        (
            "a restart that was held, released and nothing",
            ENTERED,
            "",
            RESTART_MARKER + HELD + RELEASED,
            False,
        ),
        (
            "a restart that was held again after it was released",
            ENTERED,
            "",
            RESTART_MARKER + HELD + RELEASED + HELD,
            True,
        ),
        (
            "a restart that was released and then held",
            ENTERED,
            "",
            RESTART_MARKER + RELEASED + HELD,
            True,
        ),
        (
            "a restart that was held and its guest answered",
            ENTERED,
            "",
            RESTART_MARKER + HELD + ANSWERED,
            False,
        ),
        (
            "a restart that was held and half a line",
            ENTERED,
            "",
            RESTART_MARKER + HELD + "Darwin AOT: entered rel",
            False,
        ),
        (
            "a restart that was held and a banner",
            ENTERED,
            "",
            RESTART_MARKER + HELD + BANNER,
            False,
        ),
        ("a restart that was not held", ENTERED, "", RESTART_MARKER, False),
        (
            "a restart that was held and then entered",
            ENTERED,
            "",
            RESTART_MARKER + HELD + RELEASED + ENTERED,
            True,
        ),
        (
            "a cancelled restart after a restart that entered",
            ENTERED,
            "",
            RESTART_MARKER + ENTERED + RESTART_MARKER + HELD,
            True,
        ),
        (
            "a cancelled restart before a restart that did not enter",
            ENTERED,
            "",
            RESTART_MARKER + HELD + RESTART_MARKER,
            False,
        ),
    ):
        with tempfile.TemporaryDirectory() as directory:
            status, records, errors, ran = run_launch_suite(
                suite,
                directory,
                ["DARWIN_UML_AOT=1"],
                at_boot=boot,
                after_launch=(work,),
                at_power_off=end,
            )
        check((status == 0) == ok, f"{name}: status {status}: {errors}")
    # A run that asked for none is only recorded.
    with tempfile.TemporaryDirectory() as directory:
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=0"], at_boot=ENTERED, after_launch=(BANNER,)
        )
    check(status == 0, f"a run that asked for none was failed by a banner: {errors}")
    # The record says how many restarts were cancelled.
    result = suite.aot_start.record(True, ENTERED + RESTART_MARKER + HELD, True, ENTERED)
    check(
        result["cancelled_restarts"] == 1
        and result["restarts"] == 1
        and result["expected_starts"] == 1
        and result["entered"],
        f"a cancelled restart was not recorded as one: {result}",
    )
    # A restart with a line of the component begun (cut off) is a start that was entered.
    result = suite.aot_start.record(
        True, ENTERED + RESTART_MARKER + HELD + "Darwin AOT: entered rel", True, ENTERED
    )
    check(
        result["cancelled_restarts"] == 0
        and result["expected_starts"] == 2
        and result["undecided_start"] == 2
        and not result["entered"],
        f"a restart that began its line was taken for a cancelled one: {result}",
    )


def run_with_a_fifo_console(suite, setting: str, keep_up: bool):
    """The run on a console file that is a pipe whose reader reads nothing (or, when
    `keep_up`, everything). Returns (the run hung, what run_launch_suite returned, what
    the reader read)."""
    with tempfile.TemporaryDirectory() as directory:
        fifo = pathlib.Path(directory) / "fifo"
        os.mkfifo(fifo)
        reader = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
        read: list[bytes] = []
        outcome: list = []
        done = threading.Event()

        def drain() -> None:
            while not done.is_set():
                try:
                    chunk = os.read(reader, 1 << 16)
                except BlockingIOError:
                    chunk = b""
                if chunk:
                    read.append(chunk)
                else:
                    time.sleep(0.01)

        filler = ENTERED + "[   1.000000][    T1] filler line of the guest console\n" * 8000
        worker = threading.Thread(
            target=lambda: outcome.append(
                run_launch_suite(suite, directory, [setting], at_boot=filler, console_path=fifo)
            ),
            daemon=True,
        )
        with mock.patch.object(suite, "MIRROR_SECONDS", 20 if keep_up else 1):
            if keep_up:
                threading.Thread(target=drain, daemon=True).start()
            worker.start()
            worker.join(60)
        hung = worker.is_alive()
        time.sleep(0.2)
        done.set()
        os.close(reader)
        return hung, (outcome[0] if outcome else None), b"".join(read)


def test_the_console_copy_is_bounded_and_keeps_its_errors(suite) -> None:
    """A full or stuck console file costs the run at most the bound and fails only a run that
    asked, naming why; a console file that keeps up fails nothing."""
    hung, outcome, _ = run_with_a_fifo_console(suite, "DARWIN_UML_AOT=1", keep_up=False)
    check(not hung, "the copy to a console file nobody reads held the run for good")
    status, records, errors, ran = outcome
    check(
        status == 1 and "took no more within 1 seconds" in errors,
        f"a run that asked was not failed by a stuck console file: {status} {errors[-300:]}",
    )
    hung, outcome, _ = run_with_a_fifo_console(suite, "DARWIN_UML_AOT=0", keep_up=False)
    check(
        not hung and outcome[0] == 0 and len(outcome[1]) == 2,
        f"a run that asked for none was failed by a stuck console file: {outcome}",
    )
    hung, outcome, read = run_with_a_fifo_console(suite, "DARWIN_UML_AOT=1", keep_up=True)
    check(not hung and outcome[0] == 0, f"a console file that keeps up failed a run: {outcome}")
    check(
        read.startswith(ENTERED.encode()) and len(read) > 100000,
        f"the console file did not receive the run's console: {len(read)} bytes",
    )


def test_a_write_error_of_the_console_file_is_kept(suite) -> None:
    full = OSError(errno.ENOSPC, "No space left on device")
    for setting, asked in (("DARWIN_UML_AOT=1", True), ("DARWIN_UML_AOT=0", False)):
        with (
            tempfile.TemporaryDirectory() as directory,
            mock.patch.object(suite.os, "write", side_effect=full),
        ):
            status, records, errors, ran = run_launch_suite(
                suite, directory, [setting], at_boot=ENTERED, after_launch=("", "")
            )
        check(
            (status == 1) == asked and (not asked or "cannot be written" in errors),
            f"{setting}: a console file that cannot be written gave {status}: {errors}",
        )
        check(len(records) == 2, f"{setting}: the launches did not run: {records}")
    # A write error that comes after the boot is kept as well.
    calls = []
    real = suite.os.write

    def fails_later(descriptor, data):
        calls.append(1)
        if len(calls) > 1:
            raise full
        return real(descriptor, data)

    with (
        tempfile.TemporaryDirectory() as directory,
        mock.patch.object(suite.os, "write", fails_later),
    ):
        status, records, errors, ran = run_launch_suite(
            suite, directory, ["DARWIN_UML_AOT=1"], at_boot=ENTERED, after_launch=(ENTERED, ENTERED)
        )
    check(
        status == 1 and "cannot be written" in errors,
        f"a later write error was lost: {status} {errors}",
    )


def test_the_copy_thread_ends_with_the_run_whatever_raised(suite) -> None:
    before = set(threading.enumerate())
    with tempfile.TemporaryDirectory() as directory:
        try:
            run_launch_suite(
                suite,
                directory,
                ["DARWIN_UML_AOT=1"],
                boot_raises=RuntimeError("boot check raised"),
            )
        except RuntimeError as error:
            check("boot check raised" in str(error), f"another error: {error}")
        else:
            check(False, "the boot check's error was swallowed")
    leaked = [
        thread for thread in threading.enumerate() if thread not in before and thread.is_alive()
    ]
    check(not leaked, f"the copy thread outlived the run: {leaked}")


def test_a_capture_says_why_it_is_no_longer_what_the_launcher_wrote(suite) -> None:
    """The capture a run holds is judged, never the path another process can rotate: it
    names each way the file stopped holding what the launcher wrote."""
    aot_start = suite.aot_start
    initial = "[   0.000000][    T0] Linux version 6.18\n" + ENTERED

    def cut_and_written_on(path, capture):
        capture.file.write(b"more\n")
        capture.file.flush()
        os.truncate(path, len(initial))
        capture.file.write(b"late\n")
        capture.file.flush()

    def replaced(path, capture):
        os.unlink(path)
        pathlib.Path(path).write_bytes(capture.read())

    def appended(path, capture):
        with open(path, "ab") as handle:
            handle.write(b"foreign\n")

    refusal = b"Darwin AOT: not entered: the launch states no release\n"
    ordinary = b"#" * (len(refusal) - 1) + b"\n"

    def overwrite(path, text):
        with open(path, "r+b") as handle:
            handle.seek(len(initial))
            handle.write(text)

    def read_then_rewritten(path, capture):
        capture.file.write(refusal)
        capture.file.flush()
        capture.text()
        overwrite(path, ordinary)

    def read_rewritten_and_restored(path, capture):
        read_then_rewritten(path, capture)
        capture.text()
        overwrite(path, refusal)

    def rewritten_and_restored_unread(path, capture):
        capture.file.write(refusal)
        capture.file.flush()
        capture.text()
        overwrite(path, ordinary)
        overwrite(path, refusal)

    def ordinary_then_refusal(path, capture):
        capture.file.write(ordinary)
        capture.file.flush()
        capture.text()
        overwrite(path, refusal)

    def started_over(path, capture):
        with open(path, "r+b") as handle:
            handle.write(b"XX")

    for name, meddle, words in (
        ("an undisturbed capture", lambda path, capture: None, None),
        ("a start that is not the one the boot check read", started_over, "changed under the run"),
        (
            "a cut below what was judged",
            lambda path, capture: os.truncate(path, 3),
            "changed under the run",
        ),
        ("a cut with the launcher writing on", cut_and_written_on, "hole"),
        ("a foreign appender", appended, "appended to"),
        (
            "a cut to what was judged",
            lambda path, capture: (
                capture.file.write(b"late\n"),
                capture.file.flush(),
                os.truncate(path, len(initial)),
            ),
            "appended to",
        ),
        ("an equal-length rewrite of what the run had read", read_then_rewritten, "were rewritten"),
        (
            "the reversed rewrite (ordinary text made a refusal)",
            ordinary_then_refusal,
            "were rewritten",
        ),
        (
            "a rewrite that was read and then restored",
            read_rewritten_and_restored,
            "were rewritten",
        ),
        (
            "a rewrite that was restored before the run read again",
            rewritten_and_restored_unread,
            None,
        ),
        ("a removed file", lambda path, capture: os.unlink(path), "was removed"),
        ("a replaced file", replaced, "was replaced"),
    ):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "console.log"
            capture = aot_start.Capture(path)
            capture.file.write(initial.encode())
            capture.file.flush()
            capture.mark()
            meddle(path, capture)
            reason = capture.lost()
            check(
                (reason is None) if words is None else (reason is not None and words in reason),
                f"{name}: the capture said {reason!r}",
            )
            # The verdict is kept for the judgement after the launcher has ended, whatever
            # becomes of the file then.
            text, final = capture.finish()
            check(
                final == reason and capture.lost() == reason,
                f"{name}: the verdict changed at the end: {final!r}",
            )
            check(text.startswith(initial) or words is not None, f"{name}: the text was not kept")
    # A line cut off is named whatever follows a complete one, and is no failure while the run goes on.
    cut = ENTERED + "Darwin AOT: entered rel"
    running, ended = aot_start.record(True, cut, final=False), aot_start.record(True, cut)
    check(
        running["entered"]
        and running["cut_off"] == 1
        and not ended["entered"]
        and ended["cut_off"] == 1,
        f"a cut-off line was not judged only at the end: {running} {ended}",
    )
    check(
        "cut off" in str(aot_start.problem(ended, "DARWIN_UML_AOT=1")),
        "the cut-off line was not named",
    )


def main() -> int:
    suite = load_suite()
    test_manifest(suite)
    test_first_match(suite)
    test_launch_seconds(suite)
    test_cpu_seconds(suite)
    test_thread_priorities(suite)
    test_summary(suite)
    test_scenarios(suite)
    test_default_cpus(suite)
    test_the_guest_has_4_gib_unless_asked_otherwise(suite)
    test_guest_is_provisioned_unless_the_wizard_is_kept(suite)
    test_power_off_kills_a_stubborn_launcher(suite)
    test_the_console_is_read_from_the_capture_the_run_holds(suite)
    test_a_run_that_asks_for_the_translated_libraries_and_enters_them_passes(suite)
    test_a_run_that_asks_and_boots_without_them_fails_before_any_launch(suite)
    test_a_run_that_asks_and_hears_nothing_fails(suite)
    test_a_restart_that_does_not_enter_them_stops_the_records(suite)
    test_a_restart_during_the_last_launch_fails_the_run(suite)
    test_a_restart_after_the_last_launch_fails_the_run(suite)
    test_a_run_that_asks_for_none_or_states_nothing_only_records_the_state(suite)
    test_an_explicit_setting_in_the_environment_asks_as_well(suite)
    test_an_earlier_runs_refusal_does_not_fail_this_run(suite)
    test_a_console_that_is_rotated_to_another_capture_does_not_change_the_verdict(suite)
    test_a_console_that_is_truncated_does_not_hide_a_refusal(suite)
    test_a_foreign_appender_does_not_decide_the_run(suite)
    test_a_console_that_is_gone_fails_a_run_that_asked_and_raises_for_none(suite)
    test_every_start_the_console_shows_needs_its_own_line(suite)
    test_a_capture_says_why_it_is_no_longer_what_the_launcher_wrote(suite)
    test_a_boot_belongs_to_its_own_evidence_and_a_decision_to_a_boot(suite)
    test_the_console_copy_is_bounded_and_keeps_its_errors(suite)
    test_a_write_error_of_the_console_file_is_kept(suite)
    test_the_copy_thread_ends_with_the_run_whatever_raised(suite)
    print("android launch suite contract: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
