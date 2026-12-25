#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inventory the installed Deckarium notices and verify the graphics notice inputs."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
from collections import deque
from dataclasses import dataclass
import hashlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile

import omitted
import steam_inputs


# (receipt section, source pin, display name, source directory, notice path, identifier)
GRAPHICS = (
    ("mesa", "mesa", "mesa", "mesa", "docs/license.rst", "MIT"),
    ("vulkan_loader", "vulkan-loader", "vulkan-loader", "Vulkan-Loader", "LICENSE.txt", "Apache-2.0"),
)
# Where a component's notice file only describes its terms: the directory of its tree with their texts, which the
# notice then carries after it.
LICENCE_TEXTS = {"mesa": "licenses"}
SOURCE_PIECE = "== source file "
RUNTIME = "usr/share/uml-vulkan/guest-runtime.json"
# The record of the i386 runtime the image carries beside it; its notices are those of the x86-64 one.
RUNTIME_I386 = "usr/share/uml-vulkan/guest-runtime-i386.json"
IMAGE_NOTICE = "usr/share/doc/deckarium-image/copyright"
RELAY_NOTICE = "usr/share/doc/kernarium-gamepad/copyright"
LOCAL_NOTICE_SOURCES = {IMAGE_NOTICE: "LICENSE", RELAY_NOTICE: "LICENSES/Apache-2.0.txt"}
# Program outputs also use this list in the image audit.
LOCAL_COMPONENTS = {
    "deckarium-image-files": (None, IMAGE_NOTICE, "GPL-2.0-or-later"),
    "uml-va-v4l2": ("usr/lib/dri/uml_drv_video.so", IMAGE_NOTICE, "GPL-2.0-or-later"),
    "kernarium-gamepad": ("usr/local/libexec/kernarium-gamepad", RELAY_NOTICE, "Apache-2.0"),
}
# A program that earlier images carried and this one does not. A release that was built with it keeps
# verifying, with the row in its inventory, until no accepted release carries it.
LEGACY_COMPONENTS = frozenset({"kernarium-screen"})
DIRECT_COMPONENTS = {*LOCAL_COMPONENTS, *(name for _, _, name, *_ in GRAPHICS)}
PACKAGE_HEADER = "package\tversion\tarchitecture"
LICENCE_HEADER = PACKAGE_HEADER + "\tlicences\tnotice_sha256"
COPYRIGHTS = "inventory/copyrights.tar.gz"
CANDIDATE_MANIFEST = "common/candidate-manifest.json"
INSTALLER_ROW = "steam-client-installer"
DEP5 = re.compile(r"https?://(?:www\.)?debian\.org/doc/packaging-manuals/copyright-format/1\.0/?")
LICENCE_REF = re.compile(r"LicenseRef-[A-Za-z0-9][A-Za-z0-9.-]*")
PACMAN_LOCAL = "var/lib/pacman/local"
LICENCE_DIRECTORY = "usr/share/licenses"
SPDX_DIRECTORY = f"{LICENCE_DIRECTORY}/spdx"
DECLARED = "Declared licence: "
FILE_PIECE = "== package file "
SPDX_PIECE = "== SPDX text "
EXCEPTION_PIECE = "== SPDX exception text "
MAX_NOTICE_FILE = 1 << 20
# Keep the names emitted by the producer to reviewed, current SPDX identifiers.
# A package's declared licence that is not made of them (an alias such as GPL3,
# a deprecated identifier, `custom` and `LicenseRef-` terms) still has its
# original notice, and the release lists the package as pending until a
# reviewed identifier replaces the declaration.
CANONICAL_NAMES = frozenset("""
0BSD AFL-2.0 AFL-2.1 Apache-1.1 Apache-2.0 Artistic-1.0 Artistic-1.0-Perl Artistic-2.0
BSD-1-Clause BSD-2-Clause BSD-2-Clause-Darwin BSD-2-Clause-Patent BSD-3-Clause BSD-3-Clause-Attribution
BSD-3-Clause-Clear BSD-3-Clause-Modification BSD-4-Clause BSD-4-Clause-UC BSL-1.0 CC-BY-3.0 CC-BY-4.0
CC-BY-SA-3.0 CC-BY-SA-4.0 CC0-1.0 CDDL-1.0 curl FSFAP FSFULLR FTL GFDL-1.1-only GFDL-1.1-or-later
GFDL-1.2-only GFDL-1.2-or-later GFDL-1.3-only GFDL-1.3-or-later GPL-1.0-only
GPL-1.0-or-later GPL-2.0-only GPL-2.0-or-later GPL-3.0-only GPL-3.0-or-later HPND HPND-doc HPND-doc-sell
HPND-sell-variant ICU IJG ISC LGPL-2.0-only LGPL-2.0-or-later LGPL-2.1-only LGPL-2.1-or-later LGPL-3.0-only
LGPL-3.0-or-later libpng-2.0 libtiff MIT MIT-0 MIT-CMU MIT-open-group MPL-1.1 MPL-2.0 NAIST-2003 NTP OFL-1.1
OLDAP-2.8 OpenSSL PSF-2.0 SGI-B-2.0 SISSL Sleepycat SMLNJ TCL Unicode-DFS-2016 Unicode-3.0 Unlicense X11
X11-distribute-modifications-variant Zlib ZPL-2.1
Adobe-Display-PostScript BSD-2-Clause-first-lines BSD-2-Clause-Views Beerware Bitstream-Vera
Brian-Gladman-2-Clause CC-PDDC CFITSIO DEC-3-Clause HPND-DEC HPND-UC HPND-export-US
HPND-export-US-acknowledgement HPND-export-US-modify HPND-sell-MIT-disclaimer-xserver NCSA OFL-1.1-RFN
OFL-1.1-no-RFN OpenVision RSA-MD Spencer-86 TU-Berlin-2.0 bzip2-1.0.6 lsof
""".split())
# Reviewed identifiers that a package's declaration does not settle by itself, so that an unreviewed package
# that declares one stays pending: only a row of the reviewed table may name them.
REVIEWED_ONLY_NAMES = frozenset({
    "AML-glslang", "BSD-3-Clause-LBNL", "BSD-4.3TAHOE", "MIT-Khronos-old", "MIT-Modern-Variant", "Python-2.0",
    "WTFPL", "dtoa",
})
# The (licence, exception) pairs that a WITH clause may name: an exception stands only with the licences it
# is an exception of. They are the pairs the acknowledgements reader names (the `exception` rows of
# scripts/deckarium-image-licence-names.tsv), so that what acceptance takes is what the list can show.
EXCEPTION_PAIRS = frozenset({
    ("Apache-2.0", "LLVM-exception"),
    ("GPL-2.0-only", "Classpath-exception-2.0"),
    ("GPL-2.0-or-later", "Autoconf-exception-2.0"),
    ("GPL-3.0-or-later", "Autoconf-exception-3.0"),
    ("GPL-3.0-or-later", "Bison-exception-2.2"),
    ("GPL-2.0-only", "Linux-syscall-note"),
    ("GPL-2.0-or-later", "Linux-syscall-note"),
    ("GPL-3.0-or-later", "GCC-exception-3.1"),
    ("BSD-3-Clause", "PCRE2-exception"),
    ("GPL-2.0-or-later", "Libtool-exception"),
    ("LGPL-2.0-or-later", "Libtool-exception"),
    ("GPL-3.0-only", "Qt-GPL-exception-1.0"),
})
CANONICAL_EXCEPTIONS = frozenset(exception for _, exception in EXCEPTION_PAIRS)
# The `LicenseRef-` names a reviewed row may use: the ones the reader's catalogue names.
LICENCE_REFERENCES = frozenset("""
LicenseRef-AMSFonts-2.2 LicenseRef-AOMPL-1.0 LicenseRef-Arch-licenses-collection LicenseRef-Arev-Fonts
LicenseRef-BSD-5-clause-Peter-Wemm LicenseRef-KDE-Accepted-LGPL LicenseRef-MIT-SIPB LicenseRef-OCB1
LicenseRef-PublicDomain LicenseRef-Qt-Commercial LicenseRef-Sqlite LicenseRef-Tektronix-TekHVC LicenseRef-hidapi-orig
LicenseRef-iana-etc-no-copyright LicenseRef-krb5-NRL-CCS LicenseRef-krb5-UMich-CITI
LicenseRef-leancrypto-gpl3-unspecified LicenseRef-leancrypto-nordic-bsd2 LicenseRef-libdmtx-alternate
LicenseRef-libglvnd LicenseRef-libjxl-PATENTS LicenseRef-soxr-examples-exception LicenseRef-sudo-redblack
LicenseRef-tz LicenseRef-xkeyboard-config-Soos LicenseRef-xkeyboard-config-Zinoviev-variant
""".split())
# Packages whose licence only a row of the reviewed table may settle, whatever their notice declares: the
# owner decides how each is offered. A package without such a row is pending.
HELD_PACKAGES = frozenset({"aom", "libgcrypt", "rav1e", "svt-av1"})
# The text of an exception that a package installs among its own licence files, by a line that only that text
# carries; the other exceptions are read from the SPDX exception text of the notice.
EXCEPTION_TEXTS = {
    "GCC-exception-3.1": re.compile(r"GCC\s+RUNTIME\s+LIBRARY\s+EXCEPTION\s+Version\s+3\.1", re.IGNORECASE),
    "LLVM-exception": re.compile(r"LLVM\s+Exceptions\s+to\s+the\s+Apache\s+2\.0\s+License", re.IGNORECASE),
    "PCRE2-exception": re.compile(r"The\s+second\s+condition\s+in\s+the\s+BSD\s+licen[cs]e\s+\(covering\s+binary\s+"
                                  r"redistributions\)\s+does\s+not\s+apply\s+all\s+the\s+way\s+down\s+a\s+chain\s+"
                                  r"of\s+software", re.IGNORECASE),
    "Qt-GPL-exception-1.0": re.compile(r"The\s+Qt\s+Company\s+GPL\s+Exception\s+1\.0", re.IGNORECASE),
}
# The vocabulary of the earlier Debian images' notices. A machine-readable Debian copyright is read with it,
# so a row of an accepted release keeps the terms it was accepted with when the Arch vocabulary grows.
DEBIAN_NAMES = frozenset("""
0BSD AFL-2.0 AFL-2.1 Apache-1.1 Apache-2.0 Artistic-1.0 Artistic-2.0
BSD-1-Clause BSD-2-Clause BSD-3-Clause BSD-3-Clause-Attribution
BSD-3-Clause-Clear BSD-4-Clause BSL-1.0 CC-BY-3.0 CC-BY-4.0 CC-BY-SA-3.0
CC-BY-SA-4.0 CC0-1.0 CDDL-1.0 curl FTL GFDL-1.1-only GFDL-1.1-or-later
GFDL-1.2-only GFDL-1.2-or-later GFDL-1.3-only GFDL-1.3-or-later GPL-1.0-only
GPL-1.0-or-later GPL-2.0-only GPL-2.0-or-later GPL-3.0-only GPL-3.0-or-later
ISC LGPL-2.0-only LGPL-2.0-or-later LGPL-2.1-only LGPL-2.1-or-later LGPL-3.0-only
LGPL-3.0-or-later MIT MIT-0 MIT-CMU MPL-1.1 MPL-2.0 OFL-1.1 OLDAP-2.8
PSF-2.0 TCL Unicode-DFS-2016 Unicode-3.0 Unlicense X11 Zlib ZPL-2.1
""".split())
DEBIAN_EXCEPTIONS = frozenset("""
Autoconf-exception-2.0 Autoconf-exception-3.0 Bison-exception-2.2 Classpath-exception-2.0
LLVM-exception Linux-syscall-note
""".split())
DEBIAN_EXCEPTION_PAIRS = frozenset(pair for pair in EXCEPTION_PAIRS if pair[1] in DEBIAN_EXCEPTIONS)
# Identifiers whose reviewed text is a template that names no holder: the licence stands on the notice of the
# package's own licence file, which has to carry a copyright statement. The standard text of the others
# (the GNU licences, the Mozilla licences, Apache-2.0, CC0-1.0 ...) is complete as the licences package ships it.
ATTRIBUTION_NAMES = frozenset("""
0BSD AFL-2.0 AFL-2.1 Apache-1.1 BSD-1-Clause BSD-2-Clause BSD-2-Clause-Darwin BSD-2-Clause-Patent BSD-3-Clause
BSD-3-Clause-Attribution BSD-3-Clause-Clear BSD-3-Clause-Modification BSD-4-Clause BSD-4-Clause-UC BSL-1.0
CC-BY-3.0 CC-BY-4.0 CC-BY-SA-3.0 CC-BY-SA-4.0 curl FSFAP FSFULLR FTL HPND HPND-doc HPND-doc-sell
HPND-sell-variant ICU IJG ISC libpng-2.0 libtiff MIT MIT-0 MIT-CMU MIT-open-group NAIST-2003 NTP OFL-1.1
OLDAP-2.8 OpenSSL PSF-2.0 SGI-B-2.0 SISSL Sleepycat SMLNJ TCL Unicode-3.0 Unicode-DFS-2016 X11
X11-distribute-modifications-variant Zlib ZPL-2.1
Adobe-Display-PostScript BSD-2-Clause-first-lines BSD-2-Clause-Views Beerware Bitstream-Vera
Brian-Gladman-2-Clause CFITSIO DEC-3-Clause HPND-DEC HPND-UC HPND-export-US
HPND-export-US-acknowledgement HPND-export-US-modify HPND-sell-MIT-disclaimer-xserver NCSA OFL-1.1-RFN
OFL-1.1-no-RFN OpenVision RSA-MD Spencer-86 TU-Berlin-2.0 bzip2-1.0.6 lsof
""".split())
COPYRIGHT_MARK = re.compile(r"copyright|\(c\)|\u00a9", re.IGNORECASE)
# A year, years of a range or a list: "2001", "2001-2005", "2001, 2003".
COPYRIGHT_YEARS = re.compile(r"(?:19|20)\d\d\b(?:\s*[-\u2013,]\s*(?:(?:19|20)\d\d|\d\d)\b)*")
# What may follow the years without naming anyone.
COPYRIGHT_NO_HOLDER = re.compile(r"(?:all\s+rights?\b|rights?\s+reserved)", re.IGNORECASE)
# A placeholder where a holder goes: "<owner>", "[name of copyright owner]", "<copyright holders>".
COPYRIGHT_PLACEHOLDER = re.compile(
    r"[<\[({]\s*(?:the\s+)?(?:copyright\s+)?(?:owners?|holders?|names?|authors?|your|year|yyyy|company|organi[sz]ation)\b",
    re.IGNORECASE)
