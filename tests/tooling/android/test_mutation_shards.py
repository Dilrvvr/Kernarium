#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The shards that CTest registers for the Java mutation tests run every case of the whole test once.

The icon renderer and the app shortcuts command tests run as several CTest shards (mutation_shards.py). A
shard's cases come from its own command line, and CTest runs only the shards it has registered, so the check
reads CTest's registration: for each test, the registered shards are named <test>-shard<N>, run its script with
--shard INDEX/COUNT with one COUNT and each INDEX from 0 to COUNT - 1 once, and nothing else runs the script
whole. It then asks each registered shard, and the script without a shard, for the cases they would run
(--list, which runs nothing and needs no JDK): the shards' cases together are the whole test's cases, each in
exactly one shard, and the checks that are not mutants are in the first.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import collections
import json
import re
import subprocess
import sys
from pathlib import Path

import mutation_shards

HERE = Path(__file__).resolve().parent
#: What a case that is no mutant of a Java test is called in a case list (the rest are Java mutants).
CHECK_KINDS = {
    "check",
    "glue-mutation",
    "manifest-mutation",
    "wiring-mutation",
    "platform-mutation",
}


def registered(ctest: str, build: Path) -> dict[str, list[str]]:
    """Every registered test's command, as CTest lists it."""
    listing = subprocess.run(
        [ctest, "--test-dir", str(build), "-N", "--show-only=json-v1"],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
        check=True,
    )
    return {test["name"]: test.get("command", []) for test in json.loads(listing.stdout)["tests"]}


def cases(script: str, *arguments: str) -> list[tuple[str, str]]:
    """The case list of a script run with --list, as (kind, name)."""
    done = subprocess.run(
        [sys.executable, "-B", str(HERE / script), "--list", *arguments],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    if done.returncode != 0:
        raise SystemExit(
            f"{script} --list {' '.join(arguments)} failed:\n{done.stdout}{done.stderr}"
        )
    return [tuple(line.split("\t", 1)) for line in done.stdout.splitlines()]  # type: ignore[misc]


def shards_of(test: str, script: str, commands: dict[str, list[str]]) -> dict[int, str]:
    """The shard tests registered for one test: {index: ctest name}, after checking how each is registered."""
    count = None
    found: dict[int, str] = {}
    for name, command in commands.items():
        if re.fullmatch(re.escape(test) + r"-shard\d+", name) is None:
            continue
        script_args = [argument for argument in command if Path(argument).name == script]
        if len(script_args) != 1 or "--shard" not in command:
            raise SystemExit(f"{name} does not run {script} with --shard: {command}")
        index, total = (int(part) for part in command[command.index("--shard") + 1].split("/"))
        number = int(name.rsplit("-shard", 1)[1])
        if number != index + 1:
            raise SystemExit(f"{name} runs shard {index}, not shard {number - 1}")
        if count not in (None, total):
            raise SystemExit(f"{name} says {total} shards, another says {count}")
        count = total
        if index in found:
            raise SystemExit(f"{name} and {found[index]} both run shard {index}/{total}")
        found[index] = name
    if count is None or sorted(found) != list(range(count)):
        raise SystemExit(f"{test}: the registered shards are {sorted(found)} of {count}")
    return found


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ctest", required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    commands = registered(args.ctest, args.build_dir)
    for test, script in mutation_shards.MODULES.items():
        for name, command in commands.items():
            if any(Path(argument).name == script for argument in command) and not re.fullmatch(
                re.escape(test) + r"-shard\d+", name
            ):
                raise SystemExit(f"{name} runs {script} outside the shards of {test}")
        shards = shards_of(test, script, commands)
        whole = cases(script)
        if len(set(whole)) != len(whole):
            raise SystemExit(f"{script} lists a case twice")
        if not any(kind in CHECK_KINDS for kind, _ in whole):
            raise SystemExit(f"{script} lists no check")
        together: list[tuple[str, str]] = []
        for index in sorted(shards):
            mine = cases(script, "--shard", f"{index}/{len(shards)}")
            mutants = [case for case in mine if case[0] not in CHECK_KINDS]
            if not mutants:
                raise SystemExit(f"{shards[index]} runs no Java mutant")
            if (index == 0) != any(kind in CHECK_KINDS for kind, _ in mine):
                raise SystemExit(f"{shards[index]}: the checks belong to the first shard alone")
            together += mine
        extra = collections.Counter(together) - collections.Counter(whole)
        missing = collections.Counter(whole) - collections.Counter(together)
        if extra or missing:
            raise SystemExit(
                f"{test}: the shards run {sorted(extra)} that the whole does not, and none of "
                f"{sorted(missing)}, or one twice"
            )
        print(f"{test}: {len(shards)} shards, {len(whole)} cases, each in one shard")
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
