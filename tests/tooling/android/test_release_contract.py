#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import copy
import csv
import hashlib  # noqa: E402
import json
import subprocess
import sys
import tempfile
from pathlib import Path


def fail(message: str) -> None:
    raise SystemExit(f"android release contract fixture: {message}")


def expect_failure(function, label: str) -> None:
    try:
        function()
    except SystemExit:
        return
    fail(f"release contract accepted {label}")


def check_display_edges_property(android_root: Path) -> None:
    """publish-release.py takes the display edges version from the image's own system_ext properties:
    none for an image that sets none (r29 and earlier, or no system_ext file), the digit it sets
    otherwise, and a refusal for anything else."""
    import importlib.util  # noqa: PLC0415
    import io  # noqa: PLC0415
    import zipfile  # noqa: PLC0415

    specification = importlib.util.spec_from_file_location(
        "publish_release", android_root / "tools/publish-release.py"
    )
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)

    def archive(members: dict[str, str]) -> "zipfile.ZipFile":
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as target:
            for name, text in members.items():
                target.writestr(name, text)
        return zipfile.ZipFile(io.BytesIO(stream.getvalue()))

    # The build installs the system_ext properties at system_ext/etc/build.prop, which the target files carry as
    # SYSTEM_EXT/etc/build.prop (the pinned build's sysprop.mk); a file at any other name is not read.
    properties = "SYSTEM_EXT/etc/build.prop"
    helper = "SYSTEM_EXT/priv-app/KernariumEdges/KernariumEdges.apk"
    if module.display_edges_version(archive({"SYSTEM/build.prop": "ro.build.id=X\n"})) is not None:
        fail("an image with no system_ext properties records a display edges version")
    if module.display_edges_version(archive({properties: "ro.other=1\n"})) is not None:
        fail(
            "an image whose system_ext properties omit the helper's records a display edges version"
        )
    if (
        module.display_edges_version(
            archive({"SYSTEM_EXT/build.prop": "ro.kernarium.display_edges=1\n"})
        )
        is not None
    ):
        fail("the publisher reads a system_ext property file that the build does not install")
    for text, version in (("1", 1), ("9", 9)):
        found = module.display_edges_version(
            archive({properties: f"ro.other=1\nro.kernarium.display_edges={text}\n", helper: "apk"})
        )
        if found != version:
            fail(f"display edges version {text} was read as {found}")
    for text in ("0", "10", "", "x", "1 ", "01", "-1"):
        expect_failure(
            lambda text=text: module.display_edges_version(
                archive({properties: f"ro.kernarium.display_edges={text}\n"})
            ),
            f"the image property {text!r}",
        )
    # An image that carries the helper and names no version is not published without one.
    expect_failure(
        lambda: module.display_edges_version(archive({helper: "apk"})),
        "an image with the helper and no system_ext properties",
    )
    expect_failure(
        lambda: module.display_edges_version(archive({helper: "apk", properties: "ro.other=1\n"})),
        "an image with the helper and properties that omit its version",
    )


def check_display_edges_boot_property(android_root: Path) -> None:
    """publish-release.py names the boot option "edges" from the image's own system_ext properties: only where
    ro.kernarium.display_edges_boot is 1, and never for an image without the helper."""
    import importlib.util  # noqa: PLC0415
    import io  # noqa: PLC0415
    import zipfile  # noqa: PLC0415

    specification = importlib.util.spec_from_file_location(
        "publish_release", android_root / "tools/publish-release.py"
    )
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)

    def archive(members: dict[str, str]) -> "zipfile.ZipFile":
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as target:
            for name, text in members.items():
                target.writestr(name, text)
        return zipfile.ZipFile(io.BytesIO(stream.getvalue()))

    properties = "SYSTEM_EXT/etc/build.prop"
    if module.display_edges_boot(archive({"SYSTEM/build.prop": "ro.build.id=X\n"}), None):
        fail("an image with no system_ext properties names the boot option edges")
    if module.display_edges_boot(archive({properties: "ro.kernarium.display_edges=1\n"}), 1):
        fail("an image that does not set the boot property names the boot option edges")
    if module.display_edges_boot(
        archive({"SYSTEM_EXT/build.prop": "ro.kernarium.display_edges_boot=1\n"}), 1
    ):
        fail("the publisher reads a system_ext property file that the build does not install")
    if not module.display_edges_boot(
        archive({properties: "ro.kernarium.display_edges=1\nro.kernarium.display_edges_boot=1\n"}),
        1,
    ):
        fail("an image that sets the boot property does not name the boot option edges")
    for text in ("0", "2", "", "x", "1 ", "01", "-1", "true"):
        expect_failure(
            lambda text=text: module.display_edges_boot(
                archive({properties: f"ro.kernarium.display_edges_boot={text}\n"}), 1
            ),
            f"the image property {text!r}",
        )
    expect_failure(
        lambda: module.display_edges_boot(
            archive({properties: "ro.kernarium.display_edges_boot=1\n"}), None
        ),
        "an image that takes the boot shape and carries no helper",
    )
    # What the manifest names: the option comes with the others, in the order the release_common table gives.
    from_release = importlib.util.spec_from_file_location(
        "release_common", android_root / "tools/release_common.py"
    )
    common = importlib.util.module_from_spec(from_release)
    from_release.loader.exec_module(common)
    if common.boot_options_of(["SYSTEM/build.prop"], {"ro.kernarium.display_edges_boot": "1"}) != [
        "edges"
    ]:
        fail("the boot property alone does not name edges")
    if (
        common.boot_options_of(["SYSTEM/build.prop"], {"ro.kernarium.display_edges_boot": "0"})
        != []
    ):
        fail("a boot property that is not 1 names a boot option")
    if common.boot_options_of(
        ["SYSTEM_EXT/etc/init/kernarium_safe_mode.rc"], {"ro.kernarium.display_edges_boot": "1"}
    ) != ["safe_mode", "edges"]:
        fail("the boot options are not in the table's order")

    # The marking the publisher makes of an image (what `main` hands to the table): each option only where the
    # image's own property says 1, edges only with its helper, wide colour needing nothing else.
    wide_only = {properties: "ro.kernarium.wide_colour_boot=1\n"}
    if module.marked_boot_options_of(archive(wide_only), None) != {
        "ro.kernarium.wide_colour_boot": "1"
    }:
        fail("an image that sets the wide colour property does not mark it")
    if module.marked_boot_options_of(archive({properties: "ro.other=1\n"}), None) != {}:
        fail("an image that sets no boot property marks one")
    if module.marked_boot_options_of(archive({"SYSTEM/build.prop": "ro.build.id=X\n"}), None) != {}:
        fail("an image with no system_ext properties marks a boot option")
    both = archive(
        {
            properties: "ro.kernarium.display_edges_boot=1\nro.kernarium.wide_colour_boot=1\n",
        }
    )
    marked = module.marked_boot_options_of(both, 1)
    if marked != {
        "ro.kernarium.display_edges_boot": "1",
        "ro.kernarium.wide_colour_boot": "1",
    }:
        fail(f"an image that sets both properties marks {marked}")
    if common.boot_options_of(["SYSTEM/build.prop"], marked) != ["edges", "wide_colour"]:
        fail("the marked boot options do not name edges and wide_colour")
    if common.boot_options_of(
        ["SYSTEM/build.prop"], module.marked_boot_options_of(archive(wide_only), None)
    ) != ["wide_colour"]:
        fail("a wide colour image does not name the boot option wide_colour")
    for text in ("0", "2", "", "x", "1 ", "01", "true"):
        expect_failure(
            lambda text=text: module.marked_boot_options_of(
                archive({properties: f"ro.kernarium.wide_colour_boot={text}\n"}), None
            ),
            f"the wide colour property {text!r}",
        )


