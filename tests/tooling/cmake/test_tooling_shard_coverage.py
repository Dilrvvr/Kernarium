#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verifies that CTest's registered shards cover every discovered test exactly once.

For every script referenced by CTest with `--shard` or `--part K/N`:
- Checks shard registration hygiene: one consistent COUNT per group, every
  INDEX from 0..COUNT-1 (or 1..COUNT for 1-based `--part K/N`) registered
  exactly once, and matching test names (`<group>-shard<INDEX+1>` or
  `<group>-<INDEX>`).
- Strictly parses every command's arguments (for both sharded entries and
  unsharded companions referencing a sharded script) and rejects any
  unrecognized option or filter such as `-k...`, `-p`, `--pattern`, or
  `--testNamePatterns`.
- For Python unittest modules using `automation_shards.py`, compares full
  module discovery against the multiset selected by ALL CTest commands
  referencing that script, running `ShardLoader` or `unittest.TestLoader` with
  each command's actual arguments.
- For custom Python unittest modules that implement `load_tests` with
  `--part K/N` (such as `test_android_cts_campaign.py`), compares full module
  discovery (`PART = None`) against the multiset emitted by the module's own
  `load_tests` across all registered commands.
- For custom listable runners (`test_builder_lane.py`,
  `test_engine_kind_link_audit.py`, and `test_verify_ios_x86_prefix.sh`),
  compares the full listing (`--shard 0/1 --list`, and `--part all` for
  `test_builder_lane.py`) against the multiset selected by the registered shard
  commands. With `--list` such a runner takes `--shard` more than once and
  starts each line with the shard that selects it, so one start lists all the
  shards of one set of other arguments.
