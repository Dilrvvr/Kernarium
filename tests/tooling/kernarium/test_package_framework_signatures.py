#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""package-ios-frameworks.sh leaves every packaged framework slice with a valid signature.

A fixture checkout holds the real packaging script, its checks and its privacy
manifests, and real (tiny) iOS Mach-O frameworks in the layout of the runtime
build trees. The AOT framework is signed by its own build, as
darwin/cpu/arm64/aot does, and the script then strips every framework with
`strip -S`, which renews only the signature a linker made. Each slice of the
published XCFrameworks is then checked with codesign, and the code the AOT
framework carries must be the code its build made.

The device's runtimes are built from a clone of the fixture's commit, so the
fixture's build stand-in makes each device tree of the clone from the tree of
the same name the fixture built (the template of what the commit makes), and the
Simulator's trees are the fixture's own.

Each SDK has its own Vulkan driver: KosmicKrisp in the device slice alone and
Lavapipe in the Simulator slice alone, in a run for either SDK or for both.

The GPU prefix of an SDK is the one its runtime trees were configured with. A
variable that names another, or trees configured with two, fail the run. A
runtime must also have been linked with that prefix: the record its build made
of the prefix it linked (Kernarium/Runtime/GpuPrefixRecord.cmake) has to agree.
"""

from __future__ import annotations

import sys

sys.dont_write_bytecode = True

import hashlib
import os
import plistlib
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

import automation_shards  # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
SCRIPT = "Kernarium/scripts/package-ios-frameworks.sh"
# What the script reads from its own checkout besides the build trees.
COPIED = (
    SCRIPT,
    "dependencies/publish-prefix.py",
    "scripts/check-host-name.py",
    "scripts/check-no-aot-diagnostics.py",
    "scripts/check-no-fexcore.py",
    "scripts/check-no-x86-engine.py",
    "scripts/check-privacy-manifests.py",
    "scripts/check-runtime-api-version.py",
    "scripts/check-runtime-kernel-release.py",
    "scripts/check-software-renderer.py",
    "scripts/ios_runtime_framework.py",
    "scripts/check-packaged-runtime.py",
    "scripts/packaged_runtime.py",
    "scripts/stamp-packaged-runtime.py",
    "scripts/package-from-commit.py",
    "scripts/package-output.py",
    "Andarium/scripts/check-release-archive.py",
)
HEADERS = (
    "darwin/platform/host_battery.hpp",
    "darwin/platform/video_encoder.hpp",
    "darwin/platform/video_decoder.hpp",
)
RUNTIME = "KRuntime_Android_6_18_4K"
# The Linux runtime, which a run for all runtimes packages beside the Android one.
LINUX_RUNTIME = "KRuntime_6_18_4K"
# The x86-64 runtime, which a run for that runtime alone packages.
X86_64_RUNTIME = "KRuntime_X86_64_6_18_4K"
# The step after a runtime's link records the prefix it linked, beside the framework.
GPU_RECORD_SCRIPT = "Kernarium/Runtime/GpuPrefixRecord.cmake"
# The runtime API version of the fixture's header, of the stamp its runtime carries and of the bundle
# version of every fixture framework (scripts/check-runtime-api-version.py reads all three).
API_VERSION = 1
AOT = "UmlArm64Aot"
# The device presets and the build tree of each.
DEVICE_PRESETS = {
    "kernarium-ios-device": "kernarium-runtime-ios-device",
    "kernarium-ios-device-automation": "kernarium-runtime-ios-device-automation",
    "kernarium-ios-device-android": "kernarium-runtime-ios-device-android-4k",
    "kernarium-ios-device-android-automation": "kernarium-runtime-ios-device-android-4k-automation",
    "kernarium-ios-device-x86_64": "kernarium-runtime-ios-device-x86_64-4k",
    "kernarium-ios-device-x86_64-automation": "kernarium-runtime-ios-device-x86_64-4k-automation",
    "kernarium-ios-device-x86_64-measurement": "kernarium-runtime-ios-device-x86_64-4k-measurement",
}
# The stand-in for CMake: it configures a device tree of the run's clone with the
# values of the preset and the command line, and a build copies the tree of that
# name that the fixture built into the clone. Every other call is CMake's own.
FAKE_CMAKE = """#!%(python)s
import os, pathlib, shutil, subprocess, sys

TEMPLATE = pathlib.Path(%(template)r)
PRESETS = %(presets)r
BUILDS = %(builds)r
CMAKE = %(cmake)r
arguments = sys.argv[1:]


def tree(preset):
    return pathlib.Path.cwd() / ".build" / PRESETS[preset]


def prefix(directory):
    for line in (directory / "CMakeCache.txt").read_text().splitlines():
        if line.startswith("UML_APPLE_GPU_DEPENDENCY_PREFIX:"):
            return os.path.realpath(line.split("=", 1)[1])
    return None


def link_records(source, directory):
    # A link of the clone records the prefix it is configured with, where the
    # template's record says what a link of its own tree recorded.
    if not (source / "CMakeCache.txt").is_file():
        return
    for record in directory.glob("Kernarium/Runtime/*.gpu-prefix"):
        if record.read_text() == f"{prefix(source)}\\n":
            record.write_text(f"{prefix(directory)}\\n")


if arguments[:1] == ["--preset"]:
    build = pathlib.Path.cwd() / ".build"
    values = {
        "CMAKE_BUILD_TYPE:STRING": "Release",
        "UML_APPLE_GPU_DEPENDENCY_PREFIX:PATH": build
        / "dependencies/apple-gpu-vulkan-experiment/ios-device-arm64",
        "UML_MAINLINE_618_KERNEL_ARTIFACT_DIR:PATH": build / "kernel/artifacts/linux",
        "UML_ANDROID17_KERNEL_ARTIFACT_DIR:PATH": build / "kernel/artifacts/android",
        "UML_IOS_NETWORK_DEPENDENCY_PREFIX:PATH": build / "dependencies/ios-device-arm64/network",
        "UML_IOS_X86_DEPENDENCY_PREFIX:PATH": build / "dependencies/ios-device-arm64/x86",
    }
    values = {name: str(value) for name, value in values.items()}
    for argument in arguments[2:]:
        name, _, value = argument[2:].partition("=")
        name = name.split(":")[0]
        key = next((k for k in values if k.split(":")[0] == name), name + ":STRING")
        values[key] = value
    directory = tree(arguments[1])
    directory.mkdir(parents=True)
    (directory / "CMakeCache.txt").write_text(
        "".join(f"{name}={value}\\n" for name, value in values.items())
    )
    with open(BUILDS, "a") as log:
        log.write("configure " + " ".join(arguments) + "\\n")
    sys.exit(0)
