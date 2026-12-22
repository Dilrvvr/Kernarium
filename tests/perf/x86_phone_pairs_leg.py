# SPDX-License-Identifier: GPL-2.0-or-later
"""One boot of an x86-64 phone pair: the payload it boots, and what its result
says. x86_phone_pairs.py owns the run; tests/perf/guest/x86-phone-pairs.sh is
the guest side and tests/perf/carrier writes the result file."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import dataclasses  # noqa: E402
import json  # noqa: E402
import math  # noqa: E402
import pathlib  # noqa: E402
import re  # noqa: E402
import shlex  # noqa: E402
import statistics  # noqa: E402
import sys  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(REPOSITORY / "tests" / "integration" / "support"),
    str(REPOSITORY / "tests" / "integration" / "x86_64"),
]
import probe_runner  # noqa: E402

import kernarium  # noqa: E402

INIT = pathlib.Path(__file__).resolve().parent / "guest" / "x86-phone-pairs.sh"
PROGRAMS = pathlib.Path(__file__).resolve().parent / "x86-phone-pairs.json"
RESULT_NAME = "x86pair-console.txt"
GUEST_DIRECTORY = "/x86pair"
NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,40}")
ROW = re.compile(r"bench (\S+) (\S+) batch=[0-9]+ ns_per_call=([0-9]+)")
PROGRAM = re.compile(r"X86PAIR:program (\S+) copy ([0-9]+) status ([0-9]+)")
DEVICE = re.compile(r"X86PAIR:device(-end)? thermal=(\S+) charge=(-?[0-9]+)")
REFUSED = re.compile(r"X86PAIR:refused (.+)")
# What a guest, or the engine under it, prints for an instruction it cannot run.
ILLEGAL = re.compile(r"Illegal instruction|SIGILL|invalid opcode")
SIGILL_STATUS = 128 + 4
# The debugger's own line when it has made the region executable.
PREPARED = re.compile(r"prepared 0x[0-9a-f]+\+0x[0-9a-f]+: [0-9]+ pages")
HOT = ("serious", "critical")
# The control kernels bracket a probe's rounds with a plain integer chain: they
# show a change of the machine's speed and are not judged.
CONTROL = "control"
# No call of a kernel takes this long (about 17 minutes): such a time is a probe
# whose clock reading was spoiled, and it would hide any change of the engine.
LONGEST_CALL_NS = 10**12


class PairError(RuntimeError):
    pass


@dataclasses.dataclass(frozen=True)
class Program:
    name: str
    data: bytes
    args: tuple[str, ...]


def load_programs(path: pathlib.Path, compiler: str, *, build: bool = True) -> list[Program]:
    """The named programs of a list file: a prebuilt x86-64 executable
    (``path``) or a freestanding probe to cross-build (``source``, ``pad``).
    Relative paths are from the repository root. ``build=False`` stands a
    placeholder in for every executable (a dry run)."""
    try:
        entries = json.loads(path.read_text(encoding="utf-8"))["programs"]
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise PairError(f"cannot read the program list {path}: {error}") from None
    if not isinstance(entries, list) or not entries:
        raise PairError(f"{path} names no program")
    programs: list[Program] = []
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) - {"name", "path", "source", "pad", "args"}:
            raise PairError(f"not a program entry: {entry!r}")
        name = entry.get("name")
        if not isinstance(name, str) or NAME.fullmatch(name) is None:
            raise PairError(f"not a program name: {name!r}")
        if any(name == program.name for program in programs):
            raise PairError(f"{name} is named twice")
        if ("path" in entry) == ("source" in entry):
            raise PairError(f"{name} takes one of path and source")
        args = entry.get("args", [])
        if not isinstance(args, list) or not all(isinstance(word, str) for word in args):
            raise PairError(f"{name}: args is a list of strings")
        programs.append(Program(name, _data(entry, name, compiler, build), tuple(args)))
    return programs


def _data(entry: dict, name: str, compiler: str, build: bool) -> bytes:
    pad = entry.get("pad", 0)
    if not isinstance(pad, int) or pad < 0 or pad % 16:
        raise PairError(f"{name}: pad is a multiple of 16")
    stated = entry.get("path", entry.get("source"))
    source = pathlib.Path(str(stated))
    source = source if source.is_absolute() else REPOSITORY / source
    if not source.is_file():
        raise PairError(f"{name}: no file {stated}")
    if not build:
        return f"\x7fELF {name} {pad}".encode()
    if "path" in entry:
        if pad:
            raise PairError(f"{name}: pad builds a source")
        data = source.read_bytes()
    else:
        flags = (*probe_runner.X86_64, f"-DPROBE_PAD={pad}")
        built = probe_runner.build_probes(compiler, source, {name: ("x86-64", flags)})
        (data,) = (file.contents for file in built.values())
    if data[:4] != b"\x7fELF":
        raise PairError(f"{name}: {stated} is not an ELF executable")
    return data


def plan(programs: list[Program], copies: int) -> str:
    """The guest script lines that run every program."""
    lines = []
    for program in programs:
        words = [f"/payload{GUEST_DIRECTORY}/{program.name}", *program.args]
        quoted = " ".join(shlex.quote(word) for word in words)
        lines.append(f"program {shlex.quote(program.name)} {copies} {quoted}\n")
    return "".join(lines)


def payload(programs: list[Program], copies: int) -> kernarium.Payload:
    """The boot payload: the /init, the plan and the programs. It needs no
    guest image."""
    built = kernarium.Payload()
    built.set_init(INIT.read_bytes())
    built.add(f"{GUEST_DIRECTORY}/plan", plan(programs, copies))
    for program in programs:
        built.add(f"{GUEST_DIRECTORY}/{program.name}", program.data, 0o755)
    return built


@dataclasses.dataclass
class Leg:
    """``status`` is ok, refused (the carrier would not boot), hot (the phone
    ended too hot), sigill or invalid."""

    status: str
    reason: str = ""
    rows: dict[str, float] = dataclasses.field(default_factory=dict)
    thermal: list[str] = dataclasses.field(default_factory=list)
    charge: int = -1


def read_leg(
    result: str,
    launcher: str,
    *,
    nonce: str,
    programs: list[Program],
    copies: int,
    warm: int,
    jit: bool,
) -> Leg:
    """What one boot's result file and launcher output say."""
    leg = Leg("invalid")
    for match in DEVICE.finditer(result):
        leg.thermal.append(match.group(2))
        leg.charge = int(match.group(3))
    lines = result.splitlines()
    statuses = [int(found.group(3)) for found in map(PROGRAM.search, lines) if found]
    if ILLEGAL.search(result) or ILLEGAL.search(launcher) or SIGILL_STATUS in statuses:
        leg.status, leg.reason = "sigill", "a guest met an illegal instruction"
        return leg
    # A console holds the launcher's own lines before the carrier's first one.
    if not any(line.strip() == f"X86PAIR:run {nonce}" for line in lines):
        leg.reason = "the result is not this boot's"
        return leg
    refused = REFUSED.search(result)
    if refused:
        leg.status, leg.reason = "refused", refused.group(1).strip()
        return leg
    if jit and ("X86PAIR:jit ready" not in result or PREPARED.search(launcher) is None):
        leg.reason = "the JIT was not prepared"
        return leg
    if kernarium.runtime_result(result) != 0 or kernarium.session_exit(result) != 0:
        leg.reason = "the runtime or a program did not end with status 0"
        return leg
    try:
        leg.rows = _rows(lines, programs, copies, warm)
    except PairError as error:
        leg.reason = str(error)
        return leg
    if any(state in HOT for state in leg.thermal):
        leg.status, leg.reason = "hot", "the phone was too hot"
        return leg
    leg.status = "ok"
    return leg


