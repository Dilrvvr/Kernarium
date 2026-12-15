#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that a product carries the x86-64 gadget engine, or that it does not.

Only the iOS x86_64 runtime runs x86-64 userspace on iOS. Every other Mach-O
binary and static archive of an iOS product, among them the arm64 Linux and
Android runtimes, must name none of the engine's code: the gadget routines and
the C++ engine, Berkeley SoftFloat, which only the engine links, and FEX's
numeric library. The default is that absence: any symbol of the engine, defined or only
referenced, fails. --present asks for the engine instead, so a runtime built
from the wrong configuration fails its packaging: every binary must define the
gadget engine's entry point (uml_x86_64_gadget_enter) in executable code, which
SoftFloat, the C++ engine's names, a gadget's data table, another routine or a
reference that nothing defines cannot stand in for.

--x86-64-runtime takes the XCFramework of the x86_64 runtime and asks for the
engine in the runtime executable of each slice and in its dSYM alone: every
other binary of it, a helper or a nested framework, is held to the default
absence. --x86-64-application does the same for an application bundle that
embeds the runtime. The runtime executable is the one the loader opens: the
file that the Info.plist of the framework (the one KRuntime_X86_64_*_4K
framework of an application, and no Helper beside it) names as its
CFBundleExecutable, which must be an arm64 dynamic library of the platform of
its slice. Each architecture of a universal file (32- or 64-bit file offsets)
is read alone: the engine named in any of them fails the absence, and the entry
point is asked of every one that is accepted.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import re
import subprocess
import sys
from pathlib import Path

import ios_runtime_framework as runtime  # noqa: E402


# Mach-O magics of both byte orders, thin and universal (32- and 64-bit file
# offsets), and the ar magic.
MAGICS = (
    bytes.fromhex("feedfacf"),
    bytes.fromhex("cffaedfe"),
    bytes.fromhex("feedface"),
    bytes.fromhex("cefaedfe"),
    bytes.fromhex("cafebabe"),
    bytes.fromhex("bebafeca"),
    bytes.fromhex("cafebabf"),
    bytes.fromhex("bfbafeca"),
    b"!<arch>\n",
)
NM_TIMEOUT_SECONDS = 300
# The engine's own names: the gadgets and their C interface (uml_x86_64_*),
# the C++ engine (uml::cpu::x86_64) and the numeric libraries it links. Only a
# symbol that starts a name counts, so the debug map's source paths, which
# name darwin/cpu/x86_64/, do not.
ENGINE = re.compile(
    r"^_(uml_x86_64_|_ZN3uml3cpu6x86_64|softfloat_|extF80_|f128_|"
    r"_ZN7FEXCore13cephes_128bit)"
)
# The gadget engine's entry points, which only the engine defines, and nm's
# type letters of a symbol defined in a text section (T external, t local).
GADGET = re.compile(r"^_uml_x86_64_gadget_enter(_16|_32|_64)?$")
IN_TEXT = "Tt"
# nm's header of the symbols of one architecture of a universal file.
ARCHITECTURE = re.compile(r"\(for architecture ([^)]+)\):\s*$")


def binaries(root: Path) -> list[Path]:
    candidates = [root] if root.is_file() else sorted(root.rglob("*"))
    found = []
    for path in candidates:
        if path.is_symlink() or not path.is_file():
            continue
        with path.open("rb") as handle:
            head = handle.read(8)
        if any(head.startswith(magic) for magic in MAGICS):
            found.append(path)
    return found


def dsym_of(entry: Path, name: str) -> Path:
    return entry / "dSYMs" / f"{name}.framework.dSYM" / "Contents" / "Resources" / "DWARF" / name


def runtime_principals(
    root: Path,
) -> tuple[set[Path], dict[Path, int], list[str]]:
    """The binaries of the XCFramework ROOT that must carry the engine: the
    runtime executable that the framework of each slice declares
    (CFBundleExecutable, as the loader opens it) and the slice's dSYM; the
    platform each executable must be loadable on; and a failure for a slice
    that has no executable."""
    name = root.name.removesuffix(".xcframework")
    principals: set[Path] = set()
    loadable: dict[Path, int] = {}
    failures = []
    if not root.is_dir():
        return principals, loadable, [f"{root}: is not an XCFramework directory"]
    for entry in sorted(root.iterdir()):
        if entry.is_symlink() or not entry.is_dir():
            continue
        framework = entry / f"{name}.framework"
        principal = framework / name
        if not framework.is_dir():
            failures.append(f"{entry}: holds no runtime executable {name}.framework/{name}")
        else:
            declared, why = runtime.declared_executable(framework)
            if declared is None:
                failures.append(why)
            else:
                principal = declared
                if not principal.is_file():
                    failures.append(
                        f"{entry}: holds no runtime executable {principal.relative_to(entry)}"
                    )
                platform = (
                    runtime.PLATFORM_IOS_SIMULATOR
                    if "simulator" in entry.name
                    else runtime.PLATFORM_IOS
                )
                loadable[principal] = platform
        principals.update((principal, dsym_of(entry, name)))
    return principals, loadable, failures


