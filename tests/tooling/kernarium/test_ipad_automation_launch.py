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
    "wait": ["--id", "home-jit-status"],
    "exists": ["--label", "Start"],
    "drag": ["10", "20", "30", "40"],
    "type": ["text"],
    "key": ["return"],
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
                    status, sent, _ = self.run_operation(
                        name, arguments, application=application, state=1
                    )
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


class StateTests(unittest.TestCase):
    """`state` reads the device's process list, which starts and resumes
    nothing; only `state --host` asks the host, whose query resumes a
    suspended process of the application it names."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.state_dir = Path(scratch.name) / "state"

    def run_state(self, *arguments: str, application=ANDARIUM, pids=(), failure=None):
        """Runs `state`; returns the status, what was sent to the host, which
        (device, process) the process list was read for, and what it printed."""
        sent: list[str] = []
        listed: list[tuple[str, str]] = []

        def send(options, command, timeout):
            sent.append(command["op"])
            return {"ok": True, "state": 2}

        def application_pids(device, process):
            listed.append((device, process))
            if failure is not None:
                raise failure
            return set(pids)

        options = automation.parse(
            [*DEVICE, "--state-dir", str(self.state_dir), *application, "state", *arguments]
        )
        output = io.StringIO()
        with (
            mock.patch.object(automation, "send", send),
            mock.patch.object(automation.ios_jit_debugger, "application_pids", application_pids),
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            status = automation.run_op(options)
        return status, sent, listed, output.getvalue()

    def test_the_default_query_reads_the_process_list_and_asks_no_host(self) -> None:
        status, sent, listed, printed = self.run_state(pids=(31, 17))
        self.assertEqual((status, sent), (0, []))
        self.assertEqual(listed, [(DEVICE[1], "Andarium")])
        self.assertEqual(
            json.loads(printed),
            {"ok": True, "running": True, "process": "Andarium", "pids": [17, 31]},
        )

    def test_an_application_with_no_process_is_not_running(self) -> None:
        status, sent, _, printed = self.run_state()
        self.assertEqual((status, sent), (0, []))
        self.assertEqual(json.loads(printed)["running"], False)
        self.assertEqual(json.loads(printed)["pids"], [])

    def test_the_process_asked_for_is_the_one_the_reports_are_filed_under(self) -> None:
        cases = {"com.imxieyi.Kernarium": "Kernarium", "com.example.Orchid": "Orchid"}
        cases.update({bundle: "Andarium" for bundle in COPIES})
        for bundle, process in cases.items():
            with self.subTest(bundle=bundle):
                _, sent, listed, _ = self.run_state(application=["--bundle", bundle])
                self.assertEqual((sent, [name for _, name in listed]), ([], [process]))

    def test_it_needs_no_host_that_serves(self) -> None:
        options = automation.parse([*DEVICE, "--state-dir", str(self.state_dir), "state"])

        def no_host(*_):
            raise automation.NoHost("the host is not running")

        with (
            mock.patch.object(automation, "send", no_host),
            mock.patch.object(automation.ios_jit_debugger, "application_pids", lambda *_: set()),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            self.assertEqual(automation.run_op(options), 0)

    def test_a_process_list_that_cannot_be_read_fails_and_does_not_ask_the_host(self) -> None:
        for failure in (
            automation.ios_jit_debugger.DebuggerError("the device did not list its processes"),
            subprocess.TimeoutExpired("devicectl", 60),
        ):
            with self.subTest(failure=type(failure).__name__):
                status, sent, _, printed = self.run_state(failure=failure)
                self.assertEqual((status, sent), (automation.EXIT_FAILED, []))
                reply = json.loads(printed)
                self.assertFalse(reply["ok"])
                self.assertIn("process list", reply["error"])

    def test_the_host_option_asks_the_host_for_its_run_state(self) -> None:
        status, sent, listed, printed = self.run_state("--host", pids=(5,))
        self.assertEqual((status, sent, listed), (0, ["state"], []))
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


if __name__ == "__main__":
    unittest.main()
