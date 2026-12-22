#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A device run notices a system alert before it installs, and USB-only tools
are refused for a device that is not on this Mac's cable.

The check for a system alert (tests/integration/support/ios_device_alert.py)
reads SpringBoard's element tree through the UI automation host's ``tree``
command. Here it runs against trees the fake host
(fake_automation_host.py) prints, and against fake clients that end the ways a
host can fail: it names a fixed kind of alert and nothing the alert says, it
never acts on the alert, and a host that cannot be asked is said and does not
refuse the run. The cable check (``ios_device.require_usb_cable``) runs against
the transports devicectl reports, read from the fake devicectl of
fake_device_tools.py. The runners' use of both is tested with each runner
(test_android_runner.py, test_device_report_slots.py,
tests/tooling/android/test_android_cts_campaign.py). Every device identifier,
title and label here is invented, and nothing touches a device.
"""

from __future__ import annotations

import importlib.util
import json
import os
import pathlib
import shlex
import signal
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(HERE))
import fake_automation_host as hosts  # noqa: E402
import ios_device  # noqa: E402
import ios_device_alert as alert  # noqa: E402

DEVICE = "00000000-0000000000000000"
FAKE_HOST = (sys.executable, "-B", str(HERE / "fake_automation_host.py"))


def tree(mode: str) -> str:
    return hosts.render(hosts.ALERTS[mode])


class TreeKindTests(unittest.TestCase):
    def kind(self, mode: str) -> str | None:
        return alert.front_alert_kind(tree(mode))

    def test_a_tree_with_no_alert_has_none(self) -> None:
        # An icon labelled "Alert" is no alert.
        self.assertIsNone(self.kind("none"))

    def test_the_trust_prompt_is_known_by_its_lockdown_identifiers(self) -> None:
        self.assertEqual(self.kind("trust"), alert.TRUST_PROMPT)

    def test_the_trust_prompt_is_known_when_its_container_is_no_alert_element(self) -> None:
        self.assertEqual(self.kind("untyped-trust"), alert.TRUST_PROMPT)

    def test_the_local_network_prompt_is_known(self) -> None:
        self.assertEqual(self.kind("local-network"), alert.LOCAL_NETWORK_PROMPT)

    def test_any_other_alert_is_an_unknown_system_alert(self) -> None:
        self.assertEqual(self.kind("unknown"), alert.UNKNOWN_ALERT)
        self.assertEqual(alert.UNKNOWN_ALERT, "unknown system alert")

    def test_the_front_most_alert_gives_the_kind(self) -> None:
        # The last alert the tree lists is the one in front.
        self.assertEqual(self.kind("unknown-then-trust"), alert.TRUST_PROMPT)
        self.assertEqual(self.kind("trust-then-unknown"), alert.UNKNOWN_ALERT)

    def test_an_alert_is_judged_by_its_own_elements_only(self) -> None:
        sibling = (
            "    Window, 0x600000a05000, {{0.0, 0.0}, {100.0, 200.0}}\n"
            "      StaticText, 0x600000a05010, label: 'Local Network'\n"
        )
        text = hosts.render(hosts.UNKNOWN + sibling)
        self.assertEqual(alert.front_alert_kind(text), alert.UNKNOWN_ALERT)

    def test_an_icon_labelled_like_the_trust_prompt_is_no_alert(self) -> None:
        # The prompt is known with no Alert element only by one of its buttons'
        # identifiers: a label that reads like it proves nothing.
        icon = (
            "    Icon, 0x600000a06000, {{1.0, 1.0}, {10.0, 10.0}}, "
            "identifier: 'invented-icon', label: 'Trust This Computer?'\n"
        )
        self.assertIsNone(alert.front_alert_kind(hosts.render(icon)))
        text = "    StaticText, 0x600000a06010, label: 'Trust This Computer?'\n"
        self.assertIsNone(alert.front_alert_kind(hosts.render(text)))

    def test_the_trust_identifier_is_read_with_either_quote_or_none(self) -> None:
        for quoted in ("'{0}'", '"{0}"', "{0}"):
            with self.subTest(quoted=quoted):
                text = (
                    "    Button, 0x600000a06030, {{1.0, 1.0}, {10.0, 10.0}}, identifier: "
                    + quoted.format("com.apple.lockdown.ax.trust.invented")
                    + ", label: 'Invented'\n"
                )
                self.assertEqual(alert.front_alert_kind(hosts.render(text)), alert.TRUST_PROMPT)

    def test_a_label_that_holds_a_trust_identifier_is_no_alert_either(self) -> None:
        # Only an element's own identifier is the prompt's button.
        text = (
            "    Icon, 0x600000a06020, {{1.0, 1.0}, {10.0, 10.0}}, "
            "identifier: 'invented-icon', label: 'com.apple.lockdown.ax.trust.invented'\n"
        )
        self.assertIsNone(alert.front_alert_kind(hosts.render(text)))

    def test_an_alert_that_says_trust_this_computer_is_the_trust_prompt(self) -> None:
        said = (
            "    Alert, 0x600000a07000, {{10.0, 50.0}, {80.0, 100.0}}, label: 'Invented'\n"
            "      StaticText, 0x600000a07010, label: 'Trust This Computer?'\n"
        )
        self.assertEqual(alert.front_alert_kind(hosts.render(said)), alert.TRUST_PROMPT)

    def test_text_with_no_element_is_not_a_tree(self) -> None:
        for text in ("", '{"ok": true}', "Attributes: nothing\nElement subtree:\n"):
            with self.subTest(text=text), self.assertRaises(ValueError):
                alert.front_alert_kind(text)


class HostTests(unittest.TestCase):
    """The check against the fake host."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.state = pathlib.Path(directory.name)
        self.notes: list[str] = []
        patcher = mock.patch.dict(os.environ, {"FAKE_STATE": str(self.state)})
        patcher.start()
        self.addCleanup(patcher.stop)

    def check(self, mode: str, host=FAKE_HOST, seconds: float = 30) -> None:
        with mock.patch.dict(os.environ, {"FAKE_ALERT": mode}):
            alert.require_no_system_alert(
                DEVICE, host=host, seconds=seconds, note=self.notes.append
            )

    def entries(self) -> list[dict]:
        log = self.state / "commands.jsonl"
        entries = (
            [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
        )
        return [entry for entry in entries if entry["tool"] == "automation"]

    def asked(self) -> list[list[str]]:
        return [entry["args"] for entry in self.entries()]

    def test_an_alert_that_is_up_fails_the_check_and_names_its_kind(self) -> None:
        with self.assertRaises(alert.SystemAlertUp) as caught:
            self.check("trust")
        self.assertIn("a system alert is up: trust prompt", str(caught.exception))
        self.assertEqual(caught.exception.kind, alert.TRUST_PROMPT)
        # It is a device error, which every runner already ends a run on.
        self.assertIsInstance(caught.exception, ios_device.DeviceError)

    def test_each_kind_is_named_in_the_message(self) -> None:
        for mode, kind in (
            ("trust", "trust prompt"),
            ("local-network", "local network prompt"),
            ("unknown", "unknown system alert"),
        ):
            with self.subTest(mode=mode), self.assertRaises(alert.SystemAlertUp) as caught:
                self.check(mode)
            self.assertIn(f"a system alert is up: {kind}", str(caught.exception))

    def test_no_alert_passes_and_says_so(self) -> None:
        self.check("none")
        self.assertEqual(self.notes, ["system alert check: no system alert is up"])

    def test_an_unknown_alert_fails_and_repeats_none_of_its_words(self) -> None:
        with self.assertRaises(alert.SystemAlertUp) as caught:
            self.check("unknown")
        message = str(caught.exception)
        self.assertIn("a system alert is up: unknown system alert", message)
        for word in ("Secret", "invented", "Go"):
            self.assertNotIn(word, message)
        self.assertEqual(self.notes, [])

    def test_the_tree_is_read_whole_however_long_it_is(self) -> None:
        # More than a pipe holds, with a byte that is no text and no final line end.
        client = "import sys; sys.stdout.buffer.write(b'Application\\n' * 40000 + b'end \\xff')"
        tree, unread = alert.ask_host(DEVICE, (sys.executable, "-c", client), 30)
        self.assertEqual(unread, "")
        self.assertEqual(tree, "Application\n" * 40000 + "end \ufffd")

    def test_a_host_that_cannot_be_asked_is_said_and_the_run_goes_on(self) -> None:
        cases = {
            "nohost": "no automation host is serving the device",
            "fail": "the automation host could not read SpringBoard",
            "garbage": "the automation host's answer was not an element tree",
        }
        for mode, reason in cases.items():
            self.notes.clear()
            with self.subTest(mode=mode):
                self.check(mode)
                self.assertEqual(
                    self.notes,
                    [f"system alert check: not made ({reason}); the run goes on without it"],
                )

    def test_a_host_that_does_not_answer_in_time_is_said_and_the_run_goes_on(self) -> None:
        self.check("slow", seconds=1)
        self.assertEqual(len(self.notes), 1)
        self.assertIn("the automation host did not answer in time", self.notes[0])

    def test_a_volume_that_cannot_hold_a_file_does_not_fail_the_check(self) -> None:
        # The client's answer is held in memory: where temporary files go (a
        # full volume, here one that is not there) is of no concern to it.
        nowhere = str(self.state / "no-such-directory")
        with mock.patch.object(tempfile, "tempdir", nowhere):
            with self.assertRaises(alert.SystemAlertUp) as caught:
                self.check("trust")
            self.check("none")
        self.assertEqual(caught.exception.kind, alert.TRUST_PROMPT)
        self.assertEqual(self.notes, ["system alert check: no system alert is up"])

    def test_no_command_named_for_each_device_command_gives_the_client_none(self) -> None:
        self.check("none")
        (entry,) = self.entries()
        self.assertEqual(entry["before"], "")

    def test_the_command_named_for_each_device_command_reaches_the_client(self) -> None:
        before = ("/path with space/lease", "renew", "label", "3600")
        with mock.patch.dict(os.environ, {"FAKE_ALERT": "none"}):
            alert.require_no_system_alert(
                DEVICE, host=FAKE_HOST, before=before, seconds=30, note=self.notes.append
            )
        (entry,) = self.entries()
        self.assertEqual(shlex.split(entry["before"]), list(before))

    def test_a_client_that_a_refusal_ended_raises_command_refused(self) -> None:
        with self.assertRaises(alert.CommandRefused) as caught:
            with mock.patch.dict(os.environ, {"FAKE_ALERT": "refused"}):
                alert.require_no_system_alert(
                    DEVICE, host=FAKE_HOST, before=("lease", "renew"), note=self.notes.append
                )
        self.assertIsInstance(caught.exception, ios_device.DeviceError)
        self.assertEqual(self.notes, [])
        # The status means that only for a caller that named such a command.
        self.check("refused")
        self.assertEqual(
            self.notes,
            [
                "system alert check: not made (the automation host could not read "
                "SpringBoard); the run goes on without it"
            ],
        )

    def test_a_status_of_1_is_no_refusal_for_a_caller_that_named_a_command(self) -> None:
        # Only the client's own status for a refused command is one: a client
        # that failed, as any other, leaves the run going.
        with mock.patch.dict(os.environ, {"FAKE_ALERT": "fail"}):
            alert.require_no_system_alert(
                DEVICE, host=FAKE_HOST, before=("lease", "renew"), note=self.notes.append
            )
        self.assertEqual(
            self.notes,
            [
                "system alert check: not made (the automation host could not read "
                "SpringBoard); the run goes on without it"
            ],
        )

    def test_a_command_in_the_callers_environment_is_not_the_checks(self) -> None:
        # The variable a caller's own environment holds names a command for the
        # caller's purpose: a check that names none runs none, and one that
        # names a command runs that one only.
        ambient = {alert.BEFORE_COMMAND: "/path/of/the/callers/command"}
        with mock.patch.dict(os.environ, ambient):
            self.check("none")
            with mock.patch.dict(os.environ, {"FAKE_ALERT": "none"}):
                alert.require_no_system_alert(
                    DEVICE, host=FAKE_HOST, before=("lease", "renew"), note=self.notes.append
                )
        first, second = self.entries()
        self.assertEqual(first["before"], "")
        self.assertEqual(shlex.split(second["before"]), ["lease", "renew"])

    def test_a_host_that_does_not_answer_is_ended_with_everything_it_started(self) -> None:
        pidfile = self.state / "started.pid"
        script = 'sleep 300 & echo "$!" > "$0"; wait'
        host = ("/bin/sh", "-c", script, str(pidfile))
        self.check("none", host=host, seconds=1)
        self.assertIn("did not answer in time", self.notes[0])
        pid = int(pidfile.read_text())
        self.addCleanup(self.end_process, pid)
        deadline = time.monotonic() + 10
        while self.alive(pid) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(self.alive(pid), "what the client started outlived the question")

    @staticmethod
    def alive(pid: int) -> bool:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        return True

    @staticmethod
    def end_process(pid: int) -> None:
        """Ends the process of a pid this test recorded."""
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    def test_a_caller_that_cannot_wait_is_refused_for_a_host_that_does_not_answer(self) -> None:
        with self.assertRaises(alert.QuestionTimedOut) as caught:
            with mock.patch.dict(os.environ, {"FAKE_ALERT": "slow"}):
                alert.require_no_system_alert(
                    DEVICE,
                    host=FAKE_HOST,
                    seconds=1,
                    refuse_on_timeout=True,
                    note=self.notes.append,
                )
        self.assertIsInstance(caught.exception, ios_device.DeviceError)
        self.assertEqual(self.notes, [])
        # A host that answers at once, for the same caller, is no refusal; and
        # neither is one that says it is not serving.
        for mode in ("none", "nohost"):
            with mock.patch.dict(os.environ, {"FAKE_ALERT": mode}):
                alert.require_no_system_alert(
                    DEVICE, host=FAKE_HOST, seconds=30, refuse_on_timeout=True, note=lambda _: None
                )

    def test_a_client_that_cannot_be_started_is_said_and_the_run_goes_on(self) -> None:
        self.check("none", host=(str(self.state / "no-such-client"),))
        self.assertEqual(len(self.notes), 1)
        self.assertIn("the automation host's client could not be started", self.notes[0])

    def test_what_the_host_printed_never_reaches_a_note(self) -> None:
        for mode in ("none", "garbage", "nohost", "fail", "untyped-trust"):
            with self.subTest(mode=mode):
                try:
                    self.check(mode)
                except alert.SystemAlertUp as caught:
                    self.notes.append(str(caught))
        for note in self.notes:
            for word in ("Invented", "invented", "Springboard", "pid", "0x6000", DEVICE):
                self.assertNotIn(word, note)

    def test_the_host_is_asked_once_for_springboards_tree_and_for_nothing_else(self) -> None:
        self.check("none")
        # No tap, key, launch or other command: the alert is left to its owner.
        self.assertEqual(
            self.asked(),
            [["--device", DEVICE, "--bundle", "com.apple.springboard", "--timeout", "60", "tree"]],
        )

    def test_an_alert_is_never_answered_or_dismissed(self) -> None:
        with self.assertRaises(alert.SystemAlertUp):
            self.check("trust")
        (arguments,) = self.asked()
        self.assertEqual(arguments[-1], "tree")
        for action in ("tap", "key", "drag", "type", "launch", "activate", "terminate", "siri"):
            self.assertNotIn(action, arguments)


class ClientContractTests(unittest.TestCase):
    """The words the check sends are ones the real client reads as a read."""

    def load_client(self):
        script = REPOSITORY / "Kernarium" / "scripts" / "ipad-automation.py"
        spec = importlib.util.spec_from_file_location("ipad_automation", script)
        assert spec is not None and spec.loader is not None
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module

    def test_the_default_client_is_the_repositorys_automation_script(self) -> None:
        self.assertEqual(alert.HOST_COMMAND[0], sys.executable)
        script = pathlib.Path(alert.HOST_COMMAND[1])
        self.assertEqual(script, REPOSITORY / "Kernarium" / "scripts" / "ipad-automation.py")
        self.assertTrue(script.is_file())

    def test_the_client_reads_the_command_as_one_tree_of_springboard(self) -> None:
        client = self.load_client()
        seen: list[list[str]] = []

        class Started:
            returncode = client.EXIT_NO_HOST

            def __init__(self, command, **_):
                seen.append(command)

            def communicate(self, timeout=None):
                return b"", None

        with mock.patch.object(alert.subprocess, "Popen", Started):
            alert.require_no_system_alert(DEVICE, note=lambda line: None)
        (command,) = seen
        options = client.parse(command[2:])
        self.assertEqual(
            (options.command, options.bundle, options.device),
            ("tree", alert.SPRINGBOARD, DEVICE),
        )
        self.assertEqual(client.build_command(options), {"op": "tree"})
        # The client sends it without asking the device anything first, and
        # it is no command that needs the owner's approval.
        self.assertTrue(client.acting_allowed(options))
        self.assertNotIn("tree", client.APPROVAL_GUARDED_COMMANDS)
        # The status the check reads as "no host" is the client's.
        self.assertEqual(alert.EXIT_NO_HOST, client.EXIT_NO_HOST)


class ClientBeforeCommandTests(unittest.TestCase):
    """The real client, against a fake ``xcrun``, with a command named to run
    before each device command. One ``tree`` question makes three device
    commands: it reads the host's heartbeat, writes the request, and reads the
    reply."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = pathlib.Path(directory.name).resolve()
        self.bin = self.root / "bin"
        self.bin.mkdir()
        # Each call is one line in `devicectl.calls`: copy from or copy to.
        (self.bin / "xcrun").write_text(
            f"""#!/bin/sh
printf '%s %s\\n' "$4" "$5" >> "{self.root}/devicectl.calls"
kind="$3 $4"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --source) source=$2 ;;
    --destination) destination=$2 ;;
  esac
  shift