# The text of a licence that follows the years of a statement on the next line is no holder.
COPYRIGHT_LICENCE_TEXT = re.compile(
    r"(?:permission|redistribut|licen[cs]|this\b|the\s+software|all\b|rights?\b|terms\b|without\b)", re.IGNORECASE)
# What follows the word in a licence template: "the above copyright notice", "COPYRIGHT HOLDERS".
COPYRIGHT_TEMPLATE = re.compile(r"(?:notice|holders?|owners?|statement|laws?|licen[cs]es?|act)\b", re.IGNORECASE)
# The text of a GNU licence names the Free Software Foundation, the holder of the text and not of the package.
GNU_LICENCE_TEXT = re.compile(r"GNU\s+(?:(?:LESSER|LIBRARY|AFFERO)\s+)?GENERAL\s+PUBLIC\s+LICENSE|"
                              r"GNU\s+FREE\s+DOCUMENTATION\s+LICENSE", re.IGNORECASE)
# The licence of a package as a person read it from the notice itself: each row names the package, the digest
# of the notice that was read and the terms it states, and outranks the declaration (a package whose
# declaration is no reviewed identifier, or states less than its notice does). A package whose notice changes
# has another digest and is pending again until it is read again.
REVIEWED = Path(__file__).resolve().parent / "metadata/reviewed-licences.tsv"
REVIEWED_HEADER = "package\tnotice_sha256\tlicences"


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def notice_record(data: bytes, identifier: str) -> dict[str, str]:
    if not data.strip():
        raise ValueError(f"empty {identifier} notice")
    return {"identifier": identifier, "text": data.decode("utf-8"), "sha256": digest(data)}