if arguments[:1] == ["--build"]:
    with open(BUILDS, "a") as log:
        log.write(" ".join(arguments) + "\\n")
    hook = os.environ.get("PACKAGE_TEST_BUILD_HOOK")
    if hook:
        status = subprocess.call([hook, *arguments])
        if status:
            sys.exit(status)
    if arguments[1] == "--preset":
        directory = tree(arguments[2])
        source = TEMPLATE / PRESETS[arguments[2]]
        if source.is_dir():
            shutil.copytree(
                source,
                directory,
                symlinks=True,
                dirs_exist_ok=True,
                ignore=shutil.ignore_patterns("CMakeCache.txt"),
            )
            link_records(source, directory)
    sys.exit(0)
os.execv(CMAKE, [CMAKE, *arguments])
"""
# The record of its kernel's release that a runtime's Info.plist carries.
KERNEL_RELEASE_KEY = "KernariumKernelRelease"
# The setting a Simulator runtime's host code names and a device runtime's must not.
AUDIO_SETTING = "KERNARIUM_AUDIO_OUTPUT"
SLICE_DEVICE = "ios-arm64"
SLICE_SIMULATOR = "ios-arm64-simulator"
GL = ("MesaEGL", "MesaGallium")
# The variable that makes the fixture's xcodebuild put a device slice of
# Lavapipe into the stage, which no run of the script itself can make.
PLANTED_SLICE = "PACKAGE_TEST_LAVAPIPE_DEVICE_SLICE"
# The scripts a test names run inside a step of the packaging run: before the build of each runtime
# tree, after each XCFramework is created, and instead of the step that signs a framework.
BUILD_HOOK = "PACKAGE_TEST_BUILD_HOOK"
CREATE_HOOK = "PACKAGE_TEST_CREATE_HOOK"
SIGN_HOOK = "PACKAGE_TEST_SIGN_HOOK"
MACH_O_MAGIC = 0xFEEDFACF
LC_SEGMENT_64 = 0x19


class Sdk:
    """One packaged SDK: how its frameworks are built and where the script looks for them."""

    def __init__(
        self,
        name,
        slice_name,
        xcrun_sdk,
        minimum_flag,
        tree,
        gpu_variable,
        gpu_directory,
        vulkan_driver,
        kernel_release,
    ):
        self.name = name
        # The kernel of this SDK's runtime: one of its own, so that a slice read in the
        # other's place is seen.
        self.kernel_release = kernel_release
        self.vulkan_driver = vulkan_driver
        self.slice = slice_name
        self.xcrun_sdk = xcrun_sdk
        self.minimum_flag = minimum_flag
        self.tree = tree
        self.gpu_variable = gpu_variable
        self.gpu_directory = gpu_directory


DEVICE = Sdk(
    "device",
    SLICE_DEVICE,
    "iphoneos",
    "-mios-version-min=17.0",
    "kernarium-runtime-ios-device-android-4k",
    "KERNARIUM_DEVICE_GPU_PREFIX",
    "checkout/.build/dependencies/apple-gpu-vulkan-experiment/ios-device-arm64",
    "KosmicKrisp",
    "6.18.99-gfeedface0000",
)
SIMULATOR = Sdk(
    "simulator",
    SLICE_SIMULATOR,
    "iphonesimulator",
    "-mios-simulator-version-min=17.0",
    "kernarium-runtime-ios-simulator-android-4k",
    "KERNARIUM_SIMULATOR_GPU_PREFIX",
    "gpu-simulator",
    "Lavapipe",
    "6.18.100-g0123456789ab",
)


def run(command, **kwargs):
    result = subprocess.run(
        [str(part) for part in command],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        check=False,
        **kwargs,
    )
    return result


def run_checked(command, **kwargs):
    result = run(command, **kwargs)
    if result.returncode != 0:
        raise RuntimeError(
            f"{command[0]} failed ({result.returncode}): {result.stderr}{result.stdout}"
        )
    return result


def macho_section(path: Path, segment: str, section: str) -> bytes:
    """The bytes of one section of a thin arm64 Mach-O file."""
    data = path.read_bytes()
    if struct.unpack_from("<I", data, 0)[0] != MACH_O_MAGIC:
        raise AssertionError(f"{path} is not a thin 64-bit Mach-O file")
    count = struct.unpack_from("<I", data, 16)[0]
    position = 32
    for _ in range(count):
        command, size = struct.unpack_from("<II", data, position)
        if command == LC_SEGMENT_64:
            entry = position + 72
            for _ in range(struct.unpack_from("<I", data, position + 64)[0]):
                name = data[entry : entry + 16].rstrip(b"\0").decode()
                owner = data[entry + 16 : entry + 32].rstrip(b"\0").decode()
                length, offset = struct.unpack_from("<QI", data, entry + 40)
                if (owner, name) == (segment, section):
                    return data[offset : offset + length]
                entry += 80
        position += size
    raise AssertionError(f"{path} has no {segment},{section} section")


class Fixture:
    """A checkout the packaging script runs in, with the build trees of both SDKs."""

    def __init__(self, root: Path):
        self.root = root
        self.checkout = root / "checkout"
        self.scratch = root / "objects"
        self.scratch.mkdir()
        for relative in COPIED:
            self.copy(relative)
        for manifest in sorted((ROOT / "Kernarium/PrivacyManifests").glob("*.xcprivacy")):
            self.copy(manifest.relative_to(ROOT).as_posix())
        for header in HEADERS:
            (self.checkout / header).parent.mkdir(parents=True, exist_ok=True)
            (self.checkout / header).write_text("// fixture header\n")
        runtime_header = self.checkout / "Kernarium/Runtime/KernariumRuntime.h"
        runtime_header.parent.mkdir(parents=True, exist_ok=True)
        runtime_header.write_text(f"#define KERNARIUM_RUNTIME_API_VERSION {API_VERSION}U\n")
        # The GPU prefixes' verification and the encoder archive's build are other tools' work.
        # The stand-in records the prefix it was asked to verify.
        self.verified = root / "verified-prefixes"
        verifier = self.checkout / "dependencies/build-apple-gpu.sh"
        verifier.write_text(f'#!/bin/sh\nprintf \'%s\\n\' "$*" >> "{self.verified}"\nexit 0\n')
        verifier.chmod(0o755)
        # The release the AOT component of a device package comes from, and its artifact.
        release = self.checkout / "android/lineage-24/metadata/accepted-release.env"
        release.parent.mkdir(parents=True)
        release.write_text("LINEAGE24_ACCEPTED_DIRECTORY_NAME='fixture-release'\n")
        (release.parent / "accepted-aot.env").write_text("LINEAGE24_ACCEPTED_AOT_ARCHIVES='yes'\n")
        artifact = self.checkout / ".build/android/aot/fixture-release/artifact.json"
        artifact.parent.mkdir(parents=True)
        artifact.write_text("{}\n")
        # The record of a package is of the commit it is made from: the checkout is a Git work tree
        # whose build trees are not tracked.
        (self.checkout / ".gitignore").write_text(".build/\n")
        for arguments in (
            ["init", "-q", "--template=", "."],
            ["add", "-A"],
            ["-c", "commit.gpgsign=false", "commit", "-q", "-m", "the fixture"],
        ):
            run_checked(["git", "-C", self.checkout, *arguments])
        self.bin = root / "bin"
        self.bin.mkdir()
        # The inputs the clone links: the kernels and the prefixes a device build would read.
        for name in ("linux", "android"):
            kernel = self.checkout / ".build/kernel/artifacts" / name
            kernel.mkdir(parents=True)
            (kernel / "kernel-artifact.json").write_text(f'{{"name": "{name}"}}\n')
        for name in ("network", "x86"):
            prefix = self.checkout / ".build/dependencies/ios-device-arm64" / name
            prefix.mkdir(parents=True)
            (prefix / "provenance.tsv").write_text(f"{name}\n")
        # A build of a tree is logged and, when the test asks, does a thing of its own first.
        self.builds = root / "builds.log"
        cmake = self.bin / "cmake"
        cmake.write_text(
            FAKE_CMAKE
            % {
                "python": sys.executable,
                "template": str(self.checkout / ".build"),
                "presets": DEVICE_PRESETS,
                "builds": str(self.builds),
                "cmake": shutil.which("cmake"),
            }
        )
        cmake.chmod(0o755)
        # The one signature the script makes is the step that follows the record of the package.
        codesign = self.bin / "codesign"
        codesign.write_text(
            f'#!/bin/sh\n[ -z "${{{SIGN_HOOK}:-}}" ] || "${SIGN_HOOK}" "$@" || exit $?\n'
            f'exec "{shutil.which("codesign")}" "$@"\n'
        )
        codesign.chmod(0o755)
        xcodebuild = self.bin / "xcodebuild"
        xcodebuild.write_text(
            f'#!/bin/sh\n"{shutil.which("xcodebuild")}" "$@" || exit $?\n'
            f'[ -z "${{{CREATE_HOOK}:-}}" ] || "${CREATE_HOOK}" "$@" || exit $?\n'
            f'[ -n "${{{PLANTED_SLICE}:-}}" ] || exit 0\n'
            "for argument; do output=$argument; done\n"
            'case "$output" in\n'
            "*/KosmicKrisp.xcframework)\n"
            f'\tslice="$(dirname "$output")/Lavapipe.xcframework/{SLICE_DEVICE}"\n'
            f'\tmkdir -p "$slice" && cp -R "${PLANTED_SLICE}" "$slice/Lavapipe.framework"\n'
            "\t;;\n"
            "esac\n"
        )
        xcodebuild.chmod(0o755)
        for sdk in (DEVICE, SIMULATOR):
            self.build_sdk(sdk)

    def configure(self, tree: str, prefix: Path | None):
        """The GPU prefix a configure gave the runtime tree `tree`, or none: its CMakeCache.txt names it."""
        cache = self.checkout / ".build" / tree / "CMakeCache.txt"
        if prefix is None:
            cache.unlink(missing_ok=True)
            return
        cache.parent.mkdir(parents=True, exist_ok=True)
        cache.write_text(
            "# fixture cache\n"
            "CMAKE_BUILD_TYPE:STRING=Release\n"
            f"UML_APPLE_GPU_DEPENDENCY_PREFIX:PATH={prefix}\n"
            "UML_AOT_MODE:STRING=off\n"
        )

    def copy(self, relative: str):
        destination = self.checkout / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / relative, destination)

    def compile(self, sdk: Sdk, output: Path, source: str, *flags: str):
        """An object (`-c` among the flags) or a linked image of `source`. The object is kept and linked
        in a second step: a one-step build with -g would leave a dSYM beside the image."""
        path = self.scratch / f"{sdk.name}-{output.name}.c"
        path.write_text(source)
        output.parent.mkdir(parents=True, exist_ok=True)
        base = ["xcrun", "--sdk", sdk.xcrun_sdk, "clang", "-arch", "arm64", sdk.minimum_flag]
        if "-c" in flags:
            run_checked([*base, "-g", "-c", "-o", output, path])
            return
        obj = path.with_suffix(".o")
        run_checked([*base, "-g", "-c", "-o", obj, path])
        run_checked([*base, "-o", output, obj, *flags])

    def framework(
        self,
        sdk: Sdk,
        directory: Path,
        name: str,
        source: str,
        *flags: str,
        info: dict | None = None,
    ) -> Path:
        """A framework bundle holding a dynamic library whose install name is its own, with the
        keys of `info` added to its Info.plist."""
        bundle = directory / f"{name}.framework"
        self.compile(
            sdk,
            bundle / name,
            source,
            "-dynamiclib",
            "-install_name",
            f"@rpath/{name}.framework/{name}",
            *flags,
        )
        (bundle / "Info.plist").write_bytes(
            plistlib.dumps(
                {
                    "CFBundleIdentifier": f"test.{name}",
                    "CFBundleExecutable": name,
                    "CFBundleName": name,
                    "CFBundlePackageType": "FMWK",
                    "CFBundleShortVersionString": "1.0",
                    "CFBundleVersion": str(API_VERSION),
                    "MinimumOSVersion": "17.0",
                    **(info or {}),
                }
            )
        )
        return bundle

    def make_symbols(self, bundle: Path, symbols: Path):
        """The dSYM of the bundle's library, made before the library loses its local symbols."""
        run_checked(["xcrun", "dsymutil", bundle / bundle.stem, "-o", symbols])

    def build_sdk(self, sdk: Sdk):
        tree = self.checkout / ".build" / sdk.tree
        gpu = self.root / sdk.gpu_directory
        self.configure(sdk.tree, gpu)
        aot_directory = tree / "lib"
        # The AOT framework: signed as a bundle by its own build, as darwin/cpu/arm64/aot does.
        aot = self.framework(sdk, aot_directory, AOT, "int uml_aot_entry(void) { return 1; }\n")
        run_checked(["/usr/bin/codesign", "--force", "--sign", "-", aot])
        # The GPU frameworks. The Simulator's rendering is the software one, and each SDK has its own
        # Vulkan driver.
        for name in (*GL, sdk.vulkan_driver):
            software = (
                "int softpipe_create_screen(void) { return 0; }\n"
                if sdk is SIMULATOR and name == "MesaGallium"
                else ""
            )
            bundle = self.framework(
                sdk,
                gpu / "Frameworks",
                name,
                f"{software}int {name.lower()}(void) {{ return 0; }}\n",
            )
            self.make_symbols(bundle, gpu / f"dSYMs/{name}.framework.dSYM")
        self.build_runtime(sdk, sdk.vulkan_driver)
        # The two archives the runtime tree makes for the capability tests.
        for archive in ("libuml_host_battery", "libuml_video_encoder"):
            output = tree / "darwin/platform" / f"{archive}.a"
            output.parent.mkdir(parents=True, exist_ok=True)
            obj = self.scratch / f"{sdk.name}-{archive}.o"
            self.compile(sdk, obj, f"int {archive}(void) {{ return 0; }}\n", "-c")
            run_checked(["xcrun", "libtool", "-static", "-o", output, obj])

    def configured_prefix(self, tree: str) -> str:
        """The GPU prefix the CMake cache of `tree` names: what a link of the tree uses."""
        cache = self.checkout / ".build" / tree / "CMakeCache.txt"
        for line in cache.read_text().splitlines():
            if line.startswith("UML_APPLE_GPU_DEPENDENCY_PREFIX:"):
                return line.split("=", 1)[1]
        raise AssertionError(f"{cache} names no GPU prefix")

    def record_link(self, tree: str, runtime: Path):
        """The step after a successful link: the build's own script records the prefix the tree is
        configured with, beside the framework."""
        run_checked(
            [
                shutil.which("cmake"),
                f"-DPREFIX={self.configured_prefix(tree)}",
                f"-DRECORD={runtime}.gpu-prefix",
                "-P",
                ROOT / GPU_RECORD_SCRIPT,
            ]
        )

    def build_runtime(
        self,
        sdk: Sdk,
        *drivers: str,
        carries_kernel: bool = True,
        name: str = RUNTIME,
        tree_name: str | None = None,
        source: str = "",
    ):
        """The runtime `name` of `sdk` in its tree (`tree_name`, the Android tree unless named),
        loading the named Vulkan driver frameworks, each of either SDK. It records its SDK's kernel
        release and, unless told not to, embeds that kernel's banner. A link of the build leaves
        the record of the GPU prefix the tree is configured with. Only the Android runtime links the
        AOT framework. `source` is more C for the runtime to define."""
        links_aot = name == RUNTIME
        tree = self.checkout / ".build" / (tree_name or sdk.tree)
        runtime_directory = tree / "Kernarium/Runtime"
        aot = self.checkout / ".build" / sdk.tree / "lib" / f"{AOT}.framework"
        shutil.rmtree(runtime_directory, ignore_errors=True)
        # The runtime links the AOT framework, carries the kernel's symbols only in its dSYM, and names the
        # silent audio setting only on the Simulator.
        setting = (
            f'const char *audio_setting(void) {{ return "{AUDIO_SETTING}"; }}\n'
            if sdk is SIMULATOR
            else ""
        )
        loaded = [aot / AOT] if links_aot else []
        calls = "uml_aot_entry()" if links_aot else "0"
        declarations = "extern int uml_aot_entry(void);\n" if links_aot else ""
        for driver in drivers:
            # The runtime is linked with a stand-in of the same install name, so it may name the other
            # SDK's driver.
            stub = self.framework(
                sdk,
                self.scratch / f"{sdk.name}-drivers",
                driver,
                f"int {driver.lower()}(void) {{ return 0; }}\n",
            )
            loaded.append(stub / driver)
            declarations += f"extern int {driver.lower()}(void);\n"
            calls += f" + {driver.lower()}()"
        kernel = []
        if carries_kernel:
            image = self.scratch / f"{sdk.name}-vmlinux"
            image.write_bytes(
                f"Linux version {sdk.kernel_release} (kernarium@kernarium)\0".encode()
            )
            kernel.append(f"-Wl,-sectcreate,__TEXT,__uml_elf,{image}")
        runtime = self.framework(
            sdk,
            runtime_directory,
            name,
            f"{declarations}"
            "__attribute__((used)) static int __uml_kernel_symbols = 1;\n"
            f'__attribute__((used)) const char runtime_api_stamp[] = "kernarium-runtime-api-version={API_VERSION}U";\n'
            f"{setting}{source}int runtime(void) {{ return {calls}; }}\n",
            "-Wl,-rpath,@loader_path/..",
            "-x",
            "none",
            *loaded,
            *kernel,
            info={KERNEL_RELEASE_KEY: sdk.kernel_release},
        )
        self.make_symbols(runtime, runtime_directory / f"{name}.framework.dSYM")
        run_checked(["xcrun", "strip", "-x", runtime / name])
        self.record_link(tree_name or sdk.tree, runtime)

    def invocation(
        self,
        output: Path,
        sdks=(DEVICE, SIMULATOR),
        planted_slice: Path | None = None,
        gpu_prefixes: dict[str, Path | str] | None = None,
        runtimes: str = "android",
        hooks: dict[str, Path] | None = None,
        extra: tuple[str, ...] = (),
    ) -> tuple[list, dict[str, str]]:
        """The command of a run of the script and its environment. The GPU prefixes are those of
        the runtime trees, unless a variable of `gpu_prefixes` names one. `hooks` names scripts for
        the steps of BUILD_HOOK, CREATE_HOOK and SIGN_HOOK."""
        environment = {
            **os.environ,
            "PATH": f"{self.bin}:{os.environ['PATH']}",
            "KERNARIUM_XCFRAMEWORK_OUTPUT": str(output),
        }
        for variable in (DEVICE.gpu_variable, SIMULATOR.gpu_variable, PLANTED_SLICE):
            environment.pop(variable, None)
        environment.update({name: str(prefix) for name, prefix in (gpu_prefixes or {}).items()})
        if planted_slice is not None:
            environment[PLANTED_SLICE] = str(planted_slice)
        environment.update({name: str(script) for name, script in (hooks or {}).items()})
        selected = [part for sdk in sdks for part in ("--sdk", sdk.name)]
        command = ["/bin/sh", self.checkout / SCRIPT, *selected, "--runtimes", runtimes, *extra]
        return command, environment

    def package(self, output: Path, **options):
        """A run of the script (`invocation`), from the fixture's checkout."""
        command, environment = self.invocation(output, **options)
        return run(command, env=environment, cwd=self.checkout, timeout=240)


