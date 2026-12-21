# SPDX-License-Identifier: GPL-2.0-or-later
"""The command line of a mutation test that CTest runs as several shards side by side.

The icon renderer and the app shortcuts command tests compile and run a Java test on a copy of the
sources for each mutation (about a hundred javac and java runs, each a case of its own, a mutant run on
the rows it must fail and no others), so CTest runs each of them as several processes. The test script takes:

  (no argument)          every case, as before
  --shard INDEX/COUNT    the cases of one shard (INDEX counts from 0)
  --list                 print the case ids that would run (kind, tab, name), run nothing, and need
                         no JDK; with --shard, those of one shard

The mutants of a test are one ordered list; shard INDEX takes the mutants whose place in it is INDEX
modulo COUNT, so the COUNT shards together run every mutant once, and a mutant added to a table joins
a shard by itself. The checks that are not mutants, and the text rules with their mutants (cheap and
read from the tracked files), are cases of shard 0 alone. Every shard runs the unmutated Java test
first: a mutant that fails a row says something only against a test that passes.
"""

from __future__ import annotations

import sys
from collections.abc import Sequence
from dataclasses import dataclass
from typing import TypeVar

T = TypeVar("T")
#: The registered tests that run as shards (CTest name <key>-shard<N>), each with its script in this directory.
MODULES = {
    "android17-app-shortcuts-command": "test_app_shortcuts_command.py",
    "android17-icon-renderer": "test_icon_renderer.py",
}
USAGE = "usage: [--list] [--shard INDEX/COUNT], with 0 <= INDEX < COUNT"


@dataclass(frozen=True)
class Plan:
    """Which shard this run is, and whether it only lists its cases."""

    index: int = 0
    count: int = 1
    listing: bool = False

    @property
    def first(self) -> bool:
        """The shard that also runs the checks that are not mutants."""
        return self.index == 0


def parse(arguments: Sequence[str]) -> Plan:
    """The plan of a command line, or an exit with the usage line."""
    index, count, listing = 0, 1, False
    rest = list(arguments)
    while rest:
        argument = rest.pop(0)
        if argument == "--list":
            listing = True
        elif argument == "--shard" and rest:
            try:
                index, count = (int(part) for part in rest.pop(0).split("/"))
            except ValueError:
                raise SystemExit(USAGE) from None
            if not 0 <= index < count:
                raise SystemExit(USAGE)
        else:
            raise SystemExit(USAGE)
    return Plan(index, count, listing)


def share(mutants: Sequence[T], plan: Plan, what: str) -> list[T]:
    """The mutants that fall to this shard. A shard that gets none is an error: it would pass without
    running a case."""
    mine = [mutant for place, mutant in enumerate(mutants) if place % plan.count == plan.index]
    if not mine:
        raise SystemExit(
            f"shard {plan.index}/{plan.count} selects none of the {len(mutants)} mutants of {what}"
        )
    return mine


def list_cases(cases: Sequence[tuple[str, str]]) -> None:
    """One line for each case: its kind, a tab, its name."""
    for kind, name in cases:
        print(f"{kind}\t{name}")
    sys.stdout.flush()