def graphics_notice(relative: str, data: bytes, texts: dict[str, bytes]) -> bytes:
    """A graphics component's notice: its notice file as it is, or that file and each licence text of the source
    tree, each under its path there."""
    if not texts:
        return data
    return b"".join(f"{SOURCE_PIECE}{name} ==\n".encode() + text + (b"" if text.endswith(b"\n") else b"\n")
                    for name, text in ((relative, data), *sorted(texts.items())))


def licence_texts(name: str, source: Path) -> dict[str, bytes]:
    """The licence texts of the component's checkout, by path in it; none for a component whose notice has them."""
    if name not in LICENCE_TEXTS:
        return {}
    directory = source / LICENCE_TEXTS[name]
    if directory.is_symlink() or not directory.is_dir():
        raise ValueError(f"{name}: missing source licence texts")
    texts = {}
    for path in sorted(directory.rglob("*")):
        relative = path.relative_to(source).as_posix()
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise ValueError(f"{name}: a licence text is no file: {relative}")
        if path.is_file():
            texts[relative] = path.read_bytes()
    if not texts:
        raise ValueError(f"{name}: missing source licence texts")
    return texts


def graphics_components(runtime: dict) -> list[tuple[str, ...]]:
    """The rows of GRAPHICS whose component the runtime of this record builds."""
    sections = {section for section, _ in steam_inputs.runtime_sections(runtime)}
    return [row for row in GRAPHICS if row[0] in sections]


def add_graphics_notices(receipt: Path, sources: Path) -> None:
    runtime = json.loads(receipt.read_text())
    for key, _, name, directory, relative, identifier in graphics_components(runtime):
        path = sources / directory / relative
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"{name}: missing source notice {relative}")
        texts = licence_texts(name, sources / directory)
        runtime[key]["licence"] = notice_record(graphics_notice(relative, path.read_bytes(), texts), identifier)
    staged = receipt.with_suffix(".new")
    with staged.open("x", encoding="utf-8") as output:
        json.dump(runtime, output, indent=2, sort_keys=True)
        output.write("\n")
    staged.chmod(0o444)
    staged.replace(receipt)


