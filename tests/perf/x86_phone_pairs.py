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

Every boot proves what it measured: the carrier reports the runtime it loaded,
the engine that ran and the phone, and a boot whose records do not match the
installed arm, the wanted engine or the phone the run began on is no evidence.
Two arms of one runtime are compared only with --calibration.

The exit status is 0 when the run ended, 1 when a boot, the phone's tools or
the device kit refused or failed, 2 for a usage error, 3 when the phone was
not ready (locked, too hot, low charge), 4 for a guest illegal instruction
and 10 when the phone's report store is short. A run stopped part way goes on
from its complete blocks when started again with the same --out, the same
arms and settings, on the same phone.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import dataclasses  # noqa: E402
import hashlib  # noqa: E402
import json  # noqa: E402
import os  # noqa: E402
import pathlib  # noqa: E402
import secrets  # noqa: E402
import shlex  # noqa: E402
import shutil  # noqa: E402
import signal  # noqa: E402
import statistics  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import time  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(REPOSITORY / "tests" / "integration" / "support"),
    str(pathlib.Path(__file__).resolve().parent),
]
import qualify_judge as judge  # noqa: E402
import x86_phone_carrier as carrier  # noqa: E402
import x86_phone_pairs_leg as leg  # noqa: E402
import x86_phone_pairs_phone as phones  # noqa: E402
import x86_phone_pairs_script as scripted  # noqa: E402
from ios_device import DeviceError, device_route  # noqa: E402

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


class IllegalSeen(leg.PairError):
    """An earlier start of this run met a guest illegal instruction."""


