#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that the iOS FEXCore check finds FEXCore however it is packaged, and
accepts it in the iOS device x86_64 runtime alone."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


TIMEOUT_SECONDS = 120
CLEAN = "int kernarium_fixture(int value) { return value + 1; }\n"
PLANTED = (
    "namespace FEXCore { int Embedded(int value) { return value * 3; } }\n"
    "int kernarium_fixture(int value) { return FEXCore::Embedded(value); }\n"
)
# The x86-64 gadget engine links FEX's numeric library, which lives in a
# namespace of FEXCore's name. It is not the JIT, and only it may be allowed.
NUMERICS = (
    "namespace FEXCore::cephes_128bit {\n"
    "int Kernel(int value) { return value * 2; }\n"
    "namespace { int Helper(int value) { return value + 7; } }\n"
    "int Apply(int value) { return Helper(Kernel(value)); }\n"
    "}\n"
    "int kernarium_fixture(int value) {\n"
    "  return FEXCore::cephes_128bit::Apply(value);\n"
    "}\n"
)
# A FEXCore namespace that only has the numeric library's name inside it, and
# one whose name only begins with it, are the JIT's, not the library's.
NESTED = (
    "namespace FEXCore::Backend::cephes_128bit {\n"
    "int Kernel(int value) { return value * 5; }\n"
    "}\n"
    "int kernarium_fixture(int value) {\n"
    "  return FEXCore::Backend::cephes_128bit::Kernel(value);\n"
    "}\n"
)
PREFIXED = (
    "namespace FEXCore::cephes_128bit_jit {\n"
    "int Kernel(int value) { return value * 7; }\n"
    "}\n"
    "int kernarium_fixture(int value) {\n"
    "  return FEXCore::cephes_128bit_jit::Kernel(value);\n"
    "}\n"
)
# FEXCore names its code mappings; the name outlives a stripped symbol table.
STRIPPED = 'extern "C" const char *kernarium_name() { return "FEXMemJIT"; }\n'
# The x86-64 JIT creates its FEXCore contexts through one factory, which the
# device runtime defines when it links FEXCore.
JIT_DECLARATION = (
    "namespace FEXCore { struct HostFeatures { int value; };\n"
    "namespace Context { struct Context {\n"
    "  static int CreateNewContext(const HostFeatures &features);\n"
    "}; } }\n"
)
# libFEXCore alone: the factory defined, called by nothing of ours.
JIT_FACTORY_ONLY = (
    JIT_DECLARATION + "int FEXCore::Context::Context::CreateNewContext("
    "const FEXCore::HostFeatures &features) { return features.value * 11; }\n"
    "int kernarium_fixture(int value) {\n"
    "  FEXCore::HostFeatures features{value};\n"
    "  return FEXCore::Context::Context::CreateNewContext(features);\n"
    "}\n"
)
# The first-party JIT engine, whose constructor the runtime's seam always
# links, and no FEXCore.
ENGINE = (
    "namespace uml::cpu::x86_64::jit {\n"
    "struct FexEngine { explicit FexEngine(int capabilities); int value; };\n"
    "FexEngine::FexEngine(int capabilities) : value(capabilities * 3) {}\n"
    "}\n"
    "int kernarium_fixture(int value) {\n"
    "  return uml::cpu::x86_64::jit::FexEngine(value).value;\n"
    "}\n"
)
# The same name in other namespaces is not the engine.
ENGINE_ELSEWHERE = (
    "namespace uml::cpu::x86_64 {\n"
    "struct FexEngine { explicit FexEngine(int capabilities); int value; };\n"
    "FexEngine::FexEngine(int capabilities) : value(capabilities * 5) {}\n"
    "}\n"
    "int kernarium_fixture(int value) {\n"
    "  return uml::cpu::x86_64::FexEngine(value).value;\n"
    "}\n"
)
# The JIT: the engine and the FEXCore it creates its contexts through.
JIT = (
    JIT_DECLARATION + "int FEXCore::Context::Context::CreateNewContext("
    "const FEXCore::HostFeatures &features) { return features.value * 11; }\n"
    "namespace uml::cpu::x86_64::jit {\n"
    "struct FexEngine { explicit FexEngine(int capabilities); int value; };\n"
    "FexEngine::FexEngine(int capabilities) : value(capabilities * 3) {}\n"
    "}\n"
    "int kernarium_fixture(int value) {\n"
    "  FEXCore::HostFeatures features{value};\n"
    "  return FEXCore::Context::Context::CreateNewContext(features)\n"
    "      + uml::cpu::x86_64::jit::FexEngine(value).value;\n"
    "}\n"
)
# A reference that nothing defines does not carry the JIT.
JIT_REFERENCED = (
    JIT_DECLARATION + "int kernarium_fixture(int value) {\n"
    "  FEXCore::HostFeatures features{value};\n"
    "  return FEXCore::Context::Context::CreateNewContext(features);\n"
    "}\n"
)
# Neither does the same factory name in another namespace, or another name in
# the factory's.
JIT_ELSEWHERE = (
    "namespace FEXCore { struct HostFeatures { int value; };\n"
    "namespace Backend { namespace Context { struct Context {\n"
    "  static int CreateNewContext(const HostFeatures &features);\n"
    "}; } } }\n"
    "int FEXCore::Backend::Context::Context::CreateNewContext("
    "const FEXCore::HostFeatures &features) { return features.value * 13; }\n"
    "int kernarium_fixture(int value) {\n"
    "  FEXCore::HostFeatures features{value};\n"
    "  return FEXCore::Backend::Context::Context::CreateNewContext(features);\n"
    "}\n"
)
JIT_RENAMED = (
    "namespace FEXCore { struct HostFeatures { int value; };\n"
    "namespace Context { struct Context {\n"
    "  static int CreateNewContextForTests(const HostFeatures &features);\n"
    "}; } }\n"
    "int FEXCore::Context::Context::CreateNewContextForTests("
    "const FEXCore::HostFeatures &features) { return features.value * 17; }\n"
    "int kernarium_fixture(int value) {\n"
    "  FEXCore::HostFeatures features{value};\n"
    "  return FEXCore::Context::Context::CreateNewContextForTests(features);\n"
    "}\n"
)


def run(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        check=False,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=TIMEOUT_SECONDS,
    )


