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
import re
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

said["bounds"] = [nil, 20, -1, Double.nan, 1e9].map { AutomationPolicy.answerBound(within: $0) }

var order: [String] = []
var timeUp = false
let afterTheLook = AutomationPolicy.beforePress(
    over: {
        order.append("over")
        return timeUp ? "time" : nil
    },
    front: {
        order.append("front")
        return nil
    },
    obstacle: {
        order.append("look")
        timeUp = true
        return nil
    })
said["before"] = [afterTheLook ?? none, order.joined(separator: " ")]
order = []
let behind = AutomationPolicy.beforePress(
    over: { nil }, front: { "behind" },
    obstacle: {
        order.append("look")
        return nil
    })
said["behind"] = [behind ?? none, order.joined()]

events = []
var sent = 0
var counts: [Int] = []
let interrupted = AutomationPolicy.press(
    ["a", "b", "c", "d"], gap: 0, pause: { _ in }, stop: { nil },
    send: {
        events.append($0)
        sent += 1
    },
    left: { sent == 3 ? "gone" : nil }, counted: { counts.append($0) })
said["interrupted"] = [interrupted.count, interrupted.stopped ?? none, events, counts] as [Any]

func at(_ seconds: Double) -> Date { Date(timeIntervalSince1970: 1000 + seconds) }
func told(_ result: [String: Any]?) -> Any { result ?? none as Any }
let answers = AutomationAnswers()
said["answer by"] = answers.begin(id: "1", op: "keys", within: 20, now: at(0)) == at(20)
answers.pressed(3, of: 8)
said["within its bound"] = answers.overdue(now: at(19)) == nil
let late = answers.overdue(now: at(20))
said["past its bound"] = [late?.id ?? none, told(late?.result)]
said["answered once"] = answers.overdue(now: at(30)) == nil
said["a late result is written"] = answers.end()
_ = answers.begin(id: "2", op: "tap", within: nil, now: at(40))
said["a result in time is written"] = answers.end()
said["idle answers nothing"] =
    answers.waiting(id: "9", op: "stop", within: nil, now: at(41)) == nil && !answers.stopping
_ = answers.begin(id: "3", op: "wait", within: 100, now: at(50))
said["the running one does not wait"] =
    answers.waiting(id: "3", op: "wait", within: 100, now: at(500)) == nil
said["waiting within its bound"] =
    answers.waiting(id: "4", op: "state", within: 5, now: at(51)) == nil
said["waiting past its bound"] = told(answers.waiting(id: "4", op: "state", within: 5, now: at(56)))
_ = answers.waiting(id: "6", op: "state", within: 10, now: at(56))
said["ping"] = told(answers.waiting(id: "7", op: "ping", within: 10, now: at(56)))
said["not stopping"] = answers.stopping
said["stop"] = told(answers.waiting(id: "5", op: "stop", within: 30, now: at(57)))
said["stopping"] = answers.stopping
_ = answers.end()
said["held from its arrival"] = answers.begin(id: "6", op: "state", within: 10, now: at(63)) == at(66)
let other = answers.overdue(now: at(66))
said["no count without keys"] = told(other?.result)

// XCUIApplication's place: a class of the Objective-C runtime that answers for itself
// whether it handles interruptions, and one that has no such property.
final class Handles: NSObject {
    @objc dynamic var doesNotHandleUIInterruptions: Bool { false }
}
final class HasNone: NSObject {}
said["handled before"] = Handles().doesNotHandleUIInterruptions
said["refused on it"] = AutomationPolicy.refuseInterruptionHandling(by: Handles.self)
said["handled after"] = [
    Handles().doesNotHandleUIInterruptions,
    (Handles().value(forKey: "doesNotHandleUIInterruptions") as? Bool) ?? false,
]
said["without the property"] = AutomationPolicy.refuseInterruptionHandling(by: HasNone.self)
for operation in ["tap", "double-tap", "drag", "type", "key", "keys", "tree", "launch", "ping"] {
    said["event " + operation] = [
        AutomationPolicy.eventRefusal(operation: operation, interruptionsRefused: false) ?? none,
        AutomationPolicy.eventRefusal(operation: operation, interruptionsRefused: true) ?? none,
    ]
}

