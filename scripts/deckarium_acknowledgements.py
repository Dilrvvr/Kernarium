#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate or check Deckarium's acknowledgements from the runtime and accepted image."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
from dataclasses import dataclass
import hashlib
import io
import json
import os
from pathlib import Path
import re
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "Andarium/scripts"))
sys.path.insert(0, str(ROOT / "tools/rootfs/steam-x86_64"))
sys.path.insert(0, str(ROOT / "tools/rootfs/boot-ramdisk"))
import acknowledgements as ack  # noqa: E402
import image_release  # noqa: E402
import verify_base  # noqa: E402

RESOURCE = "Deckarium/Deckarium/Shared/Acknowledgements.json"
PROJECT = "Deckarium/Deckarium.xcodeproj/project.xcproj"
PLATFORMS = "dependencies/platforms"
HOST_CONTRACTS = (
    "ios-device-gpu-vulkan-arm64.tsv",
    "ios-device-network-arm64.tsv",
    "ios-simulator-gpu-software-arm64.tsv",
    "ios-simulator-network-arm64.tsv",
)
X86_CONTRACTS = {"ios": "ios-device-x86-arm64.tsv", "ios-simulator": "ios-simulator-x86-arm64.tsv"}
LLVM_ARCHIVES = ack.LLVM_ARCHIVES
INVENTORY = "inventory/licences.tsv"
PACKAGES = "inventory/packages.tsv"
PROVENANCE = "inventory/provenance.json"
COPYRIGHTS = "inventory/copyrights.tar.gz"
PACKAGE_HEADER = "package\tversion\tarchitecture"
LICENCE_HEADER = PACKAGE_HEADER + "\tlicences\tnotice_sha256"
IMAGE_PROGRAMS = ("uml-va-v4l2", "kernarium-gamepad")
# A program an earlier image carried: its row is accepted when the inventory has it, and wanted only then.
LEGACY_IMAGE_PROGRAMS = ("kernarium-screen",)
INSTALLER_ROW = "steam-client-installer"
CLIENT_DOWNLOAD_NOTICE = "Steam is downloaded from Valve at first start under Valve’s terms."
LICENCE_NAMES = "scripts/deckarium-image-licence-names.tsv"
HOST_DIGEST = "scripts/deckarium-acknowledgements-host.sha256"
BOOT_BASE_DESCRIPTOR = "tools/rootfs/boot-ramdisk/accepted-x86_64.env"
BOOT_BASE_DIGEST = "boot_base_descriptor_sha256"
BOOT_BASE_LICENCES = "tools/rootfs/boot-ramdisk/licences-x86_64"
BOOT_BASE_INVENTORY = BOOT_BASE_LICENCES + "/inventory.tsv"
BOOT_BASE_PENDING = (
    "the accepted x86-64 boot ramdisk has no licence inventory or texts "
    "bound to its descriptor (BusyBox, e2fsprogs, util-linux and musl)"
)
# The packages whose code the accepted x86-64 boot ramdisk carries, with what schema 1 displays beside
# their notices: name, holders, terms and group. The SPDX expression comes from the inventory's row.
BOOT_BASE_PROJECTS = {
    "busybox": ("BusyBox", "BusyBox contributors", "GNU GPL v2", "system"),
    "e2fsprogs": (
        "e2fsprogs",
        "Theodore Ts'o and other e2fsprogs contributors",
        "GNU GPL v2 and LGPL v2",
        "system",
    ),
    "musl": ("musl", "2005-2020 Rich Felker, et al.", "MIT License", "libraries"),
    "util-linux": (
        "util-linux",
        "util-linux contributors",
        "GNU LGPL v2.1 or later and BSD licences",
        "libraries",
    ),
}
BOOT_BASE_IDS = frozenset(f"ramdisk-{package}" for package in BOOT_BASE_PROJECTS)
INSTALLED = ".build/deckarium/releases"
IMAGE_PROJECT = "steam-system-image"
IMAGE_DIGEST = "image_licences_sha256"
RUNTIME_DIGESTS = "x86_notices_sha256"
LLVM_DIGEST = "llvm_archive_sha256"
SOURCE_DIGEST = "source_digests_sha256"
GENERATOR_DIGEST = "shared_generator_sha256"
NOTICE_DIR = "share/uml-dependencies/licenses/"
SOFTFLOAT = "include/SoftFloat-3e/softfloat.h"
FEX = NOTICE_DIR + "fex/LICENSE"
CEPHES = NOTICE_DIR + "fex/cephes-LICENSE"

