#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate and check the acknowledgements Andarium shows in Info.

The application's Acknowledgements list is the resource
`Andarium/Andarium/Shared/Acknowledgements.json`. This script is its generator:
the table below names each project the application carries, its copyright
holders and its license, and takes every license text from a verified source
checkout (`dependencies/prepare.sh`), the kernel source or, for Skia, the copy
in tools/graphics-recording, never from the network. Do not edit the resource
by hand.

    acknowledgements.py             rewrite the resource from the sources
    acknowledgements.py --verify    fail if the resource or rendered digests differ
        both take the AOT artifact (--aot-artifact), whose notices fill
        "Translated system libraries"; without the option they read the
        accepted artifact installed below .build/android/aot
    acknowledgements.py --coverage  check framework and prefix coverage and the
                                    rendered digests without source checkouts

Translated system libraries: the application carries machine code translated
from the libraries of the Android image (UmlArm64Aot.framework). The notices
of those libraries are the artifact's own `licences.json` (tools/aot), whose
digest `artifact.json` records, so the generator verifies the artifact, takes
each distinct notice once and lists them as the texts of one project that is
shown only on the page of Android Open Source Project and only when the
application embeds the framework (`parent`, `requires_framework`). The
paragraph above the row is the application's own text. The resource records
that digest as `generated_from.aot_licences_sha256`, so the archive check
(scripts/check-embedded-artifacts.py --acknowledgements) refuses a list made
from the notices of another artifact than the accepted one, and says to run
this script again.

Magisk and BusyBox: the Android release may carry Magisk's files (root) and,
with them, BusyBox. Their projects are shown only where the release carries
root (`requires_root`, which the application answers from the release it
carries). Magisk's license text is the GPL-3.0 and is taken from two upstream
projects' own copies, which must agree byte for byte (GPL3_COPIES); BusyBox's
is the GPL-2.0 text shared with the
kernel. Each page says where the source of both is available: the Magisk
project, at the tag of the version the release carries (MAGISK_VERSION).

Coverage is measured against what the application embeds: the frameworks in
Andarium/Andarium.xcodeproj and the components of the iOS device prefixes'
contracts under dependencies/platforms. A project lists the frameworks and
components it covers; a project that covers none (the system) lists none. A
framework that only the Simulator embeds is covered by the project that
SIMULATOR_ONLY_FRAMEWORKS names for it. Notices can require a framework.

Notice text is copied verbatim from authenticated license files, source
headers, or accepted artifact records. Project labels are separate from
those texts.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import ast
import hashlib
import json
import os
import re
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHARED_GENERATOR = "Andarium/scripts/acknowledgements.py"
SOURCE_DIGESTS = "scripts/acknowledgements-source-digests.json"
sys.path.insert(0, str(ROOT / "tools/aot"))
import release_artifact  # noqa: E402

RESOURCE = ROOT / "Andarium/Andarium/Shared/Acknowledgements.json"
RENDERED_DIGESTS = ROOT / "Andarium/scripts/acknowledgements-rendered-digests.json"
LLVM_ARCHIVES = "dependencies/llvm/archives.tsv"
SIMULATOR_FRAMEWORK = "Lavapipe"
PROJECT_FILE = ROOT / "Andarium/Andarium.xcodeproj/project.xcproj"
PLATFORMS = ROOT / "dependencies/platforms"
# The iOS device prefixes whose libraries the application's runtime links.
DEVICE_CONTRACTS = (
    "ios-device-gpu-vulkan-arm64.tsv",
    "ios-device-network-arm64.tsv",
)
SCHEMA = 1
# What the resource records of the release it was generated from: the SHA-256
# of the AOT artifact's licences.json. scripts/check-embedded-artifacts.py
# reads the same key.
GENERATED_FROM = "generated_from"
AOT_LICENCES_KEY = "aot_licences_sha256"
AOT_FRAMEWORK = "UmlArm64Aot"
TRANSLATED_ID = "aot-libraries"
ACCEPTED_RELEASE = "android/lineage-24/metadata/accepted-release.env"
INSTALLED_AOT = ".build/android/aot"
TITLE_LENGTH = 80

GROUPS = [
    {"id": "system", "title": "Operating system"},
    {"id": "graphics", "title": "Graphics"},
    {"id": "libraries", "title": "Libraries"},
]