def check_wide_colour_boot_property(android_root: Path) -> None:
    """publish-release.py names the boot option "wide_colour" from the image's own system_ext properties: only
    where ro.kernarium.wide_colour_boot is 1, with no other file or helper to depend on, and the product sets it."""
    import importlib.util  # noqa: PLC0415
    import io  # noqa: PLC0415
    import zipfile  # noqa: PLC0415

    specification = importlib.util.spec_from_file_location(
        "publish_release", android_root / "tools/publish-release.py"
    )
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)

    def archive(members: dict[str, str]) -> zipfile.ZipFile:
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as target:
            for name, text in members.items():
                target.writestr(name, text)
        return zipfile.ZipFile(io.BytesIO(stream.getvalue()))

    properties = "SYSTEM_EXT/etc/build.prop"
    if module.wide_colour_boot(archive({"SYSTEM/build.prop": "ro.build.id=X\n"})):
        fail("an image with no system_ext properties names the boot option wide_colour")
    if module.wide_colour_boot(archive({properties: "ro.kernarium.display_edges_boot=1\n"})):
        fail(
            "an image that does not set the wide colour property names the boot option wide_colour"
        )
    if module.wide_colour_boot(
        archive({"SYSTEM_EXT/build.prop": "ro.kernarium.wide_colour_boot=1\n"})
    ):
        fail("the publisher reads a system_ext property file that the build does not install")
    if not module.wide_colour_boot(
        archive({properties: "ro.other=1\nro.kernarium.wide_colour_boot=1\n"})
    ):
        fail(
            "an image that sets the wide colour property does not name the boot option wide_colour"
        )
    for text in ("0", "2", "", "x", "1 ", "01", "-1", "true"):
        expect_failure(
            lambda text=text: module.wide_colour_boot(
                archive({properties: f"ro.kernarium.wide_colour_boot={text}\n"})
            ),
            f"the image property {text!r}",
        )
    # The option stands on its own: it needs neither the display edges helper nor its property.
    if not module.wide_colour_boot(archive({properties: "ro.kernarium.wide_colour_boot=1\n"})):
        fail("the wide colour option depends on another property")

    # What the manifest names: with the others, in the order the release_common table gives.
    from_release = importlib.util.spec_from_file_location(
        "release_common", android_root / "tools/release_common.py"
    )
    common = importlib.util.module_from_spec(from_release)
    from_release.loader.exec_module(common)
    marked = {"ro.kernarium.wide_colour_boot": "1"}
    if common.boot_options_of(["SYSTEM/build.prop"], marked) != ["wide_colour"]:
        fail("the wide colour property alone does not name wide_colour")
    if common.boot_options_of(
        ["SYSTEM_EXT/etc/init/kernarium_safe_mode.rc"],
        {"ro.kernarium.display_edges_boot": "1", **marked},
    ) != ["safe_mode", "edges", "wide_colour"]:
        fail("the boot options are not in the table's order")
    if common.boot_options_of(["SYSTEM/build.prop"], {"ro.kernarium.wide_colour_boot": "0"}) != []:
        fail("a wide colour property that is not 1 names a boot option")
    if common.boot_options_of(["SYSTEM/build.prop"], {"ro.kernarium.display_edges_boot": "1"}) != [
        "edges"
    ]:
        fail("the edges property names wide_colour")

    # The product sets the property once, as a system_ext property; a comment may name it, no other line does.
    setting = "PRODUCT_SYSTEM_EXT_PROPERTIES += ro.kernarium.wide_colour_boot=1"
    lines = (android_root / "overlay/lineage_andarium.mk").read_text().splitlines()
    if lines.count(setting) != 1:
        fail("the product does not set ro.kernarium.wide_colour_boot=1 exactly once")
    for line in lines:
        if "ro.kernarium.wide_colour_boot" in line and line != setting and not line.startswith("#"):
            fail(f"the product names the wide colour property in another way: {line}")


