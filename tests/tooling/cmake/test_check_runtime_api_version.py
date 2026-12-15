#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixtures for check-runtime-api-version.py."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import plistlib
import subprocess
import sys
import tempfile
from pathlib import Path


def framework(
    root: Path,
    name: str,
    stamps: tuple[int, ...] = (49,),
    bundle_version: str | None = "49",
    binary: bool = True,
) -> Path:
    path = root / f"{name}.framework"
    path.mkdir(parents=True)
    if binary:
        body = b"\xcf\xfa\xed\xfe fixture code "
        for stamp in stamps:
            body += f"kernarium-runtime-api-version={stamp}U".encode()
            body += b"\x00 more code "
        (path / name).write_bytes(body)
    if bundle_version is not None:
        with (path / "Info.plist").open("wb") as handle:
            plistlib.dump({"CFBundleVersion": bundle_version}, handle)
    return path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--checker", type=Path, required=True)
    options = parser.parse_args()
    failures = []

    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        header = root / "KernariumRuntime.h"
        header.write_text(
            "#define KERNARIUM_RUNTIME_API_VERSION 49U\n"
            "/* #define KERNARIUM_RUNTIME_API_VERSION 48U in a comment */\n",
            encoding="utf-8",
        )
        # The commented line is not at the start of a line, so it is no
        # second definition.

        def check(paths: list[Path], header_path: Path = header):
            return subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(options.checker),
                    "--header",
                    str(header_path),
                    *map(str, paths),
                ],
                check=False,
                text=True,
                capture_output=True,
            )

        def expect(label: str, result, ok: bool, text: str = "") -> None:
            if (result.returncode == 0) != ok or text not in (result.stdout + result.stderr):
                failures.append(f"{label}: rc={result.returncode}\n{result.stdout}{result.stderr}")

        good = framework(root / "good", "KRuntime_6_18_4K")
        expect(
            "matching runtime",
            check([good]),
            True,
            "1 runtime frameworks compiled for runtime API 49",
        )
        stale = framework(
            root / "stale",
            "KRuntime_Android_6_18_4K",
            stamps=(48,),
            bundle_version="48",
        )
        # The stale framework in a mixed set is named, and the set refused.
        expect(
            "stale beside good",
            check([good, stale]),
            False,
            f"{stale}: compiled for runtime API 48, the header says 49",
        )
        unstamped = framework(root / "old", "KRuntime_6_18_4K", stamps=())
        expect("no stamp", check([unstamped]), False, f"{unstamped}: carries no runtime API stamp")
        mixed = framework(root / "mixed", "KRuntime_6_18_4K", stamps=(49, 48))
        expect("two stamps", check([mixed]), False, "compiled for runtime API 48, 49")
        plist = framework(root / "plist", "KRuntime_6_18_4K", bundle_version="48")
        expect(
            "bundle version", check([plist]), False, "its bundle version is 48, the header says 49"
        )
        no_plist = framework(root / "noplist", "KRuntime_6_18_4K", bundle_version=None)
        expect("no plist", check([no_plist]), False, "has no Info.plist")
        no_binary = framework(root / "nobinary", "KRuntime_6_18_4K", binary=False)
        expect("no binary", check([no_binary]), False, "has no binary named KRuntime_6_18_4K")
        expect("missing framework", check([root / "absent.framework"]), False, "does not exist")
        # A packaged framework, after a header that moved on.
        moved = root / "moved.h"
        moved.write_text("#define KERNARIUM_RUNTIME_API_VERSION 50U\n", encoding="utf-8")
        expect(
            "header moved on",
            check([good], moved),
            False,
            "compiled for runtime API 49, the header says 50",
        )
        empty = root / "empty.h"
        empty.write_text("/* no version */\n", encoding="utf-8")
        expect(
            "header without a version",
            check([good], empty),
            False,
            "no single KERNARIUM_RUNTIME_API_VERSION definition",
        )

    if failures:
        raise SystemExit("\n".join(failures))
    print("runtime API version checker tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