def parse_arguments(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument(
        "--dry",
        nargs="?",
        const="",
        metavar="SCENARIO",
        help="run against a scripted phone, told what to do by this JSON file",
    )
    parser.add_argument("--carrier", type=pathlib.Path, help="the built X86Pair.app")
    parser.add_argument("--control", type=pathlib.Path, help="the control runtime's XCFrameworks")
    parser.add_argument("--new", type=pathlib.Path, help="the new runtime's XCFrameworks")
    parser.add_argument("--sign-identity", help="the code signing identity of the arms")
    parser.add_argument("--programs", type=pathlib.Path, default=leg.PROGRAMS)
    parser.add_argument("--engine", choices=("jit", "gadgets"), default="jit")
    parser.add_argument("--cpus", type=int, default=1, help="guest vCPUs")
    parser.add_argument("--copies", type=int, default=1, help="concurrent copies of each program")
    parser.add_argument("--memory-mib", type=int, default=1024)
    parser.add_argument(
        "--max-blocks", type=int, choices=[size for size, _ in judge.LOOKS], default=8
    )
    parser.add_argument(
        "--calibration",
        action="store_true",
        help="compare a runtime with itself, to measure the harness",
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
    phones.add_arguments(parser)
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
        if options.engine == "jit" and device_route() and not options.device_kit:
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


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def illegal_in(directory: pathlib.Path) -> pathlib.Path | None:
    """The first file below ``directory`` that tells of an illegal
    instruction."""
    for path in sorted(directory.rglob("*")):
        if path.is_file() and leg.ILLEGAL.search(path.read_text(errors="replace")):
            return path
    return None


Rows = dict[str, float]


def pair(boots: list[tuple[str, Rows]]) -> dict:
    """The record of a block's boots, each its arm and its rows: every row's
    values by arm."""
    return {
        name: {arm: [rows[name] for found, rows in boots if found == arm] for arm in ARMS}
        for name in sorted(boots[0][1])
    }


class Journal:
    """``legs.jsonl`` in the run's directory: a header that names what is
    measured, every boot, and every complete block. Only the blocks count, and
    one is taken from the file only when the four boots before it are that
    block's. Nothing is written before ``start``."""

    def __init__(self, path: pathlib.Path, config: dict) -> None:
        self.path = path
        self.calibration = config["calibration"]
        self.blocks: list[dict] = []
        self.boots = 0
        # What every good boot shares: the phone and the rows its programs print.
        self.phone: str | None = None
        self.shape: str | None = None
        digest = sha256(json.dumps(config, sort_keys=True).encode())
        self._header: dict | None = None
        if not path.exists():
            # The phone is known by a digest under this salt alone.
            self.salt = secrets.token_hex(16)
            self._header = {"kind": "header", "digest": digest, "config": config, "salt": self.salt}
            return
        try:
            records = [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]
            measured, self.salt = records[0]["digest"], records[0]["salt"]
        except (ValueError, LookupError, TypeError):
            raise leg.PairError(f"{path} is cut short or damaged: name another --out") from None
        if measured != digest:
            raise leg.PairError(
                f"{path} is of another run (other programs, arms or settings): name another --out"
            )
        legs: list[dict] = []
        try:
            for record in records[1:]:
                self._take(record, legs)
        except (ValueError, LookupError, TypeError, AttributeError):
            raise leg.PairError(f"{path} is damaged or was edited: name another --out") from None

    def _take(self, record: dict, legs: list[dict]) -> None:
        if record["kind"] == "leg":
            if not record["boot"] > self.boots:
                raise ValueError("boots out of order")
            self.boots = record["boot"]
            if record["status"] == "sigill":
                raise IllegalSeen(
                    f"{self.path} holds a guest illegal instruction: diagnose it, then "
                    "name another --out"
                )
            if record["status"] == "ok":
                if self.phone not in (None, record["phone"]) or not self.bind(
                    record["phone"], record["shape"]
                ):
                    raise ValueError("another phone or other rows")
            legs.append(record)
        elif record["kind"] == "block":
            self.blocks.append(self._block(record, legs[-len(ORDER) :]))
            legs.clear()
        else:
            raise ValueError("an unknown record")

    def _block(self, record: dict, made: list[dict]) -> dict:
        number = len(self.blocks) + 1
        found = [
            (boot["block"], boot["attempt"], boot["position"], boot["arm"], boot["status"])
            for boot in made
        ]
        wanted = [
            (number, record["attempt"], position, arm, "ok")
            for position, arm in enumerate(ORDER, start=1)
        ]
        if record["block"] != number or found != wanted:
            raise ValueError("a block without its four boots")
        loaded = {arm: {boot["runtime"] for boot in made if boot["arm"] == arm} for arm in ARMS}
        if any(len(found) != 1 for found in loaded.values()):
            raise ValueError("an arm ran two runtimes")
        if not self.calibration and loaded["control"] == loaded["new"]:
            raise ValueError("both arms ran one runtime")
        if any(sorted(boot["rows"]) != sorted(made[0]["rows"]) for boot in made):
            raise ValueError("boots with other rows")
        if not all(
            0 < value < leg.LONGEST_CALL_NS for boot in made for value in boot["rows"].values()
        ):
            raise ValueError("a time no call can take")
        rows = pair([(boot["arm"], boot["rows"]) for boot in made])
        if rows != record["rows"]:
            raise ValueError("a block that is not its boots'")
        return rows

    def bind(self, phone: str, shape: str) -> bool:
        """The first good boot says what the others must share; whether this one
        printed those rows."""
        if self.shape is None:
            self.phone, self.shape = phone, shape
        return shape == self.shape

    def start(self) -> None:
        if self._header is not None:
            self.write(self._header)
            self._header = None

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
        payload: tuple[pathlib.Path, str],
        programs: list[leg.Program],
        runtimes: dict[str, str],
    ) -> None:
        self.options = options
        self.phone = phone
        self.journal = journal
        self.out = out
        self.payload, self.payload_name = payload
        self.programs = programs
        self.runtimes = runtimes
        self.installed: str | None = None
        self.sent = False
        self.booted = False
        self.waited = 0
        self.made = boots_made(journal, out)

    def block(self, number: int) -> tuple[int, dict]:
        """The attempt that completed the block, and its record."""
        for attempt in range(1, ATTEMPTS + 1):
            made: list[tuple[str, Rows]] = []
            for position, arm in enumerate(ORDER, start=1):
                result = self.boot(arm, number, attempt, position)
                if result.status == "hot":
                    break
                if result.status == "sigill":
                    raise Stop(EXIT_SIGILL, result.reason)
                if result.status != "ok":
                    raise Stop(EXIT_FAILED, f"{arm} boot {self.made}: {result.reason}")
                made.append((arm, result.rows))
            else:
                return attempt, pair(made)
            print(f"block {number} is discarded: the phone was too hot", flush=True)
            if attempt < ATTEMPTS:
                self._cool()
        raise Stop(EXIT_NOT_READY, f"block {number}: the phone stayed too hot")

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
        self.made += 1
        number = self.made
        log = self.out / "legs" / f"{number:03d}-{arm}"
        log.mkdir(parents=True)
        nonce = secrets.token_hex(8)
        settings = kernarium.settings_for(
            rootfs=STUB_ROOTFS,
            payload=self.payload_name,
            cpus=self.options.cpus,
            memory_mib=self.options.memory_mib,
            engine=self.options.engine,
            extra={"X86PAIR_RUN": nonce, "X86PAIR_SALT": self.journal.salt},
        )
        jit = self.options.engine == "jit"
        record = {
            "kind": "leg",
            "boot": number,
            "block": block,
            "attempt": attempt,
            "position": position,
            "arm": arm,
            "log": str(log.relative_to(self.out)),
        }
        started = time.monotonic()
        try:
            text, launcher = self.phone.boot(arm, settings, jit=jit, log=log)
        except BaseException as error:
            # An illegal instruction is written down before anything else.
            if illegal_in(log) is None:
                raise
            self.journal.boots = number
            self.journal.write(record | {"status": "sigill", "reason": repr(error)})
            if not isinstance(error, Exception):
                raise
            raise Stop(EXIT_SIGILL, f"boot {number} met an illegal instruction; {error}") from error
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
            runtime=self.runtimes[arm],
            phone=self.journal.phone,
        )
        if self.phone.note:
            result.reason += f"; {self.phone.note}"
        if result.status != "sigill" and (seen := illegal_in(log)) is not None:
            result.status, result.reason = "sigill", f"{seen.name} tells of an illegal instruction"
        if result.status == "ok" and not self.journal.bind(result.phone, result.shape):
            result.status, result.reason = "invalid", "it printed other rows than the first boot"
        self.journal.boots = number
        self.journal.write(
            record
            | {
                "status": result.status,
                "reason": result.reason,
                "rows": result.rows,
                "shape": result.shape,
                "runtime": result.runtime,
                "phone": result.phone,
                "thermal": result.thermal,
                "charge": result.charge,
                "seconds": round(time.monotonic() - started, 1),
            }
        )
        print(
            f"boot {number} (block {block}, {arm}): {result.status}"
            + (f": {result.reason}" if result.reason else ""),
            flush=True,
        )
        return result