def compile_object(root: Path, name: str, source: str, arch: str = "arm64", *flags: str) -> Path:
    source_path = root / f"{name}.cpp"
    source_path.write_text(source, encoding="utf-8")
    output = root / f"{name}.o"
    built = run(
        [
            "xcrun",
            "--sdk",
            "iphoneos",
            "clang++",
            "-std=c++20",
            "-target",
            f"{arch}-apple-ios26.0",
            *flags,
            "-c",
            str(source_path),
            "-o",
            str(output),
        ]
    )
    if built.returncode != 0:
        raise SystemExit(f"could not compile {name}:\n{built.stdout}")
    return output


def universal(output: Path, *objects: Path, fat64: bool = False) -> Path:
    """A universal file of the given objects, one architecture each."""
    built = run(
        [
            "xcrun",
            "lipo",
            "-create",
            *(["-fat64"] if fat64 else []),
            *map(str, objects),
            "-output",
            str(output),
        ]
    )
    if built.returncode != 0:
        raise SystemExit(f"could not make {output.name}:\n{built.stdout}")
    return output


_DYLIBS: dict[tuple[Path, bool], Path] = {}


def dylib_of(binary: Path, simulator: bool) -> Path:
    """The dynamic library built from the source of the object BINARY, for the
    device or the Simulator, as a runtime executable is one (the loader opens a
    dynamic library). Anything that is not such an object is returned as it is."""
    source = binary.with_suffix(".cpp")
    if binary.suffix != ".o" or not source.exists():
        return binary
    key = (binary, simulator)
    if key not in _DYLIBS:
        output = binary.with_name(f"{binary.stem}-{'sim' if simulator else 'dev'}.dylib")
        sdk, target = (
            ("iphonesimulator", "arm64-apple-ios26.0-simulator")
            if simulator
            else ("iphoneos", "arm64-apple-ios26.0")
        )
        built = run(
            [
                "xcrun",
                "--sdk",
                sdk,
                "clang++",
                "-std=c++20",
                "-target",
                target,
                "-dynamiclib",
                "-Wl,-undefined,dynamic_lookup",
                str(source),
                "-o",
                str(output),
            ]
        )
        if built.returncode != 0:
            raise SystemExit(f"could not link {output.name}:\n{built.stdout}")
        _DYLIBS[key] = output
    return _DYLIBS[key]


def write_info(framework: Path, executable: str | None) -> None:
    """The framework's Info.plist, which declares its executable (none when
    EXECUTABLE is None)."""
    info = {} if executable is None else {"CFBundleExecutable": executable}
    with (framework / "Info.plist").open("wb") as handle:
        plistlib.dump(info, handle)


def app_with(root: Path, name: str, **members: Path) -> Path:
    """An application directory holding a clean binary and the given files."""
    directory = root / f"{name}.app"
    directory.mkdir()
    (directory / "Info.plist").write_text("", encoding="utf-8")
    for member, source in members.items():
        shutil.copyfile(source, directory / member)
    return directory


def xcframework(
    root: Path,
    name: str,
    slices: dict[str, Path],
    beside: dict[str, Path] | None = None,
    declared: str | None = "",
) -> Path:
    """An XCFramework named NAME whose slices hold the given binaries (as
    dynamic libraries) as the runtime executable NAME.framework/NAME, and
    BESIDE, binaries at other paths below the XCFramework. Each framework
    declares NAME as its executable, or DECLARED (None for none)."""
    bundle = root / f"{name}.xcframework"
    for slice_name, binary in slices.items():
        framework = bundle / slice_name / f"{name}.framework"
        framework.mkdir(parents=True)
        shutil.copyfile(dylib_of(binary, "simulator" in slice_name), framework / name)
        write_info(framework, name if declared == "" else declared)
    for relative, binary in (beside or {}).items():
        destination = bundle / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(binary, destination)
    bundle.mkdir(exist_ok=True)
    (bundle / "Info.plist").write_text("", encoding="utf-8")
    return bundle


def dsym(name: str) -> str:
    """Where a slice keeps the dSYM of the runtime executable NAME."""
    return f"dSYMs/{name}.framework.dSYM/Contents/Resources/DWARF/{name}"


def invocations(script: Path) -> list[tuple[str, str]]:
    """Each call of the checker in a shell script: the branch of the
    packager's per-framework loop it is in (runtime for the x86_64 runtime's,
    other for every other framework's, none outside it), and its arguments."""
    text = script.read_text(encoding="utf-8").replace("\\\n", " ")
    branch = "none"
    found = []
    for line in text.splitlines():
        if line.lstrip().startswith("#"):
            continue
        if '"$packaged_name" = "$RUNTIME_X86_64_4K"' in line:
            branch = "runtime"
        elif branch == "runtime" and line.strip() == "else":
            branch = "other"
        elif branch == "other" and line.strip() == "fi":
            branch = "none"
        _, marker, after = line.partition("check-no-fexcore.py")
        if marker:
            found.append((branch, after.lstrip('"').strip()))
    return found


def caller_failures(repository: Path) -> list[str]:
    """Only the packager's x86_64 runtime branch may ask for the JIT; every
    other call, in the packager, the XCFramework build and the Kernarium run,
    is the default absence."""
    failures = []
    packager = repository / "Kernarium/scripts/package-ios-frameworks.sh"
    calls = invocations(packager)
    runtime = [args for branch, args in calls if branch == "runtime"]
    other = [args for branch, args in calls if branch == "other"]
    if len(calls) != 2 or len(runtime) != 1 or len(other) != 1:
        failures.append(
            f"{packager.name}: expected one call for the x86_64 runtime and "
            f"one for every other framework, found {calls}"
        )
    elif not runtime[0].startswith("--x86-64-runtime ") or other[0].startswith("--"):
        failures.append(
            f"{packager.name}: the x86_64 runtime must be held to "
            f"--x86-64-runtime and every other framework to the default, "
            f"found {calls}"
        )
    for name in (
        "scripts/build-xcframework.sh",
        "Kernarium/scripts/run-ios-mac.sh",
    ):
        calls = invocations(repository / name)
        if len(calls) != 1 or calls[0][1].startswith("--"):
            failures.append(f"{name}: expected one default call, found {calls}")
    return failures


