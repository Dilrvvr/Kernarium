#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The shards of a unittest module run every test once, and a shard that runs nothing is an error.

The iPad automation watch tests run as several CTest shards (automation_shards.py). The cases run small test
modules as commands: the shards of one module partition its tests, a shard that selects no test fails
whatever the Python version, and arguments that name no shard fail.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent


def two_class_module_text() -> str:
    """Two test classes: First holds three tests and Second two."""
    return (
        f"import sys\nsys.dont_write_bytecode = True\nsys.path.insert(0, {str(HERE)!r})\n"
        "import unittest\nimport automation_shards\n\n\n"
        "class First(unittest.TestCase):\n"
        + "".join(f"    def test_1{number}(self):\n        pass\n" for number in range(3))
        + "\n\nclass Second(unittest.TestCase):\n"
        + "".join(f"    def test_2{number}(self):\n        pass\n" for number in range(2))
        + '\n\nif __name__ == "__main__":\n    automation_shards.main()\n'
    )


def options_module_text() -> str:
    """Three tests, and an option of the module's own that comes before the shard's."""
    return (
        f"import sys\nsys.dont_write_bytecode = True\nsys.path.insert(0, {str(HERE)!r})\n"
        "import argparse\nimport unittest\nimport automation_shards\n\n\n"
        "class Cases(unittest.TestCase):\n"
        + "".join(f"    def test_{number}(self):\n        pass\n" for number in range(3))
        + '\n\nif __name__ == "__main__":\n'
        "    parser = argparse.ArgumentParser()\n"
        '    parser.add_argument("--own", required=True)\n'
        "    own, rest = parser.parse_known_args()\n"
        "    automation_shards.main(argv=rest)\n"
    )


def module_text(tests: int, failing: bool = False) -> str:
    cases = (
        "".join(
            f"    def test_{number}(self):\n        self.assertTrue({not (failing and number == 0)})\n"
            for number in range(tests)
        )
        or "    pass\n"
    )
    return (
        f"import sys\nsys.dont_write_bytecode = True\nsys.path.insert(0, {str(HERE)!r})\n"
        "import unittest\nimport automation_shards\n\n\nclass Cases(unittest.TestCase):\n"
        f'{cases}\n\nif __name__ == "__main__":\n    automation_shards.main()\n'
    )


class AutomationShards(unittest.TestCase):
    def run_module(self, text: str, *arguments: str) -> tuple[int, list[str], str]:
        """Status, the tests that ran and standard error of a module run as a command."""
        with tempfile.TemporaryDirectory(prefix="automation-shards-") as directory:
            script = Path(directory) / "cases.py"
            script.write_text(text, encoding="utf-8")
            done = subprocess.run(
                [sys.executable, "-B", str(script), *arguments, "-v"],
                check=False,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=60,
            )
        ran = re.findall(r"^(test_\d+) \(", done.stderr, re.M)
        return done.returncode, ran, done.stderr

    def test_the_shards_of_a_module_run_each_test_once(self) -> None:
        text = module_text(5)
        self.assertEqual(self.run_module(text)[:2], (0, [f"test_{number}" for number in range(5)]))
        for count, sizes in ((1, [5]), (2, [3, 2]), (3, [2, 2, 1]), (5, [1] * 5)):
            ran: list[str] = []
            for index in range(count):
                status, shard, _ = self.run_module(text, "--shard", f"{index}/{count}")
                self.assertEqual((status, len(shard)), (0, sizes[index]), f"shard {index}/{count}")
                ran += shard
            self.assertEqual(
                sorted(ran), [f"test_{number}" for number in range(5)], f"{count} shards"
            )

    def test_the_shards_of_the_named_classes_run_each_of_their_tests_once(self) -> None:
        text = two_class_module_text()
        names = ["test_10", "test_11", "test_12", "test_20", "test_21"]
        every = self.run_module(text)
        self.assertEqual((every[0], sorted(every[1])), (0, names))
        for classes, expected in (("Second", names[3:]), ("First", names[:3])):
            ran: list[str] = []
            for index in range(2):
                status, shard, error = self.run_module(text, "--shard", f"{index}/2", classes, "-v")
                self.assertEqual(status, 0, error)
                ran += shard
            self.assertEqual(sorted(ran), expected, classes)
        # A shard of the named classes that selects no test is an error as well.
        status, ran, error = self.run_module(text, "--shard", "2/3", "Second")
        self.assertNotEqual(status, 0, error)
        self.assertIn("shard 2/3 selects none of the 2 tests of Second", error)

    def test_a_module_with_options_of_its_own_passes_the_rest(self) -> None:
        text = options_module_text()
        whole = self.run_module(text, "--own", "x")
        self.assertEqual((whole[0], whole[1]), (0, ["test_0", "test_1", "test_2"]), whole[2])
        ran: list[str] = []
        for index in range(2):
            status, shard, error = self.run_module(text, "--own", "x", "--shard", f"{index}/2")
            self.assertEqual(status, 0, error)
            ran += shard
        self.assertEqual(sorted(ran), ["test_0", "test_1", "test_2"])

    def test_a_shard_that_selects_no_test_is_an_error(self) -> None:
        for tests, argument in ((1, "1/2"), (5, "5/7"), (5, "6/7"), (0, "0/1"), (0, "0/3")):
            with self.subTest(tests=tests, shard=argument):
                status, ran, error = self.run_module(module_text(tests), "--shard", argument)
                self.assertNotEqual(status, 0, error)
                self.assertEqual(ran, [])
                self.assertIn(f"shard {argument} selects none of the {tests} tests", error)
        self.assertEqual(self.run_module(module_text(1), "--shard", "0/2")[:2], (0, ["test_0"]))

    def test_a_failing_test_fails_its_shard(self) -> None:
        text = module_text(4, failing=True)
        self.assertEqual(self.run_module(text, "--shard", "0/2")[0], 1)
        self.assertEqual(self.run_module(text, "--shard", "1/2")[0], 0)

    def test_arguments_that_name_no_shard_are_errors(self) -> None:
        for arguments in (
            ("--shard",),
            ("--shard", "x"),
            ("--shard", "1"),
            ("--shard", "2/2"),
            ("--shard", "0/0"),
            ("--shard", "-1/2"),
            ("--shard", "1/x"),
        ):
            with self.subTest(arguments=arguments):
                status, ran, error = self.run_module(module_text(3), *arguments)
                self.assertNotEqual(status, 0, error)
                self.assertEqual(ran, [])
                self.assertIn("usage: --shard INDEX/COUNT", error)


if __name__ == "__main__":
    unittest.main()
