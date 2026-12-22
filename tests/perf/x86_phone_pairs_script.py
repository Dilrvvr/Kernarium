# SPDX-License-Identifier: GPL-2.0-or-later
"""The scripted phone of x86_phone_pairs.py --dry. It answers one boot with a
result file and launcher output as x86_phone_pairs_phone.py's does."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib  # noqa: E402
import pathlib  # noqa: E402
import random  # noqa: E402
import sys  # noqa: E402
from collections.abc import Mapping  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import x86_phone_pairs_leg as leg  # noqa: E402
from ios_device import DeviceError  # noqa: E402


class ScriptedPhone:
    """A phone that answers from a scenario, on a clock of its own.

    The scenario's keys, all optional: ``seed``, ``noise`` (a share), ``ratio``
    (new over control, every judged row), ``ratios`` (by row name),
    ``rows`` (the ``kernel arm`` names each program prints), ``phone`` (its
    name), ``faults`` (by the boot's number, from 1): refused-thermal,
    refused-charge, hot, stale, sigill, no-jit, failed, missing-row, locked,
    swapped-runtime, other-phone, fallback."""

    def __init__(
        self,
        scenario: Mapping[str, object],
        programs: list[leg.Program],
        copies: int,
        warm: int,
        runtimes: Mapping[str, str],
        boots: int = 0,
    ) -> None:
        self.scenario = scenario
        self.programs = programs
        self.copies = copies
        self.warm = warm
        self.runtimes = runtimes
        self.clock = 0.0
        # A run that is gone on with takes the next scripted boot.
        self.boots = boots
        self.installed: str | None = None
        self.calls: list[str] = []
        self.note = ""

    def _fault(self, boot: int) -> str | None:
        faults = self.scenario.get("faults", {})
        return faults.get(str(boot))  # type: ignore[union-attr]

    def ready(self) -> str | None:
        return "the phone is locked" if self._fault(self.boots + 1) == "locked" else None

    def install(self, arm: str) -> None:
        self.installed = arm
        self.calls.append(f"install {arm}")

    def put_payload(self, path: pathlib.Path, name: str) -> None:
        self.calls.append("payload")

    def sleep(self, seconds: float) -> None:
        self.clock += seconds

    def boot(
        self,
        arm: str,
        settings: Mapping[str, str],
        *,
        jit: bool,
        log: pathlib.Path,
    ) -> tuple[str, str]:
        if arm != self.installed:
            raise DeviceError(f"{arm} is not installed")
        self.boots += 1
        self.calls.append(f"boot {arm}")
        self.clock += 60
        fault = self._fault(self.boots)
        nonce = "0" if fault == "stale" else settings["X86PAIR_RUN"]
        phone = str(self.scenario.get("phone", "scripted phone"))
        phone += " (another)" if fault == "other-phone" else ""
        salted = hashlib.sha256(f"{settings['X86PAIR_SALT']}\n{phone}".encode()).hexdigest()
        lines = [
            f"X86PAIR:run {nonce}",
            "X86PAIR:device thermal=nominal charge=80",
            f"X86PAIR:phone sha256={salted}",
        ]
        launcher = ""
        if fault in ("refused-thermal", "refused-charge"):
            lines.append(f"X86PAIR:refused {fault.removeprefix('refused-')}")
            return "\n".join(lines) + "\n", launcher
        loaded = self.runtimes[arm]
        if fault == "swapped-runtime":
            loaded = next(found for name, found in self.runtimes.items() if name != arm)
        lines.append(f"X86PAIR:runtime {loaded}")
        if jit and fault != "no-jit":
            lines.append("X86PAIR:jit ready")
            launcher = "prepared 0x100000000+0x1000000: 1024 pages in 0.5 s\n"
        status = {"sigill": leg.SIGILL_STATUS, "failed": 1}.get(fault or "", 0)
        for number, program in enumerate(self.programs):
            for copy in range(1, self.copies + 1):
                lines.append(f"X86PAIR:program {program.name} copy {copy} status {status}")
                rows = self.scenario.get("rows", ["control scalar", "sample native"])
                if fault == "missing-row" and (number, copy) == (0, 1):
                    rows = list(rows)[:-1]  # type: ignore[call-overload]
                for row in rows:  # type: ignore[union-attr]
                    lines += self._values(arm, program.name, str(row), copy)
        engine = "gadgets" if fault == "fallback" or not jit else "jit"
        if fault == "fallback":
            lines.append(f"Kernarium: {leg.FELL_BACK}: scripted")
        thermal = "serious" if fault == "hot" else "nominal"
        lines += [
            f"UML_SESSION_EXIT:{status}",
            f"X86PAIR:engine {engine}",
            f"X86PAIR:device-end thermal={thermal} charge=80",
            "Kernarium: runtime returned 0",
        ]
        return "\n".join(lines) + "\n", launcher

    def _values(self, arm: str, program: str, row: str, copy: int) -> list[str]:
        ratios = self.scenario.get("ratios", {})
        ratio = 1.0
        if arm == "new" and not row.startswith(f"{leg.CONTROL} "):
            name = f"{program} {row}"
            ratio = ratios.get(name, self.scenario.get("ratio", 1.0))  # type: ignore[union-attr]
        noise = float(self.scenario.get("noise", 0.002))  # type: ignore[arg-type]
        source = random.Random(
            f"{self.scenario.get('seed', 1)}:{self.boots}:{program}:{row}:{copy}"
        )
        lines = []
        for batch in range(self.warm + 3):
            value = 1_000_000 * ratio * (1 + noise * (2 * source.random() - 1))  # type: ignore[operator]
            lines.append(f"bench {row} batch={batch} ns_per_call={round(value)}")
        return lines