# The version of Magisk that the Android release's root files carry, and the
# public place where the source of Magisk and of the BusyBox it includes is
# available at that version's tag.
MAGISK_VERSION = "v31.1"
MAGISK_SOURCE = "https://github.com/topjohnwu/Magisk"
MAGISK_SOURCE_NOTICE = (
    f"The source code of Magisk and of the BusyBox it includes, in the version Andarium carries "
    f"({MAGISK_VERSION}), is available from the Magisk project at {MAGISK_SOURCE}, at the tag "
    f"{MAGISK_VERSION}."
)

# Two upstream projects' own copies of the GPL-3.0 text: (source, path). They
# must agree byte for byte.
GPL3_COPIES = (("gawk", "COPYING"), ("libiconv", "COPYING"))

# The graphics programs the application prepares ahead of Android were recorded
# from what Skia, inside Android, generates. The revision is the one
# android/lineage-24/metadata/base-manifest.xml pins for external/skia, and the
# licence is that revision's own.
SKIA_REVISION = "508606366e71a3daa933a4e08bc49b84e387ec18"
SKIA_LICENSE = "tools/graphics-recording/skia-LICENSE.txt"

MESA_HOLDERS = (
    "Intel Corporation, Google LLC, LunarG, Inc., Collabora Ltd., Valve Corporation, "
    "Red Hat, Inc., VMware, Inc., Advanced Micro Devices, Inc. and other Mesa contributors"
)


class Problem(Exception):
    pass


# --- text sources -----------------------------------------------------------


def source_manifest(repo: Path, *, andarium: bool = False) -> dict:
    pins = json.loads((repo / SOURCE_DIGESTS).read_bytes())
    extra = pins.pop("andarium", {})
    return pins | extra if andarium else pins


def generator_digest(repo: Path) -> str:
    return hashlib.sha256((repo / SHARED_GENERATOR).read_bytes()).hexdigest()


class Texts:
    """Reads license files from the verified source checkouts."""

    def __init__(self, source_root: Path, kernel_source: Path | None,
                 manifest: dict, repository: Path = ROOT) -> None:
        self.source_root = source_root
        self.kernel_source = kernel_source
        self.repository = repository
        self.host_notices = manifest.get("host_notices", {})
        self.digests = manifest | {
            f"{source}/{relative}": entry["sha256"]
            for source, entries in self.host_notices.items()
            for relative, entry in entries.items()
        }

    def raw(self, source: str, relative: str) -> bytes:
        content = self.path(source, relative).read_bytes()
        name = f"{source}/{relative}"
        if hashlib.sha256(content).hexdigest() != self.digests.get(name):
            raise Problem(f"{name} does not match its pinned notice digest")
        return content

    def path(self, source: str, relative: str) -> Path:
        if source == "linux":
            if self.kernel_source is None:
                raise Problem("the kernel source is not configured (--kernel-source)")
            base = self.kernel_source
        elif source == "repository":
            base = self.repository
        else:
            base = self.source_root / source
        path = base / relative
        if not path.is_file():
            raise Problem(f"{path} is missing; run dependencies/prepare.sh or pass --source-root")
        return path

    def read(self, source: str, relative: str) -> str:
        return self.raw(source, relative).decode("utf-8")

    def notices(self, source: str) -> list[dict[str, str]]:
        # The catalogue gives exact byte ranges in full, authenticated files.
        # Some source notices are comments inside code generators.
        notices = []
        seen = set()
        for relative, entry in self.host_notices.get(source, {}).items():
            content = self.raw(source, relative)
            for span in entry.get("spans", [entry]):
                text = notice_span(content, span["bytes"], f"{source}/{relative}")
                if span.get("format") == "glapi":
                    text = self.glapi_notice(text)
                elif span.get("format") == "c-strings":
                    literals = re.findall(r'"(?:[^"\\]|\\.)*"', text)
                    text = leading_comment("".join(ast.literal_eval(literal) for literal in literals))
                elif span.get("format") == "json-lines":
                    text = "\n".join(json.loads(text))
                elif "format" in span:
                    raise Problem(f"{source}/{relative}: unknown notice format {span['format']!r}")
                if text in seen:
                    raise Problem(f"{source}/{relative}: duplicate notice text")
                seen.add(text)
                notice = {"text": text}
                if "requires_framework" in span:
                    notice["requires_framework"] = span["requires_framework"]
                notices.append(notice)
        return notices

    def glapi_notice(self, arguments: str) -> str:
        # Use the pinned generator's own literal arguments and reproduce
        # gl_XML.py's printHeader without running any dependency code.
        directory = "src/mesa/glapi/glapi/gen"
        templates = self.read("mesa", f"{directory}/license.py")
        self.raw("mesa", f"{directory}/gl_XML.py")
        _, _, quoted = templates.partition('bsd_license_template = """')
        template, end, _ = quoted.partition('"""')
        if not end:
            raise Problem("Mesa GLAPI license template is missing")
        text = template % ast.literal_eval(arguments)
        return "/*\n" + (" * " + text.replace("\n", "\n * ")).replace(" \n", "\n") + "\n */"

    def agreeing(self, copies: tuple[tuple[str, str], ...]) -> str:
        first, *others = (self.raw(source, relative) for source, relative in copies)
        if any(copy != first for copy in others):
            names = ", ".join(f"{source}/{relative}" for source, relative in copies)
            raise Problem(f"the copies of one license text differ: {names}")
        return first.decode("utf-8")


