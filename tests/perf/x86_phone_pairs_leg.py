# SPDX-License-Identifier: GPL-2.0-or-later
"""One boot of an x86-64 phone pair: the payload it boots, and what its result
says. x86_phone_pairs.py owns the run; tests/perf/guest/x86-phone-pairs.sh is
the guest side and tests/perf/carrier writes the result file.

A result is taken whole or not at all. The carrier's and the guest's records are
whole lines, each there exactly once; every copy of every program has one
section that ended with status 0; and no line that reads like a row is passed
over."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import dataclasses  # noqa: E402
import hashlib  # noqa: E402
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
ROW = re.compile(r"bench (\S+) (\S+) batch=([0-9]+) ns_per_call=([0-9]+)")
PROGRAM = re.compile(r"X86PAIR:program (\S+) copy ([0-9]+) status ([0-9]+)")
DEVICE = re.compile(r"X86PAIR:device thermal=(\S+) charge=(-?[0-9]+)")
DEVICE_END = re.compile(r"X86PAIR:device-end thermal=(\S+) charge=(-?[0-9]+)")
# The runtime the carrier has loaded, and the phone it runs on, salted.
RUNTIME = re.compile(r"X86PAIR:runtime (\S+ sha256=[0-9a-f]{64})")
PHONE = re.compile(r"X86PAIR:phone sha256=([0-9a-f]{64})")
ENGINE = re.compile(r"X86PAIR:engine (jit|gadgets)")
REFUSED = re.compile(r"X86PAIR:refused (.+)")
RECORDS = (PROGRAM, DEVICE, DEVICE_END, RUNTIME, PHONE, ENGINE, REFUSED)
RUN = "X86PAIR:run "
JIT_READY = "X86PAIR:jit ready"
SESSION = re.compile(r"UML_SESSION_EXIT:([0-9]+)")
ENDED = kernarium.RUNTIME_RESULT
# The runtime's own line when a boot that asked for the JIT runs on gadgets.
FELL_BACK = "running on gadgets, not the JIT"
SIGILL_STATUS = 128 + 4
# What a guest, or the engine under it, prints for an instruction it cannot run.
ILLEGAL = re.compile(
    r"Illegal instruction|SIGILL|invalid opcode|Darwin x86 JIT: #UD"
    rf"|X86PAIR:program \S+ copy [0-9]+ status {SIGILL_STATUS}\b"
    rf"|UML_SESSION_EXIT:{SIGILL_STATUS}\b"
)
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
    ended too hot), sigill or invalid. ``shape`` is a digest of which rows each
    program printed in which batches, which every boot of a run must share."""

    status: str
    reason: str = ""
    rows: dict[str, float] = dataclasses.field(default_factory=dict)
    shape: str = ""
    runtime: str = ""
    phone: str = ""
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
    runtime: str,
    phone: str | None = None,
) -> Leg:
    """What one boot's result file and launcher output say. ``runtime`` is the
    identity of the installed arm's runtime, and ``phone`` that of the phone the
    run began on, once it has begun."""
    leg = Leg("invalid")
    lines = result.splitlines()
    for line in lines:
        found = DEVICE.fullmatch(line) or DEVICE_END.fullmatch(line)
        if found:
            leg.thermal.append(found[1])
            leg.charge = int(found[2])
    if ILLEGAL.search(result) or ILLEGAL.search(launcher):
        leg.status, leg.reason = "sigill", "a guest met an illegal instruction"
        return leg
    try:
        # A console holds the launcher's own lines before the carrier's first one.
        if [line for line in lines if line.startswith(RUN)] != [RUN + nonce]:
            raise PairError("the result is not this boot's")
        refused = next(filter(None, map(REFUSED.fullmatch, lines)), None)
        if refused:
            leg.status, leg.reason = "refused", refused[1].strip()
            return leg
        _records_are_known(lines)
        _one(lines, DEVICE, "device")
        _one(lines, DEVICE_END, "device-end")
        ready = lines.count(JIT_READY)
        if ready != int(jit) or (jit and PREPARED.search(launcher) is None):
            raise PairError("the JIT was not prepared as the run asked")
        engine = _one(lines, ENGINE, "engine")[1]
        if jit and any(FELL_BACK in line for line in lines):
            engine = "gadgets"
        if engine != ("jit" if jit else "gadgets"):
            raise PairError(f"the boot ran on {engine}, not on what the run asked for")
        leg.runtime = _one(lines, RUNTIME, "runtime")[1]
        if leg.runtime != runtime:
            raise PairError("another runtime was loaded than the installed arm's")
        leg.phone = _one(lines, PHONE, "phone")[1]
        if phone is not None and leg.phone != phone:
            raise PairError("another phone ran this boot than the run began on")
        ended = _one(lines, ENDED, "runtime result")[1]
        if int(ended) != 0 or int(_one(lines, SESSION, "session exit")[1]) != 0:
            raise PairError("the runtime or a program did not end with status 0")
        leg.rows, leg.shape = _rows(_sections(lines), programs, copies, warm)
    except PairError as error:
        leg.reason = str(error)
        return leg
    if any(state in HOT for state in leg.thermal):
        leg.status, leg.reason = "hot", "the phone was too hot"
        return leg
    leg.status = "ok"
    return leg