def graphics_rows(runtime: dict, pins: dict | None = None) -> list[tuple[str, str, str, str, bytes]]:
    pins = steam_inputs.graphics_rows() if pins is None else pins
    rows = []
    for key, pin, name, _, _, identifier in graphics_components(runtime):
        component = runtime.get(key, {})
        version = pins[pin]["release_ref"]
        if (not isinstance(component, dict) or component.get("release_ref") != version
                or component.get("release") != version):
            raise ValueError(f"{name}: version differs from the pinned release")
        record = component.get("licence")
        if not isinstance(record, dict) or not isinstance(record.get("text"), str):
            raise ValueError(f"{name}: missing or invalid licence record")
        data = record["text"].encode("utf-8")
        if record != notice_record(data, identifier):
            raise ValueError(f"{name}: missing or invalid licence record")
        rows.append((name, version, "-", identifier, data))
    return rows


def verify_graphics_notices(receipt: Path, sources: Path) -> None:
    runtime = json.loads(receipt.read_text())
    pins = steam_inputs.graphics_rows()
    rows = graphics_rows(runtime, pins)
    for (_, pin, name, directory, relative, _), (_, _, _, _, notice) in zip(
            graphics_components(runtime), rows, strict=True):
        repository = (sources / directory).resolve(strict=True)
        # The prepared repository has already been checked against the lock.
        # Read from its pinned Git object, independent of the supplied receipt
        # and of the checkout. Deckarium's current series leaves these notices
        # intact. A change to a notice requires updating this contract.
        if notice != pinned_notice(name, repository, pins[pin]["base_commit"], relative):
            raise ValueError(f"{name}: notice differs from the pinned source")


def pinned_notice(name: str, repository: Path, commit: str, relative: str) -> bytes:
    """The notice `add_graphics_notices` records, made from the objects of the pinned commit alone."""
    def read(*command: str) -> bytes:
        return subprocess.run(
            ["git", "--no-replace-objects", "-c", f"safe.directory={repository}", "-C", str(repository), *command],
            check=True, stdout=subprocess.PIPE, timeout=20, env={**os.environ, "GIT_NO_LAZY_FETCH": "1"}).stdout

    texts = {}
    if name in LICENCE_TEXTS:
        for entry in read("ls-tree", "-r", "-z", commit, "--", LICENCE_TEXTS[name]).split(b"\0")[:-1]:
            status, path = entry.split(b"\t", 1)
            if status.split()[0] not in (b"100644", b"100755"):
                raise ValueError(f"{name}: a licence text is no file: {path.decode()}")
            texts[path.decode()] = read("show", f"{commit}:{path.decode()}")
        if not texts:
            raise ValueError(f"{name}: missing source licence texts")
    return graphics_notice(relative, read("show", f"{commit}:{relative}"), texts)


@dataclass(frozen=True)
class Installed:
    """One package of the root's pacman database."""

    name: str
    version: str
    architecture: str
    licences: tuple[str, ...]
    files: tuple[str, ...]


def database_sections(text: str, where: str) -> dict[str, list[str]]:
    """The `%NAME%` sections of a pacman database file, each as its lines."""
    sections: dict[str, list[str]] = {}
    current = None
    for line in text.split("\n"):
        if re.fullmatch(r"%[A-Z0-9]+%", line):
            current = line.strip("%")
            if current in sections:
                raise ValueError(f"{where}: repeats the section {current}")
            sections[current] = []
        elif line and current is not None:
            sections[current].append(line)
        elif line:
            raise ValueError(f"{where}: text before the first section")
    return sections


def installed_database(root: Path) -> list[Installed]:
    """The packages the root's pacman database records, read as the database wrote them."""
    local = root / PACMAN_LOCAL
    if local.is_symlink() or not local.is_dir():
        raise ValueError("the root has no pacman database")
    packages = []
    for directory in sorted(local.iterdir()):
        if directory.name == "ALPM_DB_VERSION":
            continue
        if directory.is_symlink() or not directory.is_dir():
            raise ValueError(f"unexpected entry in the pacman database: {directory.name}")
        for member in ("desc", "files"):
            if (directory / member).is_symlink() or not (directory / member).is_file():
                raise ValueError(f"{directory.name}/{member} is not a regular file")
        desc = database_sections((directory / "desc").read_text(encoding="utf-8"), f"{directory.name}/desc")
        files = database_sections((directory / "files").read_text(encoding="utf-8"), f"{directory.name}/files")
        try:
            (name,), (version,), (architecture,) = desc["NAME"], desc["VERSION"], desc["ARCH"]
        except (KeyError, ValueError):
            raise ValueError(f"{directory.name}: name, version or architecture is missing or repeated") from None
        if directory.name != f"{name}-{version}":
            raise ValueError(f"{directory.name}: the entry does not match the package {name} {version}")
        if steam_inputs.PACKAGE_NAME.fullmatch(name) is None:
            raise ValueError(f"invalid package name: {name!r}")
        packages.append(Installed(name, version, architecture, tuple(desc.get("LICENSE", ())),
                                  tuple(files.get("FILES", ()))))
    names = [package.name for package in packages]
    if len(set(names)) != len(names):
        raise ValueError("duplicate installed package")
    return packages


def installed_packages(root: Path) -> set[tuple[str, str, str]]:
    return {(package.name, package.version, package.architecture) for package in installed_database(root)}


def write_packages(root: Path, output: Path) -> None:
    """The root's package inventory: what the licence inventory is checked against."""
    rows = sorted(installed_packages(root))
    output.write_text(PACKAGE_HEADER + "\n" + "".join("\t".join(row) + "\n" for row in rows), encoding="utf-8")


