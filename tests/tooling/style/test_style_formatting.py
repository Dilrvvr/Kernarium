#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The formatting cases of test_style.py, which run as shards (`uml_add_tooling_shards`).

`--shard INDEX/COUNT --build-dir DIR` runs one shard of them; their scratch
repositories go under DIR. A test case added to either class joins a shard on
its own.
"""

from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "kernarium"))
import automation_shards  # noqa: E402
import test_style  # noqa: E402
from test_style import EquivalenceCases, FormattingCases  # noqa: E402, F401

if __name__ == "__main__":
    arguments = sys.argv[1:]
    option = arguments.index("--build-dir")
    test_style.BUILD = Path(arguments[option + 1]).resolve()
    del arguments[option : option + 2]
    automation_shards.main(argv=arguments, verbosity=2)
