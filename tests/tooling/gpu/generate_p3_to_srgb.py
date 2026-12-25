#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Writes p3-to-srgb.txt: Display P3 8-bit codes and the sRGB 8-bit codes they map to.

The expected numbers come from the published primaries and transfer function,
in exact rational and 60-digit decimal arithmetic, with no reference to the
host's C++ formula (darwin/device/gpu/gamut_map.hpp) or to any Apple colour
engine:

  linear = sRGB EOTF (IEC 61966-2-1) of code / 255
  out    = P3-to-sRGB matrix from the chromaticities below, D65 white
  out    = clamp(out, 0, 1) per channel
  code   = floor(255 * sRGB OETF(out) + 1/2)

A case whose 255 * OETF lies within 1e-6 of a rounding tie is left out, so that
a correct evaluation in double precision cannot differ from the table.

    python3 tests/tooling/gpu/generate_p3_to_srgb.py > tests/unit/gpu/fixtures/p3-to-srgb.txt

`--check <file>` compares the table with <file> instead and exits 1 when they
differ (the `gpu-p3-to-srgb-fixture-current` tooling test).
"""

import sys
from decimal import Decimal, getcontext
from fractions import Fraction

getcontext().prec = 60

D65 = (Fraction(3127, 10000), Fraction(3290, 10000))
SRGB = [
    (Fraction(64, 100), Fraction(33, 100)),
    (Fraction(30, 100), Fraction(60, 100)),
    (Fraction(15, 100), Fraction(6, 100)),
]
P3 = [
    (Fraction(680, 1000), Fraction(320, 1000)),
    (Fraction(265, 1000), Fraction(690, 1000)),
    (Fraction(150, 1000), Fraction(60, 1000)),
]
TIE_MARGIN = Decimal("1e-6")


def xyz(chromaticity):
    x, y = chromaticity
    return [x / y, Fraction(1), (1 - x - y) / y]


def inverse(m):
    def minor(i, j):
        a = [[m[r][c] for c in range(3) if c != j] for r in range(3) if r != i]
        return a[0][0] * a[1][1] - a[0][1] * a[1][0]

    det = sum(m[0][j] * (-1) ** j * minor(0, j) for j in range(3))
    return [[(-1) ** (i + j) * minor(j, i) / det for j in range(3)] for i in range(3)]


def product(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(3)) for j in range(3)] for i in range(3)]


def to_xyz(primaries):
    columns = [xyz(p) for p in primaries]
    m = [[columns[j][i] for j in range(3)] for i in range(3)]
    white = xyz(D65)
    scale = [sum(inverse(m)[i][j] * white[j] for j in range(3)) for i in range(3)]
    return [[m[i][j] * scale[j] for j in range(3)] for i in range(3)]


MATRIX = product(inverse(to_xyz(SRGB)), to_xyz(P3))


def decimal(value):
    return Decimal(value.numerator) / Decimal(value.denominator)


def eotf(code):
    v = Decimal(code) / 255
    if v <= Decimal("0.04045"):
        return v / Decimal("12.92")
    return ((v + Decimal("0.055")) / Decimal("1.055")) ** Decimal("2.4")


def oetf_scaled(linear):
    """255 * the sRGB OETF of a linear value in [0, 1]."""
    if linear <= Decimal("0.0031308"):
        return 255 * Decimal("12.92") * linear
    return 255 * (Decimal("1.055") * linear ** (1 / Decimal("2.4")) - Decimal("0.055"))


def convert(code):
    linear = [eotf(c) for c in code]
    result = []
    for row in MATRIX:
        value = sum(decimal(row[k]) * linear[k] for k in range(3))
        value = min(max(value, Decimal(0)), Decimal(1))
        scaled = oetf_scaled(value)
        fraction = scaled - scaled.to_integral_value(rounding="ROUND_FLOOR")
        if abs(fraction - Decimal("0.5")) < TIE_MARGIN:
            return None
        result.append(int((scaled + Decimal("0.5")).to_integral_value(rounding="ROUND_FLOOR")))
    return tuple(result)


def cases():
    seen = set()

    def add(code):
        if code not in seen:
            seen.add(code)
            yield code

    for channel in range(3):
        for v in range(256):
            code = [0, 0, 0]
            code[channel] = v
            yield from add(tuple(code))
    for v in range(256):
        yield from add((v, v, v))
    grid = [0, 32, 64, 96, 128, 160, 192, 224, 255]
    for r in grid:
        for g in grid:
            for b in grid:
                yield from add((r, g, b))
    state = 20261216
    for _ in range(1500):
        code = []
        for _ in range(3):
            state = (state * 6364136223846793005 + 1442695040888963407) % (1 << 64)
            code.append((state >> 33) % 256)
        yield from add(tuple(code))


def table():
    lines = [
        "# Display P3 codes and the sRGB codes the gamut map gives them, from",
        "# tests/tooling/gpu/generate_p3_to_srgb.py, which states the derivation. Both",
        "# are 8-bit codes of the sRGB transfer function. A line that starts with `#`",
        "# is a comment.",
        "#",
        "# `matrix <row> <three coefficients>`: linear Display P3 to linear sRGB.",
    ]
    for i, row in enumerate(MATRIX):
        lines.append(f"matrix {i} " + " ".join(f"{decimal(v):.20f}" for v in row))
    lines += ["#", "# `<r> <g> <b> <r'> <g'> <b'>`"]
    for code in cases():
        mapped = convert(code)
        if mapped is not None:
            lines.append(" ".join(str(v) for v in code + mapped))
    return "\n".join(lines) + "\n"


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        with open(sys.argv[2], encoding="utf-8") as committed:
            if committed.read() != table():
                sys.exit(f"{sys.argv[2]} is not what generate_p3_to_srgb.py writes; regenerate it")
        return
    if len(sys.argv) != 1:
        sys.exit("usage: generate_p3_to_srgb.py [--check <file>]")
    sys.stdout.write(table())


if __name__ == "__main__":
    main()