def canonical_expression(value: str, names: frozenset[str] = CANONICAL_NAMES,
                         exceptions: frozenset[tuple[str, str]] = EXCEPTION_PAIRS, *,
                         references: bool = False) -> str:
    """The expression in its canonical spelling, or "" when a term is not a reviewed one: a name of `names`
    (and with `references`, a `LicenseRef-` name of the catalogue), joined by AND and OR, grouped, and
    followed by WITH only for a (licence, exception) pair of `exceptions`."""
    tokens = re.findall(r"[()]|[^\s()]+", value)
    result = []
    depth = 0
    state = "term"
    licence = ""
    for token in tokens:
        operator = token.upper()
        if state == "term" and token == "(":
            depth += 1
        elif state == "term" and (token in names or (references and token in LICENCE_REFERENCES)):
            state, licence = "after-name", token
        elif state == "after-name" and operator == "WITH":
            state, token = "exception", operator
        elif state == "exception" and (licence, token) in exceptions:
            state = "after-term"
        elif state in ("after-name", "after-term") and token == ")" and depth:
            state, depth = "after-term", depth - 1
        elif state in ("after-name", "after-term") and operator in ("AND", "OR"):
            state, token = "term", operator
        else:
            return ""
        result.append(token)
    if depth or state not in ("after-name", "after-term"):
        return ""
    return " ".join(result).replace("( ", "(").replace(" )", ")")


def identifiers(expression: str) -> set[str]:
    """The licence identifiers of an SPDX expression, without its operators and exception names."""
    names = set()
    previous = ""
    for token in re.findall(r"[()]|[^\s()]+", expression):
        if token not in ("(", ")") and token.upper() not in ("AND", "OR", "WITH") and previous.upper() != "WITH":
            names.add(token)
        previous = token
    return names


def notice_pieces(text: str) -> list[tuple[str, str, str]]:
    """The labelled pieces after the declared-licence line of an Arch notice, as (kind, label, text) with
    the kind `file`, `spdx` or `exception`."""
    pieces: list[list] = []
    for line in text.split("\n")[1:]:
        for kind, marker in (("file", FILE_PIECE), ("spdx", SPDX_PIECE), ("exception", EXCEPTION_PIECE)):
            if line.startswith(marker) and line.endswith(" =="):
                pieces.append([kind, line[len(marker):-3], []])
                break
        else:
            if pieces:
                pieces[-1][2].append(line)
    return [(kind, label, "\n".join(body)) for kind, label, body in pieces]


def has_copyright_statement(text: str) -> bool:
    """Whether the text states a holder's copyright: the word, the symbol or the sign, then a holder, which
    may follow years on the same line, and which a year alone is not.

    The wording of a licence template names no holder ("the above copyright notice", "COPYRIGHT HOLDERS",
    "Copyright [yyyy] [name of copyright owner]", "(c) Neither the name of", "Copyright 2020 All rights
    reserved"), and `(c)` alone needs a year and a holder. The holder follows the years on the line, or
    stands on the line after them.
    """
    lines = text.splitlines()
    for index, line in enumerate(lines):
        for mark in COPYRIGHT_MARK.finditer(line):
            rest = re.sub(r"^[\s,:]*(?:\(c\)|\u00a9)?[\s,:]*(?:by\b[\s,:]*)?", "", line[mark.end():],
                          flags=re.IGNORECASE)
            years = COPYRIGHT_YEARS.match(rest)
            if years:
                holder = re.sub(r"^[\s,.:;\-\u2013]*(?:by\b[\s,:]*)?", "", rest[years.end():],
                                flags=re.IGNORECASE)
                # The holder may stand alone on the line that follows the years, as BSD notices set it.
                following = lines[index + 1].strip() if index + 1 < len(lines) else ""
                if not holder.strip() and following and not COPYRIGHT_LICENCE_TEXT.match(following):
                    holder = following
                if (re.match(r"[<(]?[^\W\d_]", holder) and not COPYRIGHT_NO_HOLDER.match(holder)
                        and not COPYRIGHT_TEMPLATE.match(holder) and not COPYRIGHT_PLACEHOLDER.match(holder)):
                    return True
            elif (mark.group() != "(c)" and re.match(r"[A-Z][a-z]", rest)
                    and not COPYRIGHT_TEMPLATE.match(rest)):
                return True
    return False


def expression_tree(expression: str) -> tuple:
    """A canonical SPDX expression as a tree of ("and" | "or", operands) and ("name", licence, exception)."""
    tokens = re.findall(r"[()]|[^\s()]+", expression)
    position = 0

    def peek() -> str:
        return tokens[position].upper() if position < len(tokens) else ""

    def take() -> str:
        nonlocal position
        position += 1
        return tokens[position - 1]

    def operands(operator: str, parse) -> tuple:
        found = [parse()]
        while peek() == operator.upper():
            take()
            found.append(parse())
        return found[0] if len(found) == 1 else (operator, found)

    def atom() -> tuple:
        if peek() == "(":
            take()
            inner = operands("or", conjunction)
            take()
            return inner
        name = take()
        if peek() == "WITH":
            take()
            return ("name", name, take())
        return ("name", name, "")

    def conjunction() -> tuple:
        return operands("and", atom)

    return operands("or", conjunction)


MAX_ALTERNATIVES = 64


def alternatives(tree: tuple) -> list[list[tuple[str, str]]]:
    """The ways to satisfy an expression, each as the licences (with their exception) that all hold at once:
    every operand of an AND, one operand of an OR."""
    if tree[0] == "name":
        return [[(tree[1], tree[2])]]
    parts = [alternatives(operand) for operand in tree[1]]
    if tree[0] == "or":
        return [way for part in parts for way in part]
    ways: list[list[tuple[str, str]]] = [[]]
    for part in parts:
        ways = [way + other for way in ways for other in part]
        if len(ways) > MAX_ALTERNATIVES:
            raise ValueError("too many alternatives")
    return ways


def exception_names(expression: str) -> list[str]:
    """The exceptions of the WITH clauses of an expression, by name and not by what follows them."""
    return re.findall(r"\bWITH\s+([A-Za-z0-9][A-Za-z0-9.+-]*)", expression)


