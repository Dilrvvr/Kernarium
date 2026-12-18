#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""No application asks an iPad for a floating number pad.

On an iPad the number, decimal and phone pads float as a popover. A tap outside
one puts it away with the field still focused, and UIKit ends the application
when the next touch brings the floating keyboard back with constraints that
share no ancestor (`NSGenericException`, "abort() called" in the crash report).
A bare SwiftUI sheet around a number-pad field does the same, so it is an iPadOS
defect and any such field in a sheet brings the crash back. A port field
therefore takes the keyboard's own number keys on an iPad and keeps the pad on a
phone (`portKeyboard` in Andarium/Andarium/Shared/PortForwardPage.swift).

This reads the applications' sources, tests excluded, for `.numberPad`,
`.decimalPad`, `.phonePad` and `.asciiCapableNumberPad`, and accepts one only in
a statement that tests `userInterfaceIdiom`: on the same line or one of the
three before it. The fixtures change one source each. It guards that no field
asks for such a pad on an iPad and does not show what the keyboard does (the
preview UI tests' iPad cases of `PortForwardingUITests` do).
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]

# The directories of the applications' own code; each is read below its tests.
SOURCES = ("Andarium/Andarium", "Andarium/AndariumCore/Sources", "GuestHost", "Kernarium")

# The keyboards that float on an iPad.
PADS = re.compile(r"\.(?:numberPad|decimalPad|phonePad|asciiCapableNumberPad)\b")
IDIOM = re.compile(r"\buserInterfaceIdiom\b")
# How many lines before a pad the test of the idiom may stand.
REACH = 3

# The one known use: the port fields, which a phone keeps the pad for.
KNOWN_USE = "Andarium/Andarium/Shared/PortForwardPage.swift"

# Comments are not code, and a string literal's text is not either.
COMMENT_OR_STRING = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.DOTALL)


def code(text: str) -> str:
    """`text` with every comment removed and every string literal emptied, keeping its lines."""

    def blank(match: re.Match[str]) -> str:
        if match.group(0)[0] == '"':
            return '""'
        return "\n" * match.group(0).count("\n")

    return COMMENT_OR_STRING.sub(blank, text)


def pads(text: str) -> list[tuple[int, str, bool]]:
    """Each pad of `text`: its line, the pad and whether the idiom is tested near it."""
    lines = code(text).splitlines()
    found: list[tuple[int, str, bool]] = []
    for index, line in enumerate(lines):
        for match in PADS.finditer(line):
            window = lines[max(0, index - REACH) : index + 1]
            found.append((index + 1, match.group(0), any(IDIOM.search(near) for near in window)))
    return found


def problems(sources: dict[str, str]) -> list[str]:
    """What is wrong with these sources, a path mapped to its text."""
    return [
        f"{path}:{line}: {pad} floats on an iPad and ends the application; test "
        f"userInterfaceIdiom and take another keyboard there (portKeyboard in {KNOWN_USE})"
        for path, text in sorted(sources.items())
        for line, pad, guarded in pads(text)
        if not guarded
    ]


def swift_sources(root: Path) -> dict[str, str]:
    """The applications' sources below `root`, never a test's."""
    found: dict[str, str] = {}
    for directory in SOURCES:
        for path in sorted((root / directory).rglob("*.swift")):
            parts = path.relative_to(root).parts
            if any(part == ".build" or part.endswith("Tests") for part in parts):
                continue
            found[path.relative_to(root).as_posix()] = path.read_text(encoding="utf-8")
    return found


class Sources(unittest.TestCase):
    root = ROOT

    def test_no_field_asks_an_ipad_for_a_floating_pad(self) -> None:
        self.assertEqual(problems(swift_sources(self.root)), [])

    def test_the_scan_sees_the_port_fields_guarded_pad(self) -> None:
        sources = swift_sources(self.root)
        self.assertIn(KNOWN_USE, sources)
        self.assertEqual(
            [(pad, guarded) for _, pad, guarded in pads(sources[KNOWN_USE])], [(".numberPad", True)]
        )

    def test_the_tests_are_not_read(self) -> None:
        sources = swift_sources(self.root)
        self.assertFalse([path for path in sources if "Tests/" in path])