def leading_comment(text: str) -> str:
    # Copy through the closing delimiter, leaving the source code out.
    before, end, _ = text.partition("*/")
    if not end or not before.lstrip().startswith("/*"):
        raise Problem("source has no leading notice comment")
    return before + end


def notice_span(content: bytes, offsets: list[int], name: str) -> str:
    start, end = offsets
    if not 0 <= start < end <= len(content):
        raise Problem(f"{name}: invalid notice byte range")
    return content[start:end].decode("utf-8")


def graphics_notices(texts: Texts) -> dict[str, list[dict]]:
    mesa = texts.read("mesa", "docs/license.rst")
    core = leading_comment(texts.read("mesa", "src/mesa/main/context.c"))
    venus = leading_comment(texts.read("venus-protocol", "templates/common.h"))
    xml = texts.read("venus-protocol", "xmls/VK_MESA_venus_protocol.xml")
    # The registry stores the notice as the contents of an XML element.
    _, start, section = xml.partition("<comment>")
    notice, end, _ = section.partition("</comment>")
    if not start or not end:
        raise Problem("Venus protocol registry has no notice comment")
    return {"mesa": [{"text": mesa}, {"text": core}],
            "venus-protocol": [{"text": venus}, {"text": notice}]}


# --- translated system libraries ---------------------------------------------


def aot_artifact_directory(root: Path, named: Path | None) -> Path:
    """The artifact whose notices the resource carries: the one named, else the
    accepted one installed below .build/android/aot."""
    if named is not None:
        return named
    descriptor = root / release_artifact.ACCEPTED_DESCRIPTOR
    release = root / ACCEPTED_RELEASE
    if descriptor.is_file() and release.is_file():
        for line in release.read_text(encoding="utf-8").splitlines():
            match = re.fullmatch(r"LINEAGE24_ACCEPTED_DIRECTORY_NAME='([^']+)'", line)
            if match:
                installed = root / INSTALLED_AOT / match.group(1)
                if installed.is_dir():
                    return installed
                raise Problem(f"the accepted AOT artifact is not installed at {installed}; pass --aot-artifact")
    raise Problem("no AOT artifact is accepted or installed; pass --aot-artifact")


def notice_title(text: str) -> str:
    """The first line that says something, to head one notice among thirty."""
    for line in text.replace("\r\n", "\n").replace("\r", "\n").split("\n"):
        words = " ".join(line.split())
        if re.search(r"[A-Za-z0-9]", words):
            return words if len(words) <= TITLE_LENGTH else words[: TITLE_LENGTH - 1].rstrip() + "\u2026"
    raise Problem("a translated library's notice has no text")


def notices_of(licences: dict) -> list[dict[str, str]]:
    """The distinct notices the libraries of a licences.json state, each once,
    in a fixed order. A notice appears under the identifier the image's NOTICE
    gives it; where one identifier has texts that differ only in white space
    (a partition's NOTICE and an APEX's), the first in sorted order stands."""
    texts: dict[str, set[str]] = {}
    try:
        for library in licences["libraries"]:
            for notice in library["notices"]:
                texts.setdefault(notice["id"], set()).add(notice["text"])
    except (KeyError, TypeError) as error:
        raise Problem(f"licences.json does not list the notices of its libraries: {error!r}") from error
    if not texts:
        raise Problem("licences.json states no notice")
    notices = []
    for identifier, variants in texts.items():
        text = sorted(variants)[0]
        notices.append({"title": notice_title(text), "text": text, "id": identifier})
    notices.sort(key=lambda notice: (notice["title"].lower(), notice["id"]))
    return [{"title": notice["title"], "text": notice["text"]} for notice in notices]