let dialogs: [(String, String, [String])] = [
    ("help", "VoiceOver Gestures", ["OK"]),
    ("help zh", "“旁白”手势", ["好"]),
    ("off", "Are you sure you want to turn off VoiceOver?", ["Cancel", "OK"]),
    ("off zh", "你确定要停用“旁白”吗？", ["好", "取消"]),
    ("notify", "“VoiceOver” Would Like to Send You Notifications", ["Don’t Allow", "Allow"]),
    ("notify straight", "VoiceOver would like to send you notifications", ["Allow", "Don't Allow"]),
    ("notify zh", "“旁白”想给您发送通知", ["不允许", "允许"]),
    ("another application", "“Example” Would Like to Send You Notifications", ["Don’t Allow", "Allow"]),
    ("one button elsewhere", "Low Battery", ["OK"]),
    ("no title", "", ["OK"]),
    ("other buttons", "Delete the VoiceOver voice?", ["Cancel", "Delete"]),
    ("allow alone", "VoiceOver", ["Allow"]),
    ("one button more", "VoiceOver", ["Cancel", "OK", "Settings"]),
    ("twice", "VoiceOver", ["OK", "OK"]),
    ("no buttons", "VoiceOver", []),
]
for (name, title, buttons) in dialogs {
    said["dialog " + name] = AutomationPolicy.voiceOverButton(title: title, buttons: buttons) ?? none
}

let data = try JSONSerialization.data(withJSONObject: said, options: [.sortedKeys])
print(String(decoding: data, as: UTF8.self))
"""


def operation_cases() -> dict[str, str]:
    """The body of each `case` of the host's switch over operations."""
    host = HOST.read_text()
    body = host[host.index("switch op {") : host.index('throw Failure(message: "unknown op')]
    cases = {}
    for block in re.split(r"(?m)^        case (?=\")", body)[1:]:
        names, _, rest = block.partition(":\n")
        for name in re.findall(r'"([^"]+)"', names):
            cases[name] = rest
    return cases


