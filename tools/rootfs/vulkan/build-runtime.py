#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the audited guest Vulkan runtime from its pinned sources and stage it.

`stage-runtime.py` consumes builds that already exist; this is the step before
it. For one architecture and library layout (Debian's multiarch directory or
Arch's usr/lib) it replays each component's generated series onto a clone of
the fetched, pinned source, configures, builds and installs the runtime's
components with exactly the options `seal-in-vm.py` verifies, and then runs
`stage-runtime.py` over them. It runs as root, natively on the target
architecture, in the distribution root whose libraries the runtime links, and
it needs no network: the repositories and build-only archive are prepared
beforehand. The one cross build is i386 in an Arch amd64 root (`gcc -m32` into
usr/lib32), from the same sources and series.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tarfile
from typing import Any, Sequence

SCRIPT_ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_ROOT))
from build_archives import wayland_protocols_pin  # noqa: E402

# The fetched sources belong to another user, which Git refuses unless told it is a replay.
# A replay commits the series under the identity the caller resolved, never one made up here.
REPLAY_ENVIRONMENT = {"GIT_CONFIG_COUNT": "1", "GIT_CONFIG_KEY_0": "safe.directory", "GIT_CONFIG_VALUE_0": "*"}


def load(name: str, file: str) -> Any:
    specification = importlib.util.spec_from_file_location(name, SCRIPT_ROOT / file)
    if specification is None or specification.loader is None:
        raise RuntimeError(f"cannot load {file}")
    module = importlib.util.module_from_spec(specification)
    sys.modules[specification.name] = module
    specification.loader.exec_module(module)
    return module


def run(arguments: Sequence[str | Path], *, env: dict[str, str] | None = None) -> None:
    command = [str(argument) for argument in arguments]
    print("+ " + " ".join(command), flush=True)
    subprocess.run(command, check=True, env=env, stdin=subprocess.DEVNULL)


def prepare_source(runner: Any, patch_series: Any, sealer: Any, fetched: Path, work_root: Path,
                   metadata_root: Path, row: dict[str, str]) -> Path:
    """Clone one pinned component, check it out at its base and replay its series."""
    destination = work_root / "sources" / sealer.SOURCE_DIRECTORIES[row["component"]]
    runner(("git", "clone", "--quiet", "--no-checkout", fetched, destination))
    runner(("git", "-C", destination, "checkout", "--quiet", "--detach", row["base_commit"]))
    if row["series"] != "-":
        patch_series.apply_series(
            destination, [(metadata_root / row["series"]).parent],
            expected_tree=sealer.expected_tree(metadata_root, row))
    return destination


def build_wayland_protocols(runner: Any, archive: Path, work_root: Path) -> Path:
    """Install the protocol XML and pkg-config metadata into a private prefix."""
    unpack = work_root / "sources"
    with tarfile.open(archive, "r:xz") as source:
        source.extractall(unpack, filter="data")
    tree = unpack / archive.name.removesuffix(".tar.xz")
    build_dir = work_root / "build/wayland-protocols"
    install = work_root / "stage/wayland-protocols"
    # Mesa only needs pkgdatadir. Skip the optional strict enum-header targets:
    # Debian 13's scanner DTD predates the frozen attribute in these XML files.
    # Isolate this setup only; Mesa still uses the root's scanner for its own targets.
    empty_pkgconfig = work_root / "build/wayland-protocols-empty-pkgconfig"
    empty_pkgconfig.mkdir(parents=True)
    runner(("meson", "setup", build_dir, tree, "--wrap-mode=nofallback",
            f"--prefix={install}", "--datadir=share", "-Dtests=false"),
           env={**os.environ, "PKG_CONFIG_PATH": "", "PKG_CONFIG_LIBDIR": str(empty_pkgconfig)})
    runner(("meson", "install", "-C", build_dir))
    pkgconfig = install / "share/pkgconfig"
    if not (pkgconfig / "wayland-protocols.pc").is_file():
        raise RuntimeError("the pinned Wayland protocols build did not install its pkg-config file")
    return pkgconfig


def require_identity(patch_series: Any) -> None:
    """The author and committer Git resolves for the caller must name a mailbox: the replay commits carry them."""
    environment = patch_series.isolated_environment()
    for role in ("AUTHOR", "COMMITTER"):
        name, email = environment.get(f"GIT_{role}_NAME", ""), environment.get(f"GIT_{role}_EMAIL", "")
        if not name or patch_series.placeholder_email(email):
            raise RuntimeError(
                f"Git resolves no {role.lower()} identity for the replay commits: configure a Git name and email "
                f"(or GIT_{role}_NAME and GIT_{role}_EMAIL) for the user that runs the build")