def translated_notices(artifact: Path) -> tuple[list[dict[str, str]], str]:
    """The notices the artifact's libraries state, and the SHA-256 of the
    licences.json they were read from (the one artifact.json records, which
    the verification has checked)."""
    try:
        release_artifact.verify(artifact, repo=ROOT, generator=False)
        licences = json.loads((artifact / "licences.json").read_text(encoding="utf-8"))
    except (release_artifact.ArtifactError, OSError, ValueError) as error:
        raise Problem(f"{artifact} is not an AOT artifact: {error}") from error
    try:
        notices = notices_of(licences)
    except Problem as error:
        raise Problem(f"{artifact}: {error}") from error
    return notices, release_artifact.sha256_file(artifact / "licences.json")


def project_entry(**fields) -> dict:
    """A project of the table, with every list it may carry."""
    base = {"frameworks": [], "components": [], "licenses": [], "texts": []}
    base.update(fields)
    return base


def llvm_archive(repo: Path) -> tuple[str, str]:
    rows = (repo / LLVM_ARCHIVES).read_text(encoding="utf-8").splitlines()
    [(name, _, digest)] = [row.split("\t") for row in rows
                           if row and not row.startswith(("#", "name\t"))]
    return name, digest


def llvm_notices(repo: Path, archive: Path | None) -> tuple[dict, str]:
    name, digest = llvm_archive(repo)
    path = archive or repo / ".build/dependency-cache/archives" / f"{digest}-{name}"
    if release_artifact.sha256_file(path) != digest:
        raise Problem("LLVM archive differs from the Simulator graphics dependency pin")
    # LLVM and Mesa both vendor BLAKE3 1.8.2. Only LLVM's copy retains
    # the upstream C implementation's license file.
    blake3_path = "lib/Support/BLAKE3/LICENSE"
    catalog = source_manifest(repo).get("host_notices", {}).get("llvm", {})
    files = llvm_archive_notices(path, name, {"LICENSE.TXT", blake3_path, *catalog})
    texts = [{"text": files["LICENSE.TXT"].decode("utf-8")}]
    for relative, entry in catalog.items():
        content = files[relative]
        if hashlib.sha256(content).hexdigest() != entry["sha256"]:
            raise Problem(f"llvm/{relative} does not match its pinned notice digest")
        texts.append({"text": notice_span(content, entry["bytes"], f"llvm/{relative}")})
    project = project_entry(
        id="llvm", group="graphics", name="LLVM", copyright="LLVM contributors",
        license="Apache License 2.0 with LLVM exceptions", spdx="Apache-2.0 WITH LLVM-exception",
        requires_framework=SIMULATOR_FRAMEWORK, texts=texts,
    )
    return project, files[blake3_path].decode("utf-8")


def llvm_archive_notices(path: Path, name: str, wanted: set[str]) -> dict[str, bytes]:
    prefix = f"{name.removesuffix('.tar.xz')}/llvm/"
    files = {}
    with tarfile.open(path, "r|xz") as archive:
        for member in archive:
            if not member.name.startswith(prefix) or not member.isfile():
                continue
            relative = member.name.removeprefix(prefix)
            if relative in wanted:
                with archive.extractfile(member) as contents:
                    files[relative] = contents.read()
                if wanted == files.keys():
                    return files
    raise Problem(f"LLVM archive is missing notice sources {sorted(wanted - files.keys())}")


def translated_project(notices: list[dict[str, str]]) -> dict:
    """The project that lists the notices of the translated libraries, shown
    under the Android Open Source Project where UmlArm64Aot is embedded.
    scripts/check-embedded-artifacts.py derives the entry it expects from the
    accepted artifact through this function."""
    return project_entry(
        id=TRANSLATED_ID,
        group="system",
        parent="android",
        requires_framework=AOT_FRAMEWORK,
        name="Translated system libraries",
        copyright="The Android Open Source Project and the authors of the libraries it includes",
        license="Apache License 2.0, BSD, MIT, zlib and other licenses",
        spdx="NOASSERTION",
        texts=notices,
    )


# --- the table --------------------------------------------------------------