def declared_evidence(data: bytes) -> tuple[str, list[str]]:
    """The canonical terms an Arch notice declares and what it lacks of the evidence they stand on.

    A package's terms are recorded as reviewed SPDX terms only when nothing is missing: every term is a
    reviewed identifier; an identifier whose text is a template without a holder (ATTRIBUTION_NAMES) has a
    licence file of the package that carries a copyright statement, and the text of a GNU licence is no such
    file; any other identifier has its SPDX text in the notice; and every exception of a WITH clause has its
    text, as an SPDX exception text or as a licence file of the package (EXCEPTION_TEXTS). The declarations all
    hold, and of the operands of an OR one has to be backed. Several template licences that all hold at once
    are not settled here: which file is which licence is not told by counting files (one text under two
    holders is two files), so a person reads the notice, and a reviewed row settles it. Otherwise the package
    is pending, and the list says what to supply.
    """
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return "", ["the notice is not UTF-8 text"]
    first = text.partition("\n")[0]
    elements = [element.strip() for element in first.removeprefix(DECLARED).split(";")]
    names = [canonical_expression(element) for element in elements]
    if "" in names:
        bad = "; ".join(element for element, name in zip(elements, names, strict=True) if not name)
        return "", [f"declared term is not a reviewed SPDX expression: {bad}"]
    pieces = notice_pieces(text)
    texts = {label for kind, label, _ in pieces if kind == "spdx"}
    files = [body for kind, _, body in pieces if kind == "file"]
    exceptions = {label for kind, label, _ in pieces if kind == "exception"}
    exceptions |= {name for name, marker in EXCEPTION_TEXTS.items() if any(marker.search(body) for body in files)}
    attributing = any(has_copyright_statement(body) and not GNU_LICENCE_TEXT.search(body[:400])
                      for body in files)
    try:
        ways = [[]]
        for name in names:
            ways = [way + other for way in ways for other in alternatives(expression_tree(name))]
            if len(ways) > MAX_ALTERNATIVES:
                raise ValueError("too many alternatives")
    except ValueError:
        return "; ".join(sorted(set(names))), ["the declared terms have too many alternatives to check"]
    best: list[str] | None = None
    for way in ways:
        missing = set()
        attributed = sorted({name for name, _ in way if name in ATTRIBUTION_NAMES})
        if len(attributed) > 1:
            missing.add(f"{', '.join(attributed)}: {len(attributed)} licences that each name a holder; "
                        "counting licence files cannot tell which is whose, a reading of the notice is needed")
        elif attributed and not attributing:
            suffix = "" if files else " (the package installs no licence file)"
            missing.add(f"{attributed[0]}: no licence file of the package with a copyright statement{suffix}")
        for name, exception in way:
            if name not in ATTRIBUTION_NAMES and name not in texts:
                missing.add(f"{name}: no SPDX text in the image")
            if exception and exception not in exceptions:
                missing.add(f"exception {exception}: no SPDX exception text in the image")
        if best is None or (len(missing), sorted(missing)) < (len(best), best):
            best = sorted(missing)
    return "; ".join(sorted(set(names))), best or []


def declared_names(data: bytes) -> str:
    """Canonical terms of a notice that begins with the package's declared licence, empty if a term is not a
    reviewed identifier or the notice lacks the evidence for one (see declared_evidence)."""
    names, missing = declared_evidence(data)
    return "" if missing else names


def licence_names(data: bytes) -> str:
    """Read canonical short names from the declared licence of an Arch notice, or from the
    machine-readable fields of a Debian copyright file (the releases an earlier image carried)."""
    if data.startswith(DECLARED.encode()):
        return declared_names(data)
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        return ""
    paragraphs = re.split(r"\n[ \t]*\n", text)
    format_field = re.search(r"^Format:[ \t]*(\S+)[ \t]*$", paragraphs[0], re.M)
    if not format_field or not DEP5.fullmatch(format_field[1]):
        return ""
    declared = re.findall(r"^License:[ \t]*([^\n]*)$", text, re.M)
    names = {canonical_expression(value, DEBIAN_NAMES, DEBIAN_EXCEPTION_PAIRS) for value in declared}
    return "; ".join(sorted(names)) if "" not in names else ""


def read_tsv(path: Path, header: str, width: int) -> list[tuple[str, ...]]:
    first, *lines = path.read_text(encoding="utf-8").splitlines()
    if first != header:
        raise ValueError(f"wrong header in {path.name}")
    rows = [tuple(line.split("\t")) for line in lines]
    if any(len(row) != width or any(not cell for cell in row[:3]) for row in rows):
        raise ValueError(f"malformed rows in {path.name}")
    return rows


class LeadsNowhere(ValueError):
    """A path that Linux cannot resolve: `..` or a `/` after something that is not a folder."""


def confined(root: Path, relative: str, label: str) -> Path:
    """The path `relative` names inside `root`, following links within the image and never leaving it."""
    parts = deque(relative.split("/"))
    path = root
    links = 0
    while parts:
        part = parts.popleft()
        if part in ("", ".", ".."):
            # The system takes these after a folder alone, a trailing "/" being an empty part.
            if not path.is_dir():
                raise LeadsNowhere(f"{label}: the path goes through something that is not a folder")
            if part == "..":
                if path == root:
                    raise ValueError(f"{label}: link leaves the image")
                path = path.parent
        else:
            path = path / part
            if path.is_symlink():
                links += 1
                if links > 40:
                    raise ValueError(f"{label}: link loop")
                target = os.readlink(path)
                path = root if target.startswith("/") else path.parent
                parts.extendleft(reversed(target.split("/")))
    return path


def read_text(path: Path, label: str) -> str:
    data = path.read_bytes()
    if len(data) > MAX_NOTICE_FILE:
        raise ValueError(f"{label}: licence file is larger than {MAX_NOTICE_FILE} bytes")
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return data.decode("latin-1")


def package_files(root: Path, package: Installed) -> list[tuple[str, str]]:
    """The licence files the package installs: its own entries below usr/share/licenses, with any link
    followed inside the image, as (path, text) in path order."""
    found: dict[str, str] = {}
    for entry in package.files:
        relative = entry.rstrip("/")
        if (not relative.startswith(LICENCE_DIRECTORY + "/") or relative.startswith(SPDX_DIRECTORY + "/")
                or relative == SPDX_DIRECTORY):
            continue
        try:
            path = confined(root, relative, package.name)
        except LeadsNowhere:
            continue
        if path.is_dir():
            candidates = sorted(item for item in path.rglob("*") if item.is_file() and not item.is_symlink())
        elif path.is_file():
            candidates = [path]
        else:
            continue
        for item in candidates:
            found[item.relative_to(root).as_posix()] = read_text(item, f"{package.name}: {relative}")
    return sorted(found.items())