def boots_made(journal: Journal, out: pathlib.Path) -> int:
    # A boot that never got its record still has its directory.
    return max(journal.boots, len(list((out / "legs").glob("*"))))


def report(rows: list[Row], blocks: int, calibration: bool) -> str:
    lines = [f"{blocks} complete blocks; new over control, below 1 is better"]
    if calibration:
        lines.insert(0, "calibration: both arms are one runtime")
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
    route = phones.route_record()
    if route is not None:
        record["device_route"] = route
    return record


def arm_inputs(options: argparse.Namespace) -> tuple[dict, dict]:
    """The frameworks of each arm and their digests. The arms are one runtime
    exactly when the run is a calibration."""
    found = {
        arm: carrier.frameworks_of(directory)
        for arm, directory in (("control", options.control), ("new", options.new))
    }
    runtimes = {arm: sha256((made[0][1] / made[0][0]).read_bytes()) for arm, made in found.items()}
    if (runtimes["control"] == runtimes["new"]) != options.calibration:
        raise leg.PairError(
            "--calibration compares a runtime with itself, and the two runtimes differ"
            if options.calibration
            else "the two arms are one runtime: name --calibration to compare it with itself"
        )
    return found, {arm: carrier.digest(made) for arm, made in found.items()}


def configuration(
    options: argparse.Namespace,
    programs: list[leg.Program],
    scenario: dict,
    arms: dict[str, str],
    carried: str,
) -> dict:
    """What is measured. A run goes on only when it is the same."""
    config = {
        "dry": options.dry is not None,
        "engine": options.engine,
        "cpus": options.cpus,
        "copies": options.copies,
        "memory_mib": options.memory_mib,
        "warm": options.warm,
        "margin": options.margin,
        "calibration": options.calibration,
        "arms": arms,
        "carrier": carried,
        "programs": [
            {"name": program.name, "sha256": sha256(program.data), "args": list(program.args)}
            for program in programs
        ],
        "init": sha256(leg.INIT.read_bytes()),
    }
    if options.dry is not None:
        # What a scripted phone does, but not its faults.
        told = {key: scenario.get(key) for key in ("seed", "noise", "ratio", "ratios", "rows")}
        config["scenario"] = sha256(json.dumps(told, sort_keys=True).encode())
    return config