def runtime_licenses(texts: Texts) -> dict[str, dict[str, str]]:
    def notice(title: str, source: str, relative: str, *, after: str | None = None) -> dict:
        text = texts.read(source, relative)
        if after is not None:
            _, marker, text = text.partition(after)
            if not marker:
                raise Problem(f"{source}/{relative} has no {after!r} marker")
            text = text.removeprefix("\n")
        return {"title": title, "text": text}

    # Venus carries its own attributions. Copy the terms beneath the MIT
    # template's holder line, without filling it in or publishing it.
    _, grant, terms = texts.read("mesa", "licenses/MIT").partition("Permission is hereby granted")
    if not grant:
        raise Problem("the pinned MIT licence has no permission grant")
    return {
        "apache-2.0": notice(
            "Apache License, Version 2.0", "vulkan-headers", "LICENSES/Apache-2.0.txt"
        ),
        "gpl-2.0": notice(
            "GNU General Public License, Version 2",
            "linux", "LICENSES/preferred/GPL-2.0", after="License-Text:",
        ),
        "linux-syscall-note": notice(
            "Linux Kernel Syscall Exception",
            "linux", "LICENSES/exceptions/Linux-syscall-note", after="License-Text:",
        ),
        "lgpl-2.1": notice(
            "GNU Lesser General Public License, Version 2.1",
            "glib-ios", "LICENSES/LGPL-2.1-or-later.txt",
        ),
        "mit": {"title": "MIT License", "text": grant + terms},
    }


def shared_licenses(texts: Texts) -> dict[str, dict[str, str]]:
    return runtime_licenses(texts) | {
        "gpl-3.0": {
            "title": "GNU General Public License, Version 3",
            "text": texts.agreeing(GPL3_COPIES),
        },
        "gvdb-lgpl-2.1": {
            "title": "GNU Lesser General Public License, Version 2.1",
            "text": texts.read("gvdb", "COPYING"),
        },
    }


def linux_project(framework: str) -> dict:
    return project_entry(
        id="linux",
        group="system",
        name="Linux",
        copyright="Linus Torvalds and the Linux kernel contributors",
        license="GPL v2 with Linux syscall exception",
        spdx="GPL-2.0-only WITH Linux-syscall-note",
        frameworks=[framework],
        licenses=["linux-syscall-note", "gpl-2.0"],
    )


def skia_project(texts: Texts) -> dict:
    return project_entry(
        id="skia",
        group="graphics",
        name="Skia",
        copyright="2011 Google Inc.",
        license="BSD 3-Clause License",
        spdx="BSD-3-Clause",
        texts=[
            {"title": "Revision", "text": SKIA_REVISION},
            {"text": texts.read("repository", SKIA_LICENSE)},
        ],
    )


def projects(texts: Texts, notices: list[dict[str, str]], llvm: dict, blake3: str) -> list[dict]:
    return [
        project_entry(
            id="android",
            group="system",
            name="Android Open Source Project",
            copyright="The Android Open Source Project",
            license="Apache License 2.0",
            spdx="Apache-2.0",
            frameworks=["UmlArm64Aot"],
            licenses=["apache-2.0"],
        ),
        translated_project(notices),
        project_entry(
            id="lineageos",
            group="system",
            name="LineageOS",
            copyright="The LineageOS Project",
            license="Apache License 2.0",
            spdx="Apache-2.0",
            licenses=["apache-2.0"],
        ),
        linux_project("KRuntime_Android_6_18_4K"),
        project_entry(
            id="magisk",
            group="system",
            name="Magisk",
            copyright="The Magisk contributors",
            license="GNU GPL v3 or later",
            spdx="GPL-3.0-or-later",
            requires_root=True,
            licenses=["gpl-3.0"],
            texts=[{"title": "Source code", "text": MAGISK_SOURCE_NOTICE}],
        ),
        project_entry(
            id="busybox",
            group="system",
            name="BusyBox",
            copyright="The BusyBox contributors",
            license="GNU GPL v2",
            spdx="GPL-2.0-only",
            requires_root=True,
            licenses=["gpl-2.0"],
            texts=[{"title": "Source code", "text": MAGISK_SOURCE_NOTICE}],
        ),
        *host_projects(texts, blake3, mesa_holders=MESA_HOLDERS, gvdb_license="gvdb-lgpl-2.1"),
        skia_project(texts),
        llvm,
    ]