def package_notice(root: Path, package: Installed) -> bytes:
    """What the image carries of a package's licence: the declared terms, the licence files the package
    installs and the SPDX text of each declared identifier that the licences package provides."""
    declared = "; ".join(package.licences) or "none declared"
    if "\n" in declared:
        raise ValueError(f"{package.name}: the declared licence spans lines")
    pieces = [f"{DECLARED}{declared}\n"]
    for path, text in package_files(root, package):
        pieces.append(f"{FILE_PIECE}{path} ==\n{text}")
    wanted: dict[str, str] = {}
    for element in package.licences:
        names = identifiers(element)
        for name in sorted(names):
            if re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.+-]*", name):
                wanted[name] = f"{SPDX_DIRECTORY}/{name}.txt"
        for exception in exception_names(element):
            wanted[f"exception:{exception}"] = f"{SPDX_DIRECTORY}/exceptions/{exception}.txt"
    for name, relative in sorted(wanted.items()):
        try:
            path = confined(root, relative, package.name)
        except LeadsNowhere:
            continue
        if path.is_file() and not path.is_symlink():
            if name.startswith("exception:"):
                pieces.append(f"{EXCEPTION_PIECE}{name.removeprefix('exception:')} ==\n{read_text(path, relative)}")
            else:
                pieces.append(f"{SPDX_PIECE}{name} ==\n{read_text(path, relative)}")
    if len(pieces) == 1:
        pieces.append("The package installs no licence file and the image carries no SPDX text for it.\n")
    return "\n".join(piece if piece.endswith("\n") else piece + "\n" for piece in pieces).encode("utf-8")


def local_rows(root: Path, *, tracked: bool = False) -> list[tuple[str, str, str, str, bytes]]:
    rows = []
    for name, (_, relative, identifier) in LOCAL_COMPONENTS.items():
        path = root / (LOCAL_NOTICE_SOURCES[relative] if tracked else relative)
        if path.is_symlink() or not path.is_file() or not (data := path.read_bytes()).strip():
            raise ValueError(f"{name}: missing notice")
        rows.append((name, "-", "-", identifier, data))
    return rows


def require_shared_notices(rows: list[tuple[str, str, str, str, bytes]],
                           i386: list[tuple[str, str, str, str, bytes]]) -> None:
    """The i386 runtime is built from the same sources as the x86-64 one, whose rows stand for both: each of its
    components has the same version, licence and notice."""
    first = {row[0]: row for row in rows}
    for row in i386:
        if first.get(row[0]) != row:
            raise ValueError(f"{row[0]}: the i386 runtime's notice differs from the x86-64 one's")


def direct_rows(root: Path) -> list[tuple[str, str, str, str, bytes]]:
    rows = graphics_rows(json.loads((root / RUNTIME).read_text()))
    # The audit of the tree requires the record; an image of an earlier release has none.
    if (root / RUNTIME_I386).is_file():
        require_shared_notices(rows, graphics_rows(json.loads((root / RUNTIME_I386).read_text())))
    return rows + local_rows(root)


def direct_records(rows: list[tuple[str, str, str, str, bytes]]) -> dict[str, dict[str, str]]:
    return {name: {"version": version, "licences": terms, "notice_sha256": digest(data)}
            for name, version, _, terms, data in rows}


def reviewed_licences(path: Path | None = None) -> dict[tuple[str, str], str]:
    """The reviewed terms by (package, notice digest).

    A row's terms are canonical: each declaration is an SPDX expression of reviewed identifiers and
    `LicenseRef-` names, the declarations are sorted and separated by semicolons, and a package and a digest
    appear once.
    """
    path = path or REVIEWED
    rows = {}
    lines = [line for line in path.read_text(encoding="utf-8").splitlines() if not line.startswith("#")]
    if not lines or lines[0] != REVIEWED_HEADER:
        raise ValueError(f"wrong header in {path.name}")
    for number, line in enumerate(lines[1:], 1):
        fields = line.split("\t")
        where = f"{path.name} row {number}"
        if len(fields) != 3:
            raise ValueError(f"{where}: malformed row")
        package, checksum, terms = fields
        if steam_inputs.PACKAGE_NAME.fullmatch(package) is None or not re.fullmatch(r"[0-9a-f]{64}", checksum):
            raise ValueError(f"{where}: invalid package or notice digest")
        elements = terms.split("; ")
        if (not all(element and canonical_expression(element, CANONICAL_NAMES | REVIEWED_ONLY_NAMES,
                                                     references=True) == element
                    for element in elements) or elements != sorted(set(elements))):
            raise ValueError(f"{where}: the terms are not sorted reviewed expressions")
        if (package, checksum) in rows:
            raise ValueError(f"{where}: {package} is reviewed twice for one notice")
        rows[package, checksum] = terms
    return rows


def package_terms(reviewed: dict[tuple[str, str], str], name: str, data: bytes) -> str:
    """The licence terms of a package's notice, the one reading that the inventory and its verification share.

    The row of the reviewed table for this package and this notice is the terms. Without one, a package of
    HELD_PACKAGES has none (only a reviewed row settles it), and neither does a package that has a reviewed row
    for another notice: its notice changed and is read again by a person. Any other package has what its
    notice declares, when the notice carries the evidence (see declared_evidence), else none.
    """
    row = reviewed.get((name, digest(data)))
    if row:
        return row
    if name in HELD_PACKAGES or any(package == name for package, _ in reviewed):
        return ""
    return licence_names(data)


def inventory(root: Path, packages_path: Path,
              reviewed: dict[tuple[str, str], str] | None = None) -> tuple[list[tuple[str, ...]], dict[str, bytes]]:
    packages = read_tsv(packages_path, PACKAGE_HEADER, 3)
    if reviewed is None:
        reviewed = reviewed_licences()
    database = installed_database(root)
    if len(set(packages)) != len(packages) or set(packages) != {
            (package.name, package.version, package.architecture) for package in database}:
        raise ValueError("package inventory differs from the installed pacman database")
    rows = []
    notices = {}

    def append(name: str, version: str, architecture: str, terms: str, data: bytes) -> None:
        checksum = digest(data)
        notices[checksum] = data
        rows.append((name, version, architecture, terms, checksum))

    for package in sorted(database, key=lambda item: (item.name, item.version, item.architecture)):
        data = package_notice(root, package)
        terms = package_terms(reviewed, package.name, data)
        append(package.name, package.version, package.architecture, terms, data)
    for row in direct_rows(root):
        append(*row)
    return rows, notices


