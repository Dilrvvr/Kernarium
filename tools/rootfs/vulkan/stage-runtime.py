#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage the audited guest Vulkan runtime as a relocatable root and receipt.

This is the CTS-free product of the same pinned sources, generated patch
series, and build options that `seal-in-vm.py` seals into the Vulkan CTS
rootfs derivative.  It exists so a guest appliance image of any supported
architecture can import the maintained Venus/Zink runtime without carrying a
CTS payload or a whole image identity.

It runs natively on the target architecture, consumes already verified
out-of-tree Mesa, Venus protocol, Vulkan-Headers and Vulkan-Loader builds, and
records the runtime's dynamic-dependency closure against a base root of the
distribution the image will use.  It never modifies a build, a source
checkout, or an image.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import importlib.util
import json
import os
from pathlib import Path
import sys
from typing import Any


SCRIPT_ROOT = Path(__file__).resolve().parent
ARTIFACT = "uml-vulkan-guest-runtime"
SCHEMA_VERSION = 1
RUNTIME_COMPONENTS = ("venus-protocol", "mesa", "vulkan-headers", "vulkan-loader")


def load_sealer() -> Any:
    """Share the sealer's audited source, build and stage verification."""
    specification = importlib.util.spec_from_file_location(
        "vulkan_rootfs_sealer", SCRIPT_ROOT / "seal-in-vm.py"
    )
    if specification is None or specification.loader is None:
        raise RuntimeError("cannot load seal-in-vm.py")
    module = importlib.util.module_from_spec(specification)
    sys.modules[specification.name] = module
    specification.loader.exec_module(module)
    return module


sealer = load_sealer()


def runtime_components(profile: dict[str, Any]) -> tuple[str, ...]:
    """The pinned sources a profile's runtime is built from: all but the loader where it builds none."""
    return tuple(name for name in RUNTIME_COMPONENTS
                 if profile["builds_loader"] or name != "vulkan-loader")


def dpkg_owners(root: Path) -> dict[str, str]:
    """Map an installed path to its owning package without running dpkg."""
    owners: dict[str, str] = {}
    information = root / "var/lib/dpkg/info"
    if not information.is_dir():
        sealer.fail(f"closure root has no dpkg database: {root}")
    for listing in sorted(information.glob("*.list")):
        package = listing.name[: -len(".list")].split(":", 1)[0]
        for line in listing.read_text(encoding="utf-8", errors="strict").splitlines():
            if line.startswith("/"):
                owners.setdefault(line, package)
    return owners


def pacman_owners(root: Path) -> dict[str, str]:
    """Map an installed file's absolute path to its owning package without running pacman.

    A directory entry is left out: packages share directories, and only a
    closure library, which the closure reports at its resolved path under
    `/usr`, is ever looked up. Two packages claiming one file is a corrupt
    database.
    """
    owners: dict[str, str] = {}
    for name, (_, entry) in sorted(sealer.pacman_local_entries(root).items()):
        for relative in sealer.read_pacman_sections(entry / "files").get("%FILES%", []):
            parts = relative.rstrip("/").split("/")
            if (relative.startswith("/") or "\x00" in relative
                    or any(part in {"", ".", ".."} for part in parts)):
                sealer.fail(f"pacman file list has an unnormalized path: {name}: {relative!r}")
            if relative.endswith("/"):
                continue
            path = f"/{relative}"
            if owners.setdefault(path, name) != name:
                sealer.fail(f"{path} is claimed by both {owners[path]} and {name}")
    return owners


def require_closure_root(root: Path, layout: str) -> None:
    """The closure root must be a root of the distribution the layout names."""
    if layout == "arch":
        if not (root / "var/lib/pacman/local").is_dir():
            sealer.fail(f"closure root is not an Arch root: {root}")
    elif not (root / "var/lib/dpkg/status").is_file():
        sealer.fail(f"closure root is not a Debian root: {root}")


def closure_base(
    root: Path, layout: str, closure: list[dict[str, Any]], runtime_paths: set[str]
) -> tuple[list[str], dict[str, str]]:
    """The base libraries the closure needs and the installed packages that own them."""
    # The closure reports each library at its resolved path, so a library the
    # loader reached through /lib64 or /lib on a merged-/usr root is looked up
    # at its real /usr location.
    owners = pacman_owners(root) if layout == "arch" else dpkg_owners(root)
    external = sorted({record["resolved_path"] for record in closure
                       if record["resolved_path"] not in runtime_paths})
    unowned = [path for path in external if path not in owners]
    if unowned:
        sealer.fail(f"runtime depends on unpackaged base libraries: {unowned}")
    names = {owners[path] for path in external}
    if layout == "arch":
        return external, sealer.parse_pacman_local(root, names)
    return external, sealer.parse_dpkg_status(root, names)


def architecture_record(profile: dict[str, Any]) -> dict[str, str]:
    """The receipt's architecture: Debian's name for it, plus the layout where it is not Debian's."""
    record = {
        "debian": profile["debian_architecture"],
        "triplet": profile["triplet"],
        "library_directory": profile["guest_libraries"],
    }
    if profile["layout"] != sealer.DEFAULT_LAYOUT:
        record["layout"] = profile["layout"]
    return record