# What each application's archive phase may ask of the check: the Deckarium
# application embeds the x86_64 runtime and is held to it, and every other
# application is held to the default absence.
PHASE_CALL = re.compile(r'check-no-fexcore\.py\\"\s+((?:--[a-z0-9-]+\s+)*)\\"\$TARGET_BUILD_DIR')
APPLICATION_PHASES = {
    "Deckarium/Deckarium.xcodeproj/project.xcproj": "--x86-64-application",
    "Andarium/Andarium.xcodeproj/project.xcproj": "",
    "Kernarium/Kernarium.xcodeproj/project.pbxproj": "",
}


def phase_failures(repository: Path) -> list[str]:
    """Each application's archive phase calls the check once, as its products
    allow: no FEXCore in the Kernarium and Andarium applications, the JIT in
    the Deckarium runtime alone."""
    failures = []
    for name, expected in APPLICATION_PHASES.items():
        if not (repository / name).exists():
            continue  # Deckarium is its own repository, checked out at Deckarium/
        text = (repository / name).read_text(encoding="utf-8")
        calls = [match.group(1).strip() for match in PHASE_CALL.finditer(text)]
        if calls != [expected]:
            failures.append(
                f"{name}: expected one archive call of the check with {expected!r}, found {calls}"
            )
    return failures


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--checker", type=Path, required=True)
    options = parser.parse_args()

    failures = []
    with tempfile.TemporaryDirectory(prefix="uml-no-fexcore-") as directory:
        root = Path(directory)
        clean = compile_object(root, "clean", CLEAN)
        planted = compile_object(root, "planted", PLANTED)
        stripped = compile_object(root, "stripped", STRIPPED)
        numerics = compile_object(root, "numerics", NUMERICS)
        nested = compile_object(root, "nested", NESTED)
        prefixed = compile_object(root, "prefixed", PREFIXED)
        jit = compile_object(root, "jit", JIT)
        jit_factory_only = compile_object(root, "jit-factory-only", JIT_FACTORY_ONLY)
        engine = compile_object(root, "engine", ENGINE)
        engine_elsewhere = compile_object(root, "engine-elsewhere", ENGINE_ELSEWHERE)
        jit_referenced = compile_object(root, "jit-referenced", JIT_REFERENCED)
        jit_elsewhere = compile_object(root, "jit-elsewhere", JIT_ELSEWHERE)
        jit_renamed = compile_object(root, "jit-renamed", JIT_RENAMED)
        stripped_copy = root / "stripped-nosyms.o"
        shutil.copyfile(stripped, stripped_copy)
        strip = run(["xcrun", "strip", "-x", str(stripped_copy)])
        if strip.returncode != 0:
            raise SystemExit(f"could not strip the fixture:\n{strip.stdout}")
        # The runtime executable the loader opens is a dynamic library; the
        # same JIT as an object file, and for the Simulator.
        jit_simulator = dylib_of(jit, True)
        raw_object = root / "jit.obj"
        shutil.copyfile(jit, raw_object)
        stripped_simulator = root / "stripped-sim-nosyms.dylib"
        shutil.copyfile(dylib_of(stripped, True), stripped_simulator)
        strip_library = run(["xcrun", "strip", "-x", str(stripped_simulator)])
        if strip_library.returncode != 0:
            raise SystemExit(f"could not strip the fixture:\n{strip_library.stdout}")
        archive = root / "libplanted.a"
        archived = run(
            [
                "xcrun",
                "libtool",
                "-static",
                "-o",
                str(archive),
                str(clean),
                str(planted),
            ]
        )
        if archived.returncode != 0:
            raise SystemExit(f"could not archive the fixture:\n{archived.stdout}")
        # A framework binary nested in an application bundle.
        bundle = root / "Fixture.app" / "Frameworks" / "Fixture.framework"
        bundle.mkdir(parents=True)
        shutil.copyfile(planted, bundle / "Fixture")
        (root / "Fixture.app" / "Info.plist").write_text("", encoding="utf-8")
        # The numeric library beside a real FEXCore member in one archive.
        mixed = root / "libmixed.a"
        mixed_built = run(
            [
                "xcrun",
                "libtool",
                "-static",
                "-o",
                str(mixed),
                str(numerics),
                str(planted),
            ]
        )
        if mixed_built.returncode != 0:
            raise SystemExit(f"could not archive the fixture:\n{mixed_built.stdout}")
        empty = root / "Empty.app"
        empty.mkdir()
        (empty / "Info.plist").write_text("", encoding="utf-8")
        # The JIT beside a clean member in one archive.
        jit_archive = root / "libjit.a"
        jit_archived = run(
            [
                "xcrun",
                "libtool",
                "-static",
                "-o",
                str(jit_archive),
                str(clean),
                str(jit),
            ]
        )
        if jit_archived.returncode != 0:
            raise SystemExit(f"could not archive the fixture:\n{jit_archived.stdout}")
        # FEXCore's factory beside an engine of another namespace.
        factory_elsewhere = root / "libfactory-elsewhere.a"
        factory_elsewhere_built = run(
            [
                "xcrun",
                "libtool",
                "-static",
                "-o",
                str(factory_elsewhere),
                str(jit_factory_only),
                str(engine_elsewhere),
            ]
        )
        if factory_elsewhere_built.returncode != 0:
            raise SystemExit(f"could not archive the fixture:\n{factory_elsewhere_built.stdout}")
        # The JIT beside FEXCore's allocation name, which it keeps.
        jit_named = root / "libjit-named.a"
        jit_named_built = run(
            [
                "xcrun",
                "libtool",
                "-static",
                "-o",
                str(jit_named),
                str(jit),
                str(stripped),
            ]
        )
        if jit_named_built.returncode != 0:
            raise SystemExit(f"could not archive the fixture:\n{jit_named_built.stdout}")
        # One architecture of a universal file carries what the other lacks.
        clean_e = compile_object(root, "clean-e", CLEAN, "arm64e")
        planted_e = compile_object(root, "planted-e", PLANTED, "arm64e")
        numerics_e = compile_object(root, "numerics-e", NUMERICS, "arm64e")
        jit_e = compile_object(root, "jit-e", JIT, "arm64e")
        clean_second = universal(root / "universal-second.o", clean, planted_e)
        clean_second64 = universal(root / "universal-second64.o", clean, planted_e, fat64=True)
        clean_both64 = universal(root / "universal-clean64.o", clean, clean_e, fat64=True)
        numerics_second = universal(root / "universal-numerics.o", numerics, planted_e)
        jit_both = universal(root / "universal-jit.o", jit, jit_e)
        jit_first = universal(root / "universal-jit-first.o", jit, clean_e)
        jit_second = universal(root / "universal-jit-second.o", clean, jit_e)
        # What a package can hold that the check does not read, or does not
        # follow: it must fail with its path, not be skipped.
        thin = root / "thin.a"
        thin.write_bytes(b"!<thin>\n")
        elf = root / "elf.o"
        elf.write_bytes(b"\x7fELF\x02\x01\x01\x00" + bytes(56))
        bitcode = compile_object(root, "bitcode", PLANTED, "arm64", "-flto")
        unreadable = {
            "thin": app_with(root, "thin", **{"Thin.a": thin, "Clean": clean}),
            "elf": app_with(root, "elf", **{"Elf.o": elf, "Clean": clean}),
            "bitcode": app_with(root, "bitcode", **{"Bitcode.o": bitcode, "Clean": clean}),
            "universal64": app_with(
                root, "universal64", **{"Fat64": clean_second64, "Clean": clean}
            ),
            "universal64-clean": app_with(
                root,
                "universal64-clean",
                **{"Fat64": clean_both64, "Clean": clean},
            ),
            "link": app_with(root, "link", Clean=clean),
            "link-directory": app_with(root, "link-directory", Clean=clean),
            "link-text": app_with(root, "link-text", Clean=clean),
        }
        (unreadable["link"] / "Link").symlink_to(planted)
        (unreadable["link-directory"] / "Frameworks").symlink_to(unreadable["thin"])
        (unreadable["link-text"] / "Notes").symlink_to(unreadable["link-text"] / "Info.plist")
        # The x86_64 runtime's XCFramework in the shapes a package can take.
        runtime = {
            "runtime": xcframework(
                root,
                "runtime",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": numerics,
                },
            ),
            "device-only": xcframework(
                root,
                "device-only",
                {
                    "ios-arm64": jit,
                },
            ),
            "simulator-only": xcframework(
                root,
                "simulator-only",
                {
                    "ios-arm64-simulator": numerics,
                },
            ),
            "device-numerics": xcframework(
                root,
                "device-numerics",
                {
                    "ios-arm64": numerics,
                    "ios-arm64-simulator": numerics,
                },
            ),
            "device-clean": xcframework(
                root,
                "device-clean",
                {
                    "ios-arm64": clean,
                    "ios-arm64-simulator": clean,
                },
            ),
            "simulator-jit": xcframework(
                root,
                "simulator-jit",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": jit,
                },
            ),
            "simulator-engine": xcframework(
                root,
                "simulator-engine",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": planted,
                },
            ),
            "simulator-name": xcframework(
                root,
                "simulator-name",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": stripped_simulator,
                },
            ),
            "other-slice": xcframework(
                root,
                "other-slice",
                {
                    "ios-arm64": jit,
                    "ios-arm64-maccatalyst": jit,
                },
            ),
            "no-slice": xcframework(root, "no-slice", {}),
            # What the loader opens is the framework's declared executable,
            # and a dynamic library of the slice's platform.
            "declared-clean": xcframework(
                root,
                "declared-clean",
                {
                    "ios-arm64": jit,
                },
                {"ios-arm64/declared-clean.framework/Other": dylib_of(clean, False)},
                declared="Other",
            ),
            "declared-jit": xcframework(
                root,
                "declared-jit",
                {
                    "ios-arm64": clean,
                },
                {"ios-arm64/declared-jit.framework/Other": dylib_of(jit, False)},
                declared="Other",
            ),
            "no-declaration": xcframework(
                root,
                "no-declaration",
                {
                    "ios-arm64": jit,
                },
                declared=None,
            ),
            "object": xcframework(root, "object", {"ios-arm64": raw_object}),
            "archive": xcframework(
                root,
                "archive-runtime",
                {
                    "ios-arm64": jit_archive,
                },
            ),
            "device-simulator-library": xcframework(
                root, "device-simulator-library", {"ios-arm64": jit_simulator}
            ),
            "simulator-device-library": xcframework(
                root,
                "simulator-device-library",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": dylib_of(numerics, False),
                },
            ),
        }
        stray = xcframework(root, "stray", {"ios-arm64": jit})
        shutil.copyfile(planted, stray / "Stray")
        # Only the named runtime executable and its dSYM are the runtime: any
        # other binary of a slice is held to the default.
        scoped = {
            "factory-only": xcframework(
                root,
                "factory-only",
                {
                    "ios-arm64": jit_factory_only,
                    "ios-arm64-simulator": numerics,
                },
            ),
            "helper": xcframework(
                root,
                "helper",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": numerics,
                },
                {
                    "ios-arm64/Aux.framework/Aux": clean,
                    "ios-arm64-simulator/Aux.framework/Aux": clean,
                },
            ),
            "dsym": xcframework(
                root,
                "dsym",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": numerics,
                },
                {
                    f"ios-arm64/{dsym('dsym')}": jit,
                    f"ios-arm64-simulator/{dsym('dsym')}": numerics,
                },
            ),
            "nested": xcframework(
                root,
                "nested",
                {
                    "ios-arm64": jit,
                },
                {
                    "ios-arm64/Aux.framework/Frameworks/nested.framework/nested": jit,
                },
            ),
            "nested-simulator": xcframework(
                root,
                "nested-simulator",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": numerics,
                },
                {
                    "ios-arm64-simulator/Aux.framework/Aux": numerics,
                },
            ),
            "other-dsym": xcframework(
                root,
                "other-dsym",
                {
                    "ios-arm64": jit,
                },
                {
                    f"ios-arm64/{dsym('other')}": jit,
                },
            ),
            "other-name": xcframework(
                root,
                "other-name",
                {
                    "ios-arm64": jit,
                },
                {},
            ),
            "no-principal": xcframework(
                root,
                "no-principal",
                {},
                {
                    "ios-arm64/Aux.framework/Aux": jit,
                },
            ),
        }
        linked = {
            "slice": xcframework(
                root,
                "link-slice",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": numerics,
                },
            ),
            "principal": xcframework(
                root,
                "link-principal",
                {
                    "ios-arm64": jit,
                    "ios-arm64-simulator": numerics,
                },
            ),
        }
        shutil.rmtree(linked["slice"] / "ios-arm64-simulator")
        (linked["slice"] / "ios-arm64-simulator").symlink_to(linked["slice"] / "ios-arm64")
        (linked["principal"] / "ios-arm64/link-principal.framework" / "link-principal").unlink()
        (linked["principal"] / "ios-arm64/link-principal.framework" / "link-principal").symlink_to(
            jit
        )
        # The device slice's name as a link whose target is gone, beside a valid
        # Simulator slice: a link at a slice's name is refused, wherever it
        # leads.
        linked["dangling"] = xcframework(
            root,
            "link-dangling",
            {
                "ios-arm64-simulator": numerics,
            },
        )
        (root / "dangling-target").mkdir()
        (linked["dangling"] / "ios-arm64").symlink_to(root / "dangling-target")
        (root / "dangling-target").rmdir()
        # The device principal emptied, with its dSYM kept: the JIT is in the
        # dSYM, and the executable the scan would skip.
        emptied = xcframework(
            root,
            "emptied",
            {
                "ios-arm64": jit,
                "ios-arm64-simulator": numerics,
            },
            {f"ios-arm64/{dsym('emptied')}": jit},
        )
        empty_file = root / "empty.bin"
        empty_file.write_bytes(b"")
        shutil.copyfile(empty_file, emptied / "ios-arm64/emptied.framework/emptied")
        unknown_file = root / "unknown.bin"
        unknown_file.write_bytes(b"not a binary\n")
        unrecognized = xcframework(
            root,
            "unrecognized",
            {
                "ios-arm64": jit,
            },
            {f"ios-arm64/{dsym('unrecognized')}": jit},
        )
        shutil.copyfile(
            unknown_file,
            unrecognized / "ios-arm64/unrecognized.framework/unrecognized",
        )
        # An application that embeds the x86_64 runtime as its one
        # KRuntime_X86_64_* framework.
        runtime_name = "KRuntime_X86_64_fixture_4K"

        def embedding(
            name: str,
            executable: Path,
            declared: dict[str, str | None] | None = None,
            beside: dict[str, Path] | None = None,
            **frameworks: Path,
        ) -> Path:
            bundle = root / f"{name}.app"
            bundle.mkdir()
            shutil.copyfile(executable, bundle / name)
            (bundle / "Info.plist").write_text("", encoding="utf-8")
            for framework, binary in frameworks.items():
                directory = bundle / "Frameworks" / f"{framework}.framework"
                directory.mkdir(parents=True, exist_ok=True)
                # The runtime is a dynamic library, as the loader opens it.
                shutil.copyfile(
                    dylib_of(binary, False) if framework == runtime_name else binary,
                    directory / framework,
                )
                write_info(directory, (declared or {}).get(framework, framework))
            for relative, binary in (beside or {}).items():
                destination = bundle / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(binary, destination)
            return bundle

        helper = f"{runtime_name}_Helper"
        apps = {
            "app": embedding(
                "Good",
                clean,
                **{
                    runtime_name: jit,
                    "MesaEGL": clean,
                },
            ),
            "executable": embedding(
                "Executable",
                planted,
                **{
                    runtime_name: jit,
                },
            ),
            "framework": embedding(
                "Framework",
                clean,
                **{
                    runtime_name: jit,
                    "MesaEGL": planted,
                },
            ),
            "numerics": embedding(
                "Numerics",
                clean,
                **{
                    runtime_name: jit,
                    "MesaEGL": numerics,
                },
            ),
            "runtime-numerics": embedding(
                "RuntimeNumerics",
                clean,
                **{
                    runtime_name: numerics,
                },
            ),
            "factory-only": embedding(
                "FactoryOnly",
                clean,
                **{
                    runtime_name: jit_factory_only,
                },
            ),
            "none": embedding("NoRuntime", clean, MesaEGL=clean),
            "two": embedding(
                "TwoRuntimes",
                clean,
                **{
                    runtime_name: jit,
                    "KRuntime_X86_64_other_4K": jit,
                },
            ),
            "emptied": embedding("Emptied", clean, **{runtime_name: jit}),
            "linked": embedding("Linked", clean, **{runtime_name: jit}),
            "linked-frameworks": embedding("LinkedFrameworks", clean),
            "stripped-name": embedding(
                "Named",
                clean,
                **{
                    runtime_name: jit,
                    "MesaEGL": stripped_copy,
                },
            ),
            "helper": embedding(
                "Helper",
                clean,
                **{
                    runtime_name: jit,
                    helper: clean,
                },
            ),
            "helper-only": embedding("HelperOnly", clean, **{helper: jit}),
            "helper-fexcore": embedding(
                "HelperFexcore",
                clean,
                **{
                    runtime_name: jit,
                    helper: planted,
                },
            ),
            "declared-clean": embedding(
                "DeclaredClean",
                clean,
                declared={runtime_name: "Other"},
                beside={f"Frameworks/{runtime_name}.framework/Other": dylib_of(clean, False)},
                **{runtime_name: jit},
            ),
            "declared-jit": embedding(
                "DeclaredJit",
                clean,
                declared={runtime_name: "Other"},
                beside={f"Frameworks/{runtime_name}.framework/Other": dylib_of(jit, False)},
                **{runtime_name: clean},
            ),
            "no-declaration": embedding(
                "NoDeclaration",
                clean,
                declared={runtime_name: None},
                **{runtime_name: jit},
            ),
            "object": embedding("Object", clean, **{runtime_name: raw_object}),
            "archive-runtime": embedding("ArchiveRuntime", clean, **{runtime_name: jit_archive}),
            "simulator-runtime": embedding(
                "SimulatorRuntime", clean, **{runtime_name: jit_simulator}
            ),
        }
        shutil.copyfile(
            empty_file,
            apps["emptied"] / "Frameworks" / f"{runtime_name}.framework" / runtime_name,
        )
        shutil.rmtree(apps["linked"] / "Frameworks")
        (apps["linked"] / "Frameworks").symlink_to(apps["app"] / "Frameworks")
        (apps["linked-frameworks"] / "Frameworks").mkdir()
        (apps["linked-frameworks"] / "Frameworks" / f"{runtime_name}.framework").symlink_to(
            apps["app"] / "Frameworks" / f"{runtime_name}.framework"
        )
        # The principal under another name than the XCFramework's.
        shutil.move(
            scoped["other-name"] / "ios-arm64/other-name.framework",
            scoped["other-name"] / "ios-arm64/Renamed.framework",
        )
        shutil.move(
            scoped["other-name"] / "ios-arm64/Renamed.framework/other-name",
            scoped["other-name"] / "ios-arm64/Renamed.framework/Renamed",
        )

        cases = (
            ("clean object", [clean], 0, "no FEXCore in 1 binaries"),
            ("planted object", [planted], 1, "FEXCore symbol"),
            ("stripped name", [stripped_copy], 1, "FEXMemJIT"),
            ("planted archive member", [archive], 1, "FEXCore symbol"),
            ("nested framework", [root / "Fixture.app"], 1, "FEXCore symbol"),
            ("bundle without binaries", [empty], 1, "no Mach-O binary"),
            ("numeric library", [numerics], 1, "FEXCore symbol"),
            (
                "numeric library allowed",
                ["--allow-numerics", numerics],
                0,
                "no FEXCore in 1 binaries",
            ),
            (
                "engine with the numeric library allowed",
                ["--allow-numerics", planted],
                1,
                "FEXCore symbol",
            ),
            (
                "archive member with the numeric library allowed",
                ["--allow-numerics", mixed],
                1,
                "FEXCore symbol",
            ),
            (
                "numeric library's name nested in another namespace",
                ["--allow-numerics", nested],
                1,
                "FEXCore symbol",
            ),
            (
                "namespace that only begins with the library's name",
                ["--allow-numerics", prefixed],
                1,
                "FEXCore symbol",
            ),
            # A failed nm is a failure, not a clean binary.
            ("nm fails", ["--nm", "false", clean], 1, "nm failed"),
            (
                "nm fails with the numeric library allowed",
                ["--nm", "false", "--allow-numerics", numerics],
                1,
                "nm failed",
            ),
            (
                "stripped name with the numeric library allowed",
                ["--allow-numerics", stripped_copy],
                1,
                "FEXMemJIT",
            ),
            # The JIT is FEXCore like any other: refused by default and with
            # the numeric library allowed, which is every product but the
            # iOS device x86_64 runtime.
            ("JIT object", [jit], 1, "names 1 FEXCore symbol"),
            (
                "JIT object with the numeric library allowed",
                ["--allow-numerics", jit],
                1,
                "names 1 FEXCore symbol",
            ),
            (
                "JIT archive member",
                [jit_archive],
                1,
                "FEXCore symbol",
            ),
            # --present asks for it: the iOS device x86_64 runtime.
            (
                "JIT object present",
                ["--present", jit],
                0,
                "the x86-64 JIT is in 1 binaries",
            ),
            (
                "JIT archive member present",
                ["--present", jit_archive],
                0,
                "the x86-64 JIT is in 1 binaries",
            ),
            (
                "JIT with FEXCore's allocation name present",
                ["--present", jit_named],
                0,
                "the x86-64 JIT is in 1 binaries",
            ),
            # libFEXCore alone is not the JIT: the engine must be linked too.
            (
                "FEXCore's factory alone present",
                ["--present", jit_factory_only],
                1,
                "defines no x86-64 JIT engine",
            ),
            (
                "FEXCore's factory beside the engine's name elsewhere present",
                ["--present", factory_elsewhere],
                1,
                "defines no x86-64 JIT engine",
            ),
            (
                "the engine alone present",
                ["--present", engine],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "runtime whose device slice has libFEXCore alone",
                ["--x86-64-runtime", scoped["factory-only"]],
                1,
                "ios-arm64/factory-only.framework/factory-only: defines no x86-64 JIT engine",
            ),
            (
                "clean object present",
                ["--present", clean],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "numeric library present",
                ["--present", numerics],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "another FEXCore symbol present",
                ["--present", planted],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "factory only referenced present",
                ["--present", jit_referenced],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "factory name in another namespace present",
                ["--present", jit_elsewhere],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "another name in the factory's namespace present",
                ["--present", jit_renamed],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "JIT and a runtime without it present",
                ["--present", jit, clean],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "bundle without binaries present",
                ["--present", empty],
                1,
                "no Mach-O binary",
            ),
            (
                "nm fails with the JIT present",
                ["--nm", "false", "--present", jit],
                1,
                "nm failed",
            ),
            # The x86_64 runtime's XCFramework: the JIT in the device slice
            # alone, the numeric library in the Simulator slice.
            (
                "runtime with the JIT in its device slice",
                ["--x86-64-runtime", runtime["runtime"]],
                0,
                "FEXCore is in the device slice alone of 2 binaries",
            ),
            (
                "runtime of the device slice alone",
                ["--x86-64-runtime", runtime["device-only"]],
                0,
                "FEXCore is in the device slice alone of 1 binaries",
            ),
            (
                "runtime of the Simulator slice alone",
                ["--x86-64-runtime", runtime["simulator-only"]],
                0,
                "FEXCore is in the device slice alone of 1 binaries",
            ),
            (
                "runtime whose device slice has no JIT",
                ["--x86-64-runtime", runtime["device-numerics"]],
                1,
                "ios-arm64/device-numerics.framework/device-numerics: defines "
                "no FEXCore context factory",
            ),
            (
                "runtime whose device slice is clean",
                ["--x86-64-runtime", runtime["device-clean"]],
                1,
                "ios-arm64/device-clean.framework/device-clean: defines no FEXCore context factory",
            ),
            (
                "runtime whose Simulator slice has the JIT",
                ["--x86-64-runtime", runtime["simulator-jit"]],
                1,
                "ios-arm64-simulator/simulator-jit.framework/simulator-jit: names 1 FEXCore symbol",
            ),
            (
                "runtime whose Simulator slice has FEXCore",
                ["--x86-64-runtime", runtime["simulator-engine"]],
                1,
                "ios-arm64-simulator/simulator-engine.framework/"
                "simulator-engine: names 1 FEXCore symbol",
            ),
            (
                "runtime whose Simulator slice has FEXCore's allocation name",
                ["--x86-64-runtime", runtime["simulator-name"]],
                1,
                "FEXMemJIT",
            ),
            (
                "runtime with a slice of another platform",
                ["--x86-64-runtime", runtime["other-slice"]],
                1,
                "the x86_64 runtime has a device and a Simulator slice only",
            ),
            (
                "runtime with FEXCore beside its slices",
                ["--x86-64-runtime", stray],
                1,
                "Stray: names 1 FEXCore symbol",
            ),
            (
                "runtime without a slice",
                ["--x86-64-runtime", runtime["no-slice"]],
                1,
                "holds no device or Simulator slice",
            ),
            (
                "runtime that is not a directory",
                ["--x86-64-runtime", jit],
                1,
                "is not an XCFramework",
            ),
            (
                "runtime that does not exist",
                ["--x86-64-runtime", root / "missing.xcframework"],
                1,
                "does not exist",
            ),
            (
                "nm fails on the runtime",
                ["--nm", "false", "--x86-64-runtime", runtime["runtime"]],
                1,
                "nm failed",
            ),
            (
                "runtime with a clean helper beside the principal",
                ["--x86-64-runtime", scoped["helper"]],
                0,
                "FEXCore is in the device slice alone of 4 binaries",
            ),
            (
                "runtime with the dSYMs of its principal",
                ["--x86-64-runtime", scoped["dsym"]],
                0,
                "FEXCore is in the device slice alone of 4 binaries",
            ),
            (
                "runtime with a nested copy of the principal carrying FEXCore",
                ["--x86-64-runtime", scoped["nested"]],
                1,
                "ios-arm64/Aux.framework/Frameworks/nested.framework/"
                "nested: names 1 FEXCore symbol",
            ),
            (
                "runtime with a helper of the Simulator slice carrying the numeric library",
                ["--x86-64-runtime", scoped["nested-simulator"]],
                1,
                "ios-arm64-simulator/Aux.framework/Aux: names",
            ),
            (
                "runtime with the dSYM of another name carrying FEXCore",
                ["--x86-64-runtime", scoped["other-dsym"]],
                1,
                "other.framework.dSYM/Contents/Resources/DWARF/other: names 1 FEXCore symbol",
            ),
            (
                "runtime whose executable is not named as the XCFramework",
                ["--x86-64-runtime", scoped["other-name"]],
                1,
                "holds no runtime executable other-name.framework/other-name",
            ),
            (
                "runtime with FEXCore in a helper and no principal",
                ["--x86-64-runtime", scoped["no-principal"]],
                1,
                "holds no runtime executable no-principal.framework/no-principal",
            ),
            (
                "runtime whose device slice is a link to a directory that is gone",
                ["--x86-64-runtime", linked["dangling"]],
                1,
                "ios-arm64: is a symlink",
            ),
            (
                "runtime whose device executable is emptied beside its dSYM",
                ["--x86-64-runtime", emptied],
                1,
                "emptied.framework/emptied is not a binary the check reads",
            ),
            (
                "runtime whose device executable is not a binary",
                ["--x86-64-runtime", unrecognized],
                1,
                "unrecognized.framework/unrecognized is not a binary the check reads",
            ),
            (
                "runtime whose declared executable is clean and its namesake carries the JIT",
                ["--x86-64-runtime", runtime["declared-clean"]],
                1,
                "Other: defines no FEXCore context factory",
            ),
            (
                "runtime whose declared executable carries the JIT",
                ["--x86-64-runtime", runtime["declared-jit"]],
                0,
                "FEXCore is in the device slice alone",
            ),
            (
                "runtime that declares no executable",
                ["--x86-64-runtime", runtime["no-declaration"]],
                1,
                "declares no CFBundleExecutable",
            ),
            (
                "runtime whose device executable is an object file",
                ["--x86-64-runtime", runtime["object"]],
                1,
                "is Mach-O file type 1, not a dynamic library",
            ),
            (
                "runtime whose device executable is a static archive",
                ["--x86-64-runtime", runtime["archive"]],
                1,
                "is a static archive, not a dynamic library the loader loads",
            ),
            (
                "runtime whose device slice is a Simulator library",
                ["--x86-64-runtime", runtime["device-simulator-library"]],
                1,
                "is built for the iOS Simulator, not iOS",
            ),
            (
                "runtime whose Simulator slice is a device library",
                ["--x86-64-runtime", runtime["simulator-device-library"]],
                1,
                "is built for iOS, not the iOS Simulator",
            ),
            # An application that embeds the x86_64 runtime: the JIT in that
            # runtime's executable alone.
            (
                "application with the JIT in its runtime alone",
                ["--x86-64-application", apps["app"]],
                0,
                "FEXCore is in the runtime alone of 3 binaries",
            ),
            (
                "application whose own executable carries FEXCore",
                ["--x86-64-application", apps["executable"]],
                1,
                "Executable: names 1 FEXCore symbol",
            ),
            (
                "application whose other framework carries FEXCore",
                ["--x86-64-application", apps["framework"]],
                1,
                "MesaEGL.framework/MesaEGL: names 1 FEXCore symbol",
            ),
            (
                "application whose other framework carries the numeric library",
                ["--x86-64-application", apps["numerics"]],
                1,
                "MesaEGL.framework/MesaEGL: names 3 FEXCore symbol",
            ),
            (
                "application whose runtime holds the numeric library only",
                ["--x86-64-application", apps["runtime-numerics"]],
                1,
                "defines no FEXCore context factory",
            ),
            (
                "application whose runtime holds libFEXCore alone",
                ["--x86-64-application", apps["factory-only"]],
                1,
                "defines no x86-64 JIT engine",
            ),
            (
                "application whose other framework holds FEXCore's allocation name",
                ["--x86-64-application", apps["stripped-name"]],
                1,
                "FEXMemJIT",
            ),
            (
                "application without the runtime",
                ["--x86-64-application", apps["none"]],
                1,
                "holds 0 frameworks named KRuntime_X86_64_*_4K.framework",
            ),
            (
                "application with two runtimes",
                ["--x86-64-application", apps["two"]],
                1,
                "holds 2 frameworks named KRuntime_X86_64_*_4K.framework",
            ),
            (
                "application whose runtime executable is emptied",
                ["--x86-64-application", apps["emptied"]],
                1,
                "is not a binary the check reads",
            ),
            # The runtime is the framework the loader takes and the
            # executable it declares, a dynamic library: not a Helper beside
            # it.
            (
                "application with a clean Helper beside the runtime",
                ["--x86-64-application", apps["helper"]],
                0,
                "FEXCore is in the runtime alone of 3 binaries",
            ),
            (
                "application whose only runtime-named framework is a Helper",
                ["--x86-64-application", apps["helper-only"]],
                1,
                "holds 0 frameworks named KRuntime_X86_64_*_4K.framework",
            ),
            (
                "application whose Helper carries FEXCore",
                ["--x86-64-application", apps["helper-fexcore"]],
                1,
                "_Helper.framework/KRuntime_X86_64_fixture_4K_Helper: names 1 FEXCore symbol",
            ),
            (
                "application whose declared executable is clean and its namesake carries the JIT",
                ["--x86-64-application", apps["declared-clean"]],
                1,
                "Other: defines no FEXCore context factory",
            ),
            (
                "application whose declared executable carries the JIT",
                ["--x86-64-application", apps["declared-jit"]],
                0,
                "FEXCore is in the runtime alone",
            ),
            (
                "application whose runtime declares no executable",
                ["--x86-64-application", apps["no-declaration"]],
                1,
                "declares no CFBundleExecutable",
            ),
            (
                "application whose runtime executable is an object file",
                ["--x86-64-application", apps["object"]],
                1,
                "is Mach-O file type 1, not a dynamic library",
            ),
            (
                "application whose runtime executable is a static archive",
                ["--x86-64-application", apps["archive-runtime"]],
                1,
                "is a static archive, not a dynamic library the loader loads",
            ),
            (
                "application whose runtime is built for the Simulator",
                ["--x86-64-application", apps["simulator-runtime"]],
                1,
                "is built for the iOS Simulator, not iOS",
            ),
            (
                "application whose Frameworks directory is a link",
                ["--x86-64-application", apps["linked"]],
                1,
                "Frameworks: is a symlink",
            ),
            (
                "application whose runtime framework is a link",
                ["--x86-64-application", apps["linked-frameworks"]],
                1,
                "is not a framework directory",
            ),
            (
                "application that is not a directory",
                ["--x86-64-application", jit],
                1,
                "is not an application directory",
            ),
            (
                "nm fails on the application",
                ["--nm", "false", "--x86-64-application", apps["app"]],
                1,
                "nm failed",
            ),
            # Fail closed: a file the check cannot read or will not follow
            # fails with its path.
            (
                "universal file with FEXCore in its second architecture",
                [clean_second],
                1,
                "names 1 FEXCore symbol",
            ),
            (
                "universal file with the numeric library allowed",
                ["--allow-numerics", numerics_second],
                1,
                "names 1 FEXCore symbol",
            ),
            (
                "universal file whose second architecture lacks the JIT",
                ["--present", jit_first],
                1,
                "(arm64e): defines no FEXCore context factory",
            ),
            (
                "universal file whose first architecture lacks the JIT",
                ["--present", jit_second],
                1,
                "(arm64): defines no FEXCore context factory",
            ),
            (
                "universal file with the JIT in both architectures",
                ["--present", jit_both],
                0,
                "the x86-64 JIT is in 1 binaries",
            ),
            (
                "64-bit universal file with FEXCore beside a clean binary",
                [unreadable["universal64"]],
                1,
                "Fat64: names 1 FEXCore symbol",
            ),
            (
                "clean 64-bit universal file beside a clean binary",
                [unreadable["universal64-clean"]],
                0,
                "no FEXCore in 2 binaries",
            ),
            (
                "thin archive beside a clean binary",
                [unreadable["thin"]],
                1,
                "Thin.a: is a thin archive",
            ),
            (
                "ELF object beside a clean binary",
                [unreadable["elf"]],
                1,
                "Elf.o: is an ELF object",
            ),
            (
                "bitcode object with FEXCore beside a clean binary",
                [unreadable["bitcode"]],
                1,
                "Bitcode.o: names 1 FEXCore symbol",
            ),
            (
                "symlink to a binary beside a clean binary",
                [unreadable["link"]],
                1,
                "Link: is a symlink",
            ),
            (
                "symlink to a directory beside a clean binary",
                [unreadable["link-directory"]],
                1,
                "Frameworks: is a symlink",
            ),
            (
                "symlink to a text file beside a clean binary",
                [unreadable["link-text"]],
                0,
                "no FEXCore in 1 binaries",
            ),
            (
                "path that is a symlink to a binary",
                [unreadable["link"] / "Link"],
                1,
                "Link: is a symlink",
            ),
            (
                "runtime whose Simulator slice is a symlink",
                ["--x86-64-runtime", linked["slice"]],
                1,
                "ios-arm64-simulator: is a symlink",
            ),
            (
                "runtime whose principal is a symlink",
                ["--x86-64-runtime", linked["principal"]],
                1,
                "link-principal.framework/link-principal: is a symlink",
            ),
            # Every other framework is held to the default, on every slice:
            # the arm64 Linux and Android runtimes, the graphics frameworks,
            # and UMLEmulator.xcframework.
            (
                "other framework with the JIT in its device slice",
                [runtime["device-only"]],
                1,
                "names 1 FEXCore symbol",
            ),
            (
                "other framework with the numeric library in its Simulator slice",
                [runtime["simulator-only"]],
                1,
                "names",
            ),
        )
        for label, paths, expected, message in cases:
            checked = run(
                [
                    sys.executable,
                    "-B",
                    str(options.checker),
                    *map(str, paths),
                ]
            )
            if checked.returncode != expected or message not in checked.stdout:
                failures.append(
                    f"{label}: status {checked.returncode}, expected "
                    f"{expected} with {message!r}:\n{checked.stdout}"
                )

    repository = options.checker.resolve().parent.parent
    failures.extend(caller_failures(repository))
    failures.extend(phase_failures(repository))
    if failures:
        raise SystemExit("\n".join(failures))
    accepted = sum(1 for case in cases if case[2] == 0)
    print(
        f"the iOS FEXCore check accepted {accepted} and rejected "
        f"{len(cases) - accepted} of {len(cases)} cases"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
