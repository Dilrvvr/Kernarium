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
import stat
import sys
import tempfile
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

    def asked(self) -> list[list[str]]:
        log = self.state / "commands.jsonl"
        entries = (
            [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
        )
        return [entry["args"] for entry in entries if entry["tool"] == "automation"]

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

        def completed(command, **_):
            seen.append(command)
            return mock.Mock(returncode=client.EXIT_NO_HOST)

        with mock.patch.object(alert.subprocess, "run", completed):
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
        for text in (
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