def host_projects(texts: Texts, blake3: str, *, mesa_holders: str = "Mesa contributors",
                  gvdb_license: str = "lgpl-2.1") -> list[dict]:
    def own(title: str | None, source: str, relative: str) -> dict[str, str]:
        text = texts.read(source, relative)
        return {"title": title, "text": text} if title else {"text": text}

    graphics = graphics_notices(texts)
    return [
        project_entry(
            id="mesa",
            group="graphics",
            name="Mesa",
            copyright=mesa_holders,
            license="MIT License",
            spdx="MIT",
            frameworks=["MesaEGL", "MesaGallium", "KosmicKrisp"],
            components=["mesa"],
            texts=[*graphics["mesa"], *texts.notices("mesa"), {"text": blake3}],
        ),
        project_entry(
            id="virglrenderer",
            group="graphics",
            name="virglrenderer",
            copyright="Red Hat, Inc., Google LLC, VMware, Inc., Collabora Ltd., Intel Corporation and other virglrenderer contributors",
            license="MIT License",
            spdx="MIT",
            components=["virglrenderer"],
            texts=[own(None, "virglrenderer", "COPYING"), *texts.notices("virglrenderer")],
        ),
        project_entry(
            id="libepoxy",
            group="graphics",
            name="libepoxy",
            copyright="2013-2014 Intel Corporation; 2013 The Khronos Group Inc.",
            license="MIT License",
            spdx="MIT",
            components=["libepoxy"],
            texts=[own(None, "libepoxy", "COPYING")],
        ),
        project_entry(
            id="vulkan-headers",
            group="graphics",
            name="Vulkan Headers",
            copyright="2015-2026 The Khronos Group Inc.",
            license="Apache License 2.0 or MIT License",
            spdx="Apache-2.0 OR MIT",
            components=["vulkan-headers"],
            licenses=["apache-2.0"],
            texts=[own("MIT License", "vulkan-headers", "LICENSES/MIT.txt")],
        ),
        project_entry(
            id="venus-protocol",
            group="graphics",
            name="Venus Protocol",
            copyright="Google LLC",
            license="MIT License",
            spdx="MIT",
            components=["venus-protocol"],
            licenses=["mit"],
            texts=graphics["venus-protocol"],
        ),
        project_entry(
            id="glib",
            group="libraries",
            name="GLib",
            copyright="Peter Mattis, Spencer Kimball, Josh MacDonald, Red Hat, Inc. and other GLib contributors",
            license="GNU LGPL v2.1 or later",
            spdx="LGPL-2.1-or-later",
            components=["glib-ios"],
            licenses=["lgpl-2.1"],
        ),
        project_entry(
            id="gvdb",
            group="libraries",
            name="GVDB",
            copyright="2010 Codethink Limited",
            license="GNU LGPL v2.1 or later",
            spdx="LGPL-2.1-or-later",
            components=["gvdb"],
            licenses=[gvdb_license],
        ),
        project_entry(
            id="pcre2",
            group="libraries",
            name="PCRE2",
            copyright="1997-2007 University of Cambridge; 2007-2024 Philip Hazel; 2009-2024 Zoltan Herczeg",
            license="BSD 3-Clause License with PCRE2 exception",
            spdx="BSD-3-Clause WITH PCRE2-exception",
            components=["pcre2"],
            texts=[own(None, "pcre2", "LICENCE.md")],
        ),
        project_entry(
            id="libffi",
            group="libraries",
            name="libffi",
            copyright="1996-2026 Anthony Green, Red Hat, Inc. and others",
            license="MIT License",
            spdx="MIT",
            components=["libffi"],
            texts=[own(None, "libffi", "LICENSE")],
        ),
        project_entry(
            id="proxy-libintl",
            group="libraries",
            name="proxy-libintl",
            copyright="2008 Tor Lillqvist",
            license="GNU LGPL v2 or later",
            spdx="LGPL-2.0-or-later",
            components=["proxy-libintl"],
            texts=[own("GNU Library General Public License, Version 2", "proxy-libintl", "COPYING")],
        ),
        project_entry(
            id="libslirp",
            group="libraries",
            name="libslirp",
            copyright="1995, 1996 Danny Gasparovski and other contributors",
            license="BSD 3-Clause License",
            spdx="BSD-3-Clause",
            components=["libslirp"],
            texts=[
                own(None, "libslirp", "LICENSE"),
                own("Other copyright holders", "libslirp", "COPYRIGHT"),
                *texts.notices("libslirp"),
            ],
        ),
    ]


def build(texts: Texts, notices: list[dict[str, str]], licences_sha256: str, llvm: dict, blake3: str) -> dict:
    shared = shared_licenses(texts)
    table = projects(texts, notices, llvm, blake3)
    return build_document(table, shared, {AOT_LICENCES_KEY: licences_sha256})


def build_document(table: list[dict], shared: dict, generated_from: dict) -> dict:
    used = {name for project in table for name in project["licenses"]}
    if used != set(shared):
        raise Problem(f"shared licenses {sorted(set(shared) ^ used)} are unused or missing")
    return {
        "schema": SCHEMA,
        GENERATED_FROM: generated_from,
        "groups": GROUPS,
        "licenses": shared,
        "projects": table,
    }