class HostAnswersNoAlertTests(unittest.TestCase):
    """What the host's source holds to, since XCTest runs only on a device."""

    EVENT = re.compile(r"\.(?:tap|doubleTap|press|typeText|typeKey|swipe\w*|pinch|rotate)\(")

    def test_every_operation_that_makes_an_event_is_one_the_policy_knows(self) -> None:
        known = set(
            re.findall(
                r'"([^"]+)"',
                re.search(r"eventOperations: Set<String> = \[([^\]]*)\]", POLICY.read_text())[1],
            )
        )
        cases = operation_cases()
        self.assertIn("screenshot", cases)
        making = {name for name, body in cases.items() if self.EVENT.search(body)}
        self.assertEqual(making, known)

    def test_the_handling_is_refused_before_the_first_command(self) -> None:
        host = HOST.read_text()
        self.assertLess(
            host.index("refuseInterruptionHandling(\n            by: XCUIApplication.self)"),
            host.index("var executor = Executor("),
        )
        self.assertIn("AutomationPolicy.eventRefusal(", host[: host.index("switch op {")])
        self.assertNotIn("addUIInterruptionMonitor", host)

    def test_a_double_tap_in_settings_answers_only_voiceover(self) -> None:
        host = HOST.read_text()
        self.assertIn(
            "if bundle(command) == AutomationPolicy.settings {", operation_cases()["double-tap"]
        )
        finding = host[
            host.index("func voiceOverDialogButton(") : host.index("func answerVoiceOver(")
        ]
        for needed in (
            "Self.notInFront(app, bundle: AutomationPolicy.settings)",
            "UIAccessibility.isVoiceOverRunning",
            "query.count == 1",
            "AutomationPolicy.voiceOverButton(",
        ):
            self.assertIn(needed, finding)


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

    def test_no_interruption_is_handled_where_the_property_is(self) -> None:
        self.assertIs(self.said["handled before"], False)
        self.assertIs(self.said["refused on it"], True)
        self.assertEqual(self.said["handled after"], [True, True])
        self.assertIs(self.said["without the property"], False)

    def test_without_it_nothing_that_makes_an_event_runs(self) -> None:
        for operation in ("tap", "double-tap", "drag", "type", "key", "keys"):
            with self.subTest(operation=operation):
                without, with_it = self.said["event " + operation]
                self.assertIn("nothing was sent", without)
                self.assertEqual(with_it, "none")
        for operation in ("tree", "launch", "ping"):
            self.assertEqual(self.said["event " + operation], ["none", "none"])

    def test_only_the_permitted_button_of_voiceovers_own_dialogs(self) -> None:
        self.assertEqual(
            {key[7:]: value for key, value in self.said.items() if key.startswith("dialog ")},
            {
                "help": "OK",
                "help zh": "好",
                "off": "OK",
                "off zh": "好",
                "notify": "Don’t Allow",
                "notify straight": "Don't Allow",
                "notify zh": "不允许",
                "another application": "none",
                "one button elsewhere": "none",
                "no title": "none",
                "other buttons": "none",
                "allow alone": "none",
                "one button more": "none",
                "twice": "none",
                "no buttons": "none",
            },
        )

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

    def test_a_command_is_answered_within_its_sender_s_time(self) -> None:
        self.assertEqual(self.said["bounds"], [120, 20, 120, 120, 86400])
        self.assertTrue(self.said["answer by"])
        self.assertTrue(self.said["within its bound"])
        self.assertEqual(
            self.said["past its bound"],
            [
                "1",
                {
                    "ok": False,
                    "pressed": 3,
                    "error": "stopped after 3 of 8 keys: XCTest did not return within 20 s "
                    "and the host still waits for it",
                },
            ],
        )
        self.assertTrue(self.said["answered once"])
        self.assertFalse(self.said["a late result is written"])
        self.assertTrue(self.said["a result in time is written"])
        self.assertTrue(self.said["held from its arrival"])
        self.assertIn(
            "whether state took effect is not known", self.said["no count without keys"]["error"]
        )
        self.assertFalse(self.said["no count without keys"]["ok"])

    def test_stop_and_a_waiting_command_are_answered_while_one_runs(self) -> None:
        self.assertTrue(self.said["idle answers nothing"])
        self.assertTrue(self.said["the running one does not wait"])
        self.assertTrue(self.said["waiting within its bound"])
        self.assertEqual(
            self.said["waiting past its bound"],
            {"ok": False, "error": "not run: the host was still busy with wait"},
        )
        self.assertFalse(self.said["not stopping"])
        self.assertEqual(self.said["stop"], {"ok": True, "busy": "wait"})
        self.assertTrue(self.said["stopping"])

    def test_time_and_front_are_asked_again_after_the_look(self) -> None:
        # The look into the interfaces can take minutes; a press sent on what
        # was true before it goes out long after the command's time.
        self.assertEqual(self.said["before"], ["time", "over front look over"])
        self.assertEqual(self.said["behind"], ["behind", ""])

    def test_a_press_after_which_the_application_had_left_is_not_counted(self) -> None:
        reason = "gone; the key on its way then is not counted and may have reached the other application"
        self.assertEqual(self.said["interrupted"], [2, reason, ["a", "b", "c"], [1, 2]])

    def test_the_host_presses_through_the_policy(self) -> None:
        # The host's side of it runs only on a device or a Simulator: this says
        # no more than that it goes through these, and nothing else types keys.
        host = HOST.read_text()
        for call in (
            "AutomationPolicy.press(",
            "AutomationPolicy.isOurs(",
            "AutomationPolicy.beforePress(",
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
        double_tap = host[host.index('case "double-tap":') : host.index('case "drag":')]
        element = double_tap[double_tap.index("element(command, in: app)") :]
        self.assertIn(look, element[: element.index("while true {")])
        self.assertIn(look, element[element.index("while true {") :])
        # XCTest's own wait goes on for minutes once the application left.
        self.assertNotIn(".waitForExistence(", double_tap)

    def test_every_event_is_asked_of_the_system(self) -> None:
        # Asked of an application, XCTest waits for it to be idle, up to a
        # minute before the event and after it, and one that animates all the
        # time never is. No alert is answered either way: the handling is off.
        host = HOST.read_text()
        self.assertEqual(
            re.findall(r"([A-Za-z.()]+)\.typeKey\(", host), ["system", "system", "system"]
        )
        through = host[host.index("func throughSystem(") : host.index("func middle(of target:")]
        self.assertIn("system.coordinate(withNormalizedOffset: .zero)", through)
        # A point of a command goes through the system when its application is
        # in front; only then is the screen there that application's.
        point = host[host.index("private func point(") : host.index("func orientation(named")]
        self.assertLess(
            point.index("guard app.state == .runningForeground else {"),
            point.index("return throughSystem("),
        )
        middle = host[
            host.index("func middle(of target:") : host.index("func voiceOverDialogButton(")
        ]
        self.assertIn("guard app.state == .runningForeground,", middle)
        self.assertIn("return throughSystem(middle)", middle)
        cases = operation_cases()
        for name in ("tap", "double-tap", "drag"):
            with self.subTest(operation=name):
                self.assertIn("point(app,", cases[name])
                self.assertNotIn(".coordinate(", cases[name])
        for name in ("tap", "double-tap"):
            body = cases[name]
            with self.subTest(element=name):
                # An element is pressed in itself only when it has to be
                # brought into view, and named before the press can end it.
                self.assertIn("middle(of: target, in: app)", body)
                self.assertLess(
                    body.index("let label = target.label"),
                    body.index("target." + ("tap()" if name == "tap" else "doubleTap()")),
                )

    def test_a_ping_is_answered_while_a_command_runs(self) -> None:
        self.assertEqual(self.said["ping"], {"ok": True, "busy": "wait"})
        self.assertFalse(self.said["not stopping"])

    def test_the_host_answers_from_another_thread(self) -> None:
        host = HOST.read_text()
        for call in (
            "AutomationAnswers()",
            "answers.overdue(",
            "answers.waiting(",
            "answers.end()",
        ):
            with self.subTest(call=call):
                self.assertIn(call, host)


if __name__ == "__main__":
    unittest.main()
