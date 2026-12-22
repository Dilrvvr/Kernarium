#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure an x86-64 engine change in pairs on a connected iPhone.

    x86_phone_pairs.py --device D --carrier X86Pair.app --control DIR --new DIR
                       --sign-identity NAME [--device-kit COMMAND] ...
    x86_phone_pairs.py --dry [SCENARIO.json] ...

``--control`` and ``--new`` are XCFramework directories that
Kernarium/scripts/package-ios-frameworks.sh wrote for the x86_64 runtime;
x86_phone_carrier.py builds the carrier. Each arm is the carrier with that
arm's frameworks. A block boots control, new, new, control, one installed
program list per boot, and every row (a program's kernel and arm) gets one
ratio per block: new over control, so below 1 is better. The verdict is
qualify_judge's: BETTER, WORSE or UNDECIDED (LEVEL too with a margin), from
4, 8 or 20 blocks.

The exit status is 0 when the run ended, 1 when a boot, the phone's tools or
the device kit refused or failed, 2 for a usage error, 3 when the phone was
not ready (locked, too hot, low charge), 4 for a guest illegal instruction
and 10 when the phone's report store is short. A run stopped part way goes on
from its complete blocks when started again with the same --out.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import dataclasses  # noqa: E402
import hashlib  # noqa: E402
import json  # noqa: E402
import pathlib  # noqa: E402
import secrets  # noqa: E402
import shlex  # noqa: E402
import statistics  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import time  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(REPOSITORY / "tests" / "integration" / "support"),
    str(pathlib.Path(__file__).resolve().parent),
]
import ios_device  # noqa: E402
import ios_device_reports  # noqa: E402
import qualify_judge as judge  # noqa: E402
import x86_phone_carrier as carrier  # noqa: E402
import x86_phone_pairs_leg as leg  # noqa: E402
import x86_phone_pairs_phone as phones  # noqa: E402

import kernarium  # noqa: E402

DEFAULT_OUT = REPOSITORY / ".build" / "x86-phone-pairs"
ARMS = ("control", "new")
ORDER = ("control", "new", "new", "control")
ATTEMPTS = 3
COOL_STEP_SECONDS = 60
STUB_ROOTFS = "x86pair-stub.erofs"
EXIT_FAILED = 1
EXIT_USAGE = 2
EXIT_NOT_READY = 3
EXIT_SIGILL = 4


class Stop(Exception):
    def __init__(self, status: int, reason: str) -> None:
        super().__init__(reason)
        self.status = status


