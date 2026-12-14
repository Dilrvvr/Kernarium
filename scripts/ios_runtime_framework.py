# SPDX-License-Identifier: GPL-2.0-or-later
"""What the iOS packaging checks share about the runtime frameworks: the kernel
a runtime carries, and the x86_64 runtime framework.

The x86_64 runtime is the one framework that may carry the x86-64 JIT and the
gadget engine, so both checks hold that framework's executable to a different
rule from every other binary. They choose it as the loader does
(GuestHost/Sources/KernariumRuntimeLoader.mm): the embedded framework whose
name starts KRuntime_X86_64_ and ends _4K.framework, which is exactly one (a
`..._4K_Helper.framework` beside it is another framework), and the file
`CFBundleExecutable` of its Info.plist names, which is what dlopen is given.
That file must be a dynamic library the loader can load: Mach-O arm64 of the
dylib file type, for the platform of the product it is in, in every
architecture of a universal file.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import plistlib
import re  # noqa: E402
import struct
from pathlib import Path
from xml.parsers.expat import ExpatError

LOADER_PREFIX = "KRuntime_X86_64_"
LOADER_SUFFIX = "_4K.framework"
# The glob that says the loader's rule, for messages.
APPLICATION_RUNTIME = f"{LOADER_PREFIX}*{LOADER_SUFFIX}"
KERNEL_RELEASE_KEY = "KernariumKernelRelease"
# The section of a runtime that carries its kernel.
ELF_SECTION = ("__TEXT", "__uml_elf")

PLATFORM_IOS = 2
PLATFORM_IOS_SIMULATOR = 7
PLATFORM_NAMES = {PLATFORM_IOS: "iOS", PLATFORM_IOS_SIMULATOR: "the iOS Simulator"}

CPU_TYPE_ARM64 = 0x0100000C
MH_DYLIB = 6
LC_BUILD_VERSION = 0x32
LC_VERSION_MIN_IPHONEOS = 0x25
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
MACH_MAGIC_64 = bytes.fromhex("cffaedfe")
# More load commands than this are not a runtime's.
MAX_LOAD_COMMANDS_BYTES = 1 << 20


def loader_frameworks(frameworks: Path) -> list[Path]:
    """The frameworks of the directory FRAMEWORKS that the loader takes for the
    x86_64 runtime, by name alone, as it does."""
    return sorted(
        entry
        for entry in frameworks.iterdir()
        if entry.name.startswith(LOADER_PREFIX) and entry.name.endswith(LOADER_SUFFIX)
    )


def recorded_kernel_release(framework: Path) -> str | None:
    """The release of the kernel FRAMEWORK carries, as its Info.plist records it
    for the applications (Kernarium/Runtime/Info.plist.in), or None."""
    try:
        recorded = plistlib.loads((framework / "Info.plist").read_bytes()).get(KERNEL_RELEASE_KEY)
    except (OSError, ValueError, ExpatError, AttributeError):
        return None
    return recorded if isinstance(recorded, str) and recorded else None


def declared_executable(framework: Path) -> tuple[Path | None, str]:
    """The file the loader gives dlopen for FRAMEWORK, which the CFBundleExecutable
    of its Info.plist names, and what is wrong when there is none."""
    info = framework / "Info.plist"
    try:
        declared = plistlib.loads(info.read_bytes()).get("CFBundleExecutable")
    except (OSError, ValueError, ExpatError, AttributeError):
        return None, f"{framework}: has no readable Info.plist"
    if not isinstance(declared, str) or not declared or "/" in declared or declared in (".", ".."):
        return None, (
            f"{framework}: its Info.plist declares no CFBundleExecutable the loader can open"
        )
    return framework / declared, ""


class MachOError(ValueError):
    """A Mach-O file that is cut short or lists a load command that is."""


def thin_offset(data):
    if len(data) < 8:
        return None
    if struct.unpack_from(">I", data, 0)[0] == 0xCAFEBABE:
        count = min(struct.unpack_from(">I", data, 4)[0], 16)
        if len(data) < 8 + 20 * count:
            raise MachOError("the fat header is cut short")
        for index in range(count):
            cpu, _, offset, _, _ = struct.unpack_from(">IIIII", data, 8 + 20 * index)
            if cpu == 0x0100000C:
                return offset
        return None
    return 0 if struct.unpack_from("<I", data, 0)[0] == 0xFEEDFACF else None


def macho_section(path, wanted):
    """The bytes of one section of an arm64 Mach-O file, or None (a file that
    is not one, or is cut short, has no such section)."""
    data = path.read_bytes()
    try:
        base = thin_offset(data[:4096])
        if base is None:
            return None
        count = struct.unpack_from("<I", data, base + 16)[0]
        position = base + 32
        for _ in range(count):
            command, size = struct.unpack_from("<II", data, position)
            if command == 0x19:  # LC_SEGMENT_64
                sections = struct.unpack_from("<I", data, position + 64)[0]
                entry = position + 72
                for _ in range(sections):
                    name = data[entry : entry + 16].rstrip(b"\0").decode("ascii", "replace")
                    segment = data[entry + 16 : entry + 32].rstrip(b"\0").decode("ascii", "replace")
                    length, offset = struct.unpack_from("<QI", data, entry + 40)
                    if (segment, name) == wanted:
                        return data[base + offset : base + offset + length]
                    entry += 80
            position += size
    except (MachOError, struct.error):
        return None
    return None


def kernel_banner_releases(image):
    return sorted(
        {
            match.group(1).decode("ascii")
            for match in re.finditer(rb"Linux version ([0-9][0-9A-Za-z._+~-]*) \(", image)
        }
    )


def _slices(handle) -> tuple[list[tuple[int, int]], str]:
    """The (offset, size) of each architecture of the Mach-O file HANDLE, or
    why it is not one the loader can take."""
    handle.seek(0, 2)
    end = handle.tell()
    handle.seek(0)
    head = handle.read(8)
    if len(head) < 8:
        return [], "is not a Mach-O file"
    if head[:4] == MACH_MAGIC_64:
        return [(0, end)], ""
    magic, count = struct.unpack(">II", head)
    if magic not in (FAT_MAGIC, FAT_MAGIC_64):
        if head.startswith(b"!<arch>"):
            return [], "is a static archive"
        return [], "is not a Mach-O file"
    if count == 0 or count > 16:
        return [], "is a universal file of no sensible architecture count"
    size = 32 if magic == FAT_MAGIC_64 else 20
    found = []
    for index in range(count):
        handle.seek(8 + index * size)
        entry = handle.read(size)
        if len(entry) < size:
            return [], "is a truncated universal file"
        if magic == FAT_MAGIC_64:
            _, _, offset, length, _, _ = struct.unpack(">iiQQII", entry)
        else:
            _, _, offset, length, _ = struct.unpack(">iiIII", entry)
        found.append((offset, length))
    return found, ""


def _platform(commands: bytes, count: int) -> int | None:
    """The platform the load commands name, or None."""
    offset = 0
    for _ in range(count):
        if offset + 8 > len(commands):
            return None
        command, size = struct.unpack_from("<II", commands, offset)
        if size < 8 or offset + size > len(commands):
            return None
        if command == LC_BUILD_VERSION and size >= 12:
            return struct.unpack_from("<I", commands, offset + 8)[0]
        if command == LC_VERSION_MIN_IPHONEOS:
            return PLATFORM_IOS
        offset += size
    return None


def architecture_count(path: Path) -> int | None:
    """How many architectures the Mach-O file PATH holds (one for a thin file),
    or None for anything else, a static archive among it."""
    try:
        with path.open("rb") as handle:
            slices, why = _slices(handle)
    except OSError:
        return None
    return None if why else len(slices)


def dylib_problems(path: Path, platform: int) -> list[str]:
    """Why PATH is not a dynamic library that the loader can load on PLATFORM
    (arm64, the dylib file type, that platform), in every architecture of it;
    empty for one that is."""
    try:
        with path.open("rb") as handle:
            slices, why = _slices(handle)
            if why:
                return [f"{path}: {why}, not a dynamic library the loader loads"]
            problems = []
            for index, (offset, length) in enumerate(slices):
                label = f"{path}" if len(slices) == 1 else f"{path} (slice {index})"
                handle.seek(offset)
                header = handle.read(32)
                if len(header) < 32 or header[:4] != MACH_MAGIC_64:
                    problems.append(f"{label}: is not a 64-bit Mach-O file")
                    continue
                _, cpu, _, filetype, count, size, _, _ = struct.unpack("<IiiIIIII", header)
                if cpu != CPU_TYPE_ARM64:
                    problems.append(f"{label}: is not arm64 code")
                    continue
                if filetype != MH_DYLIB:
                    problems.append(
                        f"{label}: is Mach-O file type {filetype}, not a dynamic library"
                    )
                    continue
                if size > MAX_LOAD_COMMANDS_BYTES or 32 + size > length:
                    problems.append(f"{label}: has unreadable load commands")
                    continue
                found = _platform(handle.read(size), count)
                if found != platform:
                    named = PLATFORM_NAMES.get(
                        found, "no platform" if found is None else f"platform {found}"
                    )
                    problems.append(
                        f"{label}: is built for {named}, not {PLATFORM_NAMES[platform]}"
                    )
            return problems
    except OSError as error:
        return [f"{path}: cannot be read: {error}"]