def render(document: dict) -> str:
    return json.dumps(document, indent=1, ensure_ascii=False) + "\n"


def rendered_digests(document: dict) -> dict[str, str]:
    entries = {key: document[key] for key in ("schema", "groups", GENERATED_FROM)}
    entries.update((f"license {name}", text) for name, text in document["licenses"].items())
    entries.update((f"project {project['id']}", [position, project])
                   for position, project in enumerate(document["projects"]))
    return {
        name: hashlib.sha256(json.dumps(value, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()
        for name, value in entries.items()
    } | {
        "shared generator": generator_digest(ROOT),
        "sources": hashlib.sha256((ROOT / SOURCE_DIGESTS).read_bytes()).hexdigest(),
        "llvm archive": llvm_archive(ROOT)[1],
    }


def check_rendered(document: dict, expected: dict[str, str]) -> list[str]:
    actual = rendered_digests(document)
    return [f"{name}: rendered notice differs from the verified digest"
            for name in sorted(expected.keys() | actual.keys()) if actual.get(name) != expected.get(name)]


# --- coverage ---------------------------------------------------------------


def embedded_frameworks(project_file: Path = PROJECT_FILE) -> set[str]:
    """The xcframeworks the Andarium project embeds or links."""
    found = set(re.findall(r"/([A-Za-z0-9_]+)\.xcframework", project_file.read_text(encoding="utf-8")))
    return found


def device_components(
    platforms: Path = PLATFORMS, contracts: tuple[str, ...] = DEVICE_CONTRACTS
) -> set[str]:
    """The components the iOS device prefixes' contracts declare."""
    components: set[str] = set()
    for name in contracts:
        for line in (platforms / name).read_text(encoding="utf-8").splitlines():
            if line.startswith("components\t"):
                components.update(part for part in line.split("\t", 1)[1].split(",") if part)
    return components


# Frameworks that only the Simulator embeds, and the project that covers each.
SIMULATOR_ONLY_FRAMEWORKS = {SIMULATOR_FRAMEWORK: "mesa"}


def check_document(
    document: dict,
    frameworks: set[str],
    components: set[str],
    simulator_only: dict[str, str] = SIMULATOR_ONLY_FRAMEWORKS,
    *,
    digest_key: str = AOT_LICENCES_KEY,
    digest_source: str = "an AOT artifact's licences.json",
    inventory_project: str | None = None,
) -> list[str]:
    """Return what is wrong with `document` as the acknowledgements of the app."""
    problems: list[str] = []
    if document.get("schema") != SCHEMA:
        problems.append(f"schema is {document.get('schema')!r}, expected {SCHEMA}")
    generated = document.get(GENERATED_FROM)
    digest = generated.get(digest_key) if isinstance(generated, dict) else None
    if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
        problems.append(f"{GENERATED_FROM}.{digest_key} is not the SHA-256 of {digest_source}")
    groups = {group["id"] for group in document.get("groups", [])}
    licenses = document.get("licenses", {})
    seen: set[str] = set()
    covered_frameworks: set[str] = set()
    covered_components: set[str] = set()
    referenced: set[str] = set()
    for project in document.get("projects", []):
        name = project.get("id", "?")
        if name in seen:
            problems.append(f"{name}: duplicate id")
        seen.add(name)
        for field in ("name", "copyright", "license", "spdx", "group"):
            value = project.get(field)
            if not isinstance(value, str) or (not value.strip() and not (
                    name == inventory_project and field == "copyright")):
                problems.append(f"{name}: no {field}")
        if "requires_root" in project and project["requires_root"] is not True:
            problems.append(f"{name}: requires_root is {project['requires_root']!r}, expected true")
        if project.get("group") not in groups:
            problems.append(f"{name}: unknown group {project.get('group')!r}")
        body = [t for t in project.get("texts", []) if str(t.get("text", "")).strip()]
        refs = project.get("licenses", [])
        if not body and not refs:
            problems.append(f"{name}: no license text")
        for ref in refs:
            referenced.add(ref)
            if not str(licenses.get(ref, {}).get("text", "")).strip():
                problems.append(f"{name}: license text {ref!r} is missing")
        covered_frameworks.update(project.get("frameworks", []))
        covered_components.update(project.get("components", []))
    identifiers = {project.get("id") for project in document.get("projects", [])}
    for framework, covering in sorted(simulator_only.items()):
        if covering in identifiers:
            covered_frameworks.add(framework)
        else:
            problems.append(f"Simulator-only framework {framework}: {covering!r} is not a project")
    for project in document.get("projects", []):
        name = project.get("id", "?")
        parent = project.get("parent")
        if parent is not None and parent not in identifiers:
            problems.append(f"{name}: parent {parent!r} is not a project")
        requirements = {entry["requires_framework"] for entry in [project, *project.get("texts", [])]
                        if "requires_framework" in entry}
        for required in sorted(requirements):
            if required not in frameworks:
                problems.append(f"{name}: requires framework {required} that the application does not embed")
            if required not in covered_frameworks:
                problems.append(f"{name}: requires framework {required} that no project acknowledges")
    for ref in sorted(set(licenses) - referenced):
        problems.append(f"license text {ref!r} is not used by any project")
    for framework in sorted(frameworks - covered_frameworks):
        problems.append(f"embedded framework {framework} has no acknowledgement")
    for component in sorted(components - covered_components):
        problems.append(f"prefix library {component} has no acknowledgement")
    for framework in sorted(covered_frameworks - frameworks):
        problems.append(f"acknowledged framework {framework} is not embedded")
    for component in sorted(covered_components - components):
        problems.append(f"acknowledged library {component} is in no iOS device prefix")
    return problems


# --- command line -----------------------------------------------------------


def kernel_source_from(root: Path) -> Path | None:
    value = os.environ.get("UML_KERNEL_SOURCE_DIR")
    if value:
        return Path(value)
    configuration = root / "kernel/mainline-6.18/source-location.conf"
    if configuration.is_file():
        for line in configuration.read_text(encoding="utf-8").splitlines():
            if line.startswith("UML_KERNEL_SOURCE_DIR="):
                return Path(line.split("=", 1)[1].strip())
    return None


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--verify", "--verify-resource", action="store_true",
                      help="fail if the resource or its rendered digests differ from the sources")
    mode.add_argument("--coverage", action="store_true", help="fail if the app embeds something unacknowledged")
    parser.add_argument(
        "--source-root",
        type=Path,
        default=Path(os.environ.get("UML_DEPENDENCY_SOURCE_ROOT", ROOT / "external/sources")),
        help="prepared dependency sources (default: external/sources)",
    )
    parser.add_argument("--kernel-source", type=Path, help="Linux source (default: the configured replay)")
    parser.add_argument("--llvm-archive", type=Path, help="pinned LLVM source archive for Simulator graphics")
    parser.add_argument(
        "--aot-artifact",
        type=Path,
        help="the AOT artifact whose notices fill Translated system libraries (default: the accepted one installed)",
    )
    parser.add_argument("--resource", type=Path, default=RESOURCE, help=argparse.SUPPRESS)
    parser.add_argument("--rendered-digests", type=Path, default=RENDERED_DIGESTS, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        if args.coverage:
            document = json.loads(args.resource.read_text(encoding="utf-8"))
            problems = check_document(document, embedded_frameworks(), device_components())
            problems += check_rendered(document, json.loads(args.rendered_digests.read_bytes()))
            for problem in problems:
                print(f"acknowledgements.py: {problem}", file=sys.stderr)
            return 1 if problems else 0
        manifest = source_manifest(ROOT, andarium=True)
        texts = Texts(args.source_root, args.kernel_source or kernel_source_from(ROOT), manifest)
        notices, licences_sha256 = translated_notices(aot_artifact_directory(ROOT, args.aot_artifact))
        llvm, blake3 = llvm_notices(ROOT, args.llvm_archive)
        document = build(texts, notices, licences_sha256, llvm, blake3)
        problems = check_document(document, embedded_frameworks(), device_components())
        if problems:
            for problem in problems:
                print(f"acknowledgements.py: {problem}", file=sys.stderr)
            return 1
        rendered = render(document).encode("utf-8")
        digests = render(rendered_digests(document)).encode("utf-8")
        if args.verify:
            for path, want in ((args.resource, rendered), (args.rendered_digests, digests)):
                if not path.is_file() or path.read_bytes() != want:
                    print(f"acknowledgements.py: {path} is out of date; run the script", file=sys.stderr)
                    return 1
            print("Andarium acknowledgements and rendered digests match the bytes generated from the pinned inputs")
            return 0
        args.resource.write_bytes(rendered)
        args.rendered_digests.write_bytes(digests)
    except (Problem, OSError, ValueError, TypeError, KeyError, tarfile.TarError) as error:
        print(f"acknowledgements.py: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
