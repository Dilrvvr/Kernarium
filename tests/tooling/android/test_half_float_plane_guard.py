#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The bounds of the one plane of an RGBA half-float image, in the framework patch (route p0007) and the media NDK patch
(route p0028).

The predicate of each patch is compiled for the host as the patch adds it and tried at its edges against exact arithmetic.
Where it is asked is read from the patch text, and is therefore structural: before the framework locks a buffer, where the
framework describes the plane, and in both NDK getters that hand out a row stride in bytes or the data. Nothing here boots
anything.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

PROJECTS = Path(__file__).resolve().parents[3] / "android/lineage-24/patches/projects"
FRAMEWORK = (
    PROJECTS / "p0007/series/media-give-an-RGBA-half-float-image-one-plane-of-8-bytes-a-pixel.patch"
)
NDK = PROJECTS / "p0028/series/media-NDK-describe-the-plane-of-an-RGBA-half-float-image.patch"
PREDICATE = "static bool rgbaF16PlaneFits("
INT32_MAX = 2**31 - 1

# width, height, stride in pixels
CASES = (
    (720, 400, 720),
    (721, 401, 724),
    (721, 401, 721),
    (721, 401, 720),
    (0, 401, 724),
    (721, 0, 724),
    (0, 0, 0),
    (1, 0, 2**28),
    (0, 1, 2**31),
    # the last row stride in bytes that an int holds, and the first that it does not
    (1, 1, 2**28 - 1),
    (1, 1, 2**28),
    # the last lengths that an int holds, and the first that it does not
    (16383, 16384, 16383),
    (16384, 16383, 16384),
    (16384, 16384, 16384),
    (1, 2**28 - 1, 1),
    (1, 2**28, 1),
    (3, 89478485, 3),
    (3, 89478486, 3),
    # products that wrap 32 bits, and 64 bits
    (65536, 65536, 65536),
    (2**31, 2**30, 2**31),
    (1, 2**30, 2**31),
    (1, 2**32 - 1, 2**32 - 1),
)


def has_a_plane(width: int, height: int, stride: int) -> bool:
    return width > 0 and height > 0 and stride >= width and stride * height * 8 <= INT32_MAX


def added(patch: Path) -> str:
    lines = patch.read_text(encoding="utf-8").splitlines()
    return "\n".join(
        line[1:] for line in lines if line.startswith("+") and not line.startswith("+++")
    )


def predicate(patch: Path) -> str:
    """The function as the patch adds it, from its first line to the brace in the first column."""
    text = added(patch)
    start = text.index(PREDICATE)
    return text[start : text.index("\n}", start) + 2]


def new_hunks(patch: Path) -> list[str]:
    """Each hunk as the patched file reads, with its white space made single spaces."""
    hunks: list[list[str]] = []
    inside = False
    for line in patch.read_text(encoding="utf-8").splitlines():
        if line.startswith("@@"):
            hunks.append([])
            inside = True
        elif line.startswith("diff --git ") or line == "-- ":
            inside = False
        elif inside and line[:1] in (" ", "+"):
            hunks[-1].append(line[1:])
    return [re.sub(r"\s+", " ", " ".join(hunk)) for hunk in hunks]


class ArithmeticTests(unittest.TestCase):
    def test_each_predicate_answers_as_exact_arithmetic_does(self) -> None:
        compiler = (
            os.environ.get("UML_CXX")
            or shutil.which("c++")
            or shutil.which("clang++")
            or shutil.which("g++")
        )
        if compiler is None:
            self.fail("no C++ compiler (Apple Command Line Tools)")
        source = "#include <cstdint>\n#include <cstdio>\n"
        for name, patch in (("framework", FRAMEWORK), ("ndk", NDK)):
            source += f"namespace {name} {{\n{predicate(patch)}\n}}\n"
        source += """int main() {
    unsigned width, height, stride;
    while (std::scanf("%u %u %u", &width, &height, &stride) == 3) {
        std::printf("%d %d\\n", framework::rgbaF16PlaneFits(width, height, stride),
                    ndk::rgbaF16PlaneFits(width, height, stride));
    }
}
"""
        with tempfile.TemporaryDirectory(prefix="half-float-guard-") as directory:
            program = Path(directory) / "guard.cpp"
            program.write_text(source, encoding="utf-8")
            binary = Path(directory) / "guard"
            built = subprocess.run(
                [
                    compiler,
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    str(program),
                    "-o",
                    str(binary),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            answers = subprocess.run(
                [str(binary)],
                input="".join(f"{w} {h} {s}\n" for w, h, s in CASES),
                capture_output=True,
                text=True,
                check=True,
                timeout=30,
            ).stdout.splitlines()
        self.assertEqual(len(answers), len(CASES))
        for case, answer in zip(CASES, answers):
            with self.subTest(width_height_stride=case):
                self.assertEqual(answer, "1 1" if has_a_plane(*case) else "0 0")


class PlacementTests(unittest.TestCase):
    def assert_asked(self, patch: Path, condition: str, then: str) -> None:
        """One hunk asks `condition` and, its refusal done, goes on with `then`."""
        pattern = re.escape(condition) + r"[^{}]*" + re.escape(then)
        self.assertEqual(
            sum(len(re.findall(pattern, hunk)) for hunk in new_hunks(patch)), 1, pattern
        )

    def test_the_framework_asks_before_it_locks_and_where_it_describes_the_plane(self) -> None:
        self.assert_asked(
            FRAMEWORK,
            "if (buffer->getPixelFormat() == HAL_PIXEL_FORMAT_RGBA_FP16 && "
            "!rgbaF16PlaneFits(buffer->getWidth(), buffer->getHeight(), buffer->getStride())) {",
            "closeFence(fenceFd); return BAD_VALUE; } void* pData = NULL;",
        )
        self.assert_asked(
            FRAMEWORK,
            "if (!rgbaF16PlaneFits(buffer->width, buffer->height, buffer->stride)) {",
            "return BAD_VALUE; } pData = buffer->data;",
        )
        self.assertEqual(added(FRAMEWORK).count("rgbaF16PlaneFits("), 3)

    def test_the_ndk_getters_of_the_row_stride_and_the_data_refuse_alike(self) -> None:
        condition = "if (!rgbaF16PlaneFits(mLockedBuffer->width, mLockedBuffer->height, mLockedBuffer->stride)) {"
        self.assert_asked(
            NDK, condition, "return AMEDIA_ERROR_UNKNOWN; } *rowStride = mLockedBuffer->stride * 8;"
        )
        self.assert_asked(
            NDK, condition, "return AMEDIA_ERROR_UNKNOWN; } pData = mLockedBuffer->data;"
        )
        self.assertEqual(added(NDK).count("rgbaF16PlaneFits("), 3)


if __name__ == "__main__":
    unittest.main()
