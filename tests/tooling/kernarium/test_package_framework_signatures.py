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
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import os
import plistlib
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
SCRIPT = "Kernarium/scripts/package-ios-frameworks.sh"
# What the script reads from its own checkout besides the build trees.
COPIED = (
    SCRIPT,
    "dependencies/publish-prefix.py",
    "scripts/check-host-name.py",
    "scripts/check-no-aot-diagnostics.py",
    "scripts/check-no-fexcore.py",
    "scripts/check-privacy-manifests.py",
    "scripts/check-software-renderer.py",
    "Andarium/scripts/check-release-archive.py",
)
HEADERS = ("darwin/platform/host_battery.hpp", "darwin/platform/video_encoder.hpp",
           "darwin/platform/video_decoder.hpp")
RUNTIME = "KRuntime_Android_6_18_4K"
AOT = "UmlArm64Aot"
# The setting a Simulator runtime's host code names and a device runtime's must not.
AUDIO_SETTING = "KERNARIUM_AUDIO_OUTPUT"
SLICE_DEVICE = "ios-arm64"
SLICE_SIMULATOR = "ios-arm64-simulator"
MACH_O_MAGIC = 0xFEEDFACF
LC_SEGMENT_64 = 0x19


class Sdk:
    """One packaged SDK: how its frameworks are built and where the script looks for them."""

    def __init__(self, name, slice_name, xcrun_sdk, minimum_flag, tree, gpu_variable, gpu_directory):
        self.name = name
        self.slice = slice_name
        self.xcrun_sdk = xcrun_sdk
        self.minimum_flag = minimum_flag
        self.tree = tree
        self.gpu_variable = gpu_variable
        self.gpu_directory = gpu_directory


DEVICE = Sdk("device", SLICE_DEVICE, "iphoneos", "-mios-version-min=17.0",
             "kernarium-runtime-ios-device-android-4k", "KERNARIUM_DEVICE_GPU_PREFIX", "gpu-device")
SIMULATOR = Sdk("simulator", SLICE_SIMULATOR, "iphonesimulator", "-mios-simulator-version-min=17.0",
                "kernarium-runtime-ios-simulator-android-4k", "KERNARIUM_SIMULATOR_GPU_PREFIX", "gpu-simulator")


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], stdin=subprocess.DEVNULL,
                            capture_output=True, text=True, check=False, **kwargs)
    return result