def _records_are_known(lines: list[str]) -> None:
    for line in lines:
        if line.startswith("X86PAIR:") and not (
            line.startswith(RUN)
            or line == JIT_READY
            or any(pattern.fullmatch(line) for pattern in RECORDS)
        ):
            raise PairError(f"not a record: {line[:80]!r}")


def _one(lines: list[str], pattern: re.Pattern[str], what: str) -> re.Match[str]:
    found = [match for match in map(pattern.fullmatch, lines) if match]
    if len(found) != 1:
        raise PairError(f"{len(found)} {what} records, not one")
    return found[0]


Section = tuple[int, dict[str, list[tuple[int, int]]]]


def _sections(lines: list[str]) -> dict[tuple[str, int], Section]:
    """(program, copy) -> its status and, per kernel and arm, its (batch, time)
    rows."""
    sections: dict[tuple[str, int], Section] = {}
    current = None
    for line in lines:
        started = PROGRAM.fullmatch(line)
        if started:
            key = (started[1], int(started[2]))
            if key in sections:
                raise PairError(f"{key[0]} copy {key[1]} has two sections")
            current = {}
            sections[key] = (int(started[3]), current)
            continue
        found = ROW.fullmatch(line)
        if found:
            if current is None:
                raise PairError("a row outside a program's section")
            current.setdefault(f"{found[1]} {found[2]}", []).append((int(found[3]), int(found[4])))
        elif line.startswith("bench ") or "ns_per_call" in line:
            raise PairError(f"a damaged row: {line[:80]!r}")
        elif line.startswith(("X86PAIR:", "UML_SESSION_EXIT:")):
            current = None
    return sections


def _rows(
    sections: dict[tuple[str, int], Section], programs: list[Program], copies: int, warm: int
) -> tuple[dict[str, float], str]:
    """Per program, kernel and arm: the geometric mean over the copies of each
    copy's median after the first ``warm`` values. A control row keeps all."""
    expected = {(program.name, copy) for program in programs for copy in range(1, copies + 1)}
    if set(sections) != expected:
        raise PairError("not one section for every program and copy")
    rows: dict[str, float] = {}
    shape = {}
    for program in programs:
        per_copy = [sections[program.name, copy] for copy in range(1, copies + 1)]
        if any(status for status, _ in per_copy):
            raise PairError(f"{program.name} did not end with status 0")
        batches = [
            {key: [batch for batch, _ in found] for key, found in values.items()}
            for _, values in per_copy
        ]
        if not batches[0] or any(other != batches[0] for other in batches):
            raise PairError(f"{program.name} did not print the same rows from every copy")
        covered: set[int] = set()
        for key, listed in batches[0].items():
            if listed != sorted(set(listed)):
                raise PairError(f"{program.name} {key}: a batch twice or out of order")
            covered.update(listed)
        # A probe numbers its batches from 0, each with at least one row.
        if covered != set(range(len(covered))):
            raise PairError(f"{program.name}: batches are missing")
        shape[program.name] = batches[0]
        for key in batches[0]:
            found = [[value for _, value in values[key]] for _, values in per_copy]
            if any(max(values) >= LONGEST_CALL_NS for values in found):
                raise PairError(f"{program.name} {key}: a time no call can take")
            skip = 0 if key.startswith(f"{CONTROL} ") else warm
            medians = []
            for values in found:
                used = values[skip:]
                if not used or min(used) <= 0:
                    raise PairError(f"{program.name} {key}: too few values after the warm-up")
                medians.append(statistics.median(used))
            rows[f"{program.name} {key}"] = math.exp(statistics.fmean(map(math.log, medians)))
    return rows, hashlib.sha256(json.dumps(shape, sort_keys=True).encode()).hexdigest()