class Fixtures(unittest.TestCase):
    def test_a_bare_pad_is_refused(self) -> None:
        for pad in (".numberPad", ".decimalPad", ".phonePad", ".asciiCapableNumberPad"):
            with self.subTest(pad=pad):
                found = problems({"A.swift": f'TextField("", text: $text).keyboardType({pad})\n'})
                self.assertEqual(len(found), 1)
                self.assertIn(f"A.swift:1: {pad}", found[0])

    def test_a_qualified_pad_is_refused(self) -> None:
        self.assertEqual(
            len(problems({"A.swift": "let type: UIKeyboardType = UIKeyboardType.numberPad\n"})), 1
        )

    def test_the_ternary_of_the_port_fields_is_accepted(self) -> None:
        text = "UIDevice.current.userInterfaceIdiom == .pad ? .numbersAndPunctuation : .numberPad\n"
        self.assertEqual(problems({"A.swift": text}), [])

    def test_a_pad_after_a_test_of_the_idiom_a_few_lines_up_is_accepted(self) -> None:
        text = (
            "if UIDevice.current.userInterfaceIdiom == .pad {\n"
            "    return .numbersAndPunctuation\n"
            "}\n"
            "return .decimalPad\n"
        )
        self.assertEqual(problems({"A.swift": text}), [])

    def test_a_test_of_the_idiom_too_far_up_is_not_enough(self) -> None:
        text = (
            "let pad = UIDevice.current.userInterfaceIdiom == .pad\n"
            + "\n" * REACH
            + "let keyboard = .numberPad\n"
        )
        self.assertEqual(len(problems({"A.swift": text})), 1)

    def test_the_second_of_two_pads_is_judged_on_its_own(self) -> None:
        text = (
            "UIDevice.current.userInterfaceIdiom == .pad ? .numbersAndPunctuation : .numberPad\n"
            "\n\n\n\n"
            'TextField("", text: $other).keyboardType(.decimalPad)\n'
        )
        found = problems({"A.swift": text})
        self.assertEqual(len(found), 1)
        self.assertIn("A.swift:6: .decimalPad", found[0])

    def test_the_keyboards_that_do_not_float_are_no_finding(self) -> None:
        for keyboard in (
            ".default",
            ".asciiCapable",
            ".numbersAndPunctuation",
            ".emailAddress",
            ".namePhonePad",
            ".URL",
        ):
            with self.subTest(keyboard=keyboard):
                self.assertEqual(problems({"A.swift": f"field.keyboardType({keyboard})\n"}), [])

    def test_comments_and_strings_are_not_code(self) -> None:
        text = (
            "// .numberPad floats on an iPad.\n"
            "/* .decimalPad\n   .phonePad */\n"
            'let words = "the .numberPad and .asciiCapableNumberPad"\n'
        )
        self.assertEqual(problems({"A.swift": text}), [])

    def test_a_pad_after_a_comment_with_a_quote_is_still_seen(self) -> None:
        text = "// don't \"quote\n.keyboardType(.numberPad)\n"
        found = problems({"A.swift": text})
        self.assertEqual(len(found), 1)
        self.assertIn("A.swift:2:", found[0])

    def test_tests_are_not_read_and_other_directories_are(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            for relative in (
                "Andarium/Andarium/Shared/A.swift",
                "Andarium/AndariumTests/B.swift",
                "Andarium/AndariumPreviewUITests/C.swift",
                "GuestHost/Core/Tests/GuestHostCoreTests/D.swift",
                "GuestHost/UI/E.swift",
                "Kernarium/Kernarium/F.swift",
            ):
                path = root / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(".keyboardType(.numberPad)\n", encoding="utf-8")
            self.assertEqual(
                sorted(swift_sources(root)),
                [
                    "Andarium/Andarium/Shared/A.swift",
                    "GuestHost/UI/E.swift",
                    "Kernarium/Kernarium/F.swift",
                ],
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    arguments, rest = parser.parse_known_args()
    Sources.root = arguments.root.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