def script_errors(result) -> list[str]:
    """The lines of a run that the packaging script's own failure wrote."""
    return [line for line in result.stderr.splitlines() if line.startswith(f"{SCRIPT}: ")]


def codesign_verifies(path: Path) -> bool:
    return run(["/usr/bin/codesign", "--verify", "--strict", path]).returncode == 0


def is_signed(path: Path) -> bool:
    return "not signed at all" not in run(["/usr/bin/codesign", "--display", path]).stderr


def is_linker_signed(binary: Path) -> bool:
    return "linker-signed" in run(["/usr/bin/codesign", "--display", "--verbose=2", binary]).stderr


class PackagingFixtureCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix="package-signatures.")
        cls.addClassCleanup(cls.scratch.cleanup)
        root = Path(cls.scratch.name)
        cls.fixture = Fixture(root)
        cls.output = root / "published"
        result = cls.fixture.package(cls.output)
        if result.returncode != 0:
            raise AssertionError(f"packaging failed ({result.returncode}): {result.stderr}")
        cls.built_aot = {
            sdk: macho_section(
                cls.fixture.checkout / ".build" / sdk.tree / "lib" / f"{AOT}.framework" / AOT,
                "__TEXT",
                "__text",
            )
            for sdk in (DEVICE, SIMULATOR)
        }

    def slices(self):
        # The runtime, MesaEGL, MesaGallium and the AOT framework in each slice, and each SDK's Vulkan
        # driver: the device's KosmicKrisp and the Simulator's Lavapipe.
        found = sorted(self.output.glob("*.xcframework/*/*.framework"))
        self.assertEqual(len(found), 10, [str(path) for path in found])
        return found

    @staticmethod
    def driver_slices(output: Path) -> list[str]:
        """The slices of the two Vulkan drivers a published set holds."""
        return sorted(
            path.relative_to(output).as_posix()
            for name in ("KosmicKrisp", "Lavapipe")
            for path in output.glob(f"{name}.xcframework/ios-*")
        )

    def package_again(self, name: str, **options):
        output = Path(self.scratch.name) / name
        self.addCleanup(shutil.rmtree, output, True)
        return output, self.fixture.package(output, **options)

    def gpu_prefix(self, sdk: Sdk) -> Path:
        """The GPU prefix the fixture's runtime tree of `sdk` was configured with."""
        return self.fixture.root / sdk.gpu_directory

    def other_gpu_prefix(self, sdk: Sdk) -> Path:
        """A second, complete GPU prefix of `sdk`, which a package of it would accept."""
        other = self.fixture.root / f"{sdk.gpu_directory}-other"
        shutil.copytree(self.gpu_prefix(sdk), other, symlinks=True)
        self.addCleanup(shutil.rmtree, other, True)
        return other

    def configure_until_the_test_ends(self, tree: str, prefix: Path | None):
        cache = self.fixture.checkout / ".build" / tree / "CMakeCache.txt"
        recorded = cache.read_bytes() if cache.exists() else None
        if recorded is None:
            self.addCleanup(cache.unlink, True)
        else:
            self.addCleanup(cache.write_bytes, recorded)
        self.fixture.configure(tree, prefix)

    def runtime_tree_framework(self, sdk: Sdk) -> Path:
        """The runtime framework the fixture's build tree of `sdk` holds."""
        return (
            self.fixture.checkout
            / ".build"
            / sdk.tree
            / "Kernarium/Runtime"
            / f"{RUNTIME}.framework"
        )