def run_checked(command, **kwargs):
    result = run(command, **kwargs)
    if result.returncode != 0:
        raise RuntimeError(f"{command[0]} failed ({result.returncode}): {result.stderr}{result.stdout}")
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
                name = data[entry:entry + 16].rstrip(b"\0").decode()
                owner = data[entry + 16:entry + 32].rstrip(b"\0").decode()
                length, offset = struct.unpack_from("<QI", data, entry + 40)
                if (owner, name) == (segment, section):
                    return data[offset:offset + length]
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
        # The GPU prefixes' verification and the encoder archive's build are other tools' work.
        verifier = self.checkout / "dependencies/build-apple-gpu.sh"
        verifier.write_text("#!/bin/sh\nexit 0\n")
        verifier.chmod(0o755)
        self.bin = root / "bin"
        self.bin.mkdir()
        cmake = self.bin / "cmake"
        cmake.write_text(f'#!/bin/sh\n[ "$1" = --build ] && exit 0\nexec "{shutil.which("cmake")}" "$@"\n')
        cmake.chmod(0o755)
        for sdk in (DEVICE, SIMULATOR):
            self.build_sdk(sdk)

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

    def framework(self, sdk: Sdk, directory: Path, name: str, source: str, *flags: str) -> Path:
        """A framework bundle holding a dynamic library whose install name is its own."""
        bundle = directory / f"{name}.framework"
        self.compile(sdk, bundle / name, source, "-dynamiclib",
                     "-install_name", f"@rpath/{name}.framework/{name}", *flags)
        (bundle / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleIdentifier": f"test.{name}", "CFBundleExecutable": name, "CFBundleName": name,
            "CFBundlePackageType": "FMWK", "CFBundleShortVersionString": "1.0", "CFBundleVersion": "1",
            "MinimumOSVersion": "17.0",
        }))
        return bundle

    def make_symbols(self, bundle: Path, symbols: Path):
        """The dSYM of the bundle's library, made before the library loses its local symbols."""
        run_checked(["xcrun", "dsymutil", bundle / bundle.stem, "-o", symbols])

    def build_sdk(self, sdk: Sdk):
        tree = self.checkout / ".build" / sdk.tree
        gpu = self.root / sdk.gpu_directory
        runtime_directory = tree / "Kernarium/Runtime"
        aot_directory = tree / "lib"
        # The AOT framework: signed as a bundle by its own build, as darwin/cpu/arm64/aot does.
        aot = self.framework(sdk, aot_directory, AOT, "int uml_aot_entry(void) { return 1; }\n")
        run_checked(["/usr/bin/codesign", "--force", "--sign", "-", aot])
        # The runtime links the AOT framework, carries the kernel's symbols only in its dSYM, and names the
        # silent audio setting only on the Simulator.
        setting = f'const char *audio_setting(void) {{ return "{AUDIO_SETTING}"; }}\n' \
            if sdk is SIMULATOR else ""
        runtime = self.framework(
            sdk, runtime_directory, RUNTIME,
            "extern int uml_aot_entry(void);\n"
            "__attribute__((used)) static int __uml_kernel_symbols = 1;\n"
            f"{setting}int runtime(void) {{ return uml_aot_entry(); }}\n",
            "-Wl,-rpath,@loader_path/..", "-x", "none", aot / AOT)
        self.make_symbols(runtime, runtime_directory / f"{RUNTIME}.framework.dSYM")
        run_checked(["xcrun", "strip", "-x", runtime / RUNTIME])
        # The GPU frameworks. The Simulator's rendering is the software one.
        names = ["MesaEGL", "MesaGallium"] + (["KosmicKrisp"] if sdk is DEVICE else [])
        for name in names:
            software = "int softpipe_create_screen(void) { return 0; }\n" \
                if sdk is SIMULATOR and name == "MesaGallium" else ""
            bundle = self.framework(sdk, gpu / "Frameworks", name, f"{software}int {name.lower()}(void) {{ return 0; }}\n")
            self.make_symbols(bundle, gpu / f"dSYMs/{name}.framework.dSYM")
        # The two archives the runtime tree makes for the capability tests.
        for archive in ("libuml_host_battery", "libuml_video_encoder"):
            output = tree / "darwin/platform" / f"{archive}.a"
            output.parent.mkdir(parents=True, exist_ok=True)
            obj = self.scratch / f"{sdk.name}-{archive}.o"
            self.compile(sdk, obj, f"int {archive}(void) {{ return 0; }}\n", "-c")
            run_checked(["xcrun", "libtool", "-static", "-o", output, obj])

    def package(self, output: Path):
        environment = {
            **os.environ,
            "PATH": f"{self.bin}:{os.environ['PATH']}",
            "KERNARIUM_XCFRAMEWORK_OUTPUT": str(output),
            DEVICE.gpu_variable: str(self.root / DEVICE.gpu_directory),
            SIMULATOR.gpu_variable: str(self.root / SIMULATOR.gpu_directory),
        }
        return run(["/bin/sh", self.checkout / SCRIPT, "--sdk", "device", "--sdk", "simulator",
                    "--runtimes", "android"], env=environment, timeout=240)


def codesign_verifies(path: Path) -> bool:
    return run(["/usr/bin/codesign", "--verify", "--strict", path]).returncode == 0


def is_signed(path: Path) -> bool:
    return "not signed at all" not in run(["/usr/bin/codesign", "--display", path]).stderr


def is_linker_signed(binary: Path) -> bool:
    return "linker-signed" in run(["/usr/bin/codesign", "--display", "--verbose=2", binary]).stderr


class PackageFrameworkSignatureTests(unittest.TestCase):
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
        cls.built_aot = {sdk: macho_section(
            cls.fixture.checkout / ".build" / sdk.tree / "lib" / f"{AOT}.framework" / AOT, "__TEXT", "__text")
            for sdk in (DEVICE, SIMULATOR)}

    def slices(self):
        # The runtime, MesaEGL, MesaGallium and the AOT framework in each slice, and the device's KosmicKrisp.
        found = sorted(self.output.glob("*.xcframework/*/*.framework"))
        self.assertEqual(len(found), 9, [str(path) for path in found])
        return found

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
                    self.assertTrue(codesign_verifies(bundle),
                                    run(["/usr/bin/codesign", "--verify", "--strict", bundle]).stderr)

    def test_signing_leaves_the_code_of_the_aot_framework_as_its_build_made_it(self):
        # scripts/check-embedded-artifacts.py compares this section with the accepted AOT artifact.
        for sdk in (DEVICE, SIMULATOR):
            with self.subTest(sdk.slice):
                packaged = self.output / f"{AOT}.xcframework" / sdk.slice / f"{AOT}.framework" / AOT
                self.assertEqual(
                    hashlib.sha256(macho_section(packaged, "__TEXT", "__text")).hexdigest(),
                    hashlib.sha256(self.built_aot[sdk]).hexdigest())


if __name__ == "__main__":
    unittest.main()