def _rows(lines: list[str], programs: list[Program], copies: int, warm: int) -> dict[str, float]:
    """Per program, kernel and arm: the geometric mean over the copies of each
    copy's median after the first ``warm`` values. A control row keeps all."""
    values: dict[tuple[str, int], dict[str, list[int]]] = {}
    current = None
    for line in lines:
        started = PROGRAM.search(line)
        if started:
            current = (started.group(1), int(started.group(2)))
            values[current] = {}
            continue
        found = ROW.search(line)
        if found and current is not None:
            values[current].setdefault(f"{found.group(1)} {found.group(2)}", []).append(
                int(found.group(3))
            )
        elif line.startswith(("X86PAIR:", "UML_SESSION_EXIT:")):
            current = None
    rows: dict[str, float] = {}
    for program in programs:
        per_copy = [values.get((program.name, copy)) for copy in range(1, copies + 1)]
        if any(not found for found in per_copy) or len({tuple(sorted(f)) for f in per_copy}) != 1:
            raise PairError(f"{program.name} did not print the same rows from every copy")
        for key in per_copy[0]:
            if any(max(found[key]) >= LONGEST_CALL_NS for found in per_copy):
                raise PairError(f"{program.name} {key}: a time no call can take")
            skip = 0 if key.startswith(f"{CONTROL} ") else warm
            medians = []
            for found in per_copy:
                used = found[key][skip:]
                if not used or min(used) <= 0:
                    raise PairError(f"{program.name} {key}: too few values after the warm-up")
                medians.append(statistics.median(used))
            rows[f"{program.name} {key}"] = math.exp(statistics.fmean(map(math.log, medians)))
    return rows