# These are the row identifiers for the outputs of build.sh that no package
# database lists. The Deckarium files row covers the overlay and Deckarium's own
# built programs. The Vulkan importer installs its own Mesa and Vulkan Loader
# beside the distribution's packages of the same names.
GRAPHICS_ROWS = {"mesa": "mesa", "vulkan-loader": "vulkan_loader"}
MAIL_TRANSPORT_FIELDS = frozenset(
    {
        "return-path",
        "x-original-to",
        "delivered-to",
        "received",
        "x-tcpremoteip",
        "x-authenticated-uid",
        "x-x-sender",
        "in-reply-to",
        "message-id",
        "references",
        "user-agent",
        "mime-version",
        "content-type",
    }
)
DEVICE_FRAMEWORK = "KosmicKrisp"
SIMULATOR_FRAMEWORK = ack.SIMULATOR_FRAMEWORK

# The prefix manifests select and authenticate each text. This catalog gives
# the fields that schema 1 displays alongside that text.
RUNTIME_NOTICES = {
    FEX: ("fex", "FEX", "Ryan Houdek and FEX contributors", "MIT", "MIT", "fex"),
    CEPHES: ("cephes", "Cephes", "Stephen L. Moshier", "BSD", "NOASSERTION", "fex"),
    NOTICE_DIR + "fex/vixl-LICENSE": (
        "vixl",
        "VIXL",
        "VIXL authors",
        "BSD 3-Clause",
        "BSD-3-Clause",
        "fex",
    ),
    NOTICE_DIR + "fmt/LICENSE": (
        "fmt",
        "fmt",
        "Victor Zverovich and {fmt} contributors",
        "MIT",
        "MIT",
        "fmt",
    ),
    NOTICE_DIR + "unordered-dense/LICENSE": (
        "unordered-dense",
        "unordered_dense",
        "Martin Leitner-Ankerl",
        "MIT",
        "MIT",
        "unordered-dense",
    ),
    NOTICE_DIR + "xxhash/LICENSE": (
        "xxhash",
        "xxHash",
        "Yann Collet",
        "BSD 2-Clause",
        "BSD-2-Clause",
        "xxhash",
    ),
    SOFTFLOAT: (
        "softfloat",
        "Berkeley SoftFloat 3e",
        "The Regents of the University of California",
        "BSD 3-Clause",
        "BSD-3-Clause",
        "fex",
    ),
}


def component_contracts(repo: Path) -> tuple[set[str], set[str]]:
    return (
        ack.embedded_frameworks(repo / PROJECT),
        ack.device_components(repo / PLATFORMS, (*HOST_CONTRACTS, *X86_CONTRACTS.values())),
    )


def x86_notice_digests(repo: Path) -> dict[str, dict[str, str]]:
    found = {}
    for platform, contract in X86_CONTRACTS.items():
        rows = (repo / PLATFORMS / contract).read_text(encoding="utf-8").splitlines()
        digests = dict(
            line.removeprefix("sha256:").split("\t", 1)
            for line in rows
            if line.startswith("sha256:" + NOTICE_DIR)
        )
        # SoftFloat's pinned header carries its notice inline.
        for line in rows:
            if line.startswith(f"sha256:{SOFTFLOAT}\t"):
                digests[SOFTFLOAT] = line.split("\t", 1)[1]
        absent = set(digests) - RUNTIME_NOTICES.keys()
        if not digests or SOFTFLOAT not in digests or absent:
            raise ack.Problem(
                f"{contract}: unaccounted runtime notices {sorted(absent)} or missing pins"
            )
        found[platform] = dict(sorted(digests.items()))
    return found


def x86_notice_text(relative: str, text: str) -> str:
    if relative == SOFTFLOAT:
        return ack.leading_comment(text)
    if relative != CEPHES:
        return text
    # Drop mail transport fields, including their folded continuation lines.
    # Keep the correspondence itself and its original display headers.
    introduction, marker, message = text.partition("E-mail snippit from torch-cephes source:")
    blank_lines = re.match(r"(?:\r?\n)+", message)
    if not marker or not blank_lines:
        raise ack.Problem("Cephes notice has no mail transcript")
    before = message[: blank_lines.end()]
    headers, separator, body = re.split(r"(\r?\n\r?\n)", message[blank_lines.end() :], maxsplit=1)
    first_ending = "\r\n" if separator.startswith("\r\n") else "\n"
    fields = re.split(r"(?<=\n)(?=[^ \t\r\n])", headers + first_ending)
    kept = [
        field for field in fields if field.split(":", 1)[0].lower() not in MAIL_TRANSPORT_FIELDS
    ]
    return introduction + marker + before + "".join(kept) + separator[len(first_ending) :] + body