def build(options: argparse.Namespace, runner: Any = run) -> None:
    stage_runtime = load("vulkan_stage_runtime", "stage-runtime.py")
    sealer = stage_runtime.sealer
    patch_series = sealer.patch_series
    layout = getattr(options, "layout", sealer.DEFAULT_LAYOUT)
    profile = sealer.architecture_profile(options.architecture, layout)
    if options.architecture == "i386" and layout != "arch":
        raise RuntimeError("the i386 runtime is built beside amd64 in an Arch root (--layout arch)")
    work_root = options.work_root.resolve()
    metadata_root = options.metadata_root.resolve(strict=True)
    sources = options.sources.resolve(strict=True)
    require_identity(patch_series)
    sealer.require_new_path(work_root, "work root")
    archive_name, _, digest = wayland_protocols_pin(metadata_root / "archives.tsv")
    archive = sources / archive_name
    if archive.is_symlink() or not archive.is_file() or sealer.sha256(archive) != digest:
        raise RuntimeError(f"missing or corrupt build-only archive: {archive_name}")
    work_root.mkdir(parents=True)
    for name, value in REPLAY_ENVIRONMENT.items():
        os.environ.setdefault(name, value)
    rows = {row["component"]: row for row in sealer.read_tsv(metadata_root / "sources.tsv")}
    trees = {
        component: prepare_source(runner, patch_series, sealer,
                                  sources / sealer.SOURCE_DIRECTORIES[component], work_root,
                                  metadata_root, rows[component])
        for component in stage_runtime.runtime_components(profile)}

    headers_install = work_root / "stage/vulkan-headers"
    headers_build = work_root / "build/Vulkan-Headers"
    runner(("cmake", "-S", trees["vulkan-headers"], "-B", headers_build,
            *sealer.VULKAN_HEADERS_OPTIONS, f"-DCMAKE_INSTALL_PREFIX={headers_install}"))
    runner(("cmake", "--build", headers_build, "--target", "install"))

    protocol_build = work_root / "build/venus-protocol"
    runner(("meson", "setup", protocol_build, trees["venus-protocol"], "--wrap-mode=nofallback",
            f"-Dvulkan-headers-dir={trees['vulkan-headers']}"))
    runner(("meson", "compile", "-C", protocol_build))

    # Mesa resolves the package separately from the generated header path.
    protocol_pkgconfig = protocol_build / "meson-uninstalled"
    if not (protocol_pkgconfig / "venus-protocol-uninstalled.pc").is_file():
        raise RuntimeError("the pinned Venus protocol build did not generate its pkg-config file")
    wayland_pkgconfig = build_wayland_protocols(runner, archive, work_root)
    mesa_build = work_root / "build/mesa"
    mesa_stage = work_root / "stage/mesa"
    cross_options = []
    if profile["cross_file"] is not None:
        cross_file = work_root / sealer.MESON_CROSS_FILE_NAME
        cross_file.write_text(profile["cross_file"], encoding="utf-8")
        cross_options = [f"--cross-file={cross_file}"]
    runner(("meson", "setup", mesa_build, trees["mesa"], "--wrap-mode=nofallback",
            f"--pkg-config-path={protocol_pkgconfig},{wayland_pkgconfig}", *cross_options,
            *profile["mesa_options"], f"-Dvenus-protocol-dir={protocol_build}"))
    runner(("meson", "compile", "-C", mesa_build))
    runner(("meson", "install", "-C", mesa_build, "--no-rebuild", "--tags", "runtime",
            "--destdir", mesa_stage))

    if profile["builds_loader"]:
        loader_build = work_root / "build/Vulkan-Loader"
        loader_stage = work_root / "stage/vulkan-loader"
        runner(("cmake", "-S", trees["vulkan-loader"], "-B", loader_build, *profile["loader_options"],
                f"-DVULKAN_HEADERS_INSTALL_DIR={headers_install}"))
        runner(("cmake", "--build", loader_build))
        runner(("env", f"DESTDIR={loader_stage}", "cmake", "--install", loader_build))

    runner((sys.executable, "-B", SCRIPT_ROOT / "stage-runtime.py",
            "--work-root", work_root, "--metadata-root", metadata_root,
            "--outer-root", options.outer_root, "--architecture", options.architecture,
            "--layout", layout, "--runtime-root", options.runtime_root, "--receipt", options.receipt,
            "--closure-root", options.closure_root))


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--architecture", default="amd64", choices=("amd64", "arm64", "i386"),
                        help="i386 needs --layout arch and builds beside amd64 in the same root")
    parser.add_argument("--layout", default="debian", choices=("debian", "arch"),
                        help="the root's library layout: debian (usr/lib/<triplet>) or arch (usr/lib)")
    parser.add_argument("--sources", type=Path, required=True,
                        help="directory holding the pinned repositories and Wayland protocols archive")
    parser.add_argument("--work-root", type=Path, required=True, help="absent; the build happens here")
    parser.add_argument("--metadata-root", type=Path, default=SCRIPT_ROOT)
    parser.add_argument("--outer-root", type=Path, default=SCRIPT_ROOT.parents[2])
    parser.add_argument("--runtime-root", type=Path, required=True, help="absent; the staged runtime")
    parser.add_argument("--receipt", type=Path, required=True, help="absent; the runtime's receipt")
    parser.add_argument("--closure-root", type=Path, required=True,
                        help="writable copy of the distribution root the image is made from")
    return parser.parse_args(argv)


def main(argv: list[str]) -> int:
    options = parse_arguments(argv)
    if os.geteuid() != 0:
        print("build-runtime.py: run as root in the target distribution root", file=sys.stderr)
        return 1
    try:
        build(options)
    except Exception as error:  # noqa: BLE001 - every failure is one message and a status
        print(f"build-runtime.py: {type(error).__name__}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