def parse_arguments(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument(
        "--dry",
        nargs="?",
        const="",
        metavar="SCENARIO",
        help="run against a scripted phone, told what to do by this JSON file",
    )
    parser.add_argument("--device", help="devicectl identifier or name (with the route, its name)")
    parser.add_argument("--carrier", type=pathlib.Path, help="the built X86Pair.app")
    parser.add_argument("--control", type=pathlib.Path, help="the control runtime's XCFrameworks")
    parser.add_argument("--new", type=pathlib.Path, help="the new runtime's XCFrameworks")
    parser.add_argument("--sign-identity", help="the code signing identity of the arms")
    parser.add_argument(
        "--device-kit",
        default="",
        metavar="COMMAND",
        help="a command that takes `<seconds> jit-debug ...` and `<seconds> files-copy ...`, "
        "for a phone the debugger cannot reach from here",
    )
    parser.add_argument("--programs", type=pathlib.Path, default=leg.PROGRAMS)
    parser.add_argument("--engine", choices=("jit", "gadgets"), default="jit")
    parser.add_argument("--cpus", type=int, default=1, help="guest vCPUs")
    parser.add_argument("--copies", type=int, default=1, help="concurrent copies of each program")
    parser.add_argument("--memory-mib", type=int, default=1024)
    parser.add_argument(
        "--max-blocks", type=int, choices=[size for size, _ in judge.LOOKS], default=8
    )
    parser.add_argument("--warm", type=int, default=3, help="rounds discarded in every boot")
    parser.add_argument("--margin", type=float, default=0.0, help="slowdown that is still LEVEL")
    parser.add_argument("--settle", type=int, default=45, help="seconds between boots")
    parser.add_argument("--leg-timeout", type=int, default=1200)
    parser.add_argument("--cool-limit", type=int, default=900, help="seconds of waiting, in all")
    parser.add_argument("--compiler", default="/opt/homebrew/opt/llvm/bin/clang++")
    parser.add_argument(
        "--initramfs-tool", type=pathlib.Path, default=kernarium.DEFAULT_INITRAMFS_TOOL
    )
    parser.add_argument("--out", type=pathlib.Path, help="the run's directory; reuse it to resume")
    ios_device_reports.add_arguments(parser)
    options = parser.parse_args(argv)
    if options.cpus < 1 or options.copies < 1 or options.memory_mib < 512:
        parser.error("guest CPU, copy and memory settings are invalid")
    if options.warm < 0 or options.margin < 0 or options.settle < 0 or options.cool_limit < 0:
        parser.error("--warm, --margin, --settle and --cool-limit are not negative")
    if options.leg_timeout < 1:
        parser.error("--leg-timeout is positive")
    if options.dry is None:
        missing = [
            flag
            for flag, value in (
                ("--device", options.device),
                ("--carrier", options.carrier),
                ("--control", options.control),
                ("--new", options.new),
                ("--sign-identity", options.sign_identity),
            )
            if value is None
        ]
        if missing:
            parser.error(f"a run takes {', '.join(missing)}")
        if options.engine == "jit" and ios_device.device_route() and not options.device_kit:
            parser.error("the debugger cannot attach through the device route: name --device-kit")
    return options


def read_scenario(options: argparse.Namespace) -> dict:
    if not options.dry:
        return {}
    try:
        scenario = json.loads(pathlib.Path(options.dry).read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise leg.PairError(f"cannot read the scenario {options.dry}: {error}") from None
    if not isinstance(scenario, dict):
        raise leg.PairError("a scenario is an object")
    return scenario


class Journal:
    """``legs.jsonl`` in the run's directory: a header that names what is
    measured, every boot, and every complete block. Only the blocks count."""

    def __init__(self, path: pathlib.Path, config: dict) -> None:
        self.path = path
        self.blocks: list[dict] = []
        self.boots = 0
        digest = hashlib.sha256(json.dumps(config, sort_keys=True).encode()).hexdigest()
        if not path.exists():
            self.write({"kind": "header", "digest": digest, "config": config})
            return
        try:
            records = [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]
        except ValueError:
            raise leg.PairError(f"{path} is cut short or damaged: name another --out") from None
        if not records or records[0].get("digest") != digest:
            raise leg.PairError(
                f"{path} is of another run (other programs, arms or settings): name another --out"
            )
        for record in records[1:]:
            if record["kind"] == "leg":
                self.boots += 1
                if record["status"] == "sigill":
                    raise leg.PairError(
                        f"{path} holds a guest illegal instruction: diagnose it, then "
                        "name another --out"
                    )
            elif record["kind"] == "block":
                self.blocks.append(record["rows"])

    def write(self, record: dict) -> None:
        with self.path.open("a", encoding="utf-8") as stream:
            stream.write(json.dumps(record, sort_keys=True) + "\n")


@dataclasses.dataclass
class Row:
    name: str
    ratios: list[float]
    looks: list[judge.Look]
    decided: judge.Look | None

    @property
    def control(self) -> bool:
        return self.name.split(" ")[1] == leg.CONTROL

    @property
    def shown(self) -> judge.Look | None:
        return self.decided or (self.looks[-1] if self.looks else None)


def judged(blocks: list[dict], margin: float) -> list[Row]:
    rows = []
    for name in sorted(blocks[0]) if blocks else []:
        ratios = [
            statistics.fmean(block[name]["new"]) / statistics.fmean(block[name]["control"])
            for block in blocks
        ]
        looks = [
            judge.look_at(ratios[:size], t, margin, None)
            for size, t in judge.LOOKS
            if size <= len(ratios)
        ]
        rows.append(Row(name, ratios, looks, judge.decided_look(looks)))
    return rows


def all_decided(blocks: list[dict], margin: float) -> bool:
    rows = [row for row in judged(blocks, margin) if not row.control]
    return bool(rows) and all(row.decided is not None for row in rows)


class Run:
    def __init__(
        self,
        options: argparse.Namespace,
        phone,
        journal: Journal,
        out: pathlib.Path,
        programs: list[leg.Program],
        payload: tuple[pathlib.Path, str],
    ) -> None:
        self.options = options
        self.phone = phone
        self.journal = journal
        self.out = out
        self.programs = programs
        self.payload, self.payload_name = payload
        self.installed: str | None = None
        self.sent = False
        self.booted = False
        self.waited = 0
        # Every boot prints the rows the first one did.
        self.rows = set(journal.blocks[0]) if journal.blocks else None

    def block(self, number: int) -> dict:
        for attempt in range(1, ATTEMPTS + 1):
            values: dict[str, list[dict[str, float]]] = {arm: [] for arm in ARMS}
            for position, arm in enumerate(ORDER, start=1):
                result = self.boot(arm, number, attempt, position)
                if result.status == "hot":
                    break
                if result.status == "sigill":
                    raise Stop(EXIT_SIGILL, result.reason)
                if result.status != "ok":
                    raise Stop(EXIT_FAILED, f"{arm} boot {self.journal.boots}: {result.reason}")
                if self.rows is None:
                    self.rows = set(result.rows)
                elif set(result.rows) != self.rows:
                    raise Stop(
                        EXIT_FAILED,
                        f"{arm} boot {self.journal.boots} printed other rows than the first",
                    )
                values[arm].append(result.rows)
            else:
                return self._pair(values)
            print(f"block {number} is discarded: the phone was too hot", flush=True)
            if attempt < ATTEMPTS:
                self._cool()
        raise Stop(EXIT_NOT_READY, f"block {number}: the phone stayed too hot")

    def _pair(self, values: dict[str, list[dict[str, float]]]) -> dict:
        return {
            name: {arm: [boot[name] for boot in values[arm]] for arm in ARMS}
            for name in sorted(self.rows or ())
        }

    def _cool(self) -> None:
        if self.waited + COOL_STEP_SECONDS > self.options.cool_limit:
            raise Stop(EXIT_NOT_READY, "the cooling wait is used up")
        self.waited += COOL_STEP_SECONDS
        self.phone.sleep(COOL_STEP_SECONDS)

    def boot(self, arm: str, block: int, attempt: int, position: int) -> leg.Leg:
        while True:
            why = self.phone.ready()
            if why is not None:
                raise Stop(EXIT_NOT_READY, why)
            if self.installed != arm:
                self.phone.install(arm)
                self.installed = arm
            if not self.sent:
                self.phone.put_payload(self.payload, self.payload_name)
                self.sent = True
            if self.booted:
                self.phone.sleep(self.options.settle)
            self.booted = True
            result = self._one(arm, block, attempt, position)
            if result.status != "refused" or result.reason not in ("thermal", "charge"):
                return result
            print(f"the carrier refused to boot ({result.reason}): waiting", flush=True)
            self._cool()

    def _one(self, arm: str, block: int, attempt: int, position: int) -> leg.Leg:
        # A boot that never got its record still has its directory.
        number = max(self.journal.boots, len(list((self.out / "legs").glob("*")))) + 1
        log = self.out / "legs" / f"{number:03d}-{arm}"
        log.mkdir(parents=True)
        nonce = secrets.token_hex(8)
        settings = kernarium.settings_for(
            rootfs=STUB_ROOTFS,
            payload=self.payload_name,
            cpus=self.options.cpus,
            memory_mib=self.options.memory_mib,
            engine=self.options.engine,
            extra={"X86PAIR_RUN": nonce},
        )
        jit = self.options.engine == "jit"
        started = time.monotonic()
        text, launcher = self.phone.boot(arm, settings, jit=jit, log=log)
        if not (log / leg.RESULT_NAME).exists():
            (log / leg.RESULT_NAME).write_text(text, encoding="utf-8")
        result = leg.read_leg(
            text,
            launcher,
            nonce=nonce,
            programs=self.programs,
            copies=self.options.copies,
            warm=self.options.warm,
            jit=jit,
        )
        self.journal.boots = number
        self.journal.write(
            {
                "kind": "leg",
                "block": block,
                "attempt": attempt,
                "position": position,
                "arm": arm,
                "status": result.status,
                "reason": result.reason,
                "rows": result.rows,
                "thermal": result.thermal,
                "charge": result.charge,
                "seconds": round(time.monotonic() - started, 1),
                "log": str(log.relative_to(self.out)),
            }
        )
        print(
            f"boot {number} (block {block}, {arm}): {result.status}"
            + (f": {result.reason}" if result.reason else ""),
            flush=True,
        )
        return result


def report(rows: list[Row], blocks: int) -> str:
    lines = [f"{blocks} complete blocks; new over control, below 1 is better"]
    width = max((len(row.name) for row in rows), default=3)
    for title, chosen in (
        ("judged", [row for row in rows if not row.control]),
        ("control (the machine's drift, not judged)", [row for row in rows if row.control]),
    ):
        if not chosen:
            continue
        lines.append(title)
        for row in chosen:
            look = row.shown
            if look is None:
                middle = statistics.median(row.ratios)
                lines.append(f"  {row.name:{width}}  {middle:.3f}  too few blocks for a verdict")
                continue
            verdict = "" if row.control else f"  {look.verdict}"
            lines.append(
                f"  {row.name:{width}}  {look.median:.3f}  "
                f"[{look.joint[0]:.3f}, {look.joint[1]:.3f}] at {look.blocks}{verdict}"
            )
    return "\n".join(lines) + "\n"


def summary(rows: list[Row], config: dict, journal: Journal, status: int, reason: str) -> dict:
    record = {
        "schema_version": 1,
        "complete": status == 0,
        "status": status,
        "reason": reason,
        "config": config,
        "blocks": len(journal.blocks),
        "boots": journal.boots,
        "rows": {
            row.name: {
                "control": row.control,
                "ratios": row.ratios,
                "median": row.shown.median if row.shown else None,
                "interval": row.shown.joint if row.shown else None,
                "blocks": row.shown.blocks if row.shown else 0,
                "verdict": None if row.control or row.shown is None else row.shown.verdict,
            }
            for row in rows
        },
    }
    route = ios_device.route_record(("boot seconds",))
    if route is not None:
        record["device_route"] = route
    return record


def arm_apps(options: argparse.Namespace, out: pathlib.Path) -> tuple[dict, dict]:
    """The two signed applications and what each arm is made of."""
    carrier.identifier_of(options.carrier)  # refuse before any arm is built
    apps, digests = {}, {}
    for arm, frameworks in (("control", options.control), ("new", options.new)):
        found = carrier.frameworks_of(frameworks)
        digests[arm] = carrier.digest(found)
        apps[arm] = carrier.make_arm(
            options.carrier, found, out / "arms" / arm, options.sign_identity
        )
    return apps, digests


def prepare(options: argparse.Namespace, out: pathlib.Path):
    """(programs, scripted scenario, payload, arm apps, what is measured)."""
    dry = options.dry is not None
    programs = leg.load_programs(options.programs, options.compiler, build=not dry)
    scenario = read_scenario(options)
    payload = leg.payload(programs, options.copies)
    if dry:
        apps: dict = {}
        arms = {arm: f"scripted {arm}" for arm in ARMS}
        written = (out / "payload.cpio", "kernarium-payload-dry.cpio")
        carried = "scripted"
    else:
        apps, arms = arm_apps(options, out)
        path = payload.write(out / "payload.cpio", options.initramfs_tool)
        written = (path, kernarium.payload_name(path))
        carried = carrier.digest([("carrier", options.carrier / phones.PROCESS)])
    config = {
        "dry": dry,
        "engine": options.engine,
        "cpus": options.cpus,
        "copies": options.copies,
        "memory_mib": options.memory_mib,
        "warm": options.warm,
        "margin": options.margin,
        "arms": arms,
        "carrier": carried,
        "programs": [
            {
                "name": program.name,
                "sha256": hashlib.sha256(program.data).hexdigest(),
                "args": list(program.args),
            }
            for program in programs
        ],
        "init": hashlib.sha256(leg.INIT.read_bytes()).hexdigest(),
    }
    return programs, scenario, written, apps, config


def run(options: argparse.Namespace) -> int:
    stamp = ("dry-" if options.dry is not None else "") + time.strftime("%Y%m%d-%H%M%S")
    out = (options.out or DEFAULT_OUT / stamp).resolve()
    redact = None
    if options.dry is None:
        redact = ios_device.device_redactor(options.device)
    out.mkdir(parents=True, exist_ok=True)
    programs, scenario, payload, apps, config = prepare(options, out)
    journal = Journal(out / "legs.jsonl", config)
    if options.dry is not None:
        phone = phones.ScriptedPhone(scenario, programs, options.copies, options.warm)
    else:
        phone = phones.DevicePhone(
            options,
            apps,
            shlex.split(options.device_kit),
            redact,
            carrier.identifier_of(options.carrier),
        )
    measure = Run(options, phone, journal, out, programs, payload)
    status, reason = 0, ""
    try:
        while len(journal.blocks) < options.max_blocks and not all_decided(
            journal.blocks, options.margin
        ):
            number = len(journal.blocks) + 1
            rows = measure.block(number)
            journal.write({"kind": "block", "block": number, "rows": rows})
            journal.blocks.append(rows)
    except Stop as stop:
        status, reason = stop.status, str(stop)
    except ios_device_reports.ReportsShort as short:
        status, reason = ios_device_reports.EXIT_REPORTS_SHORT, str(short)
    except (ios_device.DeviceError, OSError, subprocess.SubprocessError) as error:
        status, reason = EXIT_FAILED, str(error)
    if redact is not None:
        reason = redact.sub(ios_device.DEVICE_PLACEHOLDER, reason.encode()).decode()
    rows = judged(journal.blocks, options.margin)
    text = report(rows, len(journal.blocks))
    if status:
        text += f"stopped: {reason}\n"
    (out / "report.txt").write_text(text, encoding="utf-8")
    record = summary(rows, config, journal, status, reason)
    (out / "summary.json").write_text(
        json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    print(f"{text}results: {out}", flush=True)
    return status


def main(argv: list[str] | None = None) -> int:
    options = parse_arguments(argv)
    try:
        return run(options)
    except (
        leg.PairError,
        carrier.CarrierError,
        kernarium.KernariumError,
        ios_device.DeviceError,
    ) as error:
        print(f"x86_phone_pairs.py: {error}", file=sys.stderr)
        return EXIT_FAILED


if __name__ == "__main__":
    raise SystemExit(main())
