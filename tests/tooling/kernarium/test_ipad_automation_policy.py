#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the automation host holds a pressing command to, run on this Mac.

The host presses keys and double taps with XCTest, which no host test can do.
What decides whether and how far it presses is plain Swift in
AutomationPolicy.swift: this compiles that file with a small program and runs
it, and checks that its limits are the sender's.
"""

from __future__ import annotations

import importlib.util
import json
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
POLICY = ROOT / "Kernarium/KernariumAutomation/AutomationPolicy.swift"
HOST = ROOT / "Kernarium/KernariumAutomation/AutomationHost.swift"
SCRIPT = ROOT / "Kernarium/scripts/ipad-automation.py"
SPEC = importlib.util.spec_from_file_location("ipad_automation", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
automation = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(automation)

PROGRAM = r"""
import Foundation

var said: [String: Any] = [:]
let none = "none"

said["limits"] = [
    AutomationPolicy.maximumKeys, Int(AutomationPolicy.maximumKeyPause),
    Int(AutomationPolicy.maximumPlannedPauses), Int(AutomationPolicy.maximumDoubleTapWait),
]
let refusals: [(String, Int, Double, Double)] = [
    ("one", 1, 0.1, 1), ("none", 0, 0.1, 1), ("too many", 65, 0, 0), ("most", 64, 0, 0),
    ("long gap", 2, 2.5, 0), ("long lead", 1, 0, 3), ("gap below zero", 2, -1, 0),
    ("gap not a number", 2, .nan, 0), ("lead not a number", 1, 0, .nan),
    ("pauses fit", 15, 2, 1), ("pauses too long", 16, 2, 1),
]
for (name, count, gap, lead) in refusals {
    said["refusal " + name] = AutomationPolicy.refusal(count: count, gap: gap, lead: lead) ?? none
}
for bundle in [
    "org.example.App", "org.example.Automation", "org.example.Automation.xctrunner",
    "org.exampleother.App", "com.apple.springboard", "", "org.example.", "org.example.App.",
] {
    said["ours " + bundle] = AutomationPolicy.isOurs(bundle, automation: "org.example.Automation")
}
said["ours without a namespace"] = AutomationPolicy.isOurs("App", automation: "Automation")
let shortcuts: [(String, [String])] = [
    (" ", ["command"]), ("\t", ["shift", "command"]), ("H", ["command"]), ("\t", ["shift"]),
    ("a", ["command"]), (" ", ["control"]),
    ("d", ["command", "option"]), ("D", ["option", "command"]), ("3", ["command", "shift"]),
    ("4", ["shift", "command"]), ("#", ["command", "shift"]), ("d", ["command"]),
    ("3", ["command"]), ("d", ["option"]),
]
said["leaves"] = shortcuts.map {
    AutomationPolicy.leavesTheApplication(key: $0.0, modifiers: $0.1)
}
said["pressing time"] = [nil, 120, 5, -1, Double.nan, Double.infinity].map {
    AutomationPolicy.pressingTime(within: $0)
}

var events: [String] = []
for inTheWay in 0...4 {
    events = []
    func look(_ which: Int) -> Bool {
        events.append(String(which))
        return which == inTheWay
    }
    said["obstacle \(inTheWay)"] = [
        AutomationPolicy.obstacle(
            appSecureField: { look(0) }, systemAlert: { look(1) }, systemSheet: { look(2) },
            systemSecureField: { look(3) }) ?? none,
        events.joined(),
    ]
}

events = []
var asked = 0
let pressed = AutomationPolicy.press(
    ["a", "b", "c"], gap: 0.5,
    pause: { events.append("pause \($0)") },
    stop: {
        asked += 1
        events.append("ask")
        return asked > 2 ? "the application left the front" : nil
    },
    send: { events.append("press " + $0) })
said["stopped events"] = events
said["stopped"] = [pressed.count, pressed.stopped ?? none] as [Any]

events = []
let all = AutomationPolicy.press(
    ["a", "b"], gap: 0, pause: { _ in }, stop: { nil }, send: { events.append($0) })
said["all"] = [all.count, all.stopped ?? none, events] as [Any]

