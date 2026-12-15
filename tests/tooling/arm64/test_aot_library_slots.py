#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The units a diagnostics build rewrites fit the report's counter tables.

The tables are sized by one number (library_slots, aot_diagnostics.hpp). The
build stops when the rewriter writes more units than that
(check_library_slots.cmake), and the list of tools/aot/libraries.txt, with the
two fixtures, cannot already exceed it.
"""

__import__("sys").dont_write_bytecode = True

import argparse
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[3]
AOT = ROOT / "darwin" / "cpu" / "arm64" / "aot"
CMAKE = None


def slots():
    match = re.search(
        r"^inline constexpr std::size_t library_slots = (\d+);$",
        (AOT / "aot_diagnostics.hpp").read_text(),
        re.MULTILINE,
    )
    assert match, "aot_diagnostics.hpp sets no library_slots"
    return int(match.group(1))


class LibrarySlotsTests(unittest.TestCase):
    def check(self, units, count=None):
        """Runs the build's check on a libraries.txt of `units` units."""
        with tempfile.TemporaryDirectory() as work:
            path = pathlib.Path(work) / "libraries.txt"
            path.write_text(
                "".join(
                    f"{index}\t/system/lib64/lib{index}.so\t/host/lib{index}.so\n"
                    for index in range(units)
                )
            )
            return subprocess.run(
                [
                    CMAKE,
                    f"-DLIBRARIES={path}",
                    f"-DSLOTS={slots() if count is None else count}",
                    "-P",
                    str(AOT / "check_library_slots.cmake"),
                ],
                capture_output=True,
                text=True,
                check=False,
            )

    def test_the_list_and_the_fixtures_fit(self):
        lines = (ROOT / "tools" / "aot" / "libraries.txt").read_text().splitlines()
        libraries = sum(line.startswith("library ") for line in lines)
        patterns = sum(line.startswith("boot ") for line in lines)
        # Each boot pattern names at least one image, and a diagnostics build
        # adds the library fixture and the boot fixture.
        self.assertLessEqual(
            libraries + patterns + 2, slots(), "tools/aot/libraries.txt outgrew library_slots"
        )

    def test_as_many_units_as_slots_pass(self):
        self.assertEqual(self.check(slots()).returncode, 0)

    def test_one_more_unit_than_slots_stops_the_build(self):
        result = self.check(slots() + 1)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("library_slots", result.stderr)

    def test_no_unit_is_not_a_pass(self):
        self.assertNotEqual(self.check(0).returncode, 0)

    def test_no_table_or_check_of_the_runtime_names_its_own_size(self):
        # A literal 64 beside "library" is the old table size; the probe
        # length of the rebind table and the types' own widths are not.
        source = (AOT / "aot_runtime.cpp").read_text().splitlines()
        stale = [
            (number + 1, line)
            for number, line in enumerate(source)
            if "library" in line and re.search(r"(?<![0-9A-Za-z_])64(?![0-9A-Za-z_])", line)
        ]
        self.assertEqual(stale, [])

    def test_the_differential_test_checks_the_runtimes_bound(self):
        source = (
            ROOT / "tests" / "unit" / "arm64" / "arm64_aot_differential_tests.cpp"
        ).read_text()
        self.assertIn("libraries.size() <= aot::library_slots", source)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", required=True)
    arguments, rest = parser.parse_known_args()
    CMAKE = arguments.cmake
    unittest.main(argv=[sys.argv[0]] + rest)