def x86_projects(digests: dict[str, dict[str, str]], prefixes: dict[str, Path]) -> list[dict]:
    projects = {}
    for platform, files in digests.items():
        for relative, digest in files.items():
            data = (prefixes[platform] / relative).read_bytes()
            if hashlib.sha256(data).hexdigest() != digest:
                raise ack.Problem(f"{platform}: {relative} differs from its pinned notice digest")
            identifier, name, copyright, licence, spdx, component = RUNTIME_NOTICES[relative]
            notice = [{"text": x86_notice_text(relative, data.decode("utf-8"))}]
            entry = projects.setdefault(
                identifier,
                ack.project_entry(
                    id=identifier,
                    group="libraries",
                    name=name,
                    copyright=copyright,
                    license=licence,
                    spdx=spdx,
                    components=[component],
                    texts=notice,
                ),
            )
            if entry["texts"] != notice:
                raise ack.Problem(
                    f"{identifier}: iOS prefixes carry different notices for {relative}"
                )
            if relative not in digests["ios-simulator"]:
                entry["requires_framework"] = DEVICE_FRAMEWORK
            elif relative not in digests["ios"]:
                entry["requires_framework"] = SIMULATOR_FRAMEWORK
    return list(projects.values())


def authenticated_payload(manifest: dict, directory: Path, relative: str) -> tuple[bytes, str]:
    data = (directory / relative).read_bytes()
    record = next(entry for entry in manifest["inventory"] if entry["path"] == relative)
    digest = hashlib.sha256(data).hexdigest()
    if digest != record["sha256"] or len(data) != record["size"]:
        raise ack.Problem(f"{relative} differs from the accepted Deckarium manifest")
    return data, digest


def licence_names(repo: Path, *, schema4: bool = False) -> tuple[set[str], set[tuple[str, str]]]:
    names: set[str] = set()
    exceptions: set[tuple[str, str]] = set()
    for line in (repo / LICENCE_NAMES).read_text(encoding="utf-8").splitlines():
        if not line or line.startswith(("#", "kind\t")):
            continue
        kind, name = line.split("\t")
        if kind in ("licence", "schema4-licence"):
            if kind == "licence" or schema4:
                names.add(name.lower())
        elif kind == "exception":
            licence, exception = name.lower().split(" with ")
            exceptions.add((licence, exception))
        else:
            raise ack.Problem(f"{LICENCE_NAMES}: unknown catalogue row kind {kind}")
    return names, exceptions


def named_licence(expression: str, licences: set[str], exceptions: set[tuple[str, str]]) -> bool:
    """Recognise licence names and SPDX-style AND, OR, WITH and grouping."""
    tokens = re.findall(r"[()]|[^\s()]+", expression)
    depth = 0
    want_term = True
    operand = None
    index = 0
    while index < len(tokens):
        token = tokens[index]
        index += 1
        if want_term:
            if token == "(":
                depth += 1
            elif token.lower() in licences:
                want_term = False
                operand = token.lower()
            else:
                return False
        elif token in {"AND", "OR"}:
            want_term = True
            operand = None
        elif token == ")" and depth:
            depth -= 1
            operand = None
        elif (
            token == "WITH"
            and index < len(tokens)
            and (operand, tokens[index].lower()) in exceptions
        ):
            index += 1
            operand = None
        else:
            return False
    return depth == 0 and not want_term


def package_name(value: str) -> str:
    if not image_release.PACKAGE_NAME_RE.fullmatch(value):
        raise ack.Problem(f"invalid x86-64 package name {value!r}")
    return value


