#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Configure the real iOS runtime presets with the x86-64 JIT asked for.

The x86-64 JIT embeds FEXCore. The top-level CMakeLists.txt builds it for a
macOS tree and for the iOS device runtime of the x86_64 slice, and refuses
UML_BUILD_X86_64_JIT in every other iOS configuration: the Simulator's
runtimes of either slice, and the arm64 Linux and Android runtimes of the
device. The refusal comes before any dependency is read, so each row stops at
once; the accepted rows stop at the dependency prefix they are given on purpose,
which is missing. The device runtime of the x86_64 slice must have the JIT, so
a tree that caches it off stops at configuration.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import re
import subprocess
import tempfile
from pathlib import Path


TIMEOUT_SECONDS = 120
REFUSAL = (
    "The x86-64 JIT is built for macOS and for the iOS device x86_64 "
    "runtime alone; UML_APPLE_PLATFORM={platform} with the {slice} kernel "
    "slice cannot build it"
)
# The device x86_64 runtime carries the JIT: a tree that caches it off, as a
# configuration made before the runtime built it does, must name the fix.
REQUIRED = (
    "The iOS device x86_64 runtime carries the x86-64 JIT, which "
    "UML_BUILD_X86_64_JIT=OFF in this tree turns off; configure with "
    "--fresh, or with -DUML_BUILD_X86_64_JIT=ON, to rebuild it"
)
MISSING_PREFIX = "Missing iOS x86 dependency"
# The runtime trees need no GPU or network prefix to reach the JIT rule or the
# x86 prefix, and a machine without them must reach both.
NO_PREFIXES = (
    "-DUML_BUILD_GPU=OFF",
    "-DUML_BUILD_NETWORK_PROVIDER=OFF",
)


def configure(
    cmake: Path, source: Path, root: Path, label: str, preset: str, *extra: str
) -> tuple[subprocess.CompletedProcess[str], str]:
    """Configure PRESET in a scratch tree; return the result and the cached
    value of UML_BUILD_X86_64_JIT, empty when the tree never cached it."""
    build = root / label
    result = subprocess.run(
        [
            str(cmake),
            "--preset",
            preset,
            "-S",
            str(source),
            "-B",
            str(build),
            f"-DUML_IOS_X86_DEPENDENCY_PREFIX={root / 'no-such-prefix'}",
            *extra,
        ],
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        cwd=source,
        timeout=TIMEOUT_SECONDS,
    )
    cache = build / "CMakeCache.txt"
    cached = ""
    if cache.is_file():
        match = re.search(
            r"^UML_BUILD_X86_64_JIT:BOOL=(\S+)$",
            cache.read_text(encoding="utf-8"),
            re.MULTILINE,
        )
        cached = match.group(1) if match else ""
    return result, cached