done
case "$source" in
  */state.json) echo '{{}}' > "$destination" ;;
  */outbox/*) printf '%s' '{{"ok":true,"tree":"Application, 0x1"}}' > "$destination" ;;
esac
case "$kind" in
  "info apps") printf '%s' '{{"result":{{"apps":[{{"bundleIdentifier":"com.imxieyi.andarium","url":"file:///private/var/containers/Bundle/Application/X/Andarium.app/"}}]}}}}' ;;
  "info processes") printf '%s' '{{"result":{{"runningProcesses":[]}}}}' ;;
esac
"""
        )
        (self.bin / "xcrun").chmod(0o700)
        # The command named to run first: it counts its calls, and refuses from
        # the call whose number is in `refuse-from` on.
        self.before = self.root / "before"
        self.before.write_text(
            f"""#!/bin/sh
echo run >> "{self.root}/before.calls"
[ -f "{self.root}/refuse-from" ] &&
  [ "$(wc -l < "{self.root}/before.calls")" -ge "$(cat "{self.root}/refuse-from")" ] && exit 1
exit 0
"""
        )
        self.before.chmod(0o700)
        patcher = mock.patch.dict(
            os.environ,
            {
                "PATH": f"{self.bin}:/usr/bin:/bin",
                "KERNARIUM_AUTOMATION_STATE_DIR": str(self.root / "state"),
            },
        )
        patcher.start()
        self.addCleanup(patcher.stop)
        # What a caller's own environment names is none of these tests' business.
        os.environ.pop(alert.BEFORE_COMMAND, None)

    def count(self, name: str) -> int:
        path = self.root / name
        return len(path.read_text().splitlines()) if path.exists() else 0

    def run_client(
        self, *words: str, bundle: str = alert.SPRINGBOARD, named: str | None = None
    ) -> subprocess.CompletedProcess[str]:
        """The client's command `words` for `bundle`, with `named` as the
        command to run before each device command (the variable as it stands)."""
        environment = dict(os.environ)
        if named is not None:
            environment[alert.BEFORE_COMMAND] = named
        return subprocess.run(
            [*alert.HOST_COMMAND, "--device", DEVICE, "--bundle", bundle]
            + ["--timeout", "10", *words],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            env=environment,
            timeout=60,
        )

    def client(self, *before: str) -> subprocess.CompletedProcess[str]:
        return self.run_client("tree", named=shlex.join(before) if before else None)

    def test_a_client_that_is_given_no_command_runs_none(self) -> None:
        done = self.client()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.count("devicectl.calls"), 3)
        self.assertEqual(self.count("before.calls"), 0)

    def test_the_command_runs_before_each_device_command(self) -> None:
        done = self.client(str(self.before))
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.count("devicectl.calls"), 3)
        self.assertEqual(self.count("before.calls"), 3)

    def test_a_refusal_ends_the_client_before_the_device_command_it_guards(self) -> None:
        for refused in (1, 2, 3):
            with self.subTest(refused=refused):
                for name in ("devicectl.calls", "before.calls"):
                    (self.root / name).unlink(missing_ok=True)
                (self.root / "refuse-from").write_text(str(refused))
                done = self.client(str(self.before))
                self.assertEqual(done.returncode, alert.EXIT_COMMAND_REFUSED)
                # The calls before it were made, and none after it.
                self.assertEqual(self.count("devicectl.calls"), refused - 1)
                self.assertEqual(self.count("before.calls"), refused)
                self.assertIn("no further device command was made", done.stderr)

    def test_a_command_that_cannot_run_is_a_refusal(self) -> None:
        done = self.client(str(self.root / "no-such-command"))
        self.assertEqual(done.returncode, alert.EXIT_COMMAND_REFUSED)
        self.assertEqual(self.count("devicectl.calls"), 0)

    def test_words_that_cannot_be_split_are_a_refusal_and_no_traceback(self) -> None:
        for named in ("'an unclosed quote", 'a "b', "a\\"):
            with self.subTest(named=named):
                done = self.run_client("tree", named=named)
                self.assertEqual(done.returncode, alert.EXIT_COMMAND_REFUSED, done.stderr)
                self.assertNotIn("Traceback", done.stderr)
                self.assertIn("no further device command was made", done.stderr)
                self.assertEqual(self.count("devicectl.calls"), 0)

    def test_a_command_in_a_directory_with_a_space_runs(self) -> None:
        # The words are split as a shell would, not at every space.
        directory = self.root / "a directory"
        directory.mkdir()
        spaced = directory / "before"
        spaced.write_text(self.before.read_text())
        spaced.chmod(0o700)
        done = self.run_client("tree", named=shlex.join([str(spaced)]))
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.count("before.calls"), 3)

    def test_a_command_with_an_argument_that_holds_a_space_gets_it_whole(self) -> None:
        script = self.root / "argument"
        script.write_text(
            f'#!/bin/sh\n[ "$1" = "one argument" ] && echo ok >> "{self.root}/arg.ok"\n'
        )
        script.chmod(0o700)
        done = self.run_client("tree", named=shlex.join([str(script), "one argument"]))
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.count("arg.ok"), 3)

    def test_the_default_state_query_runs_the_command_before_each_listing(self) -> None:
        bundle = "com.imxieyi.andarium"
        done = self.run_client("state", bundle=bundle, named=shlex.join([str(self.before)]))
        self.assertEqual(done.returncode, 0, done.stderr)
        # The list of applications and the list of processes: two device commands.
        self.assertEqual((self.count("devicectl.calls"), self.count("before.calls")), (2, 2))
        # Refused before the first: no device command; before the second: one.
        for refused, made in ((1, 0), (2, 1)):
            with self.subTest(refused=refused):
                for name in ("devicectl.calls", "before.calls"):
                    (self.root / name).unlink(missing_ok=True)
                (self.root / "refuse-from").write_text(str(refused))
                done = self.run_client("state", bundle=bundle, named=shlex.join([str(self.before)]))
                self.assertEqual(done.returncode, alert.EXIT_COMMAND_REFUSED, done.stderr)
                self.assertEqual(self.count("devicectl.calls"), made)

    def test_a_launch_and_an_activation_run_the_command_before_the_report_count(self) -> None:
        for command in ("launch", "activate"):
            for name in ("devicectl.calls", "before.calls", "refuse-from"):
                (self.root / name).unlink(missing_ok=True)
            with self.subTest(command=command):
                bundle = "com.imxieyi.Kernarium"
                named = shlex.join([str(self.before)])
                # Without a refusal the count is made (its device command is
                # the one the command ran before).
                done = self.run_client(command, bundle=bundle, named=named)
                self.assertNotEqual(done.returncode, alert.EXIT_COMMAND_REFUSED, done.stderr)
                self.assertGreaterEqual(self.count("devicectl.calls"), 1)
                self.assertEqual(self.count("before.calls"), self.count("devicectl.calls"))
                for name in ("devicectl.calls", "before.calls"):
                    (self.root / name).unlink(missing_ok=True)
                (self.root / "refuse-from").write_text("1")
                done = self.run_client(command, bundle=bundle, named=named)
                self.assertEqual(done.returncode, alert.EXIT_COMMAND_REFUSED, done.stderr)
                self.assertEqual(self.count("devicectl.calls"), 0)

    def test_a_command_in_the_environment_the_check_does_not_name_is_not_run(self) -> None:
        # The caller's own variable (a lease it holds for something else).
        with mock.patch.dict(os.environ, {alert.BEFORE_COMMAND: str(self.before)}):
            alert.require_no_system_alert(DEVICE, note=lambda _: None)
        self.assertEqual(self.count("devicectl.calls"), 3)
        self.assertEqual(self.count("before.calls"), 0)

    def test_the_status_is_the_clients_own(self) -> None:
        script = REPOSITORY / "Kernarium" / "scripts" / "ipad-automation.py"
        spec = importlib.util.spec_from_file_location("ipad_automation_status", script)
        assert spec is not None and spec.loader is not None
        client = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(client)
        self.assertEqual(alert.EXIT_COMMAND_REFUSED, client.EXIT_COMMAND_REFUSED)
        self.assertEqual(alert.BEFORE_COMMAND, client.BEFORE_COMMAND_VARIABLE)
        taken = {client.EXIT_FAILED, client.EXIT_NO_HOST, client.EXIT_NEEDS_APPROVAL}
        taken |= {client.EXIT_WATCH_GAVE_UP, client.EXIT_WATCH_LOCKED, client.EXIT_WATCH_STUCK}
        taken |= {client.EXIT_WATCH_CANNOT_OBSERVE, client.EXIT_WATCH_REMAINDER}
        taken.add(client.ios_device_reports.EXIT_REPORTS_SHORT)
        self.assertNotIn(client.EXIT_COMMAND_REFUSED, taken)

    def test_the_check_raises_command_refused_for_a_client_a_refusal_ended(self) -> None:
        (self.root / "refuse-from").write_text("2")
        with self.assertRaises(alert.CommandRefused):
            alert.require_no_system_alert(DEVICE, before=(str(self.before),), note=print)
        self.assertEqual(self.count("devicectl.calls"), 1)


class FakeDevicectl(unittest.TestCase):
    """The fake devicectl of fake_device_tools.py on PATH."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = pathlib.Path(directory.name)
        (root / "state").mkdir()
        (root / "bin").mkdir()
        wrapper = root / "bin" / "xcrun"
        wrapper.write_text(
            f'#!/bin/sh\nexec {sys.executable} -S -B {HERE / "fake_device_tools.py"} xcrun "$@"\n'
        )
        wrapper.chmod(wrapper.stat().st_mode | stat.S_IXUSR)
        self.root = root
        patcher = mock.patch.dict(
            os.environ,
            {"PATH": f"{root / 'bin'}:/usr/bin:/bin", "FAKE_STATE": str(root / "state")},
        )
        patcher.start()
        self.addCleanup(patcher.stop)

    def transport(self, answer: str) -> str | None:
        with mock.patch.dict(os.environ, {"FAKE_TRANSPORT": answer}):
            return ios_device.device_transport(DEVICE)


class TransportTests(FakeDevicectl):
    def test_devicectl_names_the_transport_of_a_device(self) -> None:
        self.assertEqual(self.transport("wired"), "wired")
        self.assertEqual(self.transport("localNetwork"), "localNetwork")

    def test_an_answer_that_names_no_transport_is_none(self) -> None:
        self.assertIsNone(self.transport("none"))
        with mock.patch.dict(os.environ, {"FAKE_UDID": "fail"}):
            self.assertIsNone(self.transport("wired"))

    def test_the_dictionary_that_replaces_the_deprecated_key_names_the_transport(self) -> None:
        with mock.patch.dict(os.environ, {"FAKE_TRANSPORT_LAYOUT": "properties"}):
            self.assertEqual(self.transport("wired"), "wired")
            self.assertEqual(self.transport("localNetwork"), "localNetwork")
            self.assertIsNone(self.transport("none"))
            with mock.patch.dict(os.environ, {"FAKE_TRANSPORT": "wired"}):
                ios_device.require_usb_cable(DEVICE, "iproxy")

    def test_a_missing_devicectl_is_none(self) -> None:
        with mock.patch.dict(os.environ, {"PATH": str(self.root / "empty")}):
            self.assertIsNone(ios_device.device_transport(DEVICE))

    def test_the_text_of_an_answer_is_read_for_its_transport_only(self) -> None:
        def details(properties) -> str:
            return json.dumps({"result": {"connectionProperties": properties}})

        self.assertEqual(ios_device.transport_of(details({"transportType": "wired"})), "wired")
        self.assertEqual(
            ios_device.transport_of(details({"transportType": "localNetwork"}).encode()),
            "localNetwork",
        )
        # The key devicectl deprecates, and the dictionary that replaces it.
        replaced = json.dumps(
            {"result": {"properties": {"connection": {"transportType": "wired"}}}}
        )
        self.assertEqual(ios_device.transport_of(replaced), "wired")
        self.assertEqual(
            ios_device.transport_of(replaced.replace("wired", "localNetwork")), "localNetwork"
        )
        both = {"connectionProperties": {"transportType": "wired"}, "properties": {}}
        self.assertEqual(ios_device.transport_of(json.dumps({"result": both})), "wired")
        for text in (
            json.dumps({"result": {"properties": {"connection": {"transportType": 3}}}}),
            json.dumps({"result": {"properties": {"connection": None}}}),
            json.dumps({"result": {"properties": []}}),
            details({}),
            details({"transportType": ""}),
            details({"transportType": 3}),
            details(None),
            json.dumps({"result": {}}),
            json.dumps({"result": []}),
            json.dumps([]),
            "not json",
            "",
        ):
            with self.subTest(text=text):
                self.assertIsNone(ios_device.transport_of(text))


class UsbCableTests(FakeDevicectl):
    def refusal(self, answer: str, tool: str = "iproxy") -> str:
        with mock.patch.dict(os.environ, {"FAKE_TRANSPORT": answer}):
            with self.assertRaises(ios_device.DeviceError) as caught:
                ios_device.require_usb_cable(DEVICE, tool)
        return str(caught.exception)

    def test_a_usb_tool_is_allowed_for_a_device_on_this_macs_cable(self) -> None:
        with mock.patch.dict(os.environ, {"FAKE_TRANSPORT": "wired"}):
            ios_device.require_usb_cable(DEVICE, "iproxy")
            ios_device.require_usb_cable(DEVICE, "idevicecrashreport")

    def test_a_usb_tool_is_refused_for_a_device_reached_over_the_network(self) -> None:
        message = self.refusal("localNetwork")
        self.assertEqual(
            message,
            "iproxy reaches a device only over this Mac's USB cable, and this device is "
            "reached over the network; iproxy was not started",
        )
        self.assertIn("idevicecrashreport", self.refusal("localNetwork", "idevicecrashreport"))

    def test_a_usb_tool_is_refused_for_a_device_whose_transport_is_not_read(self) -> None:
        message = self.refusal("none")
        self.assertIn("the device's transport could not be read", message)
        self.assertIn("iproxy was not started", message)

    def test_a_transport_of_another_name_is_not_this_macs_cable(self) -> None:
        # The word devicectl uses is not repeated: no value of its reaches a message.
        message = self.refusal("invented-link")
        self.assertIn("this device is not connected by it", message)
        self.assertNotIn("invented-link", message)

    def test_the_refusal_is_a_typed_device_error(self) -> None:
        with mock.patch.dict(os.environ, {"FAKE_TRANSPORT": "localNetwork"}):
            with self.assertRaises(ios_device.NotOnCable) as caught:
                ios_device.require_usb_cable(DEVICE, "iproxy")
        self.assertIsInstance(caught.exception, ios_device.DeviceError)

    def test_a_refusal_names_no_device(self) -> None:
        for answer in ("localNetwork", "none", "other"):
            with self.subTest(answer=answer):
                self.assertNotIn(DEVICE, self.refusal(answer))

    def test_the_transport_can_be_given(self) -> None:
        ios_device.require_usb_cable(DEVICE, "iproxy", transport=lambda _device: "wired")
        with self.assertRaises(ios_device.DeviceError):
            ios_device.require_usb_cable(DEVICE, "iproxy", transport=lambda _device: None)


if __name__ == "__main__":
    unittest.main()