def check_optional_bridge_properties(android_root: Path) -> None:
    """The publisher reads the media and speech versions from the packaged properties and files."""
    import importlib.util  # noqa: PLC0415
    import io  # noqa: PLC0415
    import zipfile  # noqa: PLC0415
    from unittest.mock import patch  # noqa: PLC0415

    import release_common  # noqa: PLC0415

    specification = importlib.util.spec_from_file_location(
        "publish_release_media", android_root / "tools/publish-release.py"
    )
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)

    def archive(members: dict[str, str | bytes]) -> "zipfile.ZipFile":
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as target:
            for name, text in members.items():
                target.writestr(name, text)
        return zipfile.ZipFile(io.BytesIO(stream.getvalue()))

    properties = "SYSTEM_EXT/etc/build.prop"
    tool = "SYSTEM_EXT/bin/kernarium_media"
    # r29 and the images before the tool: no system_ext properties, or the display edges one only.
    if module.media_bridge_version(archive({"SYSTEM/build.prop": "ro.build.id=X\n"})) is not None:
        fail("an image with no system_ext properties records a media bridge version")
    if (
        module.media_bridge_version(archive({properties: "ro.kernarium.display_edges=1\n"}))
        is not None
    ):
        fail("an image whose system_ext properties omit the tool's records a media bridge version")
    if (
        module.media_bridge_version(
            archive({"SYSTEM_EXT/build.prop": "ro.kernarium.media_bridge=1\n"})
        )
        is not None
    ):
        fail("the publisher reads a system_ext property file that the build does not install")
    for text, version in (("1", 1), ("9", 9)):
        found = module.media_bridge_version(
            archive({properties: f"ro.other=1\nro.kernarium.media_bridge={text}\n", tool: "script"})
        )
        if found != version:
            fail(f"media bridge version {text} was read as {found}")
    for text in ("0", "10", "", "x", "1 ", "01", "-1"):
        expect_failure(
            lambda text=text: module.media_bridge_version(
                archive({properties: f"ro.kernarium.media_bridge={text}\n"})
            ),
            f"the image property {text!r}",
        )
    expect_failure(
        lambda: module.media_bridge_version(archive({tool: "script"})),
        "an image with the tool and no system_ext properties",
    )
    expect_failure(
        lambda: module.media_bridge_version(archive({tool: "script", properties: "ro.other=1\n"})),
        "an image with the tool and properties that omit its version",
    )
    # The two versions are independent: an image with one and not the other records only that one.
    both = archive({properties: "ro.kernarium.display_edges=1\nro.kernarium.media_bridge=1\n"})
    if module.display_edges_version(both) != 1 or module.media_bridge_version(both) != 1:
        fail("an image with both properties does not record both versions")
    only_edges = archive({properties: "ro.kernarium.display_edges=1\n"})
    if (
        module.display_edges_version(only_edges) != 1
        or module.media_bridge_version(only_edges) is not None
    ):
        fail("an image with only the display edges property records a media bridge version")

    relay = "SYSTEM_EXT/bin/kernarium_speech_relay"
    if module.speech_version(only_edges) is not None:
        fail("an image without a speech property records a speech version")
    init = "SYSTEM_EXT/etc/init/kernarium_speech.rc"
    with archive(
        {properties: "ro.kernarium.speech=1\n", relay: "binary", init: "profile"}
    ) as target:
        if module.speech_version(target) != 1 or module.media_bridge_version(target) is not None:
            fail("the speech property must publish its own protocol version")
    for entries in (
        {relay: "binary"},
        {init: "profile"},
        {properties: "ro.kernarium.speech=1\n"},
        {properties: "ro.kernarium.speech=1\n", relay: "binary"},
        {properties: "ro.kernarium.speech=10\n", relay: "binary", init: "profile"},
    ):
        with archive(entries) as target:
            expect_failure(
                lambda: module.speech_version(target), "a speech relay without a valid version"
            )

    # The tail of SYSTEM_EXT/etc/build.prop appears verbatim in recovery's prop.default.
    property_bytes = b"""ro.kernarium.display_edges=1
ro.kernarium.display_edges_boot=1
ro.kernarium.speech=1
ro.kernarium.media_bridge=1
ro.audio.ihaladaptervendorextension_enabled=true
# end of file
"""
    recovery = "RECOVERY/RAMDISK/prop.default"
    packaged = {
        recovery: property_bytes + b"#\n",
        properties: property_bytes,
        relay: "binary",
        init: "profile",
    }
    with archive(packaged) as target:
        if module.speech_version(target) != 1:
            fail("the packaged normal and recovery properties do not publish speech version 1")
        print("PASS speech profile with packaged system_ext and recovery properties")
        with patch.object(release_common, "SPEECH_RECOVERY_PROPERTIES_ENTRY", ""):
            expect_failure(
                lambda: module.speech_version(target),
                "the recovery copy counted as a second assignment",
            )
        print("PASS rejected mutant: count recovery as a second normal-boot assignment")

    assignment = b"ro.kernarium.speech=1\n"
    for label, entries in (
        ("recovery-only assignment", {recovery: packaged[recovery]}),
        ("duplicate system_ext assignment", {**packaged, properties: property_bytes + assignment}),
        ("duplicate recovery assignment", {**packaged, recovery: property_bytes + assignment}),
        (
            "different recovery value",
            {**packaged, recovery: property_bytes.replace(assignment, b"ro.kernarium.speech=0\n")},
        ),
        ("duplicate product assignment", {**packaged, "PRODUCT/etc/build.prop": assignment}),
    ):
        with archive(entries) as target:
            expect_failure(lambda: module.speech_version(target), label)


def embedded_artifact_check(root: Path):
    """scripts/check-embedded-artifacts.py as a module: the one place that
    decides what a difference between an accepted release's input trees and
    the list means."""
    import importlib.util  # noqa: PLC0415

    specification = importlib.util.spec_from_file_location(
        "check_embedded_artifacts", root / "scripts/check-embedded-artifacts.py"
    )
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    return module


def check_accepted_inputs(root: Path, recorded: dict[str, str], listed: list[str]) -> None:
    """The accepted release names no path the list lacks, and a path the list
    gained since the release is exactly what the embedded-artifact check
    reports as pending until a release carries it. Nothing else may differ:
    the accepted descriptor is not edited to hide an input it never had."""
    checker = embedded_artifact_check(root)
    if sorted(set(recorded) - set(listed)):
        fail(
            "tracked acceptance descriptor names input paths the list does not: "
            + ", ".join(sorted(set(recorded) - set(listed)))
        )
    # What each path is now equals what the release recorded, so the only
    # findings left are the paths the release never had.
    current = {path: recorded.get(path, "f" * 40) for path in listed}
    findings = checker.input_findings(recorded, listed, current)
    added = sorted(set(listed) - set(recorded))
    if [path for path, what, _ in findings] != added or any(
        what != checker.NEW_INPUT for _, what, _ in findings
    ):
        fail(
            "the list and the accepted descriptor differ in more than the inputs "
            "the embedded-artifact check reports as pending"
        )