def saved_manifest(path: pathlib.Path) -> object:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def staged_payload(
    options: argparse.Namespace,
    out: pathlib.Path,
    staging: pathlib.Path,
    built: kernarium.Payload,
) -> tuple[pathlib.Path, str]:
    """The run's payload file and its name on the phone: the saved one when it
    still holds what this run boots."""
    holds = sha256(
        repr(
            sorted((name, file.mode, file.contents) for name, file in built.files.items())
        ).encode()
    )
    kept, manifest = out / "payload.cpio", out / "payload.json"
    if not kept.is_file() or saved_manifest(manifest) != [holds, sha256(kept.read_bytes())]:
        made = built.write(staging / kept.name, options.initramfs_tool)
        os.replace(made, kept)
        manifest.write_text(json.dumps([holds, sha256(kept.read_bytes())]), encoding="utf-8")
    return kept, kernarium.payload_name(kept)


def staged_arms(
    options: argparse.Namespace,
    out: pathlib.Path,
    staging: pathlib.Path,
    found: dict,
    made_of: dict,
) -> tuple[dict, dict]:
    """The two signed applications, each saved one kept when it was made of the
    same, and the identity of the runtime each one loads."""
    apps, runtimes = {}, {}
    for arm in ARMS:
        directory = out / "arms" / arm
        app = directory / options.carrier.name
        manifest = out / "arms" / f"{arm}.json"
        if not app.is_dir() or saved_manifest(manifest) != made_of[arm] | {
            "app": carrier.digest([("app", app)])
        }:
            carrier.make_arm(options.carrier, found[arm], staging / arm, options.sign_identity)
            shutil.rmtree(directory, ignore_errors=True)
            directory.parent.mkdir(exist_ok=True)
            os.replace(staging / arm, directory)
            manifest.write_text(
                json.dumps(made_of[arm] | {"app": carrier.digest([("app", app)])}),
                encoding="utf-8",
            )
        apps[arm] = app
        name = found[arm][0][0]
        loaded = (app / "Frameworks" / f"{name}.framework" / name).read_bytes()
        runtimes[arm] = f"{name} sha256={sha256(loaded)}"
    return apps, runtimes