def normalized(output: str) -> str:
    return re.sub(r"\s+", " ", output)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    options = parser.parse_args()

    failures = []
    accepted = 0
    rejected = 0
    with tempfile.TemporaryDirectory(prefix="uml-x86-jit-scope-") as scratch:
        root = Path(scratch)

        # Asked for outside its two products, the JIT is refused.
        refused = (
            ("simulator-x86", "kernarium-ios-simulator-x86_64", "ios-simulator", "x86_64"),
            (
                "simulator-x86-automation",
                "kernarium-ios-simulator-x86_64-automation",
                "ios-simulator",
                "x86_64",
            ),
            ("simulator-arm64", "kernarium-ios-simulator", "ios-simulator", "arm64"),
            ("simulator-android", "kernarium-ios-simulator-android", "ios-simulator", "arm64"),
            ("device-arm64", "kernarium-ios-device", "ios", "arm64"),
            ("device-android", "kernarium-ios-device-android", "ios", "arm64"),
        )
        for label, preset, platform, slice_name in refused:
            result, cached = configure(
                options.cmake,
                options.source,
                root,
                label,
                preset,
                "-DUML_BUILD_X86_64_JIT=ON",
            )
            rejected += 1
            expected = REFUSAL.format(platform=platform, slice=slice_name)
            if result.returncode == 0 or expected not in normalized(result.stdout):
                failures.append(
                    f"{label}: the JIT was not refused with {expected!r}:\n{result.stdout}"
                )

        # The device runtime of the x86_64 slice must have it: a tree that
        # caches it off stops at configuration instead of packaging a runtime
        # without the JIT, and the Simulator's, which never has it, does not.
        for label, preset in (
            ("device-x86-off", "kernarium-ios-device-x86_64"),
            ("device-x86-automation-off", "kernarium-ios-device-x86_64-automation"),
        ):
            result, cached = configure(
                options.cmake,
                options.source,
                root,
                label,
                preset,
                "-DUML_BUILD_X86_64_JIT=OFF",
                *NO_PREFIXES,
            )
            rejected += 1
            if result.returncode == 0 or REQUIRED not in normalized(result.stdout):
                failures.append(
                    f"{label}: the JIT turned off was not refused with "
                    f"{REQUIRED!r}:\n{result.stdout}"
                )
        result, cached = configure(
            options.cmake,
            options.source,
            root,
            "simulator-x86-off",
            "kernarium-ios-simulator-x86_64",
            "-DUML_BUILD_X86_64_JIT=OFF",
            *NO_PREFIXES,
        )
        accepted += 1
        if REQUIRED in normalized(result.stdout) or (
            MISSING_PREFIX not in normalized(result.stdout)
        ):
            failures.append(
                f"simulator-x86-off: the Simulator's runtime was asked for "
                f"the JIT or stopped for another reason:\n{result.stdout}"
            )

        # The device runtime of the x86_64 slice passes the rule and stops at
        # its missing prefix.
        for label, preset in (
            ("device-x86", "kernarium-ios-device-x86_64"),
            ("device-x86-automation", "kernarium-ios-device-x86_64-automation"),
        ):
            result, cached = configure(
                options.cmake,
                options.source,
                root,
                label,
                preset,
                "-DUML_BUILD_X86_64_JIT=ON",
                *NO_PREFIXES,
            )
            accepted += 1
            output = normalized(result.stdout)
            if (
                result.returncode == 0
                or MISSING_PREFIX not in output
                or "The x86-64 JIT is built for" in output
            ):
                failures.append(
                    f"{label}: the JIT was refused or the tree went "
                    f"unconfigured for another reason:\n{result.stdout}"
                )

        # Unasked, the configuration builds it for the device runtime of the
        # x86_64 slice alone (-U drops the preset's own value, so the answer
        # is CMakeLists.txt's default), and the presets say the same.
        defaults = (
            (
                "default-device-x86",
                "kernarium-ios-device-x86_64",
                ("-UUML_BUILD_X86_64_JIT",),
                ("ON",),
            ),
            (
                "default-device-x86-automation",
                "kernarium-ios-device-x86_64-automation",
                ("-UUML_BUILD_X86_64_JIT",),
                ("ON",),
            ),
            (
                "default-simulator-x86",
                "kernarium-ios-simulator-x86_64",
                ("-UUML_BUILD_X86_64_JIT",),
                ("OFF",),
            ),
            ("preset-device-x86", "kernarium-ios-device-x86_64", (), ("ON", "TRUE")),
            (
                "preset-device-x86-automation",
                "kernarium-ios-device-x86_64-automation",
                (),
                ("ON", "TRUE"),
            ),
            ("preset-simulator-x86", "kernarium-ios-simulator-x86_64", (), ("OFF", "FALSE")),
            (
                "preset-simulator-x86-automation",
                "kernarium-ios-simulator-x86_64-automation",
                (),
                ("OFF", "FALSE"),
            ),
        )
        for label, preset, extra, wanted in defaults:
            result, cached = configure(
                options.cmake,
                options.source,
                root,
                label,
                preset,
                *extra,
                *NO_PREFIXES,
            )
            accepted += 1
            if cached not in wanted or MISSING_PREFIX not in normalized(result.stdout):
                failures.append(
                    f"{label}: UML_BUILD_X86_64_JIT cached as {cached!r}, "
                    f"expected one of {wanted}:\n{result.stdout}"
                )

    # The comment on the x86_64 slice states the contract the rows above hold:
    # the device runtime runs the JIT beside the gadget engine, and only the
    # Simulator's runs the gadget engine alone.
    comment = re.sub(
        r"\s*#\s*",
        " ",
        (options.source / "CMakeLists.txt").read_text(encoding="utf-8"),
    )
    if "device and Simulator runtimes run the x86-64 gadget engine alone" in (comment):
        failures.append(
            "CMakeLists.txt still says the device and Simulator x86_64 "
            "runtimes run the gadget engine alone"
        )
    if "its Simulator runtime runs the x86-64 gadget engine alone" not in (comment):
        failures.append(
            "CMakeLists.txt does not say that only the Simulator's x86_64 "
            "runtime runs the gadget engine alone"
        )

    if failures:
        raise SystemExit("\n".join(failures))
    print(
        f"the x86-64 JIT configuration scope accepted {accepted} and "
        f"rejected {rejected} iOS runtime configurations"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
