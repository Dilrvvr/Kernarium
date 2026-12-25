#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The iPad automation script sends hardware keys XCTest actually delivers.

On a device, XCTest synthesizes nothing that reaches the application for the
characters of XCUIKeyboardKey.return, .delete and .escape, or for a
backspace, and still reports success; "\\n" produces the real Return key. The
script resolves key names before a command reaches the host, so `key return`
must send "\\n" and a key XCTest would drop must fail with a working route
instead of silently succeeding.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import importlib.util
import json  # noqa: E402
from pathlib import Path
import signal  # noqa: E402
import subprocess  # noqa: E402
import tempfile  # noqa: E402
import unittest
from unittest import mock  # noqa: E402


SCRIPT = Path(__file__).resolve().parents[3] / "Kernarium/scripts/ipad-automation.py"
SPEC = importlib.util.spec_from_file_location("ipad_automation", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
automation = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(automation)
REAL_PUSH = automation.push

DEVICE = ["--device", "00000000-0000000000000000"]


def key_command(*arguments: str) -> dict:
    return automation.build_command(automation.parse([*DEVICE, "key", *arguments]))


class KeyCommandTests(unittest.TestCase):
    def test_return_is_sent_as_the_character_xctest_delivers(self) -> None:
        self.assertEqual(key_command("return"), {"op": "key", "key": "\n", "modifiers": []})
        self.assertEqual(key_command("return", "--modifiers", "shift,control")["key"], "\n")
        # A carriage return names the same key.
        self.assertEqual(key_command("\r")["key"], "\n")

    def test_named_keys_resolve_to_xcuikeyboardkey_characters(self) -> None:
        # The arrows are XCUIKeyboardKey's iOS values. Its macOS values,
        # U+F700 to U+F703, press nothing on a device.
        for name, character in (
            ("tab", "\t"),
            ("space", " "),
            ("up", "\u2191"),
            ("down", "\u2193"),
            ("left", "\u2190"),
            ("right", "\u2192"),
        ):
            with self.subTest(name=name):
                self.assertEqual(key_command(name)["key"], character)

    def test_characters_pass_through(self) -> None:
        self.assertEqual(
            key_command("c", "--modifiers", "control"),
            {"op": "key", "key": "c", "modifiers": ["control"]},
        )
        self.assertEqual(key_command("\n")["key"], "\n")

    def test_keys_xctest_drops_are_refused_with_a_working_route(self) -> None:
        for key, route in (
            ("delete", "type $'\\x7f'"),
            ("\x7f", "type $'\\x7f'"),
            ("\b", "type $'\\x7f'"),
            ("escape", "tap --label Escape"),
            ("\x1b", "tap --label Escape"),
        ):
            with self.subTest(key=repr(key)):
                with self.assertRaises(ValueError) as refused:
                    key_command(key)
                self.assertIn(route, str(refused.exception))

    def test_unknown_names_are_refused(self) -> None:
        with self.assertRaises(ValueError):
            key_command("enter")

    def test_only_single_utf16_characters_reach_the_host(self) -> None:
        # XCTest's typeKey raises an Objective-C exception for anything but
        # one UTF-16 code unit, which a host cannot survive.
        for key in ("UIKeyInputUpArrow", "", "ab", "\U0001f600", "e\u0301"):
            with self.subTest(key=repr(key)):
                with self.assertRaises(ValueError):
                    key_command(key)
        self.assertEqual(key_command("\u00e9")["key"], "\u00e9")


def keys_command(*arguments: str) -> dict:
    return automation.build_command(automation.parse([*DEVICE, "keys", *arguments]))


class KeysCommandTests(unittest.TestCase):
    """`keys` presses several keys in one command, each with its own modifiers."""

    def test_each_key_carries_its_modifiers(self) -> None:
        self.assertEqual(
            keys_command("tab", "shift+tab", "control+option+space", "return", "a"),
            {
                "op": "keys",
                "keys": [
                    {"key": "\t", "modifiers": []},
                    {"key": "\t", "modifiers": ["shift"]},
                    {"key": " ", "modifiers": ["control", "option"]},
                    {"key": "\n", "modifiers": []},
                    {"key": "a", "modifiers": []},
                ],
                "gap": 0.1,
                "lead": 1.0,
                "within": 120,
            },
        )

    def test_a_plus_is_a_key_too(self) -> None:
        self.assertEqual(
            keys_command("+", "shift++")["keys"],
            [{"key": "+", "modifiers": []}, {"key": "+", "modifiers": ["shift"]}],
        )

    def test_a_wrong_key_refuses_the_whole_command(self) -> None:
        for spec in ("delete", "command+escape", "meta+a", "shift+", "ab"):
            with self.subTest(spec=spec):
                with self.assertRaises(ValueError):
                    keys_command("tab", spec)

    def test_the_pauses_stay_short_enough_to_keep_the_keyboard(self) -> None:
        self.assertEqual(keys_command("a", "--gap", "0", "--lead", "2")["lead"], 2.0)
        for arguments in (("--gap", "2.5"), ("--lead", "3"), ("--gap", "-1"), ("--lead", "nan")):
            with self.subTest(arguments=arguments):
                with self.assertRaises(ValueError):
                    keys_command("a", *arguments)

    def test_one_command_presses_a_limited_number_of_keys(self) -> None:
        self.assertEqual(len(keys_command(*["a"] * 64, "--gap", "0")["keys"]), 64)
        with self.assertRaisesRegex(ValueError, "at most 64 keys"):
            keys_command(*["a"] * 65, "--gap", "0")

    def test_the_pauses_of_one_command_add_up_to_a_limited_time(self) -> None:
        self.assertEqual(len(keys_command(*["a"] * 15, "--gap", "2")["keys"]), 15)
        with self.assertRaisesRegex(ValueError, "the pauses add up to 31 s"):
            keys_command(*["a"] * 16, "--gap", "2")
        # and to less than the time the sender waits
        with self.assertRaisesRegex(ValueError, "at most 5 s"):
            automation.build_command(
                automation.parse(
                    [*DEVICE, "--timeout", "5", "keys", "a", "a", "a", "--lead", "2", "--gap", "2"]
                )
            )

    def test_a_shortcut_that_leaves_the_application_is_not_pressed(self) -> None:
        for spec in (
            "command+space",
            "command+tab",
            "command+h",
            "command+H",
            "shift+command+tab",
            "command+option+d",
            "option+command+D",
            "command+shift+3",
            "shift+command+4",
            "command+shift+#",
        ):
            with self.subTest(spec=spec):
                with self.assertRaisesRegex(ValueError, "are the system's"):
                    keys_command("a", spec)
        kept = ("shift+tab", "command+a", "control+space", "command+d", "command+3", "option+d")
        self.assertEqual(len(keys_command(*kept)["keys"]), len(kept))

    def test_keys_are_pressed_only_with_one_of_our_applications(self) -> None:
        for bundle in (
            "com.apple.springboard",
            "com.apple.mobilesafari",
            "com.imxieyiother.App",
            "com.imxieyi.KernariumAutomation",
            "com.imxieyi.KernariumAutomation.xctrunner",
            "",
        ):
            with self.subTest(bundle=bundle):
                with self.assertRaisesRegex(ValueError, "one of our own applications"):
                    automation.build_command(
                        automation.parse([*DEVICE, "--bundle", bundle, "keys", "a"])
                    )
        self.assertEqual(
            automation.build_command(
                automation.parse([*DEVICE, "--bundle", "com.imxieyi.Andarium", "keys", "a"])
            )["op"],
            "keys",
        )

    def test_a_runner_of_the_caller_s_choosing_does_not_widen_what_is_ours(self) -> None:
        for bundle, runner in (
            ("org.example.App", "org.example.Runner.xctrunner"),
            ("com.imxieyi.", None),
        ):
            words = [*DEVICE, "--bundle", bundle]
            if runner:
                words += ["--runner", runner]
            with self.subTest(bundle=bundle):
                with self.assertRaisesRegex(ValueError, "one of our own applications"):
                    automation.build_command(automation.parse([*words, "keys", "a"]))


class MovedClock:
    """A clock only the sender moves; `hooks` run while it sleeps."""

    def __init__(self) -> None:
        self.now = 1_000_000.0
        self.hooks: list = []

    def monotonic(self) -> float:
        return self.now

    def time(self) -> float:
        return self.now

    def sleep(self, seconds: float) -> None:
        self.now += seconds
        while self.hooks:
            self.hooks.pop(0)()

    def wait(self, event, seconds: float) -> bool:
        self.sleep(seconds)
        return event.is_set()


class KeysSenderTests(unittest.TestCase):
    """The sender of `keys` waits for an approval as a tap does, and tells the
    host to press nothing more when it stops waiting."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.state = directory.name
        self.clock = MovedClock()
        self.published: list[list[str]] = []
        self.answer: dict | None = None
        for name, replacement in (
            ("log", lambda message: None),
            ("host_state", lambda *_: {"nonce": "host", "time": self.clock.time()}),
            ("liveness", lambda state: None),
            ("push", self.push),
            ("pull", self.pull),
        ):
            patcher = mock.patch.object(automation, name, replacement)
            patcher.start()
            self.addCleanup(patcher.stop)

    def push(self, options, sources, destination, timeout=60, checked=True) -> None:
        self.published.append([source.suffix for source in sources])

    def pull(self, options, source, destination, timeout=60) -> bool:
        if self.answer is None:
            return False
        destination.write_text(json.dumps(self.answer))
        return True

    def options(self, *command: str):
        return automation.parse([*DEVICE, "--state-dir", self.state, *command])

    def send(self, options):
        return automation.send(options, automation.build_command(options), 20, self.clock)

    def test_keys_wait_for_an_approval_as_a_tap_does(self) -> None:
        self.assertIn("keys", automation.APPROVAL_GUARDED_COMMANDS)
        options = self.options("keys", "a")
        automation.ApprovalLatch(options).set("observed", "host", "host.log", "approval needed")
        with self.assertRaises(automation.ApprovalRequired):
            self.send(options)
        self.assertEqual(self.published, [])

    def test_a_sender_that_gives_up_tells_the_host_to_stop(self) -> None:
        with self.assertRaises(automation.NoHost):
            self.send(self.options("keys", "a"))
        self.assertEqual(self.published, [[".json", ".ready"], [".cancel"]])

    def test_a_caller_s_refusal_since_the_publication_does_not_stop_the_cancel(self) -> None:
        copies: list[list[str]] = []
        real = subprocess.run

        def copy(command, **keywords):
            if command[:3] != ["xcrun", "devicectl", "device"]:
                return real(command, **keywords)
            copies.append(command)
            return subprocess.CompletedProcess(command, 0, "", "")

        # The command before a device command lets the publication through and
        # then refuses, as after a lease was lost.
        refusals = [None] + [automation.CommandRefused("the lease is lost")] * 8
        with (
            mock.patch.object(automation, "push", REAL_PUSH),
            mock.patch.object(automation, "require_before_command", side_effect=refusals),
            mock.patch.object(automation.subprocess, "run", copy),
        ):
            with self.assertRaises(automation.NoHost):
                self.send(self.options("keys", "a"))
        self.assertEqual(len(copies), 2)
        source = copies[-1][copies[-1].index("--source") + 1]
        self.assertTrue(source.endswith(".cancel"), copies[-1])
        # One source: devicectl takes the destination as that file's own path. With
        # the folder's name there the file replaces the folder on the device.
        self.assertEqual(
            copies[-1][copies[-1].index("--destination") + 1],
            f"{automation.CHANNEL}/inbox/{Path(source).name}",
        )

    def test_an_answered_command_is_not_cancelled(self) -> None:
        self.answer = {"ok": True}
        self.assertEqual(self.send(self.options("keys", "a")), {"ok": True})
        self.assertEqual(self.published, [[".json", ".ready"]])

    def test_a_sender_that_is_told_to_end_tells_the_host_first(self) -> None:
        for number in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
            with self.subTest(number=number):
                self.published.clear()
                # A sender that does not take the signal must fail here, not
                # end this process.
                handler = signal.default_int_handler if number == signal.SIGINT else lambda *_: None
                self.addCleanup(signal.signal, number, signal.signal(number, handler))
                self.clock.hooks.append(lambda number=number: signal.raise_signal(number))
                with self.assertRaises(
                    KeyboardInterrupt if number == signal.SIGINT else SystemExit
                ):
                    self.send(self.options("keys", "a"))
                self.assertEqual(self.published[-1], [".cancel"])
                self.assertIs(signal.getsignal(number), handler)

    def test_only_a_command_that_presses_on_is_cancelled(self) -> None:
        with self.assertRaises(automation.NoHost):
            self.send(self.options("tap", "--id", "button"))
        self.assertEqual(self.published, [[".json", ".ready"]])

    def test_every_command_says_how_long_its_sender_waits(self) -> None:
        # The host answers within it, also while XCTest still holds the command.
        bodies: list[dict] = []

        def push(options, sources, destination, timeout=60, checked=True) -> None:
            bodies.extend(
                json.loads(source.read_text()) for source in sources if source.suffix == ".json"
            )

        self.answer = {"ok": True}
        with mock.patch.object(automation, "push", push):
            for command in (("tap", "--id", "button"), ("tree",), ("state",), ("keys", "a")):
                self.send(self.options(*command))
        self.assertEqual([body["within"] for body in bodies], [20, 20, 20, 120])

    def test_a_command_with_a_number_that_is_none_is_not_published(self) -> None:
        with self.assertRaises(ValueError):
            automation.send(
                self.options("tap", "--id", "button"),
                {"op": "tap", "x": float("nan"), "y": 1.0},
                20,
                self.clock,
            )
        self.assertEqual(self.published, [])


if __name__ == "__main__":
    unittest.main()
