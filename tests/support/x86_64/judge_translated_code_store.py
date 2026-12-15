# SPDX-License-Identifier: GPL-2.0-or-later
"""Judge a balanced phone comparison from device-clock marks and task footprint."""

import argparse
import json
import math
import statistics
from pathlib import Path

ORDER = ("off", "on", "on", "off", "off", "on", "on", "off")
PEAK_ALLOWANCE_MIB = 114
BOOT_HIGH_MIB = 3.05 * 1024
MIN_REUSE_FACTOR = 1.2


def number(row, name):
    value = row[name]
    if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
        raise ValueError(f"invalid {name}")
    return value


def stop_metrics(stop):
    if stop["kind"] not in ("clean", "unclean"):
        raise ValueError("stop kind must be supported by the guest shutdown log")
    return {"kind": stop["kind"], "duration_s": number(stop, "duration_s")}


def arm_metrics(row):
    tap, boot, ready, nav_begin, nav_end = (
        number(row, field)
        for field in ("tap_ns", "boot_ns", "ready_ns", "nav_begin_ns", "nav_end_ns")
    )
    if not tap <= boot < ready < nav_begin < nav_end:
        raise ValueError("expected tap <= boot < ready < nav begin < nav end")
    if not math.isclose(nav_end - nav_begin, 30e9, abs_tol=1e8):
        raise ValueError("expected a 30 s navigation window")
    peak = number(row, "peak_mib")
    headroom = number(row, "limit_mib") - peak
    boot_peak = number(row, "boot30_mib")
    if boot_peak > peak or headroom < 0:
        raise ValueError("inconsistent physical footprint evidence")
    cache_class = 400 * 1024**2
    if number(row, "class_bytes") != cache_class or number(row, "carriers") != 6:
        raise ValueError("expected the six-carrier 400 MiB cache plan in both arms")
    reserve = number(row, "store_reserve_bytes")
    if reserve != (64 * 1024**2 + 6 * 128 * 1024 if row["mode"] == "on" else 0):
        raise ValueError("wrong arm reservation")
    if number(row, "native_bytes") + reserve + number(row, "observer_reserve_bytes") > cache_class:
        raise ValueError("arm exceeds the cache class")
    rx_request = number(row, "rx_request_bytes")
    rx_actual = number(row, "rx_actual_bytes")
    if not 0 < rx_request <= rx_actual <= 400 * 1024**2:
        raise ValueError("missing or invalid prepared executable region length")
    repeats = number(row, "repeats")
    placements = number(row, "placements")
    if not row["trace_complete"] or (placements > 0) != (row["mode"] == "on"):
        raise ValueError("trace cannot prove both arms")
    return {
        "start_s": (ready - tap) / 1e9,
        "presented_fps": number(row, "presented_frames") / ((nav_end - nav_begin) / 1e9),
        "peak_mib": peak,
        "headroom_mib": headroom,
        "boot30_mib": boot_peak,
        "high_boot": boot_peak >= BOOT_HIGH_MIB,
        "preceding_stop": stop_metrics(row["preceding_stop"]),
        "stop": stop_metrics(row["stop"]),
        "repeats": repeats,
        "placements": placements,
        "rx_actual_mib": rx_actual / 1024**2,
        "rx_plus_alias_min_mib": rx_actual / 1024**2,
        "rx_plus_alias_max_mib": 2 * rx_actual / 1024**2,
        "unattributed_peak_min_mib": max(0, peak - 2 * rx_actual / 1024**2),
        "unattributed_peak_max_mib": peak - rx_actual / 1024**2,
    }


def judge(data):
    rows = data["timed"]
    if tuple(row["mode"] for row in rows) != ORDER:
        raise ValueError("expected one complete ABBAABBA block")
    if any(number(row, "sigill") or number(row, "jetsam") for row in rows):
        return {"decision": "FAIL guest SIGILL or jetsam"}
    if any(not row["retained_disk"] or row["thermal"] != "nominal" for row in rows):
        return {"decision": "INCONCLUSIVE unmatched disk or thermal state"}
    cold = data["cold"]
    if {row["mode"] for row in cold} != {"off", "on"}:
        raise ValueError("record cold-start pressure for both arms separately")
    if any(number(row, "sigill") or number(row, "jetsam") for row in cold):
        return {"decision": "FAIL cold-start SIGILL or jetsam"}
    cold_metrics = [
        {"mode": row["mode"], "peak_mib": number(row, "peak_mib"), "pressure": row["pressure"]}
        for row in cold
    ]
    metrics = [arm_metrics(row) for row in rows]
    if any(row["preceding_stop"]["kind"] != "clean" for row in metrics):
        return {
            "decision": "INCONCLUSIVE a timed launch followed an unclean stop",
            "rows": metrics,
            "cold": cold_metrics,
        }
    paired = [
        (metrics[i], metrics[j]) if rows[i]["mode"] == "off" else (metrics[j], metrics[i])
        for i, j in zip(range(0, 8, 2), range(1, 8, 2), strict=True)
    ]
    paired_difference = {
        field: statistics.median(on[field] - off[field] for off, on in paired)
        for field in ("start_s", "presented_fps", "peak_mib")
    }
    off = [pair[0] for pair in paired]
    on = [pair[1] for pair in paired]
    off_repeats = statistics.median(row["repeats"] for row in off)
    on_repeats = statistics.median(row["repeats"] for row in on)
    raw_peak = statistics.median(row["peak_mib"] for row in on) - statistics.median(
        row["peak_mib"] for row in off
    )
    headroom = min(row["headroom_mib"] for row in on) - min(row["headroom_mib"] for row in off)
    high_off = sum(row["high_boot"] for row in off)
    high_on = sum(row["high_boot"] for row in on)
    if (
        paired_difference["peak_mib"] > PEAK_ALLOWANCE_MIB
        or raw_peak > PEAK_ALLOWANCE_MIB
        or headroom < -PEAK_ALLOWANCE_MIB
    ):
        decision = "INCONCLUSIVE clean-stop footprint or headroom"
    elif (
        off_repeats == 0
        or off_repeats < MIN_REUSE_FACTOR * on_repeats
        or paired_difference["start_s"] > 0
        or paired_difference["presented_fps"] < 0
    ):
        decision = "FAIL repeat, start or navigation line"
    else:
        decision = "PASS balanced phone proof"
    return {
        "decision": decision,
        "pairs_off_on": paired,
        "paired_on_minus_off": paired_difference,
        "arm_median_peak_delta_mib": raw_peak,
        "worst_headroom_delta_mib": headroom,
        "high_boot_off_on": [high_off, high_on],
        "repeat_medians_off_on": [off_repeats, on_repeats],
        "cold": cold_metrics,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rows", type=Path)
    args = parser.parse_args()
    result = judge(json.loads(args.rows.read_text()))
    print(json.dumps(result, indent=2))
    return 0 if result["decision"].startswith("PASS") else 1


if __name__ == "__main__":
    raise SystemExit(main())
