#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build X86Pair.app, the application x86_phone_pairs.py installs.

    x86_phone_carrier.py --profile FILE --sign-identity NAME --out DIR/X86Pair.app
    x86_phone_carrier.py --sdk simulator --out DIR/X86Pair.app

The carrier holds no runtime: the runner adds one arm's x86-64 frameworks and
signs the copy again. A device build takes a development provisioning profile
that covers the carrier's bundle identifier (--bundle-id, where a site's profile
or debugger route needs its own) and allows a debugger; the memory and address
space entitlements are used where the profile grants them.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import hashlib  # noqa: E402
import pathlib  # noqa: E402
import plistlib  # noqa: E402
import re  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
from xml.parsers.expat import ExpatError  # noqa: E402

REPOSITORY = pathlib.Path(__file__).resolve().parents[2]
SOURCES = pathlib.Path(__file__).resolve().parent / "carrier"
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
import kernarium  # noqa: E402

NAME = "X86Pair"
RUNTIME = re.compile(r"KRuntime_X86_64_\w+")
GRAPHICS = {"device": "KosmicKrisp", "simulator": "Lavapipe"}
SLICES = {"device": "ios-arm64", "simulator": "ios-arm64-simulator"}
TARGETS = {
    "device": ("iphoneos", "arm64-apple-ios26.0"),
    "simulator": ("iphonesimulator", "arm64-apple-ios26.0-simulator"),
}
MEMORY_ENTITLEMENTS = (
    "com.apple.developer.kernel.extended-virtual-addressing",
    "com.apple.developer.kernel.increased-memory-limit",
)


class CarrierError(RuntimeError):
    pass


def _tool(*command: str | pathlib.Path) -> bytes:
    done = subprocess.run(
        [str(word) for word in command],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        timeout=600,
    )
    if done.returncode:
        raise CarrierError(
            f"{pathlib.Path(str(command[0])).name} failed: "
            f"{done.stderr.decode(errors='replace').strip()}"
        )
    return done.stdout


def frameworks_of(directory: pathlib.Path, sdk: str = "device") -> list[tuple[str, pathlib.Path]]:
    """The frameworks one arm carries, of an XCFramework directory."""
    runtimes = sorted(
        path.name.removesuffix(".xcframework")
        for path in directory.glob("*.xcframework")
        if RUNTIME.fullmatch(path.name.removesuffix(".xcframework"))
    )
    if len(runtimes) != 1:
        raise CarrierError(f"{directory} holds {len(runtimes)} x86-64 runtimes, not one")
    found = []
    for name in (runtimes[0], "MesaEGL", "MesaGallium", GRAPHICS[sdk]):
        framework = directory / f"{name}.xcframework" / SLICES[sdk] / f"{name}.framework"
        if not (framework / name).is_file():
            raise CarrierError(f"{directory} has no {sdk} slice of {name}")
        found.append((name, framework))
    if not kernarium.is_automation_binary(found[0][1] / found[0][0]):
        raise CarrierError(
            f"{found[0][0]} is the release runtime, which boots no payload: package it "
            "with package-ios-frameworks.sh --automation"
        )
    return found


def digest(items: list[tuple[str, pathlib.Path]]) -> str:
    """One SHA-256 over named files and directories."""
    whole = hashlib.sha256()
    for name, root in items:
        files = [root] if root.is_file() else sorted(root.rglob("*"))
        for path in files:
            if path.is_dir() and not path.is_symlink():
                continue
            label = name if path == root else f"{name}/{path.relative_to(root)}"
            content = str(path.readlink()).encode() if path.is_symlink() else path.read_bytes()
            whole.update(f"{label}\0{len(content)}\0".encode())
            whole.update(content)
    return whole.hexdigest()


def identifier_of(app: pathlib.Path) -> str:
    """The bundle identifier of a built carrier, which is what a run launches."""
    try:
        info = plistlib.loads((app / "Info.plist").read_bytes())
        executable, identifier = info["CFBundleExecutable"], info["CFBundleIdentifier"]
    except (OSError, ValueError, KeyError, ExpatError, TypeError) as error:
        raise CarrierError(f"cannot read the Info.plist of {app}: {error}") from None
    if executable != NAME:
        raise CarrierError(f"{app} is not the carrier this script builds")
    return identifier