def tsv_rows(data: bytes, relative: str, width: int, header: str | None) -> list[list[str]]:
    lines = data.decode("utf-8").splitlines()
    if header is not None:
        if not lines or lines[0] != header:
            raise ack.Problem(f"{relative}: expected header {header!r}")
        lines = lines[1:]
    rows = []
    for number, row in enumerate(lines, 2 if header is not None else 1):
        fields = row.split("\t")
        if len(fields) != width or not fields[0] or not fields[1]:
            raise ack.Problem(f"{relative}:{number}: invalid inventory row")
        rows.append(fields)
    return rows


def installed_packages(data: bytes, schema4: bool) -> dict[tuple[str, str], str]:
    packages = {}
    for fields in tsv_rows(
        data, PACKAGES, 3 if schema4 else 2, PACKAGE_HEADER if schema4 else None
    ):
        package, version = fields[:2]
        arch = fields[2] if schema4 else ""
        # Legacy dpkg-query binary:Package can append :amd64 for Multi-Arch.
        name = package_name(package if schema4 else package.removesuffix(":amd64"))
        if schema4 and not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", arch):
            raise ack.Problem(f"{PACKAGES}: invalid installed architecture {arch!r}")
        key = name, arch
        if key in packages:
            raise ack.Problem(f"{PACKAGES}: duplicate package {name} {arch}".rstrip())
        packages[key] = version
    return packages


@dataclass(frozen=True)
class ImageInventory:
    project: dict
    digest: str
    problems: list[str]
    producer_pending: list[str]


def image_graphics(manifest: dict, location: Path) -> dict:
    provenance = image_release.contract_checks.parse_json_object(
        authenticated_payload(manifest, location, PROVENANCE)[0],
        PROVENANCE,
        ack.Problem,
    )
    runtime = provenance.get("vulkan_runtime", {})
    if not isinstance(runtime, dict):
        raise ack.Problem(f"{PROVENANCE}: invalid Vulkan runtime record")
    return runtime


def image_component_versions(
    manifest: dict, graphics: dict, has_notice_archive: bool, legacy: frozenset[str] = frozenset()
) -> dict[str, str | None]:
    versions = {"deckarium-image-files": "-"}
    if manifest["schema_version"] < image_release.NO_INSTALLER_SCHEMA:
        versions[INSTALLER_ROW] = manifest["installer"]["manifest_version"]
    if has_notice_archive:
        versions.update(dict.fromkeys((*IMAGE_PROGRAMS, *sorted(legacy)), "-"))
    for name, key in GRAPHICS_ROWS.items():
        version = graphics.get(key, {}).get("release")
        if version is not None and (not isinstance(version, str) or not version.strip()):
            raise ack.Problem(f"{PROVENANCE}: invalid {name} release")
        versions[name] = version
    mesa = versions["mesa"]
    if mesa is not None and mesa != manifest["source"]["guest_graphics"]["mesa_release"]:
        raise ack.Problem(f"{PROVENANCE}: Mesa release differs from the accepted manifest")
    return versions


def pending_installer(row: list[str]) -> bool:
    return row[0] == INSTALLER_ROW and row[2:] == ["-", "", ""]


def copyright_notices(manifest: dict, location: Path, rows: list[list[str]]) -> dict[str, bytes]:
    data, _ = authenticated_payload(manifest, location, COPYRIGHTS)
    pending = []
    if manifest["schema_version"] >= image_release.ARCH_SCHEMA:
        pending = image_release.licences.pending_names(rows)
    elif manifest["schema_version"] == image_release.LICENCE_ARCHIVE_SCHEMA:
        pending = [row[0] for row in rows if pending_installer(row)]
    if manifest.get("pending_licences", []) != pending:
        raise ack.Problem(f"{INVENTORY}: the pending licences differ from the manifest's")
    remaining = {row[4] for row in rows if not (pending and pending_installer(row))}
    if any(not re.fullmatch(r"[0-9a-f]{64}", digest) for digest in remaining):
        raise ack.Problem(f"{INVENTORY}: invalid notice SHA-256")
    notices = {}
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for member in archive:
            if not member.isfile() or member.name not in remaining:
                raise ack.Problem(f"{COPYRIGHTS}: unexpected, duplicate or non-file notice member")
            with archive.extractfile(member) as stream:
                notice = stream.read()
            if not notice.strip() or hashlib.sha256(notice).hexdigest() != member.name:
                raise ack.Problem(f"{COPYRIGHTS}: notice content differs from its declared SHA-256")
            notices[member.name] = notice
            remaining.remove(member.name)
    if remaining:
        raise ack.Problem(f"{COPYRIGHTS}: missing {len(remaining)} referenced notices")
    return notices


