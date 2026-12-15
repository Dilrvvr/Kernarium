# SPDX-License-Identifier: GPL-2.0-or-later
"""Read a completed translated-code trace offline. Phase times use CLOCK_UPTIME_RAW ns."""

import argparse
import struct
from dataclasses import dataclass
from pathlib import Path

RECORD = struct.Struct("<QQQQQIHBB")
COMPILED = 1
PLACED = 2
ENGINE_END = 3


@dataclass
class Totals:
    translations: int = 0
    repeats: int = 0
    placements: int = 0
    unfingerprinted: int = 0


def summarize(path, windows):
    total = Totals()
    start = Totals()
    nav = Totals()
    if windows is not None:
        boot, ready, nav_start, nav_end = windows
        if not 0 <= boot < ready < nav_start < nav_end:
            raise ValueError("expected boot < ready < navigation start < navigation end")
    phases = (None, start, None, nav, None)
    history = {}
    carriers = 0
    footer = [0, 0, 0]

    def phase(time_ns):
        if windows is None or time_ns < boot:
            return 0
        if time_ns < ready:
            return 1
        if time_ns < nav_start:
            return 2
        if time_ns < nav_end:
            return 3
        return 4

    with path.open("rb") as source:
        while data := source.read(RECORD.size * 65536):
            for (
                time_ns,
                generation,
                mode,
                address,
                fingerprint,
                size,
                entry,
                kind,
                flags,
            ) in RECORD.iter_unpack(data):
                where = phase(time_ns)
                part = phases[where]
                if kind == ENGINE_END:
                    carriers += 1
                    footer[0] += generation
                    footer[1] += mode
                    footer[2] += address
                elif kind == PLACED:
                    total.placements += 1
                    if part is not None:
                        part.placements += 1
                elif kind == COMPILED:
                    total.translations += 1
                    if part is not None:
                        part.translations += 1
                    if flags != 1:
                        total.unfingerprinted += 1
                        if part is not None:
                            part.unfingerprinted += 1
                        continue
                    key = (((address << 32) | size) << 16 | entry) << 64 | fingerprint
                    seen = history.setdefault((generation, mode), {})
                    measured = 1 <= where <= 3
                    old = seen.get(key, -1)
                    if old == -1:
                        seen[key] = where if measured else None
                        continue
                    total.repeats += 1
                    if not measured:
                        continue
                    if old is None:
                        # Pre-boot and post-navigation events count only in whole.
                        seen[key] = where
                    else:
                        # Carriers flush independently. Charge every compile after the
                        # earliest phase, even if its batch arrived before that phase.
                        seen[key] = min(old, where)
                        repeat_phase = phases[max(old, where)]
                        if repeat_phase is not None:
                            repeat_phase.repeats += 1
                else:
                    raise ValueError(f"unknown lab record {kind}")
    if carriers != 6 or footer != [total.translations, total.placements, total.unfingerprinted]:
        raise ValueError(f"incomplete lab trace ({carriers} carrier footers)")
    if not total.translations or total.translations == total.unfingerprinted:
        raise ValueError("trace contains no fingerprinted translations")
    result = {"whole": vars(total)}
    if windows is not None:
        result.update(start=vars(start), nav=vars(nav))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument(
        "--windows", nargs=4, type=int, metavar=("BOOT", "READY", "NAV_START", "NAV_END")
    )
    args = parser.parse_args()
    for phase, counts in summarize(args.trace, args.windows).items():
        fields = " ".join(f"{key}={value}" for key, value in counts.items())
        print(f"JITMEAS X86_STORE {phase} {fields}")


if __name__ == "__main__":
    main()
