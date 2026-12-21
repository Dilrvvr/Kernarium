#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verifies that CTest's registered shards cover every discovered test exactly once.

For every script referenced by CTest with `--shard` or `--part`:
- Checks shard registration hygiene: one consistent COUNT per group, every
  INDEX from 0..COUNT-1 (or 1..COUNT for 1-based `--part K/N`) registered
  exactly once, and matching test names (`<group>-shard<INDEX+1>` or
  `<group>-<INDEX>`).
- For Python unittest modules using `automation_shards.py`, compares full
  module discovery against the multiset selected by ALL CTest commands
  referencing that script (sharded groups plus any unsharded companion tests),
  so adding a new test class to a class-filtered module fails immediately.
"""

from __future__ import annotations

import argparse
import collections
import importlib.util
import json
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "kernarium"))
import automation_shards  # noqa: E402


def parse_fraction(token: str, *, one_based: bool) -> tuple[int, int]:
    parts = token.split("/")
    if len(parts) != 2:
        raise ValueError(f"invalid shard fraction: {token!r}")
    index, count = int(parts[0]), int(parts[1])
    if one_based:
        if not 1 <= index <= count:
            raise ValueError(f"1-based shard out of range: {token!r}")
    elif not 0 <= index < count:
        raise ValueError(f"0-based shard out of range: {token!r}")
    return index, count


def registered_tests(ctest: str, build_dir: Path) -> list[dict[str, object]]:
    done = subprocess.run(
        [ctest, "--test-dir", str(build_dir), "-N", "--show-only=json-v1"],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
        check=True,
    )
    return list(json.loads(done.stdout)["tests"])


def command_script(command: list[str]) -> str | None:
    for arg in command:
        if arg.endswith((".py", ".sh")):
            return arg
    return None


def uses_automation_shards(script: Path) -> bool:
    try:
        text = script.read_text(encoding="utf-8")
    except OSError:
        return False
    return "automation_shards" in text


def class_selector_args(command: list[str]) -> list[str]:
    """Extracts positional unittest class/name selectors after the script/options."""
    if "--shard" in command:
        tail = command[command.index("--shard") + 2 :]
    else:
        script_idx = next(i for i, a in enumerate(command) if a.endswith(".py"))
        tail = command[script_idx + 1 :]
    selectors: list[str] = []
    skip_next = False
    for arg in tail:
        if skip_next:
            skip_next = False
            continue
        if arg in (
            "--source-root",
            "--sync",
            "--scratch",
            "--cmake",
            "--audit",
            "--ctest",
            "--build-dir",
        ):
            skip_next = True
            continue
        if arg.startswith("-"):
            continue
        selectors.append(arg)
    return selectors


def load_module_fresh(script: Path, argv: list[str]):
    """Imports a unittest module fresh without executing __main__ or leaking sys.modules."""
    saved_argv = sys.argv
    saved_path = sys.path[:]
    saved_modules = set(sys.modules)
    parent = str(script.parent)
    if parent not in sys.path:
        sys.path.insert(0, parent)
    sys.argv = [str(script), *argv]
    name = f"_shard_audit_{abs(hash(str(script)))}"
    try:
        spec = importlib.util.spec_from_file_location(name, script)
        assert spec is not None and spec.loader is not None
        module = importlib.util.module_from_spec(spec)
        sys.modules[name] = module
        spec.loader.exec_module(module)
        return module
    finally:
        sys.argv = saved_argv
        sys.path[:] = saved_path
        for mod_name in list(sys.modules):
            if mod_name not in saved_modules and mod_name != name:
                sys.modules.pop(mod_name, None)


def suite_ids(suite: unittest.TestSuite) -> list[str]:
    return [test.id() for test in automation_shards.flatten(suite)]


def check_shard_groups(tests: list[dict[str, object]]) -> list[str]:
    """Validates shard counts/indices and automation_shards full discovery vs union."""
    errors: list[str] = []
    # Map script -> list of (test_name, command, group_key, kind, index, count)
    groups: dict[tuple[str, str], list[tuple[str, str, int, int]]] = collections.defaultdict(list)
    by_script: dict[str, list[tuple[str, list[str]]]] = collections.defaultdict(list)

    for entry in tests:
        name = str(entry["name"])
        command = [str(x) for x in entry.get("command", [])]
        script = command_script(command)
        if script is None:
            continue
        if "--shard" in command:
            token = command[command.index("--shard") + 1]
            try:
                index, count = parse_fraction(token, one_based=False)
            except ValueError as error:
                errors.append(f"{name}: {error}")
                continue
            match = re.fullmatch(r"(.+)-shard(\d+)", name)
            if not match:
                errors.append(f"{name}: sharded test name does not end with -shard<N>")
                continue
            base, number = match.group(1), int(match.group(2))
            if number != index + 1:
                errors.append(f"{name}: runs shard index {index} instead of {number - 1}")
            groups[(script, base)].append((name, "0based", index, count))
            by_script[script].append((name, command))
        elif "--part" in command and "/" in command[command.index("--part") + 1]:
            token = command[command.index("--part") + 1]
            try:
                index, count = parse_fraction(token, one_based=True)
            except ValueError as error:
                errors.append(f"{name}: {error}")
                continue
            match = re.fullmatch(r"(.+)-(\d+)", name)
            if not match:
                errors.append(f"{name}: --part test name does not end with -<N>")
                continue
            base, number = match.group(1), int(match.group(2))
            if number != index:
                errors.append(f"{name}: runs part {index} instead of {number}")
            groups[(script, base)].append((name, "1based", index, count))
            by_script[script].append((name, command))

    for (script, base), items in sorted(groups.items()):
        counts = {count for _, _, _, count in items}
        if len(counts) != 1:
            errors.append(
                f"{base} ({Path(script).name}): inconsistent shard counts {sorted(counts)}"
            )
            continue
        count = next(iter(counts))
        kind = items[0][1]
        expected = list(range(1, count + 1)) if kind == "1based" else list(range(count))
        seen = sorted(index for _, _, index, _ in items)
        if seen != expected:
            errors.append(
                f"{base} ({Path(script).name}): registered shards {seen}, expected {expected}"
            )

    # Also gather unsharded companion commands referencing any sharded script.
    for entry in tests:
        name = str(entry["name"])
        command = [str(x) for x in entry.get("command", [])]
        script = command_script(command)
        if (
            script in by_script
            and "--shard" not in command
            and not ("--part" in command and "/" in command[command.index("--part") + 1])
        ):
            by_script[script].append((name, command))

    for script_str, entries in sorted(by_script.items()):
        script = Path(script_str)
        if not script.suffix == ".py" or not uses_automation_shards(script):
            continue
        try:
            module = load_module_fresh(script, [])
        except Exception as error:  # noqa: BLE001
            errors.append(f"{script.name}: failed to import for discovery: {error}")
            continue
        full_ids = suite_ids(unittest.TestLoader().loadTestsFromModule(module))
        full_counter = collections.Counter(full_ids)
        selected_counter: collections.Counter[str] = collections.Counter()
        for name, command in entries:
            selectors = class_selector_args(command)
            if "--shard" in command:
                index, count = parse_fraction(
                    command[command.index("--shard") + 1], one_based=False
                )
                loader = automation_shards.ShardLoader(index, count)
                try:
                    suite = (
                        loader.loadTestsFromNames(selectors, module)
                        if selectors
                        else loader.loadTestsFromModule(module)
                    )
                except SystemExit as error:
                    errors.append(f"{name}: {error}")
                    continue
            else:
                loader = unittest.TestLoader()
                suite = (
                    loader.loadTestsFromNames(selectors, module)
                    if selectors
                    else loader.loadTestsFromModule(module)
                )
            selected_counter.update(suite_ids(suite))
        missing = full_counter - selected_counter
        extra = selected_counter - full_counter
        if missing:
            errors.append(
                f"{script.name}: discovered tests not selected by any CTest command: "
                f"{sorted(missing.elements())}"
            )
        if extra:
            errors.append(
                f"{script.name}: tests selected more than once or absent from discovery: "
                f"{sorted(extra.elements())}"
            )
    return errors


class GuardSelfTests(unittest.TestCase):
    def test_catches_unpicked_class_in_class_filtered_shards(self) -> None:
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = Path(scratch) / "sample.py"
            script.write_text(
                "import unittest\n"
                f"import sys\nsys.path.insert(0, {str(HERE.parent / 'kernarium')!r})\n"
                "import automation_shards\n"
                "class First(unittest.TestCase):\n"
                "    def test_a(self): pass\n"
                "    def test_b(self): pass\n"
                "class Unlisted(unittest.TestCase):\n"
                "    def test_new(self): pass\n",
                encoding="utf-8",
            )
            fake_ctest = [
                {
                    "name": "sample-shard1",
                    "command": [sys.executable, "-B", str(script), "--shard", "0/2", "First"],
                },
                {
                    "name": "sample-shard2",
                    "command": [sys.executable, "-B", str(script), "--shard", "1/2", "First"],
                },
            ]
            errors = check_shard_groups(fake_ctest)
            self.assertTrue(any("Unlisted.test_new" in e for e in errors), errors)

    def test_catches_missing_shard_index_from_mismatched_loop_bound(self) -> None:
        fake_ctest = [
            {"name": f"tool-shard{i + 1}", "command": ["/bin/sh", "tool.sh", "--shard", f"{i}/4"]}
            for i in range(3)
        ]
        errors = check_shard_groups(fake_ctest)
        self.assertTrue(
            any("registered shards [0, 1, 2], expected [0, 1, 2, 3]" in e for e in errors), errors
        )

    def test_catches_duplicate_selected_test_across_shards_and_companion(self) -> None:
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = Path(scratch) / "sample2.py"
            script.write_text(
                "import unittest\n"
                f"import sys\nsys.path.insert(0, {str(HERE.parent / 'kernarium')!r})\n"
                "import automation_shards\n"
                "class Only(unittest.TestCase):\n"
                "    def test_a(self): pass\n"
                "    def test_b(self): pass\n",
                encoding="utf-8",
            )
            fake_ctest = [
                {
                    "name": "sample2-shard1",
                    "command": [sys.executable, "-B", str(script), "--shard", "0/2", "Only"],
                },
                {
                    "name": "sample2-shard2",
                    "command": [sys.executable, "-B", str(script), "--shard", "1/2", "Only"],
                },
                {
                    "name": "sample2-extra",
                    "command": [sys.executable, "-B", str(script), "Only"],
                },
            ]
            errors = check_shard_groups(fake_ctest)
            self.assertTrue(any("more than once" in e for e in errors), errors)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ctest", required=True)
    parser.add_argument("--build-dir", required=True, type=Path)
    args = parser.parse_args()

    self_tests = unittest.TestLoader().loadTestsFromTestCase(GuardSelfTests)
    result = unittest.TextTestRunner(stream=sys.stderr, verbosity=1).run(self_tests)
    if not result.wasSuccessful():
        return 1

    tests = registered_tests(args.ctest, args.build_dir)
    errors = check_shard_groups(tests)
    if errors:
        for error in errors:
            print(f"shard coverage error: {error}", file=sys.stderr)
        return 1
    print(f"shard coverage OK across {len(tests)} registered CTest entries")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