def graphics_notice_problem(name: str, graphics: dict, terms: str, checksum: str) -> str | None:
    record = graphics.get(GRAPHICS_ROWS[name], {}).get("licence")
    if record is None:
        return f"{name}: missing producer licence record in {PROVENANCE}"
    if (
        not isinstance(record, dict)
        or (terms and record.get("identifier") != terms)
        or record.get("sha256") != checksum
        or not isinstance(record.get("text"), str)
        or hashlib.sha256(record["text"].encode("utf-8")).hexdigest() != checksum
    ):
        raise ack.Problem(f"{name}: licence row differs from its producer notice")
    return None


def legacy_programs(rows: list[list[str]]) -> frozenset[str]:
    """The earlier image's programs this inventory still lists: the only ones it is held to."""
    return frozenset(row[0] for row in rows if row[0] in LEGACY_IMAGE_PROGRAMS)


def read_inventory(repo: Path, manifest: dict, location: Path) -> ImageInventory:
    schema = manifest["schema_version"]
    if schema not in image_release.SUPPORTED_SCHEMAS:
        raise ack.Problem(f"unsupported image licence inventory schema {schema}")
    has_notice_archive = schema >= image_release.LICENCE_ARCHIVE_SCHEMA
    has_legacy_installer_notice = schema == image_release.LICENCE_ARCHIVE_SCHEMA
    contents, digest = authenticated_payload(manifest, location, INVENTORY)
    packages = installed_packages(
        authenticated_payload(manifest, location, PACKAGES)[0], has_notice_archive
    )
    graphics = image_graphics(manifest, location)
    licences, exceptions = licence_names(repo, schema4=has_notice_archive)
    rows = tsv_rows(
        contents,
        INVENTORY,
        5 if has_notice_archive else 3,
        LICENCE_HEADER if has_notice_archive else "package\tversion\tlicences",
    )
    versions = image_component_versions(
        manifest, graphics, has_notice_archive, legacy_programs(rows)
    )

    if schema >= image_release.NO_INSTALLER_SCHEMA and any(row[0] == INSTALLER_ROW for row in rows):
        raise ack.Problem(f"{INVENTORY}: current image carries an installer licence row")
    copyrights = copyright_notices(manifest, location, rows) if has_notice_archive else {}
    missing_packages = packages.copy()
    seen_direct = set()
    seen_packages = set()
    notices = []
    problems = []
    producer_pending = []
    for fields in rows:
        package, version = fields[:2]
        if has_notice_archive:
            arch, names, checksum = fields[2:]
            name = package_name(package)
            direct = arch == "-"
        else:
            arch, names, checksum = "", fields[2], ""
            name = package_name(package.removesuffix(":amd64"))
            direct = name in versions
        title = f"{package} {version}" + (f" ({arch})" if arch and not direct else "")
        if direct:
            if name in seen_direct:
                raise ack.Problem(f"{INVENTORY}: duplicate image component {name}")
            seen_direct.add(name)
            if name not in versions:
                problems.append(f"{title}: licence row has no installed image component")
                continue
            expected = versions[name]
        else:
            key = name, arch
            if key in seen_packages:
                raise ack.Problem(f"{INVENTORY}: duplicate package {name} {arch}".rstrip())
            seen_packages.add(key)
            expected = missing_packages.pop(key, None)
            if expected is None:
                problems.append(
                    f"{title}: licence row has no installed package with that architecture"
                )
                continue
        if expected is not None and version != expected:
            problems.append(f"{title}: licence row version differs from installed {expected}")
            continue
        if has_legacy_installer_notice and pending_installer(fields):
            producer_pending.append(f"{title}: distribution notice pending")
            continue
        tokens = [token.strip() for token in names.split(";")]
        named = [
            token
            for token in tokens
            if named_licence(token, licences, exceptions)
            or (
                has_legacy_installer_notice
                and direct
                and name == INSTALLER_ROW
                and re.fullmatch(r"LicenseRef-[A-Za-z0-9][A-Za-z0-9.-]*", token)
            )
        ]
        if has_notice_archive and not names.strip():
            producer_pending.append(f"{title}: catalogue review needed for notice {checksum}")
        elif len(named) != len(tokens):
            problems.append(
                f"{title}: unnamed licence or catalogue review needed in {INVENTORY}: "
                f"{names or '(empty)'}"
            )
        if expected is None:
            producer_pending.append(f"{name}: missing producer version in {PROVENANCE}")
            continue
        if has_notice_archive:
            if name in GRAPHICS_ROWS and direct:
                problem = graphics_notice_problem(name, graphics, names, checksum)
                if problem is not None:
                    producer_pending.append(problem)
            try:
                notice = copyrights[checksum].decode("utf-8")
            except UnicodeDecodeError:
                producer_pending.append(
                    f"{title}: catalogue review needed for non-UTF-8 notice {checksum}"
                )
                continue
            title += f" · {'; '.join(named)}" if named else ""
            notices.append({"title": title, "text": notice})
        elif named:
            notices.append({"title": title, "text": "; ".join(named)})
    for name, arch in sorted(missing_packages):
        label = f"{name} ({arch})" if arch else name
        problems.append(f"{label}: missing licence row in {INVENTORY}")
    for name in sorted(set(versions) - seen_direct):
        message = f"{name}: missing licence row in {INVENTORY}"
        if name in GRAPHICS_ROWS or (has_legacy_installer_notice and name == INSTALLER_ROW):
            producer_pending.append(message)
        else:
            problems.append(message)
    # An image inventory has individual package holders and terms. The
    # aggregate project has no single holder.
    texts = sorted(notices, key=lambda notice: notice["title"])
    if schema >= image_release.NO_INSTALLER_SCHEMA:
        texts.insert(0, {"text": CLIENT_DOWNLOAD_NOTICE})
    project = ack.project_entry(
        id=IMAGE_PROJECT,
        group="system",
        name="Deckarium system image",
        copyright="",
        license="Package licences",
        spdx="NOASSERTION",
        texts=texts,
    )
    return ImageInventory(project, digest, problems, producer_pending)