def check_unexplained_differences_still_fail(
    root: Path, recorded: dict[str, str], listed: list[str]
) -> None:
    """Rows that must stay refused: an input the descriptor names and the list
    dropped, and a recorded tree that is not an object ID."""
    some = sorted(recorded)[0]
    expect_failure(
        lambda: check_accepted_inputs(root, recorded, [path for path in listed if path != some]),
        "an accepted input the list no longer names",
    )
    expect_failure(
        lambda: check_accepted_inputs(
            root, {**recorded, "android/lineage-24/removed-since": "a" * 40}, listed
        ),
        "an accepted path that is not on the list",
    )
    checker = embedded_artifact_check(root)
    moved = checker.input_findings(recorded, listed, {path: "e" * 40 for path in listed})
    if not moved or all(what == checker.NEW_INPUT for _, what, _ in moved):
        fail("a recorded input whose tree moved is not reported")


def read_routes(projects_path: Path, android_root: Path, provenance) -> list[dict]:
    lines = [
        line
        for line in projects_path.read_text(encoding="utf-8").splitlines()
        if line and not line.startswith("#")
    ]
    reader = csv.DictReader(lines, delimiter="\t")
    routes = []
    for row in reader:
        patch_count, series_digest = provenance(android_root / row["series_dir"])
        routes.append(
            {
                "route_id": row["route_id"],
                "manifest_remote": row["manifest_remote"],
                "manifest_project": row["manifest_project"],
                "checkout_path": row["checkout_path"],
                "base_commit": row["base_commit"],
                "base_tree": row["base_tree"],
                "final_tree": row["final_tree"],
                "patch_count": patch_count,
                "series_manifest_sha256": series_digest,
            }
        )
    return routes


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, required=True)
    args = parser.parse_args()

    root = args.source_root.resolve()
    android_root = root / "android/lineage-24"
    sys.path.insert(0, str(android_root / "tools"))
    from release_common import (  # noqa: PLC0415
        BUILD_VARIANTS,
        OTA_CERTIFICATE_BUILD_MEMBER,
        OTA_CERTIFICATE_MEMBERS,
        RELEASE_BUILD_VARIANTS,
        ota_certificate_member,
        require_release_build_variant,
        signed_ota_certificate_member,
        DIRECTORY_PREFIX,
        KERNEL_FAMILY,
        PAYLOAD_SPECS,
        PRODUCT_FAMILY,
        SCHEMA_VERSION,
        LEGACY_SCHEMA_VERSION,
        INPUT_TREES_SCHEMA,
        ACCEPTANCE_KEYS,
        INPUT_TREES_ACCEPTANCE_KEYS,
        LEGACY_ACCEPTANCE_KEYS,
        ROOT_ACCEPTANCE_KEYS,
        ROOT_SCHEMA,
        SYSTEM_PARTITIONS,
        INPUT_TREES_KEY,
        acceptance_values,
        kernel_series_provenance,
        parse_env,
        render_acceptance,
        series_provenance,
        sha256_path,
        verify_release,
    )
    import release_inputs  # noqa: PLC0415

    def provenance(*directories: Path) -> tuple[int, str]:
        return series_provenance(root, *directories)

    schema = json.loads((android_root / "support/release/release-manifest.schema.json").read_text())
    if schema.get("properties", {}).get("product_family", {}).get("const") != PRODUCT_FAMILY:
        fail("release schema does not pin the Android product family")

    aosp = parse_env(android_root / "metadata/lineage.env")
    kernel_root = root / "kernel/mainline-6.18"
    kernel = parse_env(kernel_root / "patches/metadata.env")
    kernel_patch_count, kernel_patch_digest = kernel_series_provenance(root)
    abi = parse_env(root / "kernel/common/abi/identity.env")
    tracked_acceptance = parse_env(android_root / "metadata/accepted-release.env")
    # The accepted release may predate the recorded input trees (schema 6); the
    # embedded-artifact check then refuses it as unverifiable until a release of
    # schema 7 or later is accepted.
    tracked_schema = tracked_acceptance.get("LINEAGE24_ACCEPTED_SCHEMA")
    if tracked_schema == str(INPUT_TREES_SCHEMA):
        tracked_keys = INPUT_TREES_ACCEPTANCE_KEYS
    elif tracked_schema == str(ROOT_SCHEMA):
        tracked_keys = ROOT_ACCEPTANCE_KEYS
    elif tracked_schema == str(SCHEMA_VERSION):
        tracked_keys = ACCEPTANCE_KEYS
    elif tracked_schema == str(LEGACY_SCHEMA_VERSION):
        tracked_keys = LEGACY_ACCEPTANCE_KEYS
    else:
        fail(f"tracked acceptance descriptor has an unknown schema {tracked_schema!r}")
    if set(tracked_acceptance) != tracked_keys:
        fail("tracked acceptance descriptor keys differ from the release contract")
    if INPUT_TREES_KEY in tracked_acceptance:
        trees = release_inputs.parse_trees(tracked_acceptance[INPUT_TREES_KEY])
        listed = release_inputs.input_paths(root / release_inputs.LIST_RELATIVE)
        check_accepted_inputs(root, trees, listed)
        check_unexplained_differences_still_fail(root, trees, listed)
    tracked_expected = {
        "LINEAGE24_ACCEPTED_PRODUCT_FAMILY": PRODUCT_FAMILY,
        "LINEAGE24_ACCEPTED_ANDROID_MAJOR": "17",
        "LINEAGE24_ACCEPTED_PAGE_SIZE": "4096",
    }
    if tracked_acceptance["LINEAGE24_ACCEPTED_BUILD_VARIANT"] not in BUILD_VARIANTS:
        fail("tracked acceptance descriptor names an unsupported build variant")
    for key, value in tracked_expected.items():
        if tracked_acceptance.get(key) != value:
            fail(f"tracked acceptance descriptor differs at {key}")
    if tracked_acceptance["LINEAGE24_ACCEPTED_DIRECTORY_NAME"] != (
        DIRECTORY_PREFIX + tracked_acceptance["LINEAGE24_ACCEPTED_RELEASE_ID"]
    ):
        fail("tracked acceptance directory does not match its release ID")
    release_id = "fixture-1"
    directory_name = DIRECTORY_PREFIX + release_id

    manifest = {
        "schema_version": SCHEMA_VERSION,
        "release_id": release_id,
        "directory_name": directory_name,
        "product_family": PRODUCT_FAMILY,
        "acceptance": "accepted",
        "published_at_utc": "2026-08-21T00:00:00Z",
        "android": {
            "major": 17,
            "sdk": 37,
            "build_id": "FIXTURE",
            "build_number": 7,
            "security_patch": "2026-10-05",
            "build_variant": aosp["LINEAGE24_BUILD_VARIANT"],
            "fingerprint": "fixture/fingerprint",
            "vendor_api_level": 202704,
            "product": aosp["LINEAGE24_PRODUCT"],
            "release_config": aosp["LINEAGE24_RELEASE_CONFIG"],
            "abi_list": ["arm64-v8a", "armeabi-v7a", "armeabi"],
        },
        "source": {
            "manifest_repository": aosp["LINEAGE24_MANIFEST_REPOSITORY"],
            "manifest_revision": aosp["LINEAGE24_MANIFEST_REVISION"],
            "manifest_commit": aosp["LINEAGE24_MANIFEST_COMMIT"],
            "manifest_tree": aosp["LINEAGE24_MANIFEST_TREE"],
            "aosp_tag": aosp["LINEAGE24_AOSP_TAG"],
            "base_manifest_sha256": aosp["LINEAGE24_BASE_MANIFEST_SHA256"],
            "projects_manifest_sha256": sha256_path(android_root / "patches/projects.tsv"),
            "routes": read_routes(android_root / "patches/projects.tsv", android_root, provenance),
        },
        "kernel": {
            "family": KERNEL_FAMILY,
            "repository": kernel["UML_KERNEL_UPSTREAM_REPOSITORY"],
            "branch": kernel["UML_KERNEL_UPSTREAM_BRANCH"],
            "base_commit": kernel["UML_KERNEL_UPSTREAM_COMMIT"],
            "base_tree": kernel["UML_KERNEL_UPSTREAM_TREE"],
            "final_tree": kernel["UML_KERNEL_FINAL_TREE"],
            "patch_count": kernel_patch_count,
            "patch_manifest_sha256": kernel_patch_digest,
            "release": "6.18.21-fixture",
            "page_size": 4096,
            "abi_version": int(abi["DARWIN_UML_ABI_VERSION"]),
            "abi_fingerprint": abi["DARWIN_UML_ABI_FINGERPRINT"],
            "elf_role": "darwin-uml",
        },
        "outer": {
            "revision": "a" * 40,
            "dirty": False,
            "input_trees": release_inputs.object_ids(
                root, release_inputs.input_paths(root / release_inputs.LIST_RELATIVE)
            ),
        },
        "producer": {
            "entry_point": "android/lineage-24/build/publish-release.sh",
            "functional_options": ["pinned AOSP source", "verified Android kernel build"],
            "builder": {
                "os": "Linux fixture",
                "architecture": "x86_64",
                "jdk": "fixture JDK",
                "clang": "fixture clang",
                "linker": "fixture linker",
                "darwin_sdk": "fixture SDK",
                "android_build_tools": "fixture build tools",
            },
        },
        "inventory": [],
    }

    with tempfile.TemporaryDirectory(prefix="android-release-contract-") as temporary:
        temporary_root = Path(temporary)
        release_root = temporary_root / directory_name
        release_root.mkdir()
        manifest["partitions"] = {
            name: hashlib.sha256(name.encode()).hexdigest() for name in SYSTEM_PARTITIONS
        }
        layout = json.dumps(
            {
                "system_disk": {
                    "partitions": [
                        {"name": name, "sha256": digest}
                        for name, digest in manifest["partitions"].items()
                    ]
                }
            }
        ).encode()
        for relative, (role, file_format) in sorted(PAYLOAD_SPECS.items()):
            path = release_root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            payload = layout if relative == "guest/partition-layout.json" else b"x"
            path.write_bytes(payload)
            manifest["inventory"].append(
                {
                    "path": relative,
                    "role": role,
                    "format": file_format,
                    "size": len(payload),
                }
            )

        manifest_path = release_root / "release-manifest.json"
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        acceptance = temporary_root / "accepted-release.env"
        acceptance.write_text(render_acceptance(manifest))
        rendered = parse_env(acceptance)
        if rendered != acceptance_values(manifest) or set(rendered) != ACCEPTANCE_KEYS:
            fail("the rendered descriptor does not repeat the manifest")
        if rendered["LINEAGE24_ACCEPTED_SCHEMA"] != str(
            SCHEMA_VERSION
        ) or not acceptance.read_text().startswith("# SPDX-License-Identifier: GPL-2.0-or-later\n"):
            fail(
                f"the rendered descriptor is not a schema {SCHEMA_VERSION} descriptor with its header"
            )
        for path, tree in manifest["outer"]["input_trees"].items():
            if f"{path}={tree}" not in rendered[INPUT_TREES_KEY].split(" "):
                fail(f"the rendered descriptor omits the input tree of {path}")

        verify_release(
            release_root,
            android_root,
            acceptance_path=acceptance,
            semantic=False,
        )

        # --print-acceptance writes the descriptor and nothing else to standard
        # output: the verifiers' own "verified ..." lines, from this process and
        # from the tools it runs, go to standard error.
        print_acceptance = subprocess.run(
            [
                sys.executable,
                "-B",
                "-c",
                (
                    "import importlib.util, subprocess, sys\n"
                    "tools = sys.argv[1]\n"
                    "sys.path.insert(0, tools)\n"
                    "import release_common\n"
                    "def verified(release_root, android_root, *, acceptance_path=None, semantic=True, pin=None):\n"
                    "    print('verified in process')\n"
                    "    subprocess.run(['echo', 'verified in a tool'], check=True)\n"
                    "    return {}\n"
                    "release_common.verify_release = verified\n"
                    "spec = importlib.util.spec_from_file_location('install_release', tools + '/install-release.py')\n"
                    "module = importlib.util.module_from_spec(spec)\n"
                    "spec.loader.exec_module(module)\n"
                    "sys.argv = ['install-release.py', '--source', sys.argv[2], '--print-acceptance']\n"
                    "module.main()\n"
                ),
                str(android_root / "tools"),
                str(release_root),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if print_acceptance.returncode != 0:
            fail(f"--print-acceptance failed: {print_acceptance.stderr.strip()}")
        if print_acceptance.stdout != render_acceptance(manifest):
            fail("--print-acceptance wrote more than the descriptor to standard output")
        if (
            "verified in process" not in print_acceptance.stderr
            or "verified in a tool" not in print_acceptance.stderr
        ):
            fail("--print-acceptance lost the verifiers' report")

        historical = copy.deepcopy(manifest)
        historical["source"]["projects_manifest_sha256"] = "b" * 64
        historical["kernel"]["final_tree"] = "c" * 40
        historical["kernel"]["patch_manifest_sha256"] = "d" * 64
        historical["kernel"]["abi_version"] = 7
        historical["kernel"]["abi_fingerprint"] = "0x0123456789abcdef"
        historical_manifest = temporary_root / "historical-release-manifest.json"
        historical_manifest.write_text(json.dumps(historical, indent=2, sort_keys=True) + "\n")
        manifest_path.write_bytes(historical_manifest.read_bytes())
        historical_acceptance = temporary_root / "historical-accepted-release.env"
        historical_acceptance.write_text(
            acceptance.read_text()
            .replace(manifest["source"]["projects_manifest_sha256"], "b" * 64)
            .replace(manifest["kernel"]["final_tree"], "c" * 40)
            .replace(manifest["kernel"]["patch_manifest_sha256"], "d" * 64)
            .replace(
                f"LINEAGE24_ACCEPTED_ABI_VERSION={manifest['kernel']['abi_version']}",
                "LINEAGE24_ACCEPTED_ABI_VERSION=7",
            )
            .replace(
                manifest["kernel"]["abi_fingerprint"],
                "0x0123456789abcdef",
            )
        )
        verify_release(
            release_root,
            android_root,
            acceptance_path=historical_acceptance,
            semantic=False,
        )
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "a historical release without its acceptance descriptor",
        )
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")

        # A schema 6 release predates the input trees: it stays valid as history
        # under a schema 6 descriptor, and is never the tracked tree's own release.
        legacy = copy.deepcopy(manifest)
        legacy["schema_version"] = LEGACY_SCHEMA_VERSION
        del legacy["outer"]["input_trees"]
        del legacy["partitions"]
        manifest_path.write_text(json.dumps(legacy, indent=2, sort_keys=True) + "\n")
        legacy_acceptance = temporary_root / "legacy-accepted-release.env"
        legacy_acceptance.write_text(render_acceptance(legacy))
        if set(parse_env(legacy_acceptance)) != LEGACY_ACCEPTANCE_KEYS:
            fail("a schema 6 descriptor carries input trees")
        verify_release(
            release_root, android_root, acceptance_path=legacy_acceptance, semantic=False
        )
        expect_failure(
            lambda: verify_release(
                release_root, android_root, acceptance_path=acceptance, semantic=False
            ),
            "a schema 6 release against a schema 9 descriptor",
        )
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "a schema 6 release as the tracked tree's own",
        )
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        expect_failure(
            lambda: verify_release(
                release_root, android_root, acceptance_path=legacy_acceptance, semantic=False
            ),
            "a schema 9 release against a schema 6 descriptor",
        )
        for label, edit in (
            (
                "a schema 6 release that records input trees",
                lambda value: (
                    value.pop("partitions"),
                    value.update(schema_version=LEGACY_SCHEMA_VERSION),
                ),
            ),
            (
                "a schema 9 release without input trees",
                lambda value: value["outer"].pop("input_trees"),
            ),
            ("no input trees", lambda value: value["outer"].update(input_trees={})),
            (
                "a short object ID",
                lambda value: value["outer"]["input_trees"].update(
                    {"android/lineage-24/overlay": "abc"}
                ),
            ),
            (
                "an input path that is not normalized",
                lambda value: value["outer"]["input_trees"].update({"../escape": "a" * 40}),
            ),
            (
                "an object ID in capitals",
                lambda value: value["outer"]["input_trees"].update(
                    {"android/lineage-24/overlay": "A" * 40}
                ),
            ),
        ):
            broken = copy.deepcopy(manifest)
            edit(broken)
            manifest_path.write_text(json.dumps(broken, indent=2, sort_keys=True) + "\n")
            expect_failure(
                lambda: verify_release(
                    release_root, android_root, acceptance_path=acceptance, semantic=False
                ),
                label,
            )
        # The descriptor repeats the manifest's input trees, and a release the
        # tracked tree publishes records its own.
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        changed = copy.deepcopy(manifest)
        changed["outer"]["input_trees"]["android/lineage-24/overlay"] = "e" * 40
        stale_acceptance = temporary_root / "stale-accepted-release.env"
        stale_acceptance.write_text(render_acceptance(changed))
        expect_failure(
            lambda: verify_release(
                release_root, android_root, acceptance_path=stale_acceptance, semantic=False
            ),
            "a descriptor whose input trees differ from the manifest's",
        )
        manifest_path.write_text(json.dumps(changed, indent=2, sort_keys=True) + "\n")
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "a release whose input trees differ from the tracked tree's",
        )
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        verify_release(release_root, android_root, semantic=False)

        # A release of the mainline kernel line records no kernel tag and
        # carries the mainline product family. The ACK-built releases' tag and
        # family are no longer valid.
        tagged = copy.deepcopy(manifest)
        tagged["kernel"]["tag"] = "android16-6.18-fixture"
        ack_family = copy.deepcopy(manifest)
        ack_family["product_family"] = "lineage-24-ack-6.18-4k"
        for invalid, label in ((tagged, "a kernel tag"), (ack_family, "the ACK product family")):
            manifest_path.write_text(json.dumps(invalid, indent=2, sort_keys=True) + "\n")
            expect_failure(
                lambda: verify_release(
                    release_root, android_root, acceptance_path=acceptance, semantic=False
                ),
                label,
            )
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")

        extra = release_root / "support/undeclared"
        extra.write_bytes(b"x")
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "an undeclared payload",
        )
        extra.unlink()

        extra_dir = release_root / "undeclared-directory"
        extra_dir.mkdir()
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "an undeclared directory",
        )
        extra_dir.rmdir()

        payload = release_root / "kernel/System.map"
        payload.write_bytes(b"xx")
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "a changed payload size",
        )
        payload.write_bytes(b"x")

        original = copy.deepcopy(manifest)
        manifest["kernel"]["page_size"] = 16384
        manifest_path.write_text(json.dumps(manifest))
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "a 16 KiB Android kernel",
        )
        tracked_variant = original["android"]["build_variant"]
        for variant in RELEASE_BUILD_VARIANTS:
            require_release_build_variant(variant)
        expect_failure(
            lambda: require_release_build_variant("userdebug"),
            "a diagnostics build published as a release",
        )
        # Only a user build is signed, with the release keys: its otacerts.zip member is the release
        # certificate's. An unsigned build of either variant holds the AOSP test certificate's file name,
        # and a userdebug build keeps it, as it is never re-signed.
        if set(OTA_CERTIFICATE_MEMBERS) != set(BUILD_VARIANTS):
            fail("the variants with an OTA certificate member are not the build variants")
        if (
            "testkey.x509.pem" != OTA_CERTIFICATE_MEMBERS["userdebug"]
            or OTA_CERTIFICATE_BUILD_MEMBER != "testkey.x509.pem"
        ):
            fail("a userdebug build's otacerts.zip member is not the test certificate's file name")
        if signed_ota_certificate_member("user") != "keys/releasekey.x509.pem":
            fail("a user build's otacerts.zip member is not the release certificate's")
        for variant in BUILD_VARIANTS:
            if ota_certificate_member(variant, False) != "testkey.x509.pem":
                fail(f"an unsigned {variant} build does not hold the test certificate's file name")
        if ota_certificate_member("user", True) != "keys/releasekey.x509.pem":
            fail("a signed user build does not hold the release certificate's member")
        expect_failure(
            lambda: signed_ota_certificate_member("userdebug"),
            "a diagnostics build signed with the release keys",
        )
        expect_failure(
            lambda: ota_certificate_member("userdebug", True),
            "a diagnostics build checked as signed",
        )
        for variant, label in (
            (
                next(name for name in BUILD_VARIANTS if name != tracked_variant),
                "a build variant other than the tracked one",
            ),
            ("userdebug", "a diagnostics build in a release manifest"),
            ("eng", "an unsupported build variant"),
        ):
            manifest = copy.deepcopy(original)
            manifest["android"]["build_variant"] = variant
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                label,
            )
        for key, value, label in (
            ("build_number", 0, "a zero build number"),
            ("build_number", "7", "a textual build number"),
            ("build_number", True, "a boolean build number"),
            ("build_number", 10_000_000_000, "an oversized build number"),
            ("security_patch", "2026-13-01", "an impossible security patch date"),
            ("security_patch", "20261005", "a security patch without separators"),
            ("security_patch", "", "an empty security patch"),
        ):
            manifest = copy.deepcopy(original)
            manifest["android"][key] = value
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                label,
            )
        # A release number of any width up to ten digits is a build number, and
        # so is one of the old counter: the contract orders no releases.
        for value in (1, 26, 10_000, 2026110817, 9_999_999_999):
            manifest = copy.deepcopy(original)
            manifest["android"]["build_number"] = value
            manifest_path.write_text(json.dumps(manifest))
            verify_release(release_root, android_root, semantic=False)
        for key in ("build_number", "security_patch"):
            manifest = copy.deepcopy(original)
            del manifest["android"][key]
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                f"a release without {key}",
            )
        # The ABI list is optional, so a release published before it was added
        # still verifies; when present it names distinct ABIs.
        manifest = copy.deepcopy(original)
        del manifest["android"]["abi_list"]
        manifest_path.write_text(json.dumps(manifest))
        verify_release(release_root, android_root, semantic=False)
        for value, label in (
            ([], "an empty ABI list"),
            ("arm64-v8a", "a textual ABI list"),
            (["arm64-v8a", "arm64-v8a"], "a repeated ABI"),
            (["arm64-v8a", 7], "a numeric ABI"),
            (["ARM64"], "an ABI with capitals"),
            (["arm64-v8a,armeabi"], "a joined ABI list"),
        ):
            manifest = copy.deepcopy(original)
            manifest["android"]["abi_list"] = value
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                label,
            )
        # The display edges version is optional too: a release published before
        # the helper (r29 and earlier) records none and still verifies, and one
        # that records it names a protocol version from 1 to 9.
        manifest = copy.deepcopy(original)
        manifest["android"].pop("display_edges", None)
        manifest_path.write_text(json.dumps(manifest))
        verify_release(release_root, android_root, semantic=False)
        for version in (1, 9):
            manifest = copy.deepcopy(original)
            manifest["android"]["display_edges"] = version
            manifest_path.write_text(json.dumps(manifest))
            verify_release(release_root, android_root, semantic=False)
        for value, label in (
            (0, "display edges version 0"),
            (10, "display edges version 10"),
            (-1, "a negative display edges version"),
            (True, "a boolean display edges version"),
            (1.0, "a fractional display edges version"),
            ("1", "a textual display edges version"),
            ([1], "a list as the display edges version"),
            (None, "a null display edges version"),
        ):
            manifest = copy.deepcopy(original)
            manifest["android"]["display_edges"] = value
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                label,
            )
        manifest_path.write_text(json.dumps(original))
        # The boot options are optional too: a release without them verifies, and one that names
        # safe_mode (the image carries the init file for it) does, with or without the ABI list.
        manifest = copy.deepcopy(original)
        manifest["android"]["boot_options"] = ["safe_mode"]
        manifest_path.write_text(json.dumps(manifest))
        verify_release(release_root, android_root, semantic=False)
        # "bluetooth" is a retired name that stays valid: a release made before Bluetooth was dropped
        # names it, alone or with the others.
        for options in (
            ["bluetooth"],
            ["safe_mode", "bluetooth"],
            ["edges"],
            ["safe_mode", "bluetooth", "edges"],
            ["wide_colour"],
            ["edges", "wide_colour"],
            ["safe_mode", "bluetooth", "edges", "wide_colour"],
        ):
            manifest["android"]["boot_options"] = options
            manifest_path.write_text(json.dumps(manifest))
            verify_release(release_root, android_root, semantic=False)
        manifest["android"]["boot_options"] = ["safe_mode"]
        del manifest["android"]["abi_list"]
        manifest_path.write_text(json.dumps(manifest))
        verify_release(release_root, android_root, semantic=False)
        for value, label in (
            ([], "an empty boot option list"),
            ("safe_mode", "a textual boot option list"),
            (["safe_mode", "safe_mode"], "a repeated boot option"),
            (["bluetooth", "bluetooth"], "a repeated Bluetooth boot option"),
            (["Bluetooth"], "the Bluetooth boot option with a capital"),
            (["bluetooth_le"], "a Bluetooth option no verifier knows"),
            (["safe_mode", 7], "a numeric boot option"),
            (["Safe_Mode"], "a boot option with capitals"),
            (["something_new"], "a boot option no verifier knows"),
            (["safe_mode", "something_new"], "a known boot option beside an unknown one"),
            (["wide_colour", "wide_colour"], "a repeated wide colour boot option"),
            (["Wide_Colour"], "the wide colour boot option with capitals"),
            (["wide-colour"], "the wide colour boot option with a hyphen"),
            (["wide_color"], "the wide colour boot option in American spelling"),
            ({"safe_mode": True}, "an object of boot options"),
            (None, "a null boot option list"),
        ):
            manifest = copy.deepcopy(original)
            manifest["android"]["boot_options"] = value
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                label,
            )
        # The media bridge version is optional too, and independent of the display edges one: a release published
        # before the reader tool (r29 and earlier) records none and still verifies; one that records it names a
        # protocol version from 1 to 9, with or without the display edges version.
        manifest = copy.deepcopy(original)
        manifest["android"].pop("media_bridge", None)
        manifest_path.write_text(json.dumps(manifest))
        verify_release(release_root, android_root, semantic=False)
        # The accepted release r29 records neither the display edges nor the media bridge version.
        manifest["android"].pop("display_edges", None)
        manifest_path.write_text(json.dumps(manifest))
        verify_release(release_root, android_root, semantic=False)
        for version in (1, 9):
            manifest = copy.deepcopy(original)
            manifest["android"]["media_bridge"] = version
            manifest_path.write_text(json.dumps(manifest))
            verify_release(release_root, android_root, semantic=False)
            manifest["android"].pop("display_edges", None)
            manifest_path.write_text(json.dumps(manifest))
            verify_release(release_root, android_root, semantic=False)
        for value, label in (
            (0, "media bridge version 0"),
            (10, "media bridge version 10"),
            (-1, "a negative media bridge version"),
            (True, "a boolean media bridge version"),
            (1.0, "a fractional media bridge version"),
            ("1", "a textual media bridge version"),
            ([1], "a list as the media bridge version"),
            (None, "a null media bridge version"),
        ):
            manifest = copy.deepcopy(original)
            manifest["android"]["media_bridge"] = value
            manifest_path.write_text(json.dumps(manifest))
            expect_failure(
                lambda: verify_release(release_root, android_root, semantic=False),
                label,
            )
        manifest_path.write_text(json.dumps(original))
        for version in (1, 9, 0, 10, True, "1", None):
            manifest = copy.deepcopy(original)
            manifest["android"]["speech"] = version
            manifest_path.write_text(json.dumps(manifest))
            if type(version) is int and 1 <= version <= 9:
                verify_release(release_root, android_root, semantic=False)
            else:
                expect_failure(
                    lambda: verify_release(release_root, android_root, semantic=False),
                    f"invalid speech protocol version {version!r}",
                )
        manifest_path.write_text(json.dumps(original))
        # An unknown key of the Android section is still refused.
        manifest = copy.deepcopy(original)
        manifest["android"]["boot_option"] = ["safe_mode"]
        manifest_path.write_text(json.dumps(manifest))
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "a misspelled boot options key",
        )
        manifest_path.write_text(json.dumps(original))
        check_display_edges_property(android_root)
        check_display_edges_boot_property(android_root)
        check_wide_colour_boot_property(android_root)
        check_optional_bridge_properties(android_root)
        manifest = copy.deepcopy(original)
        manifest["source"]["aosp_tag"] = "android-0.0.0_r0"
        manifest_path.write_text(json.dumps(manifest))
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "an Android source release different from the tracked one",
        )
        manifest = copy.deepcopy(original)
        manifest["product_family"] = "wrong-family"
        manifest_path.write_text(json.dumps(manifest))
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "the wrong product family",
        )
        manifest = copy.deepcopy(original)
        manifest["inventory"][0]["path"] = "../escape"
        manifest_path.write_text(json.dumps(manifest))
        expect_failure(
            lambda: verify_release(release_root, android_root, semantic=False),
            "an inventory path traversal",
        )
        manifest_path.write_text(json.dumps(original, indent=2, sort_keys=True) + "\n")

        acceptance_text = acceptance.read_text()
        acceptance.write_text(acceptance_text.replace(release_id, "wrong", 1))
        expect_failure(
            lambda: verify_release(
                release_root,
                android_root,
                acceptance_path=acceptance,
                semantic=False,
            ),
            "a mismatched acceptance descriptor",
        )

        remote_syntax = subprocess.run(
            [
                sys.executable,
                "-B",
                str(android_root / "tools/install-release.py"),
                "--source",
                "builder.invalid:/incoming/release",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        if remote_syntax.returncode == 0:
            fail("local installer accepted non-filesystem source syntax")

    print("Android 17 release contract passed")


if __name__ == "__main__":
    main()
