#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The UI automation host's `launch`, `activate` and acting commands on Andarium.

A launch of Andarium names a test guest, or says `--ordinary-vm`: with neither
it would open the device's ordinary virtual machine, and it is not sent. An
automated run on the phone also plays no haptics unless it tests them: the
launch states `ANDARIUM_HAPTICS=0`, and `--haptics` (the runners' name for a
run that tests haptics) states nothing, so the application's own Haptics switch
decides. The host's `activate` starts a stopped application with no
environment, so a stopped Andarium is activated only with both options. So do
tap, wait, exists, drag, type, key and tree, which have no such options: they
are refused while no process of Andarium runs. A copy signed under another
identifier is Andarium still. Kernarium and every other application are
launched, activated and acted on as they were.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib
import importlib.util
import io
import json  # noqa: E402
import os  # noqa: E402
from pathlib import Path
import subprocess  # noqa: E402
import tempfile
import unittest
from unittest import mock


SCRIPT = Path(__file__).resolve().parents[3] / "Kernarium/scripts/ipad-automation.py"
HOST_SOURCE = (
    Path(__file__).resolve().parents[3] / "Kernarium/KernariumAutomation/AutomationHost.swift"
)
SPEC = importlib.util.spec_from_file_location("ipad_automation", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
automation = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(automation)

DEVICE = ["--device", "00000000-0000000000000000"]
ANDARIUM = ["--bundle", "com.imxieyi.andarium"]
GUEST = ["--env", "ANDARIUM_GUEST_INSTANCE=bench"]
STATED = {"ANDARIUM_GUEST_INSTANCE": "bench"}
# Signed again: a signer's part after the name, or before it, in any case.
COPIES = (
    "com.imxieyi.andarium.ABCDE12345",
    "com.example.ABCDE12345.andarium",
    "com.example.Andarium",
    "COM.IMXIEYI.ANDARIUM",
)
OTHERS = (
    "com.imxieyi.Kernarium",
    "com.imxieyi.deckarium",
    "com.imxieyi.AndariumPreview",
    "com.example.Orchid",
)


def launch(*arguments: str, application: list[str] = ()) -> dict:
    return automation.build_command(automation.parse([*DEVICE, *application, "launch", *arguments]))


def parser_refusal(*arguments: str) -> str | None:
    """What the parser says when it refuses the command line, or None."""
    errors = io.StringIO()
    try:
        with contextlib.redirect_stderr(errors):
            automation.parse([*DEVICE, *arguments])
    except SystemExit:
        return errors.getvalue()
    return None


class LaunchGuestTests(unittest.TestCase):
    def assert_refused(self, *arguments: str, says: str) -> None:
        refusal = parser_refusal(*arguments)
        self.assertIsNotNone(refusal, arguments)
        self.assertIn(says, refusal)

    def test_a_launch_that_names_no_test_guest_is_refused(self) -> None:
        for arguments in (
            (),
            ("--haptics",),
            ("--env", "ANDARIUM_START=normal"),
            ("--env", "ANDARIUM_GUEST_INSTANCE"),
            ("--env", "ANDARIUM_GUEST_INSTANCE="),
            ("--env", "ANDARIUM_GUEST_INSTANCE=a b"),
            ("--env", "ANDARIUM_GUEST_INSTANCE=" + "n" * 65),
            ("--env", "ANDARIUM_GUEST_INSTANCE=bench", "--env", "ANDARIUM_GUEST_INSTANCE="),
            ("--arg", "ANDARIUM_GUEST_INSTANCE=bench"),
        ):
            with self.subTest(arguments=arguments):
                self.assert_refused(*ANDARIUM, "launch", *arguments, says="--ordinary-vm")

    def test_the_refusal_comes_before_anything_reaches_the_device(self) -> None:
        reached = mock.Mock(side_effect=AssertionError("reached the device"))
        with (
            mock.patch.object(automation, "devicectl", reached),
            mock.patch.object(automation, "send", reached),
            mock.patch.object(automation, "report_slots_refusal", reached),
            contextlib.redirect_stderr(io.StringIO()),
            self.assertRaises(SystemExit) as stopped,
        ):
            automation.main([*DEVICE, *ANDARIUM, "launch"])
        self.assertNotEqual(stopped.exception.code, 0)
        reached.assert_not_called()

    def test_a_launch_that_names_a_test_guest_is_sent(self) -> None:
        for name in ("bench", "a-b_9", "n" * 64):
            with self.subTest(name=name):
                self.assertEqual(
                    launch("--env", f"ANDARIUM_GUEST_INSTANCE={name}", application=ANDARIUM)[
                        "environment"
                    ],
                    {"ANDARIUM_GUEST_INSTANCE": name, "ANDARIUM_HAPTICS": "0"},
                )

    def test_the_ordinary_virtual_machine_has_an_option_of_its_own(self) -> None:
        self.assertEqual(
            launch("--ordinary-vm", application=ANDARIUM)["environment"], {"ANDARIUM_HAPTICS": "0"}
        )
        self.assertEqual(
            launch("--ordinary-vm", "--haptics", application=ANDARIUM)["environment"], {}
        )
        self.assert_refused(
            *ANDARIUM, "launch", "--ordinary-vm", *GUEST, says="two different virtual machines"
        )

    def test_a_copy_under_another_identifier_is_andarium(self) -> None:
        for bundle in COPIES:
            with self.subTest(bundle=bundle):
                application = ["--bundle", bundle]
                self.assert_refused(*application, "launch", says="--ordinary-vm")
                self.assertEqual(
                    launch(*GUEST, application=application)["environment"],
                    {**STATED, "ANDARIUM_HAPTICS": "0"},
                )

    def test_kernarium_and_every_other_application_need_no_name(self) -> None:
        self.assertEqual(launch()["environment"], {})
        for bundle in OTHERS:
            with self.subTest(bundle=bundle):
                self.assertEqual(launch(application=["--bundle", bundle])["environment"], {})


class LaunchHapticsTests(unittest.TestCase):
    def test_a_launch_of_andarium_silences_the_phone_by_default(self) -> None:
        self.assertEqual(
            launch(*GUEST, application=ANDARIUM)["environment"], {**STATED, "ANDARIUM_HAPTICS": "0"}
        )
        self.assertEqual(
            launch(*GUEST, "--env", "ANDARIUM_START=normal", "--env", "A=b", application=ANDARIUM)[
                "environment"
            ],
            {**STATED, "ANDARIUM_START": "normal", "A": "b", "ANDARIUM_HAPTICS": "0"},
        )

    def test_a_launch_that_tests_haptics_states_no_haptics_setting(self) -> None:
        self.assertEqual(launch("--haptics", *GUEST, application=ANDARIUM)["environment"], STATED)
        self.assertEqual(
            launch("--haptics", *GUEST, "--env", "ANDARIUM_START=normal", application=ANDARIUM)[
                "environment"
            ],
            {**STATED, "ANDARIUM_START": "normal"},
        )

    def test_a_launch_of_kernarium_is_as_it_was(self) -> None:
        # Kernarium has no vibrator and no haptics of its own to silence.
        self.assertEqual(launch()["environment"], {})
        self.assertEqual(
            launch("--env", "KERNARIUM_ROOTFS=none.erofs")["environment"],
            {"KERNARIUM_ROOTFS": "none.erofs"},
        )
        self.assertEqual(launch("--haptics")["environment"], {})

    def test_the_haptics_setting_is_the_option_s_and_not_an_environment_pair(self) -> None:
        for value in ("0", "1"):
            with self.subTest(value=value):
                self.assertIn(
                    "--haptics",
                    parser_refusal(
                        *ANDARIUM, "launch", *GUEST, "--env", f"ANDARIUM_HAPTICS={value}"
                    )
                    or "",
                )

    def test_only_a_launch_states_it(self) -> None:
        # The host's activate carries no environment (and a running host is
        # never rebuilt for one), so an activation cannot state it either:
        # ActivationTests has what it does instead.
        for name in ("terminate", "state", "tree", "ping"):
            with self.subTest(name=name):
                command = automation.build_command(automation.parse([*DEVICE, *ANDARIUM, name]))
                self.assertNotIn("environment", command)


class ActivationTests(unittest.TestCase):
    """Activating an application that is not running starts it, with no
    environment, so a stopped Andarium is launched and not activated."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.state_dir = Path(scratch.name) / "state"

    def activate(
        self, *arguments: str, application=ANDARIUM, state: int | None = 4, state_ok: bool = True
    ):
        """Runs `activate` against a host that reports `state` for the
        application; returns the status, what was sent, which applications
        the report check named, and what was logged."""
        sent: list[str] = []
        checked: list[str] = []

        def send(options, command, timeout):
            sent.append(command["op"])
            if command["op"] == "state":
                return {"ok": state_ok, **({"state": state} if state_ok else {})}
            return {"ok": True}

        def preflight(options, applications, **keywords):
            checked.extend(keywords["extra_processes"])

        options = automation.parse(
            [*DEVICE, "--state-dir", str(self.state_dir), *application, "activate", *arguments]
        )
        errors = io.StringIO()
        with (
            mock.patch.object(automation, "send", send),
            mock.patch.object(automation.ios_device_reports, "preflight", preflight),
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(errors),
        ):
            status = automation.run_op(options)
        return status, sent, checked, errors.getvalue()

    def test_a_stopped_andarium_is_not_activated_and_the_refusal_names_launch(self) -> None:
        # XCUIApplication.State: unknown 0, notRunning 1. Testing haptics is
        # no leave to open the ordinary virtual machine.
        for state in (0, 1):
            for arguments in ((), ("--haptics",)):
                with self.subTest(state=state, arguments=arguments):
                    status, sent, checked, errors = self.activate(*arguments, state=state)
                    self.assertEqual(status, automation.EXIT_FAILED)
                    self.assertEqual(sent, ["state"])
                    # The report check comes first, as before any device action.
                    self.assertEqual(checked, ["Andarium"])
                    self.assertIn("launch", errors)
                    self.assertIn("ANDARIUM_GUEST_INSTANCE", errors)
                    self.assertIn("--ordinary-vm", errors)

    def test_the_ordinary_virtual_machine_alone_does_not_play_haptics(self) -> None:
        status, sent, _, errors = self.activate("--ordinary-vm", state=1)
        self.assertEqual(status, automation.EXIT_FAILED)
        self.assertEqual(sent, ["state"])
        self.assertIn("--haptics", errors)

    def test_a_running_andarium_is_brought_to_the_front(self) -> None:
        # runningBackgroundSuspended 2, runningBackground 3, runningForeground 4.
        for state in (2, 3, 4):
            for arguments in ((), ("--haptics",), ("--ordinary-vm",)):
                with self.subTest(state=state, arguments=arguments):
                    status, sent, checked, _ = self.activate(*arguments, state=state)
                    self.assertEqual(status, 0)
                    self.assertEqual(sent, ["state", "activate"])
                    self.assertEqual(checked, ["Andarium"])

    def test_both_options_may_start_it_by_activation(self) -> None:
        status, sent, checked, _ = self.activate("--ordinary-vm", "--haptics", state=1)
        self.assertEqual(status, 0)
        self.assertEqual(sent, ["activate"])
        self.assertEqual(checked, ["Andarium"])

    def test_a_stopped_copy_under_another_identifier_is_not_activated(self) -> None:
        for bundle in COPIES:
            with self.subTest(bundle=bundle):
                status, sent, checked, _ = self.activate(application=["--bundle", bundle], state=1)
                self.assertEqual(status, automation.EXIT_FAILED)
                self.assertEqual(sent, ["state"])
                # Its reports are filed under the application's name.
                self.assertEqual(checked, ["Andarium"])

    def test_another_application_is_activated_as_it_was(self) -> None:
        for application in ([], *(["--bundle", bundle] for bundle in OTHERS)):
            with self.subTest(application=application):
                status, sent, _, _ = self.activate(application=application, state=1)
                self.assertEqual(status, 0)
                self.assertEqual(sent, ["activate"])

    def test_a_reply_with_no_state_is_taken_as_not_running(self) -> None:
        status, sent, _, _ = self.activate(state=None)
        self.assertEqual(status, automation.EXIT_FAILED)
        self.assertEqual(sent, ["state"])

    def test_a_state_the_host_cannot_give_stops_the_activation(self) -> None:
        status, sent, checked, _ = self.activate(state_ok=False)
        self.assertEqual(status, automation.EXIT_FAILED)
        self.assertEqual(sent, ["state"])
        self.assertEqual(checked, ["Andarium"])


# The operations that act through the application, with arguments that parse.
ACTING = {
    "tap": ["--id", "home-jit-turn-on"],
    "double-tap": ["--x", "10", "--y", "20"],
    "wait": ["--id", "home-jit-status"],
    "exists": ["--label", "Start"],
    "drag": ["10", "20", "30", "40"],
    "type": ["text"],
    "key": ["return"],
    "keys": ["tab", "return"],
    "tree": [],
}
# The operations that leave the application alone, or name it to start it.
OTHER_OPERATIONS = {
    "state": ["--host"],
    "terminate": [],
    "orientation": ["portrait"],
    "siri": ["a request"],
    "screenshot": ["-o", "screen.png"],
}
SPRINGBOARD = ["--bundle", "com.apple.springboard"]


def host_operations_on_the_application() -> set[str]:
    """The operations of the host's source that act on the application it is
    given by `application(command)`, with the ones that start, bring up, end
    or query it left out."""
    source = HOST_SOURCE.read_text()
    body = source[source.index("private mutating func perform(") :]
    operations = set()
    for case in body.split('\n        case "')[1:]:
        if "application(command)" in case:
            operations.add(case.split('"', 1)[0])
    return operations - {"launch", "activate", "terminate", "state"}


class ActingTests(unittest.TestCase):
    """An operation that acts through an application that is not running
    starts it, with no environment, so it is refused for a stopped Andarium
    and the refusal tells how to start a test guest."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.state_dir = Path(scratch.name) / "state"

    def run_operation(
        self,
        name: str,
        arguments: list[str],
        application=ANDARIUM,
        state: int | None = 4,
        state_ok: bool = True,
    ):
        """Runs one operation against a host that reports `state` for the
        application; returns the status, what was sent and what was logged."""
        sent: list[str] = []

        def send(options, command, timeout):
            sent.append(command["op"])
            if command["op"] == "state":
                return {"ok": state_ok, **({"state": state} if state_ok else {})}
            return {"ok": True, "exists": True, "tree": ""}

        options = automation.parse(
            [*DEVICE, "--state-dir", str(self.state_dir), *application, name, *arguments]
        )
        errors = io.StringIO()
        with (
            mock.patch.object(automation, "send", send),
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(errors),
        ):
            status = automation.run_op(options)
        return status, sent, errors.getvalue()

    def test_the_guarded_operations_are_the_ones_the_host_acts_with(self) -> None:
        # An operation the host later gains that acts on the application, and
        # is not named here, would start a stopped Andarium unguarded.
        self.assertEqual(set(automation.ACTING_COMMANDS), host_operations_on_the_application())
        self.assertEqual(set(automation.ACTING_COMMANDS), set(ACTING))

    def test_a_stopped_andarium_is_refused_before_anything_is_sent(self) -> None:
        # XCUIApplication.State: unknown 0, notRunning 1.
        for name, arguments in ACTING.items():
            for state in (0, 1):
                with self.subTest(name=name, state=state):
                    status, sent, errors = self.run_operation(name, arguments, state=state)
                    self.assertEqual(status, automation.EXIT_FAILED)
                    self.assertEqual(sent, ["state"])
                    self.assertEqual(len(errors.strip().splitlines()), 1)
                    self.assertIn(f"refusing {name}", errors)
                    self.assertIn("com.imxieyi.andarium", errors)
                    self.assertIn("launch", errors)
                    self.assertIn("ANDARIUM_GUEST_INSTANCE", errors)

    def test_a_running_andarium_is_acted_on(self) -> None:
        # runningBackgroundSuspended 2, runningBackground 3, runningForeground 4.
        for name, arguments in ACTING.items():
            for state in (2, 3, 4):
                with self.subTest(name=name, state=state):
                    status, sent, errors = self.run_operation(name, arguments, state=state)
                    self.assertEqual(status, 0)
                    self.assertEqual(sent, ["state", name])
                    self.assertEqual(errors, "")

    def test_a_stopped_copy_under_another_identifier_is_refused(self) -> None:
        for bundle in COPIES:
            for name in ("tap", "tree"):
                with self.subTest(bundle=bundle, name=name):
                    status, sent, _ = self.run_operation(
                        name, ACTING[name], application=["--bundle", bundle], state=1
                    )
                    self.assertEqual(status, automation.EXIT_FAILED)
                    self.assertEqual(sent, ["state"])

    def test_another_application_is_acted_on_as_it_was(self) -> None:
        applications = ([], SPRINGBOARD, *(["--bundle", bundle] for bundle in OTHERS))
        for application in applications:
            for name, arguments in ACTING.items():
                with self.subTest(application=application, name=name):
                    status, sent, errors = self.run_operation(
                        name, arguments, application=application, state=1
                    )
                    ours = not application or application[1].startswith("com.imxieyi.")
                    if name in automation.PRESSING_COMMANDS and not ours:
                        # these press only with one of our own applications
                        self.assertEqual((status, sent), (automation.EXIT_FAILED, []))
                        self.assertIn("one of our own applications", errors)
                        continue
                    self.assertEqual(status, 0)
                    self.assertEqual(sent, [name])

    def test_the_operations_that_never_start_it_are_sent_unprobed(self) -> None:
        for name, arguments in OTHER_OPERATIONS.items():
            with self.subTest(name=name):
                status, sent, errors = self.run_operation(name, arguments, state=1)
                self.assertEqual(status, 0)
                self.assertEqual(sent, [name])
                self.assertEqual(errors, "")

    def test_a_reply_with_no_state_is_taken_as_not_running(self) -> None:
        status, sent, errors = self.run_operation("tap", ACTING["tap"], state=None)
        self.assertEqual(status, automation.EXIT_FAILED)
        self.assertEqual(sent, ["state"])
        self.assertIn("refusing tap", errors)

    def test_a_state_the_host_cannot_give_stops_the_operation(self) -> None:
        status, sent, errors = self.run_operation("tree", [], state_ok=False)
        self.assertEqual(status, automation.EXIT_FAILED)
        self.assertEqual(sent, ["state"])
        self.assertIn("cannot tell whether", errors)

    def test_an_argument_the_script_refuses_is_refused_before_the_probe(self) -> None:
        status, sent, _ = self.run_operation("key", ["escape"], state=1)
        self.assertEqual(status, automation.EXIT_FAILED)
        self.assertEqual(sent, [])


def apps_listing(*apps: tuple[str, str]) -> dict:
    """What `devicectl device info apps` prints for (bundle identifier, location) pairs."""
    return {
        "result": {
            "apps": [
                {"bundleIdentifier": bundle, "name": url.rstrip("/").rsplit("/", 1)[-1], "url": url}
                for bundle, url in apps
            ]
        }
    }


def processes_listing(*processes: tuple[int, str]) -> dict:
    """What `devicectl device info processes` prints for (pid, executable) pairs."""
    return {
        "result": {
            "runningProcesses": [
                {"processIdentifier": pid, "executable": executable}
                for pid, executable in processes
            ]
        }
    }


CONTAINERS = "file:///private/var/containers/Bundle/Application"
# The application of the first container, and another copy of the same program in a second.
FIRST_ANDARIUM = f"{CONTAINERS}/AAAA-1111/Andarium.app/"
SECOND_ANDARIUM = f"{CONTAINERS}/BBBB-2222/Andarium.app/"
AUDIO_INTERRUPTER = f"{CONTAINERS}/CCCC-3333/AudioInterrupter.app/"
SYSTEM = (1, "file:///sbin/launchd"), (90, "file:///usr/libexec/other")


class StateTests(unittest.TestCase):
    """`state` reads the device's lists of installed applications and of
    processes, which start and resume nothing; only `state --host` asks the
    host, whose query resumes a suspended process of the application it
    names. The lists are what `xcrun devicectl` prints, answered at the
    subprocess boundary."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.state_dir = Path(scratch.name) / "state"

    def run_state(
        self,
        *arguments: str,
        application=ANDARIUM,
        apps=None,
        processes=None,
        replies=None,
        failure=None,
    ):
        """Runs `state`; returns the status, what was sent to the host, the devicectl commands
        that were run, and what it printed. `apps` and `processes` are the lists the device
        prints, with status 0; `replies` gives (status, output) of a listing by name instead;
        `failure` is raised by every command."""
        sent: list[str] = []
        commands: list[list[str]] = []
        answers = {
            "apps": (0, json.dumps(apps if apps is not None else apps_listing())),
            "processes": (
                0,
                json.dumps(processes if processes is not None else processes_listing()),
            ),
            **(replies or {}),
        }

        def send(options, command, timeout):
            sent.append(command["op"])
            return {"ok": True, "state": 2}

        def run(command, **kwargs):
            commands.append(list(command))
            if failure is not None:
                raise failure
            status, output = answers[command[command.index("info") + 1]]
            return subprocess.CompletedProcess(command, status, output.encode(), b"")

        options = automation.parse(
            [*DEVICE, "--state-dir", str(self.state_dir), *application, "state", *arguments]
        )
        output = io.StringIO()
        with (
            mock.patch.object(automation, "send", send),
            mock.patch.object(automation.ios_jit_debugger.subprocess, "run", run),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            status = automation.run_op(options)
        return status, sent, commands, output.getvalue()

    def assert_no_answer(self, status, sent, printed, *parts):
        """The query failed: it asked no host, and it says nothing about the application running."""
        self.assertEqual((status, sent), (automation.EXIT_FAILED, []))
        reply = json.loads(printed)
        self.assertFalse(reply["ok"])
        self.assertNotIn("running", reply)
        for part in parts:
            self.assertIn(part, reply["error"])

    def test_the_default_query_reads_the_device_lists_and_asks_no_host(self) -> None:
        status, sent, commands, printed = self.run_state(
            apps=apps_listing(("com.imxieyi.andarium", FIRST_ANDARIUM)),
            processes=processes_listing(
                *SYSTEM, (31, FIRST_ANDARIUM + "Andarium"), (17, FIRST_ANDARIUM + "Andarium")
            ),
        )
        self.assertEqual((status, sent), (0, []))
        self.assertEqual(
            [(command[3:5], command[command.index("--device") + 1]) for command in commands],
            [(["info", "apps"], DEVICE[1]), (["info", "processes"], DEVICE[1])],
        )
        self.assertEqual(
            json.loads(printed),
            {"ok": True, "running": True, "bundle": "com.imxieyi.andarium", "pids": [17, 31]},
        )

    def test_an_application_with_no_process_is_not_running(self) -> None:
        status, sent, _, printed = self.run_state(
            apps=apps_listing(("com.imxieyi.andarium", FIRST_ANDARIUM)),
            processes=processes_listing(*SYSTEM),
        )
        self.assertEqual((status, sent), (0, []))
        self.assertEqual(json.loads(printed)["running"], False)
        self.assertEqual(json.loads(printed)["pids"], [])

    def test_an_application_whose_name_is_not_its_identifiers_last_part_is_found(self) -> None:
        # The audio interrupter's identifier ends in KernariumAudioInterrupter; its application is
        # AudioInterrupter.app.
        bundle = "com.imxieyi.KernariumAudioInterrupter"
        listing = apps_listing((bundle, AUDIO_INTERRUPTER))
        for processes, running, pids in (
            (processes_listing(*SYSTEM, (55, AUDIO_INTERRUPTER + "AudioInterrupter")), True, [55]),
            (processes_listing(*SYSTEM), False, []),
        ):
            with self.subTest(running=running):
                status, sent, _, printed = self.run_state(
                    application=["--bundle", bundle], apps=listing, processes=processes
                )
                self.assertEqual((status, sent), (0, []))
                reply = json.loads(printed)
                self.assertEqual((reply["running"], reply["pids"]), (running, pids))

    def test_another_copy_of_the_program_in_another_container_is_not_the_application(self) -> None:
        # Andarium signed again installs beside the original, each in a container of its own; the
        # one that is asked about is stopped while the other runs.
        for bundle in COPIES:
            with self.subTest(bundle=bundle):
                status, sent, _, printed = self.run_state(
                    application=["--bundle", bundle],
                    apps=apps_listing(
                        ("com.imxieyi.Andarium", FIRST_ANDARIUM), (bundle, SECOND_ANDARIUM)
                    ),
                    processes=processes_listing(*SYSTEM, (1234, FIRST_ANDARIUM + "Andarium")),
                )
                self.assertEqual((status, sent), (0, []))
                reply = json.loads(printed)
                self.assertEqual((reply["running"], reply["pids"]), (False, []))
                # And it is the running one that is reported when it is the one asked about.
                status, _, _, printed = self.run_state(
                    application=["--bundle", bundle],
                    apps=apps_listing(
                        ("com.imxieyi.Andarium", FIRST_ANDARIUM), (bundle, SECOND_ANDARIUM)
                    ),
                    processes=processes_listing(
                        (1234, FIRST_ANDARIUM + "Andarium"), (2345, SECOND_ANDARIUM + "Andarium")
                    ),
                )
                self.assertEqual(json.loads(printed)["pids"], [2345])

    def test_only_the_main_executable_of_the_application_counts(self) -> None:
        nested = (
            (41, FIRST_ANDARIUM + "PlugIns/Share.appex/Share"),
            (42, FIRST_ANDARIUM + "Frameworks/Core.framework/Core"),
            (43, FIRST_ANDARIUM.replace("Andarium.app/", "Andarium.app.old/") + "Andarium"),
            (44, FIRST_ANDARIUM.rstrip("/")),
        )
        listing = apps_listing(("com.imxieyi.andarium", FIRST_ANDARIUM))
        status, _, _, printed = self.run_state(apps=listing, processes=processes_listing(*nested))
        self.assertEqual(status, 0)
        self.assertEqual(json.loads(printed)["pids"], [])
        status, _, _, printed = self.run_state(
            apps=listing,
            processes=processes_listing(*nested, (45, FIRST_ANDARIUM + "Andarium")),
        )
        self.assertEqual(json.loads(printed)["pids"], [45])

    def test_a_location_spelled_without_private_is_the_same_directory(self) -> None:
        status, _, _, printed = self.run_state(
            apps=apps_listing(
                ("com.imxieyi.andarium", FIRST_ANDARIUM.replace("/private/var", "/var"))
            ),
            processes=processes_listing((7, FIRST_ANDARIUM + "Andarium")),
        )
        self.assertEqual((status, json.loads(printed)["pids"]), (0, [7]))

    def test_an_application_the_device_does_not_place_gives_no_answer(self) -> None:
        listed = ("com.imxieyi.andarium", FIRST_ANDARIUM)
        running = processes_listing((31, FIRST_ANDARIUM + "Andarium"))
        cases = {
            "not installed": (
                apps_listing(("com.imxieyi.Kernarium", AUDIO_INTERRUPTER)),
                "not installed",
            ),
            "two of them": (
                apps_listing(listed, ("com.imxieyi.andarium", SECOND_ANDARIUM)),
                "2 installed applications",
            ),
            "only a longer identifier": (
                apps_listing((listed[0] + ".ABCDE12345", SECOND_ANDARIUM)),
                "not installed",
            ),
            "no location": ({"result": {"apps": [{"bundleIdentifier": listed[0]}]}}, "no location"),
            "another kind of location": (
                apps_listing((listed[0], "https://example.invalid/Andarium.app/")),
                "no location",
            ),
        }
        for name, (apps, message) in cases.items():
            with self.subTest(name):
                status, sent, _, printed = self.run_state(apps=apps, processes=running)
                self.assert_no_answer(status, sent, printed, "com.imxieyi.andarium", message)

    def test_a_listing_that_failed_or_is_not_a_listing_gives_no_answer(self) -> None:
        # A command that exits 1 and prints {} is not a device with no process.
        installed = apps_listing(("com.imxieyi.andarium", FIRST_ANDARIUM))
        bad_replies = {
            "failed with an empty object": (1, "{}"),
            "failed with a listing": (1, json.dumps(processes_listing())),
            "an empty object": (0, "{}"),
            "no result": (0, json.dumps({"info": {}})),
            "no list": (0, json.dumps({"result": {}})),
            "a list that is not one": (0, json.dumps({"result": {"runningProcesses": "none"}})),
            "not json": (0, "devicectl: the device is locked"),
            "nothing": (0, ""),
        }
        for name, reply in bad_replies.items():
            with self.subTest("processes " + name):
                status, sent, _, printed = self.run_state(
                    apps=installed, replies={"processes": reply}
                )
                self.assert_no_answer(status, sent, printed, "processes")
            with self.subTest("apps " + name):
                status, sent, _, printed = self.run_state(replies={"apps": reply})
                self.assert_no_answer(status, sent, printed, "apps")

    def test_a_listing_that_cannot_be_run_gives_no_answer(self) -> None:
        for failure in (
            subprocess.TimeoutExpired("devicectl", 60),
            FileNotFoundError("xcrun"),
        ):
            with self.subTest(failure=type(failure).__name__):
                status, sent, commands, printed = self.run_state(failure=failure)
                self.assert_no_answer(status, sent, printed, "cannot tell whether")
                self.assertEqual(len(commands), 1)

    def test_an_empty_list_of_processes_is_an_application_that_is_not_running(self) -> None:
        status, sent, _, printed = self.run_state(
            apps=apps_listing(("com.imxieyi.andarium", FIRST_ANDARIUM)),
            processes={"result": {"runningProcesses": []}},
        )
        self.assertEqual((status, sent), (0, []))
        self.assertEqual(
            json.loads(printed),
            {"ok": True, "running": False, "bundle": "com.imxieyi.andarium", "pids": []},
        )

    def test_it_needs_no_host_that_serves(self) -> None:
        options = automation.parse(
            [*DEVICE, "--state-dir", str(self.state_dir), *ANDARIUM, "state"]
        )

        def no_host(*_):
            raise automation.NoHost("the host is not running")

        def run(command, **kwargs):
            listing = (
                apps_listing(("com.imxieyi.andarium", FIRST_ANDARIUM))
                if "apps" in command
                else processes_listing()
            )
            return subprocess.CompletedProcess(command, 0, json.dumps(listing).encode(), b"")

        with (
            mock.patch.object(automation, "send", no_host),
            mock.patch.object(automation.ios_jit_debugger.subprocess, "run", run),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            self.assertEqual(automation.run_op(options), 0)

    def test_the_host_option_asks_the_host_for_its_run_state(self) -> None:
        status, sent, commands, printed = self.run_state("--host")
        self.assertEqual((status, sent, commands), (0, ["state"], []))
        self.assertEqual(json.loads(printed), {"ok": True, "state": 2})

    def test_the_tool_says_what_the_host_query_does(self) -> None:
        text = " ".join(automation.__doc__.split())
        self.assertIn("`state` reads the device's process list", text)
        self.assertIn("resumes a suspended process of the application it names", text)
        help_text = io.StringIO()
        with contextlib.redirect_stdout(help_text), self.assertRaises(SystemExit):
            automation.parse([*DEVICE, "state", "--help"])
        text = " ".join(help_text.getvalue().split())
        self.assertIn("--host", text)
        self.assertIn("resumes a suspended process", text)


class BeforeCommandScopeTests(unittest.TestCase):
    """The command a caller names to run before each device command belongs to
    one-shot commands: the ones that live on their own neither run it nor pass
    it to what they start (the supervisor, a detached watch, a watch started
    again in place, xcodebuild), which all take their environment from this
    process."""

    ONE_SHOT = ("tree", "state", "status", "stop", "launch", "activate", "tap", "screenshot")
    LONG_RUNNING = ("build", "start", "watch", "_supervise")

    def setUp(self) -> None:
        patcher = mock.patch.dict(os.environ, {automation.BEFORE_COMMAND_VARIABLE: "true"})
        patcher.start()
        self.addCleanup(patcher.stop)
        self.addCleanup(setattr, automation, "armed_before_command", "")

    def test_the_commands_that_live_on_their_own_are_the_ones_named(self) -> None:
        self.assertEqual(set(automation.LONG_RUNNING_COMMANDS), set(self.LONG_RUNNING))

    def test_a_one_shot_command_is_armed(self) -> None:
        for command in self.ONE_SHOT:
            with self.subTest(command=command):
                os.environ[automation.BEFORE_COMMAND_VARIABLE] = "true"
                automation.take_before_command(command)
                self.assertEqual(automation.armed_before_command, "true")
                self.assertNotIn(automation.BEFORE_COMMAND_VARIABLE, os.environ)

    def test_a_command_that_lives_on_its_own_is_not_armed_and_hands_on_nothing(self) -> None:
        for command in self.LONG_RUNNING:
            with self.subTest(command=command):
                os.environ[automation.BEFORE_COMMAND_VARIABLE] = "false"
                automation.take_before_command(command)
                self.assertEqual(automation.armed_before_command, "")
                self.assertNotIn(automation.BEFORE_COMMAND_VARIABLE, os.environ)
                # So that it asks nothing of the caller's command, whatever it is.
                automation.require_before_command()

    def test_main_takes_the_variable_before_it_runs_any_command(self) -> None:
        seen: list[dict[str, str]] = []

        def handler(options):
            seen.append(dict(os.environ))
            return 0

        for command, armed in (("status", "true"), ("watch", "")):
            with self.subTest(command=command):
                seen.clear()
                with (
                    mock.patch.object(automation, "command_status", handler),
                    mock.patch.object(automation, "command_watch", handler),
                ):
                    automation.main([*DEVICE, command])
                (environment,) = seen
                self.assertNotIn(automation.BEFORE_COMMAND_VARIABLE, environment)
                self.assertEqual(automation.armed_before_command, armed)
                os.environ[automation.BEFORE_COMMAND_VARIABLE] = "true"

    def test_a_command_that_does_not_end_in_time_is_a_refusal(self) -> None:
        automation.armed_before_command = "/bin/sleep 30"
        with (
            mock.patch.object(automation, "BEFORE_COMMAND_SECONDS", 0.3),
            self.assertRaises(automation.CommandRefused),
        ):
            automation.require_before_command()

    def test_words_that_cannot_be_split_are_a_refusal_when_a_device_command_is_next(self) -> None:
        automation.armed_before_command = "'an unclosed quote"
        with self.assertRaises(automation.CommandRefused):
            automation.require_before_command()
        automation.armed_before_command = ""
        automation.require_before_command()


class RunFileTests(unittest.TestCase):
    def test_the_run_file_of_the_last_sdk_is_the_last_by_number(self) -> None:
        names = [
            f"KernariumAutomation_iphoneos{sdk}-arm64.xctestrun"
            for sdk in ("100.0", "27.10", "27.2", "99.0", "27.3")
        ]
        ordered = sorted((Path("/x") / name for name in names), key=automation.run_file_order)
        self.assertEqual(
            [path.name.split("iphoneos")[1].split("-")[0] for path in ordered],
            ["27.2", "27.3", "27.10", "99.0", "100.0"],
        )


if __name__ == "__main__":
    unittest.main()