let data = try JSONSerialization.data(withJSONObject: said, options: [.sortedKeys])
print(String(decoding: data, as: UTF8.self))
"""


@unittest.skipUnless(shutil.which("xcrun"), "the policy needs the Swift toolchain of Xcode")
class AutomationPolicyTests(unittest.TestCase):
    said: dict

    @classmethod
    def setUpClass(cls) -> None:
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        program = Path(directory.name) / "main.swift"
        program.write_text(PROGRAM)
        binary = Path(directory.name) / "policy"
        built = subprocess.run(
            [
                "xcrun",
                "--sdk",
                "macosx",
                "swiftc",
                "-swift-version",
                "5",
                "-module-cache-path",
                str(Path(directory.name) / "modules"),
                str(POLICY),
                str(program),
                "-o",
                str(binary),
            ],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=300,
            check=False,
        )
        if built.returncode != 0 or "warning:" in built.stderr:
            raise AssertionError(built.stdout + built.stderr)
        ran = subprocess.run(
            [str(binary)],
            capture_output=True,
            text=True,
            stdin=subprocess.DEVNULL,
            timeout=60,
            check=True,
        )
        cls.said = json.loads(ran.stdout)

    def test_the_host_holds_the_limits_the_sender_holds(self) -> None:
        self.assertEqual(
            self.said["limits"],
            [
                automation.MAXIMUM_KEYS,
                automation.MAXIMUM_KEY_PAUSE,
                automation.MAXIMUM_PLANNED_PAUSES,
                automation.MAXIMUM_DOUBLE_TAP_WAIT,
            ],
        )

    def test_keys_outside_the_limits_are_not_pressed(self) -> None:
        for name in ("one", "most", "pauses fit"):
            with self.subTest(name=name):
                self.assertEqual(self.said["refusal " + name], "none")
        for name, says in (
            ("none", "1 to 64 keys"),
            ("too many", "1 to 64 keys"),
            ("long gap", "0 to 2 seconds"),
            ("long lead", "0 to 2 seconds"),
            ("gap below zero", "0 to 2 seconds"),
            ("gap not a number", "0 to 2 seconds"),
            ("lead not a number", "0 to 2 seconds"),
            ("pauses too long", "more than 30 seconds"),
        ):
            with self.subTest(name=name):
                self.assertIn(says, self.said["refusal " + name])

    def test_only_our_applications_are_ours(self) -> None:
        self.assertEqual(
            {key[5:]: value for key, value in self.said.items() if key.startswith("ours ")},
            {
                "org.example.App": True,
                "org.example.": False,
                "org.example.App.": False,
                "org.example.Automation": False,
                "org.example.Automation.xctrunner": False,
                "org.exampleother.App": False,
                "com.apple.springboard": False,
                "": False,
                "without a namespace": False,
            },
        )

    def test_a_shortcut_that_hands_the_keyboard_to_the_system_is_known(self) -> None:
        self.assertEqual(
            self.said["leaves"],
            [True] * 3 + [False] * 3 + [True] * 5 + [False] * 3,
        )

    def test_a_password_field_an_alert_or_a_sheet_stops_the_press(self) -> None:
        self.assertEqual(
            [self.said[f"obstacle {index}"] for index in range(5)],
            [
                ["the application shows a password field", "0"],
                ["a system alert is in front", "01"],
                ["a system sheet is in front", "012"],
                ["the system shows a password field", "0123"],
                ["none", "0123"],
            ],
        )

    def test_the_time_of_pressing_is_bounded(self) -> None:
        self.assertEqual(self.said["pressing time"], [60, 60, 5, 0, 60, 60])

    def test_the_host_is_asked_right_before_each_press(self) -> None:
        self.assertEqual(
            self.said["stopped events"],
            ["ask", "press a", "pause 0.5", "ask", "press b", "pause 0.5", "ask"],
        )
        self.assertEqual(self.said["stopped"], [2, "the application left the front"])
        self.assertEqual(self.said["all"], [2, "none", ["a", "b"]])

    def test_the_host_presses_through_the_policy(self) -> None:
        # The host's side of it runs only on a device or a Simulator: this says
        # no more than that it goes through these, and nothing else types keys.
        host = HOST.read_text()
        for call in (
            "AutomationPolicy.press(",
            "AutomationPolicy.isOurs(",
            "reasonNotToPress(",
            "AutomationPolicy.obstacle(",
            "app.secureTextFields.firstMatch.exists",
            "system.alerts.firstMatch.exists",
            "system.sheets.firstMatch.exists",
            "system.secureTextFields.firstMatch.exists",
        ):
            with self.subTest(call=call):
                self.assertIn(call, host)
        # A double tap looks before it waits for its element, not only after.
        look = "try requireInFront(app, bundle: bundle(command))"
        before_the_wait = host[: host.index("target.waitForExistence(timeout: limit)")]
        self.assertIn(look, before_the_wait[before_the_wait.rindex("element(command, in: app)") :])


if __name__ == "__main__":
    unittest.main()