def accepted_inventory(repo: Path, directory: Path | None) -> ImageInventory:
    values = image_release.read_acceptance(repo / image_release.DESCRIPTOR)
    if values is None:
        raise ack.Problem("no Deckarium image release is accepted")
    directory = directory or repo / INSTALLED / values[image_release.PREFIX + "DIRECTORY_NAME"]
    manifest = image_release.load_manifest(directory)
    image_release.verify_acceptance(manifest, values, manifest.sha256)
    return read_inventory(repo, manifest, directory)


def boot_base_inventory(repo: Path) -> tuple[list[dict], str | None]:
    """The boot ramdisk's entries, or why no inventory is bound to the accepted base."""
    inventory = repo / BOOT_BASE_INVENTORY
    if not inventory.is_file():
        return [], BOOT_BASE_PENDING
    lines = [
        line
        for line in inventory.read_text(encoding="utf-8").splitlines()
        if not line.startswith("#")
    ]
    try:
        accepted = verify_base.read_descriptor(repo / BOOT_BASE_DESCRIPTOR)["SHA256"]
    except verify_base.VerificationError as error:
        raise ack.Problem(str(error)) from error
    # A new base needs its own inventory, so one that names another base covers nothing.
    if not lines or lines[0] != f"boot-base-sha256\t{accepted}":
        return [], BOOT_BASE_PENDING
    table = tsv_rows("\n".join(lines[1:]).encode("utf-8"), BOOT_BASE_INVENTORY, 5, LICENCE_HEADER)
    rows = {row[0]: row[1:] for row in table}
    if len(rows) != len(table) or rows.keys() != BOOT_BASE_PROJECTS.keys():
        raise ack.Problem(
            f"{BOOT_BASE_INVENTORY}: expected one row for each of {', '.join(BOOT_BASE_PROJECTS)}"
        )
    directory = repo / BOOT_BASE_LICENCES
    if {path.name for path in directory.glob("*.txt")} != {f"{name}.txt" for name in rows}:
        raise ack.Problem(
            f"{BOOT_BASE_LICENCES}: the notice files differ from the inventory's rows"
        )
    licences, exceptions = licence_names(repo, schema4=True)
    projects = []
    for package, (name, holders, terms, group) in BOOT_BASE_PROJECTS.items():
        version, architecture, named, checksum = rows[package]
        tokens = [token.strip() for token in named.split(";")]
        if architecture != "x86_64":
            raise ack.Problem(f"{BOOT_BASE_INVENTORY}: {package} is not an x86_64 row")
        if not all(named_licence(token, licences, exceptions) for token in tokens):
            raise ack.Problem(f"{BOOT_BASE_INVENTORY}: {package}: unnamed licence in {named!r}")
        data = (directory / f"{package}.txt").read_bytes()
        if hashlib.sha256(data).hexdigest() != checksum:
            raise ack.Problem(
                f"{BOOT_BASE_LICENCES}/{package}.txt differs from its inventory digest"
            )
        projects.append(
            ack.project_entry(
                id=f"ramdisk-{package}",
                group=group,
                name=name,
                copyright=holders,
                license=terms,
                spdx=" AND ".join(token for token in tokens if token != "public-domain"),
                texts=[
                    {
                        "title": f"{name} {version} · {'; '.join(tokens)}",
                        "text": data.decode("utf-8"),
                    }
                ],
            )
        )
    return projects, None


