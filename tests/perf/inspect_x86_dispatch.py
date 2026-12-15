#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Print digest-checked disassembly and imports for offline selector review."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import selectors
import shutil
import subprocess
import tempfile
import time


MAX_ELF_BYTES = 256 * 1024 * 1024


def address_range(value):
    try:
        first, last = (int(part, 16) for part in value.split(":"))
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected hex START:STOP") from error
    if not 0 <= first < last <= 1 << 64 or last - first > 65536:
        raise argparse.ArgumentTypeError("expected a nonempty range of at most 64 KiB")
    return first, last


def resolve_objdump(name):
    tool = Path(name)
    if tool.is_absolute():
        resolved = shutil.which(name)
    else:
        if os.sep in name:
            raise ValueError("objdump must be an absolute path or a tool name")
        cwd = Path.cwd()
        entries = [Path(entry) for entry in os.get_exec_path()]
        safe_path = os.pathsep.join(
            str(entry) for entry in entries if entry.is_absolute() and entry.resolve() != cwd
        )
        resolved = shutil.which(name, path=safe_path)
    if resolved is None:
        raise ValueError("no executable objdump on the absolute tool path")
    return Path(resolved).resolve()


def objdump(tool, elf, *arguments):
    command = [str(tool), *arguments, str(elf)]
    output = bytearray()
    limit = 4 * 1024 * 1024
    deadline = time.monotonic() + 30
    with subprocess.Popen(
        command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT
    ) as child:
        try:
            with selectors.DefaultSelector() as ready:
                ready.register(child.stdout, selectors.EVENT_READ)
                while True:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0 or not ready.select(remaining):
                        raise subprocess.TimeoutExpired(command, 30)
                    chunk = os.read(child.stdout.fileno(), 65536)
                    if not chunk:
                        break
                    if len(output) + len(chunk) > limit:
                        raise ValueError("objdump output exceeds 4 MiB")
                    output.extend(chunk)
            code = child.wait(timeout=max(0, deadline - time.monotonic()))
            if code:
                raise subprocess.CalledProcessError(code, command)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=5)
    return output.decode("utf-8")


def snapshot_elf(source_path, snapshot, expected_sha256):
    with source_path.open("rb") as source:
        if os.fstat(source.fileno()).st_size > MAX_ELF_BYTES:
            raise ValueError("ELF exceeds 256 MiB")
        header = source.read(64)
        if header[:7] != b"\x7fELF\x02\x01\x01" or header[18:20] != b"\x3e\x00":
            raise ValueError("expected a little-endian x86-64 ELF")
        digest = hashlib.sha256(header)
        size = len(header)
        with snapshot.open("xb") as copy:
            copy.write(header)
            for block in iter(lambda: source.read(1024 * 1024), b""):
                size += len(block)
                if size > MAX_ELF_BYTES:
                    raise ValueError("ELF exceeds 256 MiB")
                digest.update(block)
                copy.write(block)
    if digest.hexdigest() != expected_sha256.lower():
        raise ValueError("ELF digest mismatch")
    return digest.hexdigest()


def inspect_snapshot(arguments, tool, snapshot, digest):
    print(f"{arguments.elf.name} sha256 {digest}")

    if arguments.imports:
        symbols = objdump(tool, snapshot, "--dynamic-syms")
        for name in arguments.imports:
            matches = [
                row
                for row in symbols.splitlines()
                if "*UND*" in row.split() and row.split()[-1] == name
            ]
            if not matches:
                raise ValueError(f"no undefined dynamic symbol {name}")
            for row in matches:
                print(row)

    for start, stop in arguments.range:
        output = objdump(
            tool,
            snapshot,
            "--disassemble",
            "--x86-asm-syntax=intel",
            f"--start-address={start:#x}",
            f"--stop-address={stop:#x}",
        )
        instructions = [
            line.strip() for line in output.splitlines() if re.match(r"^\s*[0-9a-fA-F]+:\s", line)
        ]
        if not instructions:
            raise ValueError(f"no instructions in {start:#x}:{stop:#x}")
        print(f"[{start:#x}, {stop:#x})")
        print("\n".join(instructions))


def inspect(arguments):
    tool = resolve_objdump(arguments.objdump)
    with tempfile.TemporaryDirectory(prefix="uml-x86-dispatch-") as directory:
        snapshot = Path(directory).resolve() / "input.elf"
        digest = snapshot_elf(arguments.elf, snapshot, arguments.sha256)
        inspect_snapshot(arguments, tool, snapshot, digest)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--sha256", required=True, help="expected ELF SHA-256")
    parser.add_argument("--objdump", default="llvm-objdump")
    parser.add_argument("--range", action="append", type=address_range, default=[])
    parser.add_argument("--import", action="append", dest="imports", default=[])
    arguments = parser.parse_args()
    if not arguments.range and not arguments.imports:
        parser.error("request at least one disassembly range or import")
    try:
        inspect(arguments)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f"dispatch inspection: {error}\n")


if __name__ == "__main__":
    main()
