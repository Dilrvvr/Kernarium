#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Writes ten-bit.txt: the expected numbers of the 10-bit scanout's unit tests.

Nothing here refers to the host's C++ (darwin/device/gpu/ten_bit.hpp,
gamut_map.hpp) or to a GPU. The sections are:

  round <code10> <code8>
      The 8-bit code nearest to code10 / 1023, for all 1024 codes, in exact
      rational arithmetic. 1023 is odd, so no code is halfway between two
      8-bit codes and the rule has no tie.
  widen <code8> <code10>
      The 10-bit code nearest to code8 / 255, for all 256 codes.
  sixteen <code10> <code16>
      The 16-bit code nearest to code10 * 65535 / 1023, for all 1024 codes:
      the code a capture's PNG holds. 1023 is odd, so there is no tie.
  word <r> <g> <b> <alpha bits> <word>
      The 32-bit word of DRM's ABGR2101010 (alpha 31:30, blue 29:20, green
      19:10, red 9:0), in hexadecimal.
  p3 <r> <g> <b> <r'> <g'> <b'>
      A Display P3 colour of 10-bit codes and the sRGB 8-bit codes the gamut
      map gives it, derived as generate_p3_to_srgb.py derives the 8-bit table
      from codes / 1023, with one rounding at the end. A case whose scaled
      value lies within 1e-6 of a rounding tie is left out.

    python3 tests/tooling/gpu/generate_ten_bit.py > tests/unit/gpu/fixtures/ten-bit.txt

`--check <file>` compares the table with <file> instead and exits 1 when they
differ (the `gpu-ten-bit-fixture-current` tooling test).
"""

import importlib.util
import os
import sys
from decimal import Decimal
from fractions import Fraction

_here = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "generate_p3_to_srgb", os.path.join(_here, "generate_p3_to_srgb.py")
)
p3 = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(p3)


def round_to_eight(code10):
    """floor(255 * code10 / 1023 + 1/2), exactly."""
    value = Fraction(255 * code10, 1023) + Fraction(1, 2)
    return value.numerator // value.denominator


def widen_to_ten(code8):
    value = Fraction(1023 * code8, 255) + Fraction(1, 2)
    return value.numerator // value.denominator


def scale_to_sixteen(code10):
    """floor(65535 * code10 / 1023 + 1/2), exactly."""
    value = Fraction(65535 * code10, 1023) + Fraction(1, 2)
    return value.numerator // value.denominator


def eotf_ten(code):
    v = Decimal(code) / 1023
    if v <= Decimal("0.04045"):
        return v / Decimal("12.92")
    return ((v + Decimal("0.055")) / Decimal("1.055")) ** Decimal("2.4")


def convert_ten(code):
    linear = [eotf_ten(c) for c in code]
    result = []
    for row in p3.MATRIX:
        value = sum(p3.decimal(row[k]) * linear[k] for k in range(3))
        value = min(max(value, Decimal(0)), Decimal(1))
        scaled = p3.oetf_scaled(value)
        fraction = scaled - scaled.to_integral_value(rounding="ROUND_FLOOR")
        if abs(fraction - Decimal("0.5")) < p3.TIE_MARGIN:
            return None
        result.append(int((scaled + Decimal("0.5")).to_integral_value(rounding="ROUND_FLOOR")))
    return tuple(result)


def p3_cases():
    seen = set()

    def add(code):
        if code not in seen:
            seen.add(code)
            yield code

    for channel in range(3):
        for v in range(1024):
            code = [0, 0, 0]
            code[channel] = v
            yield from add(tuple(code))
    for v in range(1024):
        yield from add((v, v, v))
    grid = [0, 128, 256, 384, 512, 640, 768, 896, 1023]
    for r in grid:
        for g in grid:
            for b in grid:
                yield from add((r, g, b))
    state = 20261217
    for _ in range(1500):
        code = []
        for _ in range(3):
            state = (state * 6364136223846793005 + 1442695040888963407) % (1 << 64)
            code.append((state >> 33) % 1024)
        yield from add(tuple(code))


def word(r, g, b, alpha):
    return (alpha << 30) | (b << 20) | (g << 10) | r


def table():
    lines = [
        "# The expected numbers of the 10-bit scanout's unit tests, from",
        "# tests/tooling/gpu/generate_ten_bit.py, which states the derivation. A line",
        "# that starts with `#` is a comment.",
        "#",
        "# `round <code10> <code8>`",
    ]
    for code in range(1024):
        lines.append(f"round {code} {round_to_eight(code)}")
    lines += ["#", "# `widen <code8> <code10>`"]
    for code in range(256):
        lines.append(f"widen {code} {widen_to_ten(code)}")
    lines += ["#", "# `sixteen <code10> <code16>`"]
    for code in range(1024):
        lines.append(f"sixteen {code} {scale_to_sixteen(code)}")
    lines += ["#", "# `word <r> <g> <b> <alpha bits> <word>`"]
    for r, g, b, a in [
        (0, 0, 0, 0),
        (0, 0, 0, 3),
        (1023, 0, 0, 3),
        (0, 1023, 0, 3),
        (0, 0, 1023, 3),
        (1023, 1023, 1023, 3),
        (1, 2, 3, 0),
        (341, 682, 5, 1),
        (512, 511, 1000, 2),
    ]:
        lines.append(f"word {r} {g} {b} {a} {word(r, g, b, a):08x}")
    lines += ["#", "# `p3 <r> <g> <b> <r'> <g'> <b'>`"]
    for code in p3_cases():
        mapped = convert_ten(code)
        if mapped is not None:
            lines.append("p3 " + " ".join(str(v) for v in code + mapped))
    return "\n".join(lines) + "\n"


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        with open(sys.argv[2], encoding="utf-8") as committed:
            if committed.read() != table():
                sys.exit(f"{sys.argv[2]} is not what generate_ten_bit.py writes; regenerate it")
        return
    if len(sys.argv) != 1:
        sys.exit("usage: generate_ten_bit.py [--check <file>]")
    sys.stdout.write(table())


if __name__ == "__main__":
    main()