def entitlements(profile: dict, bundle: str) -> dict:
    """What the carrier signs with, from a decoded provisioning profile."""
    granted = profile.get("Entitlements", {})
    identifier = granted.get("application-identifier", "")
    team, _, pattern = identifier.partition(".")
    covered = pattern == bundle or (pattern.endswith("*") and bundle.startswith(pattern[:-1]))
    if not team or not covered:
        raise CarrierError(f"the profile does not cover {bundle}")
    if granted.get("get-task-allow") is not True:
        raise CarrierError("the profile is not a development one: no debugger could attach")
    signed = {
        "application-identifier": f"{team}.{bundle}",
        "com.apple.developer.team-identifier": team,
        "get-task-allow": True,
    }
    signed.update({name: True for name in MEMORY_ENTITLEMENTS if granted.get(name) is True})
    return signed


def _sign(path: pathlib.Path, identity: str, *options: str) -> None:
    _tool("codesign", "--force", "--sign", identity, "--timestamp=none", *options, path)


def build(
    app: pathlib.Path,
    *,
    sdk: str,
    identity: str,
    profile: pathlib.Path | None,
    bundle_id: str | None = None,
) -> None:
    if app.exists():
        raise CarrierError(f"{app} exists: name another --out")
    if app.name != f"{NAME}.app":
        raise CarrierError(f"the application is named {NAME}.app")
    name, target = TARGETS[sdk]
    app.mkdir(parents=True)
    includes = ("GuestHost/Sources", "Kernarium/Runtime", "darwin", "darwin/api/include")
    _tool(
        "xcrun", "--sdk", name, "clang++", "-std=c++20", "-fobjc-arc", "-O2",
        "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-target", target,
        *(f"-I{REPOSITORY / directory}" for directory in includes),
        SOURCES / "x86_pair_carrier.mm",
        REPOSITORY / "GuestHost" / "Sources" / "KernariumRuntimeLoader.mm",
        "-framework", "UIKit", "-framework", "MetalKit", "-framework", "Metal",
        "-framework", "Foundation", "-o", app / NAME,
    )  # fmt: skip
    info = plistlib.loads((SOURCES / "Info.plist").read_bytes())
    if bundle_id:
        info["CFBundleIdentifier"] = bundle_id
    if sdk == "simulator":
        info["CFBundleSupportedPlatforms"] = ["iPhoneSimulator"]
    (app / "Info.plist").write_bytes(plistlib.dumps(info))
    if sdk == "simulator":
        _sign(app, "-")
        return
    if profile is None:
        raise CarrierError("a device build takes --profile")
    decoded = plistlib.loads(_tool("security", "cms", "-D", "-i", profile))
    shutil.copyfile(profile, app / "embedded.mobileprovision")
    with tempfile.NamedTemporaryFile(suffix=".plist") as stream:
        stream.write(plistlib.dumps(entitlements(decoded, info["CFBundleIdentifier"])))
        stream.flush()
        _sign(app, identity, "--generate-entitlement-der", "--entitlements", stream.name)


def make_arm(
    carrier: pathlib.Path,
    frameworks: list[tuple[str, pathlib.Path]],
    directory: pathlib.Path,
    identity: str,
) -> pathlib.Path:
    """A copy of the carrier with one arm's frameworks, signed again."""
    app = directory / carrier.name
    if app.exists():
        shutil.rmtree(app)
    shutil.copytree(carrier, app, symlinks=True)
    held = app / "Frameworks"
    shutil.rmtree(held, ignore_errors=True)
    held.mkdir()
    for name, path in frameworks:
        shutil.copytree(path, held / f"{name}.framework", symlinks=True)
        _sign(held / f"{name}.framework", identity)
    _sign(app, identity, "--preserve-metadata=identifier,entitlements,flags")
    return app


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--sdk", choices=tuple(SLICES), default="device")
    parser.add_argument("--profile", type=pathlib.Path, help="a development provisioning profile")
    parser.add_argument("--sign-identity", default="-", help="the code signing identity")
    parser.add_argument("--bundle-id", help="instead of the tracked Info.plist's identifier")
    parser.add_argument("--out", type=pathlib.Path, required=True, help="the X86Pair.app to make")
    options = parser.parse_args(argv)
    if options.sdk == "device" and (options.profile is None or options.sign_identity == "-"):
        parser.error("a device build takes --profile and --sign-identity")
    try:
        build(
            options.out.resolve(),
            sdk=options.sdk,
            identity=options.sign_identity,
            profile=options.profile,
            bundle_id=options.bundle_id,
        )
    except (CarrierError, OSError, subprocess.SubprocessError) as error:
        print(f"x86_phone_carrier.py: {error}", file=sys.stderr)
        return 1
    print(f"built {options.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