def install_runtime_files(
    profile: dict[str, Any],
    mesa_stage: Path,
    loader_library: Path | None,
    root: Path,
) -> None:
    """Materialize exactly the runtime the receipt will describe."""
    for relative in sorted(profile["mesa_runtime_files"]):
        sealer.copy_file(mesa_stage / relative, root, f"/{relative}")
    if loader_library is not None:
        sealer.copy_file(loader_library, root, profile["loader_runtime"])
    links = {
        **{f"/{relative}": target
           for relative, target in profile["mesa_guest_symlinks"].items()},
        **profile["loader_symlinks"],
    }
    for path_in_guest, target in sorted(links.items()):
        link = sealer.guest_path(root, path_in_guest)
        link.parent.mkdir(parents=True, exist_ok=True)
        link.unlink(missing_ok=True)
        link.symlink_to(target)
    # A software ICD must never mask a Venus failure in the importing image.
    manifests = sealer.guest_path(root, "/usr/share/vulkan/icd.d")
    for path in sorted(manifests.glob("*.json")):
        if path.name != "virtio_icd.json":
            path.unlink()


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-root", type=Path, required=True)
    parser.add_argument("--metadata-root", type=Path, default=SCRIPT_ROOT)
    parser.add_argument("--outer-root", type=Path, default=SCRIPT_ROOT.parents[2])
    parser.add_argument(
        "--architecture",
        default=sealer.DEFAULT_ARCHITECTURE,
        choices=sorted(sealer.MULTIARCH_TRIPLETS),
    )
    parser.add_argument(
        "--layout",
        default=sealer.DEFAULT_LAYOUT,
        choices=sealer.LAYOUTS,
        help="the closure root's library layout: debian (usr/lib/<triplet>) or arch (usr/lib)",
    )
    parser.add_argument("--mesa-build-root", type=Path)
    parser.add_argument("--mesa-stage-root", type=Path)
    parser.add_argument("--runtime-root", type=Path, required=True)
    parser.add_argument("--receipt", type=Path, required=True)
    parser.add_argument(
        "--closure-root",
        type=Path,
        required=True,
        help=(
            "writable base root of the target distribution; the runtime is "
            "installed into it to record its dynamic-dependency closure"
        ),
    )
    return parser.parse_args(argv)


