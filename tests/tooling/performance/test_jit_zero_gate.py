#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the zero gate against the measurement line's public fields."""

from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    checker = Path(__file__).resolve().parents[2] / "perf/check_jit_zero_gate.py"
    counters = " ".join(
        f"mode{mode}_{field}={int(mode == 0 and field == 'entries')}"
        for mode in range(4)
        for field in ("entries", "insert_refused", "steps", "traps")
    )
    legacy = counters + " " + " ".join(f"mode{mode}_legacy=0" for mode in range(4))
    v2_only_fixtures = (
        (counters, 0, "PASS zero gate"),
        (counters.replace("mode0_entries=1", "mode0_entries=0"), 1, "FAIL zero gate"),
        (counters.replace("mode0_insert_refused=0", "mode0_insert_refused=1"), 1, "FAIL zero gate"),
        (
            counters.replace("mode0_insert_refused=0", ""),
            1,
            "FAIL zero gate: invalid mode counters",
        ),
        (legacy, 1, "FAIL zero gate: invalid mode counters"),
    )
    baseline_fixtures = (
        (legacy, 0, "PASS zero gate"),
        (legacy.replace("mode3_legacy=0", "mode3_legacy=1"), 1, "FAIL zero gate"),
        (legacy.replace("mode3_legacy=0", ""), 1, "FAIL zero gate: invalid mode counters"),
        (counters, 1, "FAIL zero gate: invalid mode counters"),
    )
    fixtures = [(fields, [], expected, line) for fields, expected, line in v2_only_fixtures]
    fixtures += [
        (fields, ["--legacy-counters", "required"], expected, line)
        for fields, expected, line in baseline_fixtures
    ]
    with tempfile.TemporaryDirectory() as directory:
        log = Path(directory) / "measurement.log"
        for fields, flags, expected, line in fixtures:
            log.write_text(f"JITMEAS final {fields}\n", encoding="utf-8")
            result = subprocess.run(
                [sys.executable, "-B", str(checker), str(log), "--mode", "0", *flags],
                capture_output=True,
                text=True,
                check=False,
                stdin=subprocess.DEVNULL,
                timeout=5,
            )
            verdict = result.stdout.splitlines()[-1] if result.stdout else ""
            if result.returncode != expected or not verdict.startswith(line):
                raise SystemExit(
                    f"expected {expected} / {line!r}, got {result.returncode} / {result.stdout!r}"
                )
    print("A64 JIT zero gate validates both counter layouts and rejects legacy handovers")


if __name__ == "__main__":
    main()