def pending_names(rows: list[tuple[str, ...]]) -> list[str]:
    """The installed packages whose licence the producer could not put in reviewed SPDX terms, by name.

    Their rows carry no terms: the notice is still in the inventory, and the release lists the package as
    pending until a reviewed identifier replaces the declared licence.
    """
    return sorted({row[0] for row in rows if row[2] != "-" and not row[3]})


def write_inventory(output: Path, archive: Path, rows: list[tuple[str, ...]], notices: dict[str, bytes]) -> None:
    output.write_text(LICENCE_HEADER + "\n" + "".join("\t".join(row) + "\n" for row in rows),
                      encoding="utf-8")
    with tarfile.open(archive, "w:gz", compresslevel=9) as tar:
        for checksum, data in sorted(notices.items()):
            member = tarfile.TarInfo(checksum)
            member.size = len(data)
            tar.addfile(member, io.BytesIO(data))


def verify_inventory(packages: Path, licences: Path, archive: Path,
                     components: dict[str, dict[str, str]],
                     *, legacy_installer_version: str | None = None,
                     reviewed: dict[tuple[str, str], str] | None = None) -> None:
    if reviewed is None:
        reviewed = reviewed_licences()
    expected = read_tsv(packages, PACKAGE_HEADER, 3)
    rows = read_tsv(licences, LICENCE_HEADER, 5)
    left_out = sorted(set(omitted.package_names(omitted.read())) & {name for name, _, _ in expected})
    if left_out:
        raise ValueError(f"the package inventory names packages the image leaves out: {', '.join(left_out)}")
    installed = [row[:3] for row in rows if row[2] != "-"]
    if expected != installed or len(set(expected)) != len(expected):
        raise ValueError("licence rows differ from the package inventory")
    direct = {name for name, _, arch, _, _ in rows if arch == "-"}
    if any(name == INSTALLER_ROW and (arch != "-" or legacy_installer_version is None)
           for name, _, arch, _, _ in rows):
        raise ValueError("licence inventory has a bundled installer")
    expected_direct = set(components)
    if legacy_installer_version is not None:
        expected_direct.add(INSTALLER_ROW)
    if direct != expected_direct or len(rows) != len(installed) + len(direct):
        raise ValueError("licence inventory has missing or duplicate directly installed components")
    needed = {}
    for name, version, arch, terms, checksum in rows:
        if name == INSTALLER_ROW and arch == "-":
            if version != legacy_installer_version:
                raise ValueError("Steam installer notice version differs from the pinned manifest")
            if not LICENCE_REF.fullmatch(terms) and not canonical_expression(terms):
                raise ValueError("Steam installer distribution notice needs a reviewed licence identifier")
        elif arch == "-" and components[name] != {
                "version": version, "licences": terms, "notice_sha256": checksum}:
            raise ValueError(f"{name}: licence version, identifier or notice differs from the component record")
        if not re.fullmatch(r"[0-9a-f]{64}", checksum):
            raise ValueError(f"{name}: invalid notice digest")
        if arch != "-":
            needed.setdefault(checksum, set()).add((name, terms))
        else:
            needed.setdefault(checksum, set())
    with tarfile.open(archive, "r:gz") as tar:
        for member in tar:
            if not member.isfile() or member.name not in needed:
                raise ValueError("copyright archive has an unexpected or duplicate member")
            with tar.extractfile(member) as stream:
                data = stream.read()
            if not data.strip() or digest(data) != member.name:
                raise ValueError("copyright archive has an invalid notice")
            for name, terms in needed.pop(member.name):
                if terms and terms != package_terms(reviewed, name, data):
                    raise ValueError("package licence terms differ from the notice")
    if needed:
        raise ValueError("copyright archive is missing a notice")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    stages = parser.add_mutually_exclusive_group()
    stages.add_argument("--measure-graphics", nargs=2, type=Path, metavar=("RECEIPT", "SOURCES"))
    stages.add_argument("--verify-graphics", nargs=2, type=Path, metavar=("RECEIPT", "SOURCES"))
    parser.add_argument("--root", type=Path)
    parser.add_argument("--packages", type=Path)
    parser.add_argument("--write-packages", type=Path, metavar="OUTPUT",
                        help="write the package inventory of --root and stop")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--copyrights", type=Path)
    parser.add_argument("--candidate-manifest", type=Path)
    options = parser.parse_args()
    try:
        if options.measure_graphics:
            add_graphics_notices(*options.measure_graphics)
        elif options.verify_graphics:
            verify_graphics_notices(*options.verify_graphics)
            print("Graphics notices match the pinned sources")
        elif options.write_packages:
            if options.root is None:
                parser.error("--write-packages needs --root")
            write_packages(options.root, options.write_packages)
        else:
            if None in (options.root, options.packages, options.output, options.copyrights, options.candidate_manifest):
                parser.error("--root, --packages, --output, --copyrights and --candidate-manifest are required")
            rows, notices = inventory(options.root, options.packages)
            write_inventory(options.output, options.copyrights, rows, notices)
            verify_inventory(options.packages, options.output, options.copyrights,
                             direct_records(direct_rows(options.root)))
            pending = pending_names(rows)
            options.candidate_manifest.write_text(json.dumps({"pending_licences": pending}, indent=2) + "\n",
                                                  encoding="utf-8")
            package_rows = [row for row in rows if row[2] != "-"]
            print(f"Package licence names: {len(package_rows) - len(pending)}/{len(package_rows)} "
                  f"({len(pending)} pending: {', '.join(pending) or 'none'})")
            print(f"Copyright archive: {options.copyrights.stat().st_size} bytes ({len(notices)} notices)")
    except (OSError, ValueError, KeyError, subprocess.SubprocessError, tarfile.TarError) as error:
        parser.exit(1, f"licences.py: {error}\n")


if __name__ == "__main__":
    main()
