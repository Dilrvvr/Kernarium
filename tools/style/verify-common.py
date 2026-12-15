# SPDX-License-Identifier: GPL-2.0-or-later

"""Shared input handling for the formatting equivalence checks."""

import argparse
from pathlib import Path
import runpy
import subprocess
import sys

SOURCE = Path(__file__).resolve().parents[2]
FORMAT = runpy.run_path(str(SOURCE / "scripts/check-formatting.py"))
invoke = FORMAT["invoke"]


class Unverified(ValueError):
    """The supplied inputs lack the context needed to finish the proof."""


def read(path):
    path = path.absolute()
    return FORMAT["POLICY"]["regular_path"](Path(path.anchor), path.as_posix()[1:]).read_bytes()


def main(verify, options=None):
    parser = argparse.ArgumentParser(description=sys.modules["__main__"].__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    if options:
        options(parser)
    args = parser.parse_args()
    try:
        if not verify(read(args.before), read(args.after), args):
            raise ValueError("inputs differ beyond formatting")
    except Unverified as error:
        print(f"{parser.prog}: unverified: {error}", file=sys.stderr)
        sys.exit(2)
    except (OSError, ValueError, SyntaxError, subprocess.TimeoutExpired) as error:
        sys.exit(f"{parser.prog}: {error}")
    print(f"{parser.prog}: equivalent")
