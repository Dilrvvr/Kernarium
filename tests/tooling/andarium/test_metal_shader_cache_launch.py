#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Both applications measure Metal's shader cache before anything else runs.

Metal reads a process's whole shader cache index into memory the first time
anything in the process compiles a pipeline, and removing the files afterwards
returns none of it (`GuestHost/Sources/MetalShaderCache.swift`). Each
application therefore calls `MetalShaderCache.removeIfBloatedBeforeFirstUse()`
as the first statement of its launch entry: Kernarium's `init()` and Andarium's
`application(_:didFinishLaunchingWithOptions:)`. A launch entry that calls it
after other work, or never, leaves a conformance campaign's two-gigabyte cache
to be paid for in memory from the first frame. Andarium alone has one statement
before it, which points unread output at `/dev/null`: the check can print, and
that must not block the launch. The Simulator preview of
Andarium compiles the same entry without `GuestHost/Sources`, so it carries a
no-op of the same name. This reads the sources for each of those facts and does
not run the removal (Kernarium's `MetalShaderCacheTests` do).
"""

from __future__ import annotations

import argparse
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]

CALL = "MetalShaderCache.removeIfBloatedBeforeFirstUse()"

# The one statement that may stand before the call, in Andarium: it touches the
# standard streams alone.
REDIRECT = "Self.discardPipedOutputAtLaunch()"

# The application's launch entry: its file and the declaration whose body the
# call opens.
ENTRIES = {
    "Kernarium": ("Kernarium/Kernarium/KernariumApp.swift", r"\binit\s*\(\s*\)\s*\{"),
    "Andarium": (
        "Andarium/Andarium/Shared/AndariumApp.swift",
        r"\bfunc\s+application\s*\(\s*_\s+application\s*:[^{]*?didFinishLaunchingWithOptions[^{]*?\{",
    ),
}

# The Simulator preview's stand-in for GuestHost's type.
PREVIEW_STAND_IN = "Andarium/Andarium/Preview/MetalShaderCache.swift"

# Comments are not code, and a string literal's text is not either.
COMMENT_OR_STRING = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.DOTALL)


def code(text: str) -> str:
    return COMMENT_OR_STRING.sub(lambda match: "" if match.group(0)[0] == "/" else '""', text)


def body(source: str, declaration: str) -> str | None:
    """What is between the braces of the first declaration matching `declaration`."""
    opening = re.search(declaration, code(source), re.DOTALL)
    if opening is None:
        return None
    text = code(source)
    depth = 1
    for index in range(opening.end(), len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            return text[opening.end() : index]
    return None


def problem(source: str, declaration: str, before: str = "") -> str | None:
    """Why `source`'s launch entry does not measure the cache first, or None.

    `before` is the one statement that may stand ahead of the call."""
    entry = body(source, declaration)
    if entry is None:
        return "the launch entry is not where this check looks for it"
    if CALL not in entry:
        return f"the launch entry does not call {CALL}"
    if not entry.strip().removeprefix(before).lstrip().startswith(CALL):
        return f"the launch entry does other work before {CALL}"
    if entry.count(CALL) != 1:
        return f"the launch entry calls {CALL} more than once"
    return None


class LaunchEntries(unittest.TestCase):
    root = ROOT

    def test_each_application_measures_the_cache_as_its_first_statement(self) -> None:
        for name, (relative, declaration) in ENTRIES.items():
            with self.subTest(application=name):
                source = (self.root / relative).read_text(encoding="utf-8")
                before = REDIRECT if name == "Andarium" else ""
                self.assertIsNone(problem(source, declaration, before), relative)

    def test_the_preview_carries_a_no_op_of_the_same_name(self) -> None:
        stand_in = code((self.root / PREVIEW_STAND_IN).read_text(encoding="utf-8"))
        self.assertRegex(stand_in, r"enum\s+MetalShaderCache\b")
        self.assertRegex(
            stand_in, r"static\s+func\s+removeIfBloatedBeforeFirstUse\s*\(\s*\)\s*\{\s*\}"
        )


class Fixtures(unittest.TestCase):
    """The check refuses an entry that does not measure first."""

    ANDARIUM = ENTRIES["Andarium"][1]
    KERNARIUM = ENTRIES["Kernarium"][1]

    def andarium(self, statements: str) -> str:
        return (
            "final class AndariumApp: UIResponder, UIApplicationDelegate {\n"
            "    func application(_ application: UIApplication, didFinishLaunchingWithOptions options: "
            "[UIApplication.LaunchOptionsKey: Any]?) -> Bool {\n"
            f"{statements}\n        return true\n    }}\n}}\n"
        )

    def test_the_call_first_passes(self) -> None:
        source = self.andarium(f"        {CALL}\n        MesaShaderCache.configureBeforeFirstUse()")
        self.assertIsNone(problem(source, self.ANDARIUM))

    def test_only_the_named_redirect_may_stand_before_the_call(self) -> None:
        for statements, allowed in (
            (f"        {REDIRECT}\n        {CALL}", True),
            (f"        {REDIRECT}\n        {REDIRECT}\n        {CALL}", False),
            (f"        {REDIRECT}\n        makeScreen()\n        {CALL}", False),
            (f"        makeScreen()\n        {REDIRECT}\n        {CALL}", False),
        ):
            with self.subTest(statements=statements):
                found = problem(self.andarium(statements), self.ANDARIUM, REDIRECT)
                self.assertEqual(found is None, allowed)
        redirected = self.andarium(f"        {REDIRECT}\n        {CALL}")
        self.assertIn("other work before", problem(redirected, self.ANDARIUM) or "")

    def test_a_comment_before_the_call_is_no_work(self) -> None:
        source = self.andarium(
            f'        // Before any view.\n        {CALL}\n        setenv("A", "1", 1)'
        )
        self.assertIsNone(problem(source, self.ANDARIUM))

    def test_no_call_is_refused(self) -> None:
        source = self.andarium("        MesaShaderCache.configureBeforeFirstUse()")
        self.assertIn("does not call", problem(source, self.ANDARIUM) or "")

    def test_a_call_after_other_work_is_refused(self) -> None:
        source = self.andarium(f"        MesaShaderCache.configureBeforeFirstUse()\n        {CALL}")
        self.assertIn("other work before", problem(source, self.ANDARIUM) or "")

    def test_a_call_only_in_a_comment_or_a_string_is_refused(self) -> None:
        for text in (f"        // {CALL}", f'        print("{CALL}")', f"        /* {CALL} */"):
            with self.subTest(text=text):
                source = self.andarium(text)
                self.assertIsNotNone(problem(source, self.ANDARIUM))

    def test_a_second_call_is_refused(self) -> None:
        source = self.andarium(f"        {CALL}\n        {CALL}")
        self.assertIn("more than once", problem(source, self.ANDARIUM) or "")

    def test_a_missing_entry_is_refused(self) -> None:
        self.assertIn("not where", problem("struct Other {}\n", self.ANDARIUM) or "")

    def test_the_initializer_of_kernarium_is_read_the_same_way(self) -> None:
        good = f'struct KernariumApp: App {{\n    init() {{\n        {CALL}\n        setenv("A", "1", 1)\n    }}\n}}\n'
        bad = f'struct KernariumApp: App {{\n    init() {{\n        setenv("A", "1", 1)\n        {CALL}\n    }}\n}}\n'
        self.assertIsNone(problem(good, self.KERNARIUM))
        self.assertIsNotNone(problem(bad, self.KERNARIUM))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    arguments, rest = parser.parse_known_args()
    LaunchEntries.root = arguments.root.resolve()
    unittest.main(argv=[sys.argv[0], *rest])