"""

from __future__ import annotations

import argparse
import collections
import dataclasses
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

# Custom sharded runners that support `--list` to print selected ids without
# executing checks or external build tools.
LISTABLE_RUNNERS = frozenset(
    {
        "test_builder_lane.py",
        "test_engine_kind_link_audit.py",
        "test_verify_ios_x86_prefix.sh",
    }
)
# Value-taking options accepted by sharded scripts in this repository.
KNOWN_VALUE_OPTIONS = frozenset(
    {
        "--source-root",
        "--sync",
        "--scratch",
        "--cmake",
        "--audit",
        "--ctest",
        "--build-dir",
        "--part",
    }
)


@dataclasses.dataclass(frozen=True)
class ParsedCommand:
    shard: tuple[int, int] | None  # 0-based (index, count) for --shard
    part: tuple[int, int] | None  # 1-based (index, count) for --part K/N
    options: dict[str, str]  # known value options (excluding --shard and --part K/N)
    selectors: tuple[str, ...]  # positional unittest class/name selectors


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


def script_index(command: list[str]) -> int:
    return next(i for i, arg in enumerate(command) if arg.endswith((".py", ".sh")))


def uses_automation_shards(script: Path) -> bool:
    try:
        text = script.read_text(encoding="utf-8")
    except OSError:
        return False
    return "automation_shards" in text


def parse_command_args(command: list[str]) -> ParsedCommand:
    """Strictly parses arguments after the script path; rejects unknown flags/filters."""
    args = command[script_index(command) + 1 :]
    shard: tuple[int, int] | None = None
    part: tuple[int, int] | None = None
    options: dict[str, str] = {}
    selectors: list[str] = []
    pos = 0
    while pos < len(args):
        arg = args[pos]
        if arg == "--shard":
            if pos + 1 >= len(args):
                raise ValueError("--shard requires INDEX/COUNT")
            if shard is not None:
                raise ValueError("duplicate --shard option")
            shard = parse_fraction(args[pos + 1], one_based=False)
            pos += 2
            continue
        if arg == "--part":
            if pos + 1 >= len(args):
                raise ValueError("--part requires a value")
            value = args[pos + 1]
            if "/" in value:
                if part is not None:
                    raise ValueError("duplicate --part K/N option")
                part = parse_fraction(value, one_based=True)
            else:
                options[arg] = value
            pos += 2
            continue
        if arg in KNOWN_VALUE_OPTIONS:
            if pos + 1 >= len(args):
                raise ValueError(f"{arg} requires a value")
            options[arg] = args[pos + 1]
            pos += 2
            continue
        if arg.startswith("-"):
            raise ValueError(f"unsupported filter or option {arg!r}")
        selectors.append(arg)
        pos += 1
    return ParsedCommand(shard=shard, part=part, options=options, selectors=tuple(selectors))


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


def _check_part_module(
    script: Path,
    parsed_entries: list[tuple[str, ParsedCommand]],
    errors: list[str],
) -> None:
    """Validates a custom unittest module implementing `load_tests` with `PART`."""
    import_argv: list[str] = []
    source_root = parsed_entries[0][1].options.get("--source-root")
    if source_root is not None:
        import_argv.extend(["--source-root", source_root])
    try:
        module = load_module_fresh(script, import_argv)
    except Exception as error:  # noqa: BLE001
        errors.append(f"{script.name}: failed to import for discovery: {error}")
        return
    if not hasattr(module, "load_tests") or not hasattr(module, "PART"):
        return
    saved_part = module.PART
    try:
        module.PART = None
        full_ids = suite_ids(unittest.TestLoader().loadTestsFromModule(module))
        full_counter = collections.Counter(full_ids)
        selected_counter: collections.Counter[str] = collections.Counter()
        for name, parsed in parsed_entries:
            if parsed.selectors:
                errors.append(
                    f"{name}: unexpected positional selectors for --part module: "
                    f"{list(parsed.selectors)}"
                )
                continue
            module.PART = parsed.part
            try:
                suite = unittest.TestLoader().loadTestsFromModule(module)
            except SystemExit as error:
                errors.append(f"{name}: {error}")
                continue
            selected_counter.update(suite_ids(suite))
    finally:
        module.PART = saved_part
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


def _split_shard(command: list[str]) -> tuple[tuple[str, ...], str]:
    """A command without its `--shard`, and the shard it asks for."""
    idx = script_index(command)
    args = command[: idx + 1]
    spec = "0/1"
    pos = idx + 1
    while pos < len(command):
        if command[pos] == "--shard":
            spec = command[pos + 1]
            pos += 2
            continue
        args.append(command[pos])
        pos += 1
    return tuple(args), spec


def _full_list_arguments(command: list[str], script: Path) -> tuple[str, ...]:
    """The command without `--shard` whose 0/1 listing is everything the runner holds."""
    args, _ = _split_shard(command)
    if script.name != "test_builder_lane.py":
        return args
    kept: list[str] = []
    pos = 0
    while pos < len(args):
        if args[pos] == "--part":
            pos += 2
            continue
        kept.append(args[pos])
        pos += 1
    return (*kept, "--part", "all")


def _run_list_command(
    args: tuple[str, ...], specs: list[str], label: str, errors: list[str]
) -> dict[str, list[str]] | None:
    """Lists in one run what each shard of `specs` selects, from lines `SPEC ID`."""
    command = [*args, "--list"]
    for spec in specs:
        command += ["--shard", spec]
    try:
        done = subprocess.run(
            command,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        errors.append(f"{label}: failed to run --list: {error}")
        return None
    if done.returncode != 0:
        detail = (done.stderr or done.stdout).strip().splitlines()
        summary = detail[-1] if detail else f"exit {done.returncode}"
        errors.append(f"{label}: --list exited {done.returncode}: {summary}")
        return None
    listed: dict[str, list[str]] = {spec: [] for spec in specs}
    for line in done.stdout.splitlines():
        if not line.strip():
            continue
        spec, _, entry = line.strip().partition(" ")
        if spec not in listed or not entry:
            errors.append(f"{label}: --list printed an unexpected line: {line.strip()!r}")
            return None
        listed[spec].append(entry)
    return listed


def _check_listable_runner(
    script: Path,
    raw_commands: list[tuple[str, list[str]]],
    errors: list[str],
) -> None:
    """Compares a custom runner's full `--list` output with all registered shards.

    The runner is started once for each distinct set of its other arguments, with every shard the
    commands of that set ask for.
    """
    full_args = _full_list_arguments(raw_commands[0][1], script)
    wanted: dict[tuple[str, ...], list[str]] = {full_args: ["0/1"]}
    asked: list[tuple[str, tuple[str, ...], str]] = []
    for name, command in raw_commands:
        args, spec = _split_shard(command)
        asked.append((name, args, spec))
        specs = wanted.setdefault(args, [])
        if spec not in specs:
            specs.append(spec)
    listed = {
        args: _run_list_command(args, specs, script.name, errors) for args, specs in wanted.items()
    }
    full = listed[full_args]
    if full is None:
        return
    if not full["0/1"]:
        errors.append(f"{script.name} (full): --list produced no entries")
        return
    full_counter = collections.Counter(full["0/1"])
    selected_counter: collections.Counter[str] = collections.Counter()
    for name, args, spec in asked:
        shard = listed[args]
        if shard is None:
            continue
        if not shard[spec]:
            errors.append(f"{name}: --list produced no entries")
            continue
        selected_counter.update(shard[spec])
    missing = full_counter - selected_counter
    extra = selected_counter - full_counter
    if missing:
        errors.append(
            f"{script.name}: listed entries not selected by any CTest command "
            f"({sum(missing.values())} missing): {sorted(missing.elements())[:20]}"
        )
    if extra:
        errors.append(
            f"{script.name}: listed entries selected more than once or absent from full listing "
            f"({sum(extra.values())} extra): {sorted(extra.elements())[:20]}"
        )


def check_shard_groups(tests: list[dict[str, object]]) -> list[str]:
    """Validates shard counts/indices, strict args, and discovered vs selected IDs."""
    errors: list[str] = []
    groups: dict[tuple[str, str], list[tuple[str, str, int, int]]] = collections.defaultdict(list)
    by_script: dict[str, list[tuple[str, ParsedCommand]]] = collections.defaultdict(list)
    raw_by_script: dict[str, list[tuple[str, list[str]]]] = collections.defaultdict(list)

    parsed_by_index: dict[int, ParsedCommand] = {}
    sharded_scripts: set[str] = set()

    for idx, entry in enumerate(tests):
        name = str(entry["name"])
        command = [str(x) for x in entry.get("command", [])]
        script = command_script(command)
        if script is None:
            continue
        has_shard_flag = "--shard" in command
        part_pos = command.index("--part") if "--part" in command else -1
        has_part_fraction = (
            part_pos >= 0 and part_pos + 1 < len(command) and "/" in command[part_pos + 1]
        )
        if not (has_shard_flag or has_part_fraction):
            continue
        sharded_scripts.add(script)
        try:
            parsed = parse_command_args(command)
        except ValueError as error:
            errors.append(f"{name}: {error}")
            continue
        parsed_by_index[idx] = parsed
        if parsed.shard is not None and parsed.part is not None:
            errors.append(f"{name}: specifies both --shard and --part K/N")
            continue
        if parsed.shard is not None:
            index, count = parsed.shard
            match = re.fullmatch(r"(.+)-shard(\d+)", name)
            if not match:
                errors.append(f"{name}: sharded test name does not end with -shard<N>")
                continue
            base, number = match.group(1), int(match.group(2))
            if number != index + 1:
                errors.append(f"{name}: runs shard index {index} instead of {number - 1}")
            groups[(script, base)].append((name, "0based", index, count))
            by_script[script].append((name, parsed))
            raw_by_script[script].append((name, command))
        elif parsed.part is not None:
            index, count = parsed.part
            match = re.fullmatch(r"(.+)-(\d+)", name)
            if not match:
                errors.append(f"{name}: --part test name does not end with -<N>")
                continue
            base, number = match.group(1), int(match.group(2))
            if number != index:
                errors.append(f"{name}: runs part {index} instead of {number}")
            groups[(script, base)].append((name, "1based", index, count))
            by_script[script].append((name, parsed))
            raw_by_script[script].append((name, command))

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

    # Gather unsharded companion commands referencing any sharded script.
    for idx, entry in enumerate(tests):
        if idx in parsed_by_index:
            continue
        name = str(entry["name"])
        command = [str(x) for x in entry.get("command", [])]
        script = command_script(command)
        if script not in sharded_scripts:
            continue
        has_shard_flag = "--shard" in command
        part_pos = command.index("--part") if "--part" in command else -1
        has_part_fraction = (
            part_pos >= 0 and part_pos + 1 < len(command) and "/" in command[part_pos + 1]
        )
        if has_shard_flag or has_part_fraction:
            continue
        try:
            parsed = parse_command_args(command)
        except ValueError as error:
            errors.append(f"{name}: {error}")
            continue
        by_script[script].append((name, parsed))
        raw_by_script[script].append((name, command))

    for script_str, entries in sorted(by_script.items()):
        script = Path(script_str)
        if script.suffix != ".py":
            for name, parsed in entries:
                if parsed.selectors:
                    errors.append(
                        f"{name}: unexpected positional arguments for shell script: "
                        f"{list(parsed.selectors)}"
                    )
        if script.name in LISTABLE_RUNNERS:
            _check_listable_runner(script, raw_by_script[script_str], errors)
            continue
        if script.suffix != ".py":
            continue
        if uses_automation_shards(script):
            try:
                module = load_module_fresh(script, [])
            except Exception as error:  # noqa: BLE001
                errors.append(f"{script.name}: failed to import for discovery: {error}")
                continue
            full_ids = suite_ids(unittest.TestLoader().loadTestsFromModule(module))
            full_counter = collections.Counter(full_ids)
            selected_counter: collections.Counter[str] = collections.Counter()
            for name, parsed in entries:
                selectors = list(parsed.selectors)
                if parsed.shard is not None:
                    index, count = parsed.shard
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
        elif any(parsed.part is not None for _, parsed in entries):
            _check_part_module(script, entries, errors)
    return errors


class GuardSelfTests(unittest.TestCase):
    def _write_automation_sample(self, scratch: str, filename: str, body: str) -> Path:
        script = Path(scratch) / filename
        script.write_text(
            "import unittest\n"
            f"import sys\nsys.path.insert(0, {str(HERE.parent / 'kernarium')!r})\n"
            "import automation_shards\n" + body,
            encoding="utf-8",
        )
        return script

    def test_catches_unpicked_class_in_class_filtered_shards(self) -> None:
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = self._write_automation_sample(
                scratch,
                "sample.py",
                "class First(unittest.TestCase):\n"
                "    def test_a(self): pass\n"
                "    def test_b(self): pass\n"
                "class Unlisted(unittest.TestCase):\n"
                "    def test_new(self): pass\n",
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
            script = self._write_automation_sample(
                scratch,
                "sample2.py",
                "class Only(unittest.TestCase):\n"
                "    def test_a(self): pass\n"
                "    def test_b(self): pass\n",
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

    def test_rejects_k_filter_on_all_shards_or_one_shard(self) -> None:
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = self._write_automation_sample(
                scratch,
                "sample_k.py",
                "class Only(unittest.TestCase):\n"
                "    def test_alpha(self): pass\n"
                "    def test_the_beta(self): pass\n",
            )
            all_filtered = [
                {
                    "name": "sample-shard1",
                    "command": [
                        sys.executable,
                        "-B",
                        str(script),
                        "--shard",
                        "0/2",
                        "-ktest_a",
                        "Only",
                    ],
                },
                {
                    "name": "sample-shard2",
                    "command": [
                        sys.executable,
                        "-B",
                        str(script),
                        "--shard",
                        "1/2",
                        "-ktest_a",
                        "Only",
                    ],
                },
            ]
            errors = check_shard_groups(all_filtered)
            self.assertTrue(any("-ktest_a" in e for e in errors), errors)

            one_filtered = [
                {
                    "name": "sample-shard1",
                    "command": [
                        sys.executable,
                        "-B",
                        str(script),
                        "--shard",
                        "0/2",
                        "-ktest_the",
                        "Only",
                    ],
                },
                {
                    "name": "sample-shard2",
                    "command": [sys.executable, "-B", str(script), "--shard", "1/2", "Only"],
                },
            ]
            errors = check_shard_groups(one_filtered)
            self.assertTrue(any("-ktest_the" in e for e in errors), errors)

    def test_lists_a_listable_runner_once(self) -> None:
        # One start of a runner lists what every shard of it selects.
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = Path(scratch) / "test_engine_kind_link_audit.py"
            starts = Path(scratch) / "starts"
            script.write_text(
                "import sys\n"
                f"with open({str(starts)!r}, 'a') as log:\n"
                "    print(sys.argv[1:], file=log)\n"
                "specs = [b for a, b in zip(sys.argv, sys.argv[1:]) if a == '--shard']\n"
                "for spec in specs or ['0/1']:\n"
                "    index, count = (int(x) for x in spec.split('/'))\n"
                "    for graph in range(index, 7, count):\n"
                "        print(f'{spec} graph:{graph}')\n",
                encoding="utf-8",
            )
            fake_ctest = [
                {
                    "name": f"audit-shard{i + 1}",
                    "command": [sys.executable, "-B", str(script), "--shard", f"{i}/3"],
                }
                for i in range(3)
            ]
            errors = check_shard_groups(fake_ctest)
            self.assertEqual(len(starts.read_text().splitlines()), 1, starts.read_text())
            self.assertEqual(errors, [])

    def test_catches_mutated_custom_part_selector(self) -> None:
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = Path(scratch) / "sample_part.py"
            script.write_text(
                "import unittest\n"
                "PART = None\n"
                "class Only(unittest.TestCase):\n"
                "    def test_a(self): pass\n"
                "    def test_b(self): pass\n"
                "    def test_c(self): pass\n"
                "def load_tests(loader, tests, pattern):\n"
                "    if PART is None:\n"
                "        return tests\n"
                "    number, count = PART\n"
                "    def flat(s):\n"
                "        for item in s:\n"
                "            if isinstance(item, unittest.TestSuite): yield from flat(item)\n"
                "            else: yield item\n"
                "    ordered = sorted(flat(tests), key=lambda t: t.id())\n"
                "    return unittest.TestSuite(\n"
                "        t for at, t in enumerate(ordered) if at % count == max(0, number - 2)\n"
                "    )\n",
                encoding="utf-8",
            )
            fake_ctest = [
                {
                    "name": f"sample-part-{i}",
                    "command": [sys.executable, "-B", str(script), "--part", f"{i}/3"],
                }
                for i in (1, 2, 3)
            ]
            errors = check_shard_groups(fake_ctest)
            self.assertTrue(any("not selected" in e for e in errors), errors)
            self.assertTrue(any("more than once" in e for e in errors), errors)

    def test_catches_mutated_builder_selector_and_missing_part(self) -> None:
        with tempfile.TemporaryDirectory(prefix="shard-guard-") as scratch:
            script = Path(scratch) / "test_builder_lane.py"
            script.write_text(
                "import argparse\n"
                "p = argparse.ArgumentParser()\n"
                "p.add_argument('--part', default='all')\n"
                "p.add_argument('--shard', action='append')\n"
                "p.add_argument('--list', action='store_true')\n"
                "a = p.parse_args()\n"
                "for spec in a.shard or ['0/1']:\n"
                "    idx, cnt = (int(x) for x in spec.split('/'))\n"
                "    if a.part in ('all', 'verifiers'):\n"
                "        for i in range(6):\n"
                "            if i % cnt == max(0, idx - 1):\n"
                "                print(f'{spec} verifiers:{i}')\n"
                "    if a.part in ('all', 'target-files'):\n"
                "        for i in range(4):\n"
                "            if i % cnt == idx:\n"
                "                print(f'{spec} target-files:{i}')\n",
                encoding="utf-8",
            )
            mutated_selector = [
                {
                    "name": f"builder-shard{i + 1}",
                    "command": [
                        sys.executable,
                        "-B",
                        str(script),
                        "--part",
                        "verifiers",
                        "--shard",
                        f"{i}/3",
                    ],
                }
                for i in range(3)
            ] + [
                {
                    "name": f"tf-shard{i + 1}",
                    "command": [
                        sys.executable,
                        "-B",
                        str(script),
                        "--part",
                        "target-files",
                        "--shard",
                        f"{i}/2",
                    ],
                }
                for i in range(2)
            ]
            errors = check_shard_groups(mutated_selector)
            self.assertTrue(any("missing" in e for e in errors), errors)
            self.assertTrue(any("extra" in e for e in errors), errors)

            # Replacing every verifiers registration with target-files drops all verifiers.
            all_target_files = [
                {
                    "name": entry["name"],
                    "command": [
                        "target-files" if token == "verifiers" else token
                        for token in entry["command"]
                    ],
                }
                for entry in mutated_selector
            ]
            errors = check_shard_groups(all_target_files)
            self.assertTrue(any("verifiers:" in e and "missing" in e for e in errors), errors)
            self.assertTrue(any("target-files:" in e and "extra" in e for e in errors), errors)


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