def application_principals(
    root: Path,
) -> tuple[set[Path], dict[Path, int], list[str]]:
    """The binary of the application ROOT that must carry the engine: the
    executable that the loader opens in the one framework it takes for the
    x86_64 runtime, which is not a Helper framework beside it."""
    frameworks = root / "Frameworks"
    runtimes = (
        runtime.loader_frameworks(frameworks)
        if frameworks.is_dir() and not frameworks.is_symlink()
        else []
    )
    if len(runtimes) != 1 or runtimes[0].is_symlink():
        return (
            set(),
            {},
            [
                f"{root}: holds {len(runtimes)} frameworks named "
                f"{runtime.APPLICATION_RUNTIME}, expected one"
            ],
        )
    principal, why = runtime.declared_executable(runtimes[0])
    if principal is None:
        return set(), {}, [why]
    if not principal.is_file():
        return set(), {}, [f"{runtimes[0]}: holds no runtime executable {principal.name}"]
    return {principal}, {principal: runtime.PLATFORM_IOS}, []


def engine_listing(path: Path, nm: list[str]) -> tuple[dict[str, tuple[list[str], list[str]]], str]:
    """For each architecture of PATH, keyed by the architecture's name (empty
    for a file of one), the engine's symbols in it and the gadget entry points
    it defines in text; and nm's complaint when it failed."""
    listed = subprocess.run(
        [*nm, "--arch=all", "-a", "-P", str(path)],
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
        timeout=NM_TIMEOUT_SECONDS,
    )
    if listed.returncode != 0:
        return {}, listed.stderr.strip() or "nm failed"
    groups: dict[str, list[list[str]]] = {"": []}
    arch = ""
    for line in listed.stdout.splitlines():
        header = ARCHITECTURE.search(line)
        if header:
            arch = header.group(1)
            groups.setdefault(arch, [])
            continue
        row = line.split()
        if row:
            groups[arch].append(row)
    if len(groups) > 1 and not groups[""]:
        del groups[""]
    # Every architecture of a universal file is looked at: a listing that
    # names fewer than the file holds would let one go by unread.
    expected = runtime.architecture_count(path)
    if expected is not None and len(groups) != expected:
        return {}, (f"nm listed {len(groups)} of the {expected} architectures")
    return {
        arch: (
            [row[0] for row in rows if ENGINE.match(row[0])],
            [row[0] for row in rows if GADGET.match(row[0]) and len(row) > 1 and row[1] in IN_TEXT],
        )
        for arch, rows in groups.items()
    }, ""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--nm",
        default="xcrun nm",
        help="nm command that lists Mach-O files and archives",
    )
    scopes = parser.add_mutually_exclusive_group()
    scopes.add_argument(
        "--present",
        action="store_true",
        help="require the engine in every binary instead of its absence",
    )
    scopes.add_argument(
        "--x86-64-runtime",
        action="store_true",
        help="require the engine in the runtime executable of each slice of "
        "each path, the x86_64 runtime's XCFramework, and in its dSYM, and "
        "its absence from every other binary of it",
    )
    scopes.add_argument(
        "--x86-64-application",
        action="store_true",
        help="require the engine in the x86_64 runtime executable that each "
        "path, an application, embeds, and its absence from every other "
        "binary of it",
    )
    parser.add_argument("paths", nargs="+", type=Path)
    arguments = parser.parse_args()

    nm = arguments.nm.split()
    checked = 0
    failures = []
    for root in arguments.paths:
        if not root.exists():
            failures.append(f"{root}: does not exist")
            continue
        principals: set[Path] = set()
        loadable: dict[Path, int] = {}
        if arguments.x86_64_runtime:
            principals, loadable, missing = runtime_principals(root)
            failures.extend(missing)
        elif arguments.x86_64_application:
            principals, loadable, missing = application_principals(root)
            failures.extend(missing)
        found = binaries(root)
        if not found:
            failures.append(f"{root}: holds no Mach-O binary or archive")
        for path in found:
            checked += 1
            required = arguments.present or path in principals
            groups, complaint = engine_listing(path, nm)
            if complaint:
                failures.append(f"{path}: nm failed: {complaint}")
                continue
            # Each architecture of a universal file stands alone: the engine
            # in one is the engine in the file, and the entry point is asked
            # of every one that is accepted.
            for arch, (symbols, defined) in groups.items():
                where = f"{path} ({arch})" if arch else f"{path}"
                if symbols and not required:
                    failures.append(
                        f"{where}: names {len(symbols)} x86-64 engine symbol(s), first {symbols[0]}"
                    )
                elif required and not defined:
                    failures.append(
                        f"{where}: defines no x86-64 gadget entry point "
                        f"({len(symbols)} engine symbol(s) named)"
                    )
        # A runtime executable that the scan did not read (an empty file, a
        # link, contents it does not recognize) is not a clean one, nor is
        # one the loader could not load.
        for path in sorted(principals):
            if not path.is_file():
                continue
            if path not in found:
                failures.append(f"{path}: is not a binary the check reads")
            elif path in loadable:
                failures.extend(runtime.dylib_problems(path, loadable[path]))
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    if arguments.present:
        what = "carry the x86-64 engine"
    elif arguments.x86_64_runtime or arguments.x86_64_application:
        what = "carry the x86-64 engine in the runtime alone"
    else:
        what = "carry no x86-64 engine"
    print(f"{checked} binaries {what}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
