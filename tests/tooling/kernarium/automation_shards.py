# SPDX-License-Identifier: GPL-2.0-or-later
"""Runs a unittest module whole, or one shard of it.

A module whose tests start many processes or wait in real time (the iPad
automation watch tests, the Deckarium image audit, the device runners, the
packaging scripts) runs as several shards that CTest starts side by side
(`uml_add_tooling_shards`). `--shard INDEX/COUNT` (INDEX counts from 0) runs
the tests whose place among the module's tests, or among the tests of the
classes and names given after it, sorted by id, is INDEX modulo COUNT: the COUNT
processes together run every test once, and a test added to the module joins a
shard on its own. A shard that selects no test is an error. Any other argument
is unittest's. A module with options of its own parses them first and passes the
rest as `argv`.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import sys
import unittest


def flatten(suite: unittest.TestSuite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from flatten(item)
        else:
            yield item


class ShardLoader(unittest.TestLoader):
    def __init__(self, index: int, count: int) -> None:
        super().__init__()
        self.index = index
        self.count = count

    def choose(self, suite: unittest.TestSuite, what: str) -> unittest.TestSuite:
        tests = sorted(flatten(suite), key=lambda test: test.id())
        chosen = [test for place, test in enumerate(tests) if place % self.count == self.index]
        if not chosen:
            # unittest ends such a run with status 5 only from Python 3.12; a shard that runs nothing
            # must not pass as a shard that ran its tests.
            raise SystemExit(
                f"shard {self.index}/{self.count} selects none of the {len(tests)} tests of {what}"
            )
        return unittest.TestSuite(chosen)

    def loadTestsFromModule(self, module, *args, **kwargs):
        return self.choose(super().loadTestsFromModule(module, *args, **kwargs), module.__name__)

    def loadTestsFromNames(self, names, module=None):
        return self.choose(super().loadTestsFromNames(names, module), " ".join(names))


def main(module: str = "__main__", argv: list[str] | None = None, **options) -> None:
    """Runs the module; `argv` is the command line left after the module's own options."""
    arguments = sys.argv[1:] if argv is None else argv
    if arguments[:1] != ["--shard"]:
        if argv is not None:
            options["argv"] = [sys.argv[0], *arguments]
        unittest.main(module=module, **options)
        return
    try:
        index, count = (int(part) for part in arguments[1].split("/"))
    except (IndexError, ValueError):
        index = count = 0
    if not 0 <= index < count:
        raise SystemExit("usage: --shard INDEX/COUNT, with 0 <= INDEX < COUNT")
    unittest.main(
        module=module,
        argv=[sys.argv[0], *arguments[2:]],
        testLoader=ShardLoader(index, count),
        **options,
    )