def stage(options: argparse.Namespace) -> dict[str, Any]:
    if os.geteuid() != 0:
        sealer.fail("stage-runtime.py must run as root to inspect a guest root")
    layout = getattr(options, "layout", sealer.DEFAULT_LAYOUT)
    profile = sealer.architecture_profile(options.architecture, layout)
    work_root = options.work_root.resolve(strict=True)
    metadata_root = options.metadata_root.resolve(strict=True)
    outer_root = options.outer_root.resolve(strict=True)
    runtime_root = options.runtime_root.resolve(strict=False)
    receipt_path = options.receipt.resolve(strict=False)
    closure_root = options.closure_root.resolve(strict=True)
    sealer.require_new_path(runtime_root, "runtime root")
    sealer.require_new_path(receipt_path, "output receipt")
    require_closure_root(closure_root, layout)

    sealer.run(
        (metadata_root / "verify-inputs.py", "--metadata-root", metadata_root,
         "--outer-root", outer_root),
        capture=False,
    )
    rows = {row["component"]: row
            for row in sealer.read_tsv(metadata_root / "sources.tsv")}
    sources: dict[str, Any] = {}
    trees: dict[str, Path] = {}
    for component in runtime_components(profile):
        sources[component], trees[component] = sealer.verify_source(
            work_root, metadata_root, rows[component]
        )

    sealer.verify_bundled_vulkan(trees["mesa"], trees["vulkan-headers"])
    protocol = {**sources["venus-protocol"], "patched": True}
    protocol_build = work_root / "build/venus-protocol"
    protocol["generation"] = sealer.verify_protocol_build(
        work_root, trees["venus-protocol"], trees["vulkan-headers"], protocol_build
    )

    mesa_build_root = sealer.require_within(
        work_root, options.mesa_build_root or work_root / "build/mesa",
        "Mesa build root")
    mesa_stage = sealer.require_within(
        work_root, options.mesa_stage_root or work_root / "stage/mesa",
        "Mesa stage root")
    cross_file = None
    if profile["cross_file"] is not None:
        cross_file = sealer.require_within(
            work_root, work_root / sealer.MESON_CROSS_FILE_NAME, "Meson cross file")
    mesa_configure_argv = sealer.verify_mesa_build_stage(
        trees["mesa"], mesa_build_root, mesa_stage, protocol_build, profile, cross_file
    )
    (
        headers_build_root,
        headers_install,
        loader_build_root,
        loader_stage,
        loader_library,
        loader_build_id,
    ) = sealer.verify_runtime_stages(
        work_root, trees["vulkan-headers"], mesa_stage, profile
    )

    runtime_root.mkdir(parents=True)
    install_runtime_files(profile, mesa_stage, loader_library, runtime_root)
    install_runtime_files(profile, mesa_stage, loader_library, closure_root)
    sealer.run(("chroot", closure_root, "/sbin/ldconfig"),
               env=sealer.GUEST_INSPECTION_ENV, capture=False)
    closure = sealer.dynamic_closure(closure_root, profile["closure_consumers"])

    mesa_files = [sealer.file_record(runtime_root, f"/{relative}")
                  for relative in sorted(profile["mesa_runtime_files"])]
    # What this build also made and does not install: the amd64 runtime brings these, and they must be the same bytes.
    shared_files = [sealer.host_file_record(mesa_stage / relative, f"/{relative}")
                    for relative in sorted(profile["mesa_shared_files"])]
    symlinks = {
        **{f"/{relative}": target
           for relative, target in profile["mesa_guest_symlinks"].items()},
        **profile["loader_symlinks"],
    }
    # A dependency the runtime itself provides is not something the importing
    # image has to supply, even where it replaces a distribution path.
    runtime_paths = {record["path"] for record in mesa_files}
    if profile["builds_loader"]:
        runtime_paths.add(profile["loader_runtime"])
    runtime_paths.update(symlinks)
    external, base_packages = closure_base(closure_root, layout, closure, runtime_paths)
    receipt = {
        "schema_version": SCHEMA_VERSION,
        "artifact": ARTIFACT,
        "architecture": architecture_record(profile),
        "claim_scope": {
            "backend": "venus-kosmickrisp",
            "downstream_guest_mesa": True,
            "formal_conformance": False,
            "cts_payload": False,
            "purpose": (
                "Relocatable guest Venus/Zink runtime for an appliance image; "
                "not a CTS qualification, a Khronos conformance submission, or "
                "a claim about game rendering."
            ),
        },
        "protocol": protocol,
        "mesa": {
            **sources["mesa"],
            "release": rows["mesa"]["release_ref"],
            "configure_argv": mesa_configure_argv,
            "build_targets": ["env", f"DESTDIR={mesa_stage}", "meson", "install",
                              "-C", str(mesa_build_root), "--tags", "runtime"],
            "install_prefix": "/usr",
            "files": mesa_files,
            "reported_api_version": sealer.EXPECTED_ICD_MANIFEST["ICD"]["api_version"],
            "portability_driver": False,
        },
        "vulkan_headers": {
            **sources["vulkan-headers"],
            "release": rows["vulkan-headers"]["release_ref"],
            "patched": False,
            "configure_argv": ["cmake", "-S", str(trees["vulkan-headers"]),
                               "-B", str(headers_build_root),
                               *sealer.VULKAN_HEADERS_OPTIONS,
                               f"-DCMAKE_INSTALL_PREFIX={headers_install}"],
            "build_targets": ["cmake", "--build", str(headers_build_root),
                              "--target", "install"],
            "installed_in_guest": False,
        },
        "symlinks": symlinks,
        "selected_icd_manifest": sealer.ICD_MANIFEST,
        "toolchain": sealer.toolchain_record(profile["debian_architecture"], layout),
        "install_closure": closure,
        "closure_base": {
            "distribution": (closure_root / "etc/os-release")
            .read_text(encoding="utf-8").strip().splitlines()[0],
            "required_libraries": external,
            "packages": base_packages,
        },
    }
    if profile["builds_loader"]:
        receipt["vulkan_loader"] = {
            **sources["vulkan-loader"],
            "release": rows["vulkan-loader"]["release_ref"],
            "patched": False,
            "configure_argv": ["cmake", "-S", str(trees["vulkan-loader"]),
                               "-B", str(loader_build_root),
                               *profile["loader_options"],
                               f"-DVULKAN_HEADERS_INSTALL_DIR={headers_install}"],
            "build_targets": ["cmake", "--build", str(loader_build_root)],
            "install_argv": ["env", f"DESTDIR={loader_stage}", "cmake",
                             "--install", str(loader_build_root)],
            "install_prefix": "/usr",
            "runtime": sealer.file_record(runtime_root, profile["loader_runtime"]),
            "build_id": loader_build_id,
            "soname": "libvulkan.so.1",
            "symlinks": dict(profile["loader_symlinks"]),
            "reported_api_version": "1.4.363",
        }
    if shared_files:
        receipt["shared_files"] = shared_files
    if profile["cross_file"] is not None:
        receipt["mesa"]["cross_file"] = profile["cross_file"]
    sealer.write_json(receipt_path, receipt, mode=0o444)
    return {"runtime_root": str(runtime_root), "receipt": str(receipt_path),
            "files": len(mesa_files) + profile["builds_loader"], "symlinks": len(symlinks),
            "closure_entries": len(closure),
            "closure_packages": sorted(base_packages)}


def main(argv: list[str]) -> int:
    try:
        print(json.dumps(stage(parse_arguments(argv)), indent=2))
    except (OSError, UnicodeError, json.JSONDecodeError, sealer.SealError) as error:
        print(f"stage-runtime.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