def host_notice_digest(document: dict) -> str:
    """Identity of the rendered host entries, including their visibility and shared texts."""
    payload = {key: document[key] for key in ("schema", "groups", "licenses")}
    payload["projects"] = [
        project
        for project in document["projects"]
        if project["id"] != IMAGE_PROJECT and project["id"] not in BOOT_BASE_IDS
    ]
    payload[ack.GENERATED_FROM] = {
        key: value for key, value in document[ack.GENERATED_FROM].items() if key != IMAGE_DIGEST
    }
    return hashlib.sha256(
        json.dumps(payload, sort_keys=True, ensure_ascii=False).encode("utf-8")
    ).hexdigest()


def generated_from(repo: Path, digest: str) -> dict:
    # Bind the shared pins in the original manifest format without tying
    # Deckarium's provenance to Andarium-only sources.
    pins = json.dumps(ack.source_manifest(repo), indent=2, sort_keys=True) + "\n"
    return {
        IMAGE_DIGEST: digest,
        RUNTIME_DIGESTS: x86_notice_digests(repo),
        LLVM_DIGEST: ack.llvm_archive(repo)[1],
        SOURCE_DIGEST: hashlib.sha256(pins.encode("utf-8")).hexdigest(),
        GENERATOR_DIGEST: ack.generator_digest(repo),
        BOOT_BASE_DIGEST: image_release.sha256_file(repo / BOOT_BASE_DESCRIPTOR),
    }


def check_document(repo: Path, document: dict, image: dict, digest: str) -> list[str]:
    frameworks, components = component_contracts(repo)
    projects = document["projects"]
    image_entries = [project for project in projects if project["id"] == IMAGE_PROJECT]
    problems = ack.check_document(
        document,
        frameworks,
        components,
        {},
        digest_key=IMAGE_DIGEST,
        digest_source=f"the accepted image's {INVENTORY}",
        inventory_project=IMAGE_PROJECT,
    )
    shared = document["licenses"]
    for project in projects:
        if project["id"] == IMAGE_PROJECT:
            continue
        texts = [notice["text"] for notice in project["texts"]]
        texts += [shared[name]["text"] for name in project["licenses"] if name in shared]
        terms = (
            line
            for text in texts
            for line in text.splitlines()
            if "SPDX-License-Identifier:" not in line
            and not line.lstrip(" /*#>\t").lower().startswith("copyright")
        )
        if not any(
            re.search(r"\b(permission|redistribut\w*|warranty|disclaimer)\b", line, re.I)
            for line in terms
        ):
            problems.append(
                f"{project['id']}: identifiers and attributions require applicable licence terms"
            )
    if image_entries != [image]:
        problems.append(
            f"{IMAGE_PROJECT}: expected exactly the notices from the accepted {INVENTORY}"
        )
    if [p for p in projects if p["id"] in BOOT_BASE_IDS] != boot_base_inventory(repo)[0]:
        problems.append(
            f"the boot ramdisk: expected exactly the notices from {BOOT_BASE_INVENTORY}"
        )
    if document.get(ack.GENERATED_FROM) != generated_from(repo, digest):
        problems.append(
            "the acknowledgements were generated from different image or runtime inputs"
        )
    if host_notice_digest(document) != (repo / HOST_DIGEST).read_text(encoding="ascii").strip():
        problems.append("the rendered host notices differ from the verified host notice digest")
    return problems