def run(options: argparse.Namespace) -> int:
    dry = options.dry is not None
    stamp = ("dry-" if dry else "") + time.strftime("%Y%m%d-%H%M%S")
    out = (options.out or DEFAULT_OUT / stamp).resolve()
    redact = None if dry else phones.redactor(options.device)
    out.mkdir(parents=True, exist_ok=True)
    if (seen := illegal_in(out / "legs")) is not None:
        raise IllegalSeen(
            f"{seen.relative_to(out)} holds a guest illegal instruction: diagnose it, then "
            "name another --out"
        )
    # What is measured is settled, and held against what was measured before,
    # before anything saved is replaced.
    programs = leg.load_programs(options.programs, options.compiler, build=not dry)
    scenario = read_scenario(options)
    built = leg.payload(programs, options.copies)
    if dry:
        identifier = ""
        found: dict = {}
        arms = {arm: f"scripted {ARMS[0] if options.calibration else arm}" for arm in ARMS}
        carried = "scripted"
    else:
        identifier = carrier.identifier_of(options.carrier)
        found, arms = arm_inputs(options)
        carried = carrier.digest([("carrier", options.carrier)])
    config = configuration(options, programs, scenario, arms, carried)
    journal = Journal(out / "legs.jsonl", config)
    if dry:
        payload = (out / "payload.cpio", "kernarium-payload-dry.cpio")
        apps: dict = {}
        runtimes = {arm: f"scripted sha256={sha256(arms[arm].encode())}" for arm in ARMS}
    else:
        # The signing identity is remembered by a digest under the run's salt.
        signer = sha256(f"{journal.salt}\n{options.sign_identity}".encode())
        made_of = {
            arm: {"frameworks": arms[arm], "carrier": carried, "signer": signer} for arm in ARMS
        }
        with tempfile.TemporaryDirectory(dir=out, prefix="staging-") as staging:
            payload = staged_payload(options, out, pathlib.Path(staging), built)
            apps, runtimes = staged_arms(options, out, pathlib.Path(staging), found, made_of)
    journal.start()
    if dry:
        phone = scripted.ScriptedPhone(
            scenario,
            programs,
            options.copies,
            options.warm,
            runtimes,
            boots_made(journal, out),
        )
    else:
        phone = phones.DevicePhone(
            options, apps, shlex.split(options.device_kit), redact, identifier
        )
    measure = Run(options, phone, journal, out, payload, programs, runtimes)
    status, reason = 0, ""
    try:
        while len(journal.blocks) < options.max_blocks and not all_decided(
            journal.blocks, options.margin
        ):
            number = len(journal.blocks) + 1
            attempt, rows = measure.block(number)
            journal.write({"kind": "block", "block": number, "attempt": attempt, "rows": rows})
            journal.blocks.append(rows)
    except Stop as stop:
        status, reason = stop.status, str(stop)
    except phones.ReportsShort as short:
        status, reason = phones.SHORT_STATUS, str(short)
    except (DeviceError, OSError, subprocess.SubprocessError) as error:
        status, reason = EXIT_FAILED, str(error)
    if redact is not None:
        reason = phones.scrub(redact, reason)
    rows = judged(journal.blocks, options.margin)
    text = report(rows, len(journal.blocks), options.calibration)
    if status:
        text += f"stopped: {reason}\n"
    (out / "report.txt").write_text(text, encoding="utf-8")
    record = summary(rows, config, journal, status, reason)
    (out / "summary.json").write_text(
        json.dumps(record, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    print(f"{text}results: {out}", flush=True)
    return status


def stop_on_signals() -> None:
    """A launcher runs in a session of its own, so a request to stop has to end
    it through the code that waits for it."""

    def stop(number: int, frame: object) -> None:
        raise KeyboardInterrupt

    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, stop)


def main(argv: list[str] | None = None) -> int:
    options = parse_arguments(argv)
    try:
        return run(options)
    except (leg.PairError, carrier.CarrierError, kernarium.KernariumError, DeviceError) as error:
        print(f"x86_phone_pairs.py: {error}", file=sys.stderr)
        return EXIT_SIGILL if isinstance(error, IllegalSeen) else EXIT_FAILED


if __name__ == "__main__":
    stop_on_signals()
    raise SystemExit(main())