class PackageFrameworkSignatureTests(PackagingFixtureCase):
    def test_each_packaged_runtime_slice_keeps_the_record_of_its_kernels_release(self):
        for sdk in (DEVICE, SIMULATOR):
            with self.subTest(sdk.name):
                framework = (
                    self.output / f"{RUNTIME}.xcframework" / sdk.slice / f"{RUNTIME}.framework"
                )
                record = plistlib.loads((framework / "Info.plist").read_bytes())
                self.assertEqual(record.get(KERNEL_RELEASE_KEY), sdk.kernel_release)
                self.assertIn(
                    f"Linux version {sdk.kernel_release} ".encode(),
                    macho_section(framework / RUNTIME, "__TEXT", "__uml_elf"),
                )

    def test_a_runtime_that_records_another_release_than_it_embeds_fails_packaging(self):
        # What a tree holds after a configure for another kernel bundle and no build of the runtime.
        for sdk, other in ((DEVICE, SIMULATOR), (SIMULATOR, DEVICE)):
            with self.subTest(sdk.name):
                framework = self.runtime_tree_framework(sdk)
                info = framework / "Info.plist"
                recorded = info.read_bytes()
                self.addCleanup(info.write_bytes, recorded)
                values = plistlib.loads(recorded)
                values[KERNEL_RELEASE_KEY] = other.kernel_release
                info.write_bytes(plistlib.dumps(values))
                output, result = self.package_again("stale-record")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    f"{sdk.tree}/Kernarium/Runtime/{RUNTIME}.framework: records the kernel release "
                    f"{other.kernel_release} but embeds {sdk.kernel_release}",
                    result.stderr,
                )
                self.assertFalse(output.exists())
                info.write_bytes(recorded)

    def test_a_runtime_that_embeds_no_kernel_fails_packaging(self):
        self.addCleanup(self.fixture.build_runtime, DEVICE, DEVICE.vulkan_driver)
        self.fixture.build_runtime(DEVICE, DEVICE.vulkan_driver, carries_kernel=False)
        output, result = self.package_again("no-kernel", sdks=(DEVICE,))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(
            f"records the kernel release {DEVICE.kernel_release} but embeds no kernel",
            result.stderr,
        )
        self.assertFalse(output.exists())

    def test_a_runtime_that_records_no_kernel_release_fails_packaging(self):
        for sdk in (DEVICE, SIMULATOR):
            info = self.runtime_tree_framework(sdk) / "Info.plist"
            recorded = info.read_bytes()
            for value in (None, ""):
                with self.subTest(sdk.name, value=value):
                    self.addCleanup(info.write_bytes, recorded)
                    values = plistlib.loads(recorded)
                    del values[KERNEL_RELEASE_KEY]
                    if value is not None:
                        values[KERNEL_RELEASE_KEY] = value
                    info.write_bytes(plistlib.dumps(values))
                    output, result = self.package_again("no-release", sdks=(sdk,))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("records no kernel release", result.stderr)
                    self.assertFalse(output.exists())
                    info.write_bytes(recorded)

    def test_each_vulkan_driver_has_the_slice_of_its_own_sdk_alone(self):
        self.assertEqual(
            self.driver_slices(self.output),
            [f"KosmicKrisp.xcframework/{SLICE_DEVICE}", f"Lavapipe.xcframework/{SLICE_SIMULATOR}"],
        )

    def test_a_run_for_one_sdk_packages_that_sdks_vulkan_driver_alone(self):
        for sdk, other in ((DEVICE, SIMULATOR), (SIMULATOR, DEVICE)):
            with self.subTest(sdk.name):
                output, result = self.package_again(f"only-{sdk.name}", sdks=(sdk,))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(
                    self.driver_slices(output), [f"{sdk.vulkan_driver}.xcframework/{sdk.slice}"]
                )
                self.assertFalse((output / f"{other.vulkan_driver}.xcframework").exists())

    def test_a_device_slice_of_lavapipe_fails_a_run_for_the_device_alone(self):
        planted = self.fixture.root / DEVICE.gpu_directory / "Frameworks/MesaEGL.framework"
        output, result = self.package_again("planted", sdks=(DEVICE,), planted_slice=planted)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Lavapipe has a device slice", result.stderr)
        self.assertFalse(output.exists())

    def test_a_simulator_prefix_without_lavapipe_fails_simulator_packaging(self):
        frameworks = self.fixture.root / SIMULATOR.gpu_directory / "Frameworks"
        hidden = frameworks / "Lavapipe.hidden"
        (frameworks / "Lavapipe.framework").rename(hidden)
        self.addCleanup(hidden.rename, frameworks / "Lavapipe.framework")
        for sdks in ((SIMULATOR,), (DEVICE, SIMULATOR)):
            with self.subTest([sdk.name for sdk in sdks]):
                output, result = self.package_again("no-lavapipe", sdks=sdks)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("missing framework slice", result.stderr)
                self.assertIn("Lavapipe.framework", result.stderr)
                self.assertFalse(output.exists())
        # The device's packaging does not read the Simulator's prefix.
        output, result = self.package_again("no-lavapipe-device", sdks=(DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_simulator_runtime_loads_lavapipe_and_no_other_vulkan_driver(self):
        self.addCleanup(self.fixture.build_runtime, SIMULATOR, SIMULATOR.vulkan_driver)
        for drivers, message in (
            ((), "does not load Lavapipe"),
            (("KosmicKrisp",), "does not load Lavapipe"),
            (("Lavapipe", "KosmicKrisp"), "loads KosmicKrisp"),
        ):
            with self.subTest(drivers):
                self.fixture.build_runtime(SIMULATOR, *drivers)
                output, result = self.package_again("wrong-driver", sdks=(SIMULATOR,))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                self.assertFalse(output.exists())

    def test_a_device_runtime_that_loads_lavapipe_fails_device_packaging(self):
        self.addCleanup(self.fixture.build_runtime, DEVICE, DEVICE.vulkan_driver)
        self.fixture.build_runtime(DEVICE, "Lavapipe")
        output, result = self.package_again("device-lavapipe", sdks=(DEVICE,))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("its load commands name @rpath/Lavapipe.framework/Lavapipe", result.stderr)
        self.assertFalse(output.exists())

    def test_a_simulator_package_uses_the_prefix_its_trees_were_configured_with(self):
        # A rebuild of a tag configures its trees with the prefix of that release and names no other.
        other = self.other_gpu_prefix(SIMULATOR)
        self.addCleanup(self.fixture.build_runtime, SIMULATOR, SIMULATOR.vulkan_driver)
        self.configure_until_the_test_ends(SIMULATOR.tree, other)
        self.fixture.build_runtime(SIMULATOR, SIMULATOR.vulkan_driver)
        original = self.gpu_prefix(SIMULATOR)
        hidden = original.with_name(f"{original.name}-hidden")
        original.rename(hidden)
        self.addCleanup(hidden.rename, original)
        self.fixture.verified.unlink(missing_ok=True)
        output, result = self.package_again("configured", sdks=(SIMULATOR,))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.driver_slices(output), [f"Lavapipe.xcframework/{SLICE_SIMULATOR}"])
        verified = [line.split()[-3:] for line in self.fixture.verified.read_text().splitlines()]
        self.assertEqual(verified, [["--prefix", str(other), "--verify-only"]])

    def test_a_device_package_uses_the_prefix_the_variable_names(self):
        other = self.other_gpu_prefix(DEVICE)
        self.fixture.verified.unlink(missing_ok=True)
        output, result = self.package_again(
            "named", sdks=(DEVICE,), gpu_prefixes={DEVICE.gpu_variable: other}
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        verified = [line.split()[-3:] for line in self.fixture.verified.read_text().splitlines()]
        self.assertEqual(verified, [["--prefix", str(other), "--verify-only"]])
        self.assertIn(f"-DUML_APPLE_GPU_DEPENDENCY_PREFIX={other}", self.fixture.builds.read_text())

    def test_a_device_package_does_not_take_the_prefix_a_tree_of_the_checkout_names(self):
        self.configure_until_the_test_ends(DEVICE.tree, self.other_gpu_prefix(DEVICE))
        self.fixture.verified.unlink(missing_ok=True)
        output, result = self.package_again("preset-prefix", sdks=(DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)
        (line,) = self.fixture.verified.read_text().splitlines()
        self.assertTrue(
            line.split()[-2].endswith(
                "source/.build/dependencies/apple-gpu-vulkan-experiment/ios-device-arm64"
            ),
            line,
        )

    def test_a_variable_that_names_another_prefix_than_the_configured_one_fails_packaging(self):
        other = self.other_gpu_prefix(SIMULATOR)
        output, result = self.package_again(
            "other-prefix", sdks=(SIMULATOR,), gpu_prefixes={SIMULATOR.gpu_variable: other}
        )
        self.assertNotEqual(result.returncode, 0)
        (line,) = result.stderr.strip().splitlines()
        parts = (
            SIMULATOR.gpu_variable,
            str(other),
            str(self.gpu_prefix(SIMULATOR)),
            SIMULATOR.tree,
        )
        for part in parts:
            self.assertIn(part, line)
        self.assertFalse(output.exists())

    def test_a_variable_that_repeats_the_configured_prefix_is_accepted(self):
        # Spelled through a symbolic link and with a trailing slash.
        spelled = {}
        for sdk in (DEVICE, SIMULATOR):
            link = self.fixture.root / f"{sdk.name}-link"
            link.symlink_to(self.gpu_prefix(sdk))
            self.addCleanup(link.unlink)
            spelled[sdk.gpu_variable] = f"{link}/"
        output, result = self.package_again("same-prefix", gpu_prefixes=spelled)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_simulator_trees_configured_with_two_prefixes_fail_packaging(self):
        other = self.other_gpu_prefix(SIMULATOR)
        linux_tree = "kernarium-runtime-ios-simulator"
        self.configure_until_the_test_ends(linux_tree, other)
        output, result = self.package_again("two-prefixes", sdks=(SIMULATOR,), runtimes="all")
        self.assertNotEqual(result.returncode, 0)
        (line,) = result.stderr.strip().splitlines()
        for part in (linux_tree, SIMULATOR.tree, str(other), str(self.gpu_prefix(SIMULATOR))):
            self.assertIn(part, line)
        self.assertFalse(output.exists())

    def test_a_run_for_one_sdk_reads_the_trees_and_the_variable_of_that_sdk_alone(self):
        # The Simulator's trees and variable disagree; a run for the device does not read them.
        other = self.other_gpu_prefix(SIMULATOR)
        self.configure_until_the_test_ends(SIMULATOR.tree, other)
        output, result = self.package_again(
            "device-alone",
            sdks=(DEVICE,),
            gpu_prefixes={SIMULATOR.gpu_variable: self.gpu_prefix(SIMULATOR)},
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_simulator_trees_that_name_no_prefix_leave_it_to_the_variable_and_the_default(self):
        self.configure_until_the_test_ends(SIMULATOR.tree, None)
        output, result = self.package_again(
            "named",
            sdks=(SIMULATOR,),
            gpu_prefixes={SIMULATOR.gpu_variable: self.gpu_prefix(SIMULATOR)},
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        output, result = self.package_again("default", sdks=(SIMULATOR,))
        self.assertNotEqual(result.returncode, 0)
        # The default prefix is the one selected: the runtime was not linked with it.
        self.assertIn(
            ".build/dependencies/apple-gpu-vulkan-experiment/ios-simulator-arm64", result.stderr
        )
        self.assertFalse(output.exists())

    def test_the_packaged_aot_framework_verifies_as_a_bundle_in_each_slice(self):
        for sdk in (DEVICE, SIMULATOR):
            with self.subTest(sdk.slice):
                bundle = self.output / f"{AOT}.xcframework" / sdk.slice / f"{AOT}.framework"
                result = run(["/usr/bin/codesign", "--verify", "--strict", "--verbose=2", bundle])
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_no_packaged_slice_carries_a_signature_that_fails(self):
        # A signature that the packaging broke would stop dyld at the first page it maps: a slice is
        # unsigned (Xcode signs it on embedding), linker-signed and intact, or a bundle that verifies.
        for bundle in self.slices():
            with self.subTest(str(bundle.relative_to(self.output))):
                binary = bundle / bundle.stem
                if not is_signed(binary):
                    continue
                if is_linker_signed(binary):
                    alone = Path(self.scratch.name) / "alone"
                    shutil.copy2(binary, alone)
                    verified = codesign_verifies(alone)
                    alone.unlink()
                    self.assertTrue(verified, "the linker's signature no longer matches the binary")
                else:
                    self.assertTrue(
                        codesign_verifies(bundle),
                        run(["/usr/bin/codesign", "--verify", "--strict", bundle]).stderr,
                    )

    def test_signing_leaves_the_code_of_the_aot_framework_as_its_build_made_it(self):
        # scripts/check-embedded-artifacts.py compares this section with the accepted AOT artifact.
        for sdk in (DEVICE, SIMULATOR):
            with self.subTest(sdk.slice):
                packaged = self.output / f"{AOT}.xcframework" / sdk.slice / f"{AOT}.framework" / AOT
                self.assertEqual(
                    hashlib.sha256(macho_section(packaged, "__TEXT", "__text")).hexdigest(),
                    hashlib.sha256(self.built_aot[sdk]).hexdigest(),
                )


class RuntimeGpuPrefixRecordPackagingTests(PackagingFixtureCase):
    """Packaging reads the prefix a runtime was linked with from the record its build left."""

    @staticmethod
    def linux_tree(sdk: Sdk) -> str:
        return {
            DEVICE: "kernarium-runtime-ios-device",
            SIMULATOR: "kernarium-runtime-ios-simulator",
        }[sdk]

    @staticmethod
    def x86_64_tree(sdk: Sdk) -> str:
        return {
            DEVICE: "kernarium-runtime-ios-device-x86_64-4k",
            SIMULATOR: "kernarium-runtime-ios-simulator-x86_64-4k",
        }[sdk]

    def build_runtime_until_the_test_ends(self, sdk: Sdk, name: str, tree: str):
        """A runtime `name` in the tree `tree` beside the Android one, linked with the prefix
        the tree is configured with; the tree goes with the test."""
        self.addCleanup(shutil.rmtree, self.fixture.checkout / ".build" / tree, True)
        self.fixture.configure(tree, self.gpu_prefix(sdk))
        self.fixture.build_runtime(sdk, sdk.vulkan_driver, name=name, tree_name=tree)

    def record_of(self, sdk: Sdk, tree: str | None = None, name: str = RUNTIME) -> Path:
        return (
            self.fixture.checkout
            / ".build"
            / (tree or sdk.tree)
            / "Kernarium/Runtime"
            / f"{name}.framework.gpu-prefix"
        )

    def assert_refused_as_unlinked_with(self, result, output: Path, *parts: str):
        """The run failed on one line that names what a reader needs to rebuild the runtime."""
        self.assertNotEqual(result.returncode, 0)
        (line,) = script_errors(result)
        for part in ("linked with the GPU prefix", "rebuild it: cmake --build .build/", *parts):
            self.assertIn(part, line)
        self.assertFalse(output.exists())

    def test_a_runtime_linked_with_another_prefix_than_its_tree_names_now_fails_packaging(self):
        # A configure for another valid prefix relinks nothing, and a build that is interrupted before
        # its link leaves the runtime as it was: the caches agree with the selected prefix, the
        # runtime does not. A device runtime is linked by the run that packages it.
        for sdk in (SIMULATOR,):
            with self.subTest(sdk.name):
                other = self.other_gpu_prefix(sdk)
                self.addCleanup(self.fixture.build_runtime, sdk, sdk.vulkan_driver)
                self.configure_until_the_test_ends(sdk.tree, other)
                output, result = self.package_again("unlinked", sdks=(sdk,))
                self.assert_refused_as_unlinked_with(
                    result,
                    output,
                    sdk.tree,
                    RUNTIME,
                    os.path.realpath(self.gpu_prefix(sdk)),
                    str(other),
                )
                # The build that links it again records the prefix of the tree, and the package passes.
                self.fixture.build_runtime(sdk, sdk.vulkan_driver)
                output, result = self.package_again("relinked", sdks=(sdk,))
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_run_for_all_runtimes_refuses_an_android_runtime_left_linked_with_the_other_prefix(
        self,
    ):
        # run-ios-mac.sh builds the Linux runtime alone by default. After an interrupted switch of the
        # Android tree from an alternate prefix to the default, both caches name the default and the
        # Android runtime is still the one linked with the alternate.
        for sdk in (SIMULATOR,):
            with self.subTest(sdk.name):
                other = self.other_gpu_prefix(sdk)
                self.build_runtime_until_the_test_ends(sdk, LINUX_RUNTIME, self.linux_tree(sdk))
                self.addCleanup(self.fixture.build_runtime, sdk, sdk.vulkan_driver)
                self.configure_until_the_test_ends(sdk.tree, other)
                self.fixture.build_runtime(sdk, sdk.vulkan_driver)
                self.fixture.configure(sdk.tree, self.gpu_prefix(sdk))
                output, result = self.package_again("switch", sdks=(sdk,), runtimes="all")
                self.assert_refused_as_unlinked_with(
                    result, output, sdk.tree, RUNTIME, str(self.gpu_prefix(sdk))
                )
                self.assertIn(os.path.realpath(other), result.stderr)
                # Linked again with the default, the same layout packages both runtimes.
                self.fixture.build_runtime(sdk, sdk.vulkan_driver)
                output, result = self.package_again("switched", sdks=(sdk,), runtimes="all")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertTrue((output / f"{LINUX_RUNTIME}.xcframework").is_dir())

    def test_a_run_for_all_runtimes_refuses_a_linux_runtime_linked_with_the_other_prefix(self):
        for sdk in (SIMULATOR,):
            with self.subTest(sdk.name):
                tree = self.linux_tree(sdk)
                self.build_runtime_until_the_test_ends(sdk, LINUX_RUNTIME, tree)
                other = self.other_gpu_prefix(sdk)
                self.configure_until_the_test_ends(tree, other)
                self.fixture.build_runtime(
                    sdk, sdk.vulkan_driver, name=LINUX_RUNTIME, tree_name=tree
                )
                self.fixture.configure(tree, self.gpu_prefix(sdk))
                output, result = self.package_again("linux", sdks=(sdk,), runtimes="all")
                self.assert_refused_as_unlinked_with(
                    result, output, tree, LINUX_RUNTIME, os.path.realpath(other)
                )

    def test_a_run_for_the_x86_64_runtime_refuses_one_linked_with_the_other_prefix(self):
        for sdk in (SIMULATOR,):
            with self.subTest(sdk.name):
                tree = self.x86_64_tree(sdk)
                self.build_runtime_until_the_test_ends(sdk, X86_64_RUNTIME, tree)
                other = self.other_gpu_prefix(sdk)
                # A configure of the tree for the other prefix, and no link.
                self.configure_until_the_test_ends(tree, other)
                output, result = self.package_again("x86", sdks=(sdk,), runtimes="x86_64")
                self.assert_refused_as_unlinked_with(
                    result, output, tree, X86_64_RUNTIME, str(other)
                )

    def test_a_runtime_without_a_record_of_its_prefix_fails_packaging(self):
        record = self.record_of(DEVICE)
        saved = record.read_bytes()
        self.addCleanup(record.write_bytes, saved)
        for content in (None, b"", b"\n"):
            with self.subTest(content):
                if content is None:
                    record.unlink()
                else:
                    record.write_bytes(content)
                output, result = self.package_again("unrecorded", sdks=(DEVICE,))
                self.assertNotEqual(result.returncode, 0)
                (line,) = script_errors(result)
                for part in (
                    RUNTIME,
                    DEVICE.tree,
                    "no record of the GPU prefix",
                    f"rebuild it: cmake --build .build/{DEVICE.tree}",
                ):
                    self.assertIn(part, line)
                self.assertFalse(output.exists())

    def test_a_record_that_names_the_prefix_through_a_link_is_accepted(self):
        # The record is canonical when a build writes it; a spelling through a symbolic link still
        # names the selected prefix.
        record = self.record_of(DEVICE)
        saved = record.read_bytes()
        self.addCleanup(record.write_bytes, saved)
        link = self.fixture.root / "device-record-link"
        link.symlink_to(self.gpu_prefix(DEVICE))
        self.addCleanup(link.unlink)
        record.write_text(f"{link}/\n")
        output, result = self.package_again("link-record", sdks=(DEVICE,))
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_record_of_a_runtime_stays_beside_the_framework_and_out_of_the_package(self):
        for sdk in (DEVICE, SIMULATOR):
            with self.subTest(sdk.name):
                framework = self.runtime_tree_framework(sdk)
                self.assertEqual(
                    self.record_of(sdk).read_text(), f"{os.path.realpath(self.gpu_prefix(sdk))}\n"
                )
                self.assertFalse(list(framework.rglob("*.gpu-prefix")))
        self.assertEqual(list(self.output.rglob("*.gpu-prefix")), [])


if __name__ == "__main__":
    automation_shards.main()
