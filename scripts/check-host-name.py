#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check whether the host code of a Mach-O file carries a name.

The Kernarium framework packaging asks this of each packaged runtime for the
name of a setting that only the Simulator's runtimes read:

  --absent   no file may carry the name (a device slice);
  --present  every file must carry it (a Simulator slice).

Host code is what the archive check of Andarium means by it
(Andarium/scripts/check-release-archive.py): the file's code, data and
strings, but not the guest's own sections (the kernel image, which any of its
strings may name) of any slice of a universal file. A file that cannot be read,
is no Mach-O or is a container the archive check does not read is a failure in
both modes, never an absence.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import struct
import sys
from pathlib import Path

CHECKER = Path(__file__).resolve().parents[1] / "Andarium" / "scripts" / "check-release-archive.py"


def load_checker():
    specification = importlib.util.spec_from_file_location("check_release_archive", CHECKER)
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--absent", action="store_true")
    mode.add_argument("--present", action="store_true")
    parser.add_argument("name")
    parser.add_argument("paths", nargs="+", type=Path)
    arguments = parser.parse_args()

    checker = load_checker()
    name = arguments.name.encode()
    failures = []
    for path in arguments.paths:
        try:
            found = checker.names_in_host_code(path, (name,))
        except (OSError, checker.UnsupportedContainer, struct.error) as error:
            failures.append(
                f"{path}: cannot be read as host code: {getattr(error, 'strerror', None) or error}"
            )
            continue
        if found is None:
            failures.append(f"{path}: is no Mach-O file")
        elif arguments.absent and found:
            failures.append(f"{path}: carries {arguments.name} in its host code")
        elif arguments.present and not found:
            failures.append(f"{path}: does not carry {arguments.name} in its host code")
    for failure in failures:
        print(failure, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