def generate(
    repo: Path,
    texts: ack.Texts,
    image: dict,
    digest: str,
    prefixes: dict[str, Path],
    archive: Path | None,
) -> dict:
    frameworks, _ = component_contracts(repo)
    kernels = sorted(name for name in frameworks if re.fullmatch(r"KRuntime_X86_64_[\d_]+4K", name))
    if len(kernels) != 1:
        raise ack.Problem("the Deckarium project must reference one x86-64 kernel runtime")
    llvm, blake3 = ack.llvm_notices(repo, archive)
    host = ack.host_projects(texts, blake3)
    next(project for project in host if project["id"] == "mesa")["frameworks"].append(
        SIMULATOR_FRAMEWORK
    )
    provenance = generated_from(repo, digest)
    table = [
        ack.linux_project(kernels[0]),
        image,
        *boot_base_inventory(repo)[0],
        *host,
        llvm,
        *x86_projects(provenance[RUNTIME_DIGESTS], prefixes),
    ]
    return ack.build_document(table, ack.runtime_licenses(texts), provenance)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--verify", action="store_true", help="check all inputs and compare generated bytes"
    )
    mode.add_argument(
        "--verify-resource",
        action="store_true",
        help="compare generated bytes while inputs are pending",
    )
    mode.add_argument(
        "--print-host-digest",
        action="store_true",
        help="print the digest from verified host sources",
    )
    mode.add_argument(
        "--coverage", action="store_true", help="check archive readiness without source trees"
    )
    mode.add_argument(
        "--check-image", action="store_true", help="check just the accepted image inventory"
    )
    parser.add_argument("--image-release", type=Path, help="accepted image directory")
    parser.add_argument(
        "--source-root",
        type=Path,
        default=Path(os.environ.get("UML_DEPENDENCY_SOURCE_ROOT", ROOT / "external/sources")),
    )
    parser.add_argument("--kernel-source", type=Path)
    parser.add_argument(
        "--device-prefix", type=Path, default=ROOT / ".build/dependencies/ios-device-arm64/x86"
    )
    parser.add_argument(
        "--simulator-prefix",
        type=Path,
        default=ROOT / ".build/dependencies/ios-simulator-arm64/x86",
    )
    parser.add_argument("--llvm-archive", type=Path)
    parser.add_argument("--resource", type=Path, default=ROOT / RESOURCE, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        image = accepted_inventory(ROOT, args.image_release)
        incomplete = [*image.problems, *image.producer_pending]
        for line in incomplete:
            print(f"deckarium_acknowledgements.py: {line}", file=sys.stderr)
        if args.check_image:
            return int(bool(incomplete))
        if args.coverage:
            document = json.loads(args.resource.read_bytes())
        else:
            pins = ack.source_manifest(ROOT)
            texts = ack.Texts(
                args.source_root, args.kernel_source or ack.kernel_source_from(ROOT), pins
            )
            prefixes = {"ios": args.device_prefix, "ios-simulator": args.simulator_prefix}
            document = generate(
                ROOT, texts, image.project, image.digest, prefixes, args.llvm_archive
            )
        if args.print_host_digest:
            print(host_notice_digest(document))
            return 0
        boot_pending = boot_base_inventory(ROOT)[1]
        if boot_pending:
            print(f"deckarium_acknowledgements.py: {boot_pending}", file=sys.stderr)
        problems = check_document(ROOT, document, image.project, image.digest)
        release_blocked = bool(incomplete or boot_pending)
        for line in problems:
            print(f"deckarium_acknowledgements.py: {line}", file=sys.stderr)
        if problems:
            return 1
        if args.coverage:
            return int(release_blocked)
        rendered = ack.render(document).encode("utf-8")
        if args.verify or args.verify_resource:
            if args.resource.read_bytes() != rendered:
                print("deckarium_acknowledgements.py: resource is out of date", file=sys.stderr)
                return 1
            print("Deckarium acknowledgements match the bytes generated from the accepted inputs")
            return int(args.verify and release_blocked)
        args.resource.write_bytes(rendered)
        print(
            f"Generated {len(document['projects'])} projects and {len(image.project['texts'])} image inventory notices"
            f" ({len(incomplete)} pending image licence rows)"
        )
    except (
        ack.Problem,
        OSError,
        ValueError,
        TypeError,
        KeyError,
        AttributeError,
        SystemExit,
        tarfile.TarError,
    ) as error:
        print(f"deckarium_acknowledgements.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
