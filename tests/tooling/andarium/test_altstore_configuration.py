#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The AltStore configuration of Andarium is Release with a few stated differences.

Config/AltStore.xcconfig includes Config/Release.xcconfig (Andarium/README.md#configurations).
The cases ask `xcodebuild -showBuildSettings` of the tracked project and bind what the
configuration is for: it differs from Release in the settings it names and no others; its
bundle identifier is Release's with ".pal" appended; it compiles the DuskEmber icon where
every other configuration compiles DuskJade; the ALTSTORE and NO_JIT conditions and the
files that carry the JIT's words (the string tables and the notes about it) are its alone
to leave out; and it has no update notice, so Info.plist (read through the preprocessor
the way Xcode does) carries no stikdebug, altstore or sidestore URL scheme and no update
key, while Release still declares stikdebug and, where it names an update source, the rest.
It has no background mode either: the NO_BACKGROUND_MODES condition leaves out the choice of what Android does
behind the screen (Keep media playing and Picture in Picture), the window and the Now Playing card with their
frameworks, the call probe and the sound observers that only they serve, their string tables and notes, and
Info.plist declares no UIBackgroundModes where Release and Debug do.
The Swift files that hold the JIT surfaces leave their code out under NO_JIT, and a
structural scan of the sources as the AltStore build sees them (NO_JIT and ALTSTORE
defined, DEBUG not) finds no other surface that names the JIT: a new button, row or text
about it outside a `#if !NO_JIT` guard fails here. The AltStore bundle itself is checked
by the build.
"""

from __future__ import annotations

import argparse
import functools
import json
import plistlib
import re
import shutil
import subprocess
import sys
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "support"))
import tracked_tree  # noqa: E402

ROOT = Path(".")
PROJECT = "Andarium/Andarium.xcodeproj"
SCHEMES = f"{PROJECT}/xcshareddata/xcschemes"
# A reserved example host, stated on the command line so the machine's own local file takes no part.
UPDATE_HOST = "updates.example.com"
# The directories of the configuration; each local file that a tracked one includes has its example beside it.
CONFIG_DIRECTORIES = ("Andarium/Config", "GuestHost/Config")

# The settings of the application target that AltStore resolves differently from Release.
DIFFERENCES = {
    "APP_BUILD_NUMBER",
    "APP_ICON_NAME",
    "ASSETCATALOG_COMPILER_APPICON_NAME",
    "BUNDLE_IDENTIFIER_SUFFIX",
    "CURRENT_PROJECT_VERSION",
    "DISTRIBUTION_CONDITIONS",
    "DISTRIBUTION_EXCLUDED_SOURCE_FILE_NAMES",
    "DISTRIBUTION_PLIST_DEFINITION",
    "EXCLUDED_SOURCE_FILE_NAMES",
    "INFOPLIST_PREPROCESSOR_DEFINITIONS",
    "PRODUCT_BUNDLE_IDENTIFIER",
    "SWIFT_ACTIVE_COMPILATION_CONDITIONS",
    "VERSION_INFO_STRING",
}

# What each token-list setting may differ by, as (AltStore only, Release only). A setting that
# lists exclusions or conditions is compared token by token, so a further exclusion that only
# one of the two configurations has cannot hide behind the setting's name.
JIT_WORDS_FILES = ("JIT.xcstrings", "WhatsNewJIT.xcstrings", "WhatsNewJIT.json")
BACKGROUND_WORDS_FILES = (
    "Background.xcstrings",
    "WhatsNewBackground.xcstrings",
    "WhatsNewBackground.json",
)
LEFT_OUT_FILES = (*JIT_WORDS_FILES, *BACKGROUND_WORDS_FILES)
ALTSTORE_CONDITIONS = {"ALTSTORE", "NO_JIT", "NO_BACKGROUND_MODES"}
ALTSTORE_DEFINITIONS = {"NO_JIT=1", "NO_BACKGROUND_MODES=1"}
TOKEN_DIFFERENCES = {
    "EXCLUDED_SOURCE_FILE_NAMES": ({"DuskJade.icon", *LEFT_OUT_FILES}, {"DuskEmber.icon"}),
    "DISTRIBUTION_EXCLUDED_SOURCE_FILE_NAMES": (set(LEFT_OUT_FILES), set()),
    "SWIFT_ACTIVE_COMPILATION_CONDITIONS": (ALTSTORE_CONDITIONS, set()),
    "DISTRIBUTION_CONDITIONS": (ALTSTORE_CONDITIONS, set()),
    "INFOPLIST_PREPROCESSOR_DEFINITIONS": (ALTSTORE_DEFINITIONS, set()),
    "DISTRIBUTION_PLIST_DEFINITION": (ALTSTORE_DEFINITIONS, set()),
}

# The sources of the application target that the AltStore build compiles beside AndariumCore.
SURFACE_DIRECTORIES = (
    "Andarium/Andarium/Shared",
    "Andarium/Andarium/Live",
    "GuestHost/UI",
    "GuestHost/Sources",
)
# The words of the JIT in a string literal: a text, an identifier of a table, a log line.
JIT_WORDS = re.compile(r"jit|stikdebug", re.IGNORECASE)
# What the sources outside a NO_JIT guard may still say with those words, as (file, literal):
# the harness's own environment variable, the defaults key of the retired switch, and the names
# of the files of notes that only a build with the JIT bundles (loaded when present).
INERT_JIT_LITERALS = {
    ("Andarium/Andarium/Shared/Jit.swift", '"ANDARIUM_JIT"'),
    ("Andarium/Andarium/Shared/Jit.swift", '"andarium.jit"'),
    ("Andarium/Andarium/Shared/WhatsNewModel.swift", '"WhatsNewJIT"'),
}
# The resources whose words a person reads: the string catalogs and the notes.
RESOURCE_PATTERNS = (
    "Andarium/Localization/*.xcstrings",
    "Andarium/Andarium/Shared/*.json",
    "Andarium/AndariumCore/Sources/AndariumCore/Resources/*.xcstrings",
    "GuestHost/Core/Sources/GuestHostCore/Resources/*.xcstrings",
)
# The JIT's words in a resource a person can read, whole words: the licence text of a library
# whose name ends in "jit" is none.
JIT_RESOURCE_WORDS = re.compile(r"\bjit\b|stikdebug", re.IGNORECASE)
# What the AltStore build defines: the answer of a condition the scan cannot settle is None.
KNOWN_CONDITIONS = {
    "NO_JIT": True,
    "NO_BACKGROUND_MODES": True,
    "ALTSTORE": True,
    "DEBUG": False,
    "true": True,
    "false": False,
}

# Files that hold a JIT surface of the application; each leaves its code out under NO_JIT.
JIT_FILES = (
    "Andarium/Andarium/Live/JitDebugger.swift",
    "Andarium/Andarium/Shared/JitQuestionPanel.swift",
    "Andarium/Andarium/Shared/JitRunMark.swift",
    "Andarium/Andarium/Shared/JitStatusRow.swift",
    "GuestHost/UI/JitDisplayFrame.swift",
    "GuestHost/Sources/StikDebugLive.swift",
)

# Files that hold a surface or a path of the background modes only; each leaves its code out under
# NO_BACKGROUND_MODES. The window and the Now Playing card are the two that need a background mode of iOS:
# they are the only files that import AVKit and MediaPlayer.
BACKGROUND_FILES = (
    "Andarium/Andarium/Shared/BackgroundRows.swift",
    "Andarium/Andarium/Shared/BackgroundSection.swift",
    "Andarium/Andarium/Shared/BackgroundWords.swift",
    "Andarium/Andarium/Live/LiveCallProbe.swift",
    "Andarium/Andarium/Live/MediaBridgeChannel.swift",
    "Andarium/Andarium/Live/MediaChannel.swift",
    "Andarium/Andarium/Live/NowPlayingCenter.swift",
    "GuestHost/Sources/GuestPictureInPicture.swift",
)
# The types of those paths that sit in files the build compiles for other reasons: the sound observers and the
# launch settings of the background QoS and the sound cushion, each guarded where it is declared.
BACKGROUND_TYPES_IN_SHARED_FILES = (
    "AudioActivityBridge",
    "AudioCushionLaunch",
    "AudioSessionObserver",
    "BackgroundModesLaunch",
    "BackgroundQoSLaunch",
)
# The frameworks and system types of those paths: no source the AltStore build compiles may name one.
BACKGROUND_SYSTEM_WORDS = re.compile(
    r"\b(?:import\s+(?:AVKit|MediaPlayer|CallKit|BackgroundTasks)|AVPictureInPicture\w*|"
    r"AVSampleBufferDisplayLayer|MPNowPlaying\w*|MPRemoteCommand\w*|MPMediaItem\w*|CXCall\w*|BGTask\w*)\b"
)
# The words of the two modes in a resource a person can read: a choice, a note, a release note.
BACKGROUND_RESOURCE_WORDS = re.compile(
    r"keep media playing|picture in picture|music and podcasts|small window|pause android|"
    r"android pauses while you are away|dynamic island|under background on home",
    re.IGNORECASE,
)


def local_files() -> list[str]:
    """The developer-owned files the tracked configuration includes with `#include?`, as the
    names of their examples: a file that Git ignores and a checkout may hold."""
    found: set[str] = set()
    for directory in CONFIG_DIRECTORIES:
        for relative in tracked_tree.glob(ROOT, f"{directory}/*.xcconfig"):
            for line in (ROOT / relative).read_text(encoding="utf-8").splitlines():
                include = re.fullmatch(r'\s*#include\?\s+"([^"]+)"\s*', line)
                if include:
                    found.add(f"{directory}/{include.group(1)}.example")
    return sorted(found)


def local_setting_names() -> list[str]:
    """The settings that the local files give values, as the tracked examples of the files name them."""
    names: set[str] = set()
    for example in local_files():
        for line in (ROOT / example).read_text(encoding="utf-8").splitlines():
            assignment = re.fullmatch(r"\s*([A-Z][A-Z0-9_]*)\s*=.*", line)
            if assignment:
                names.add(assignment.group(1))
    return sorted(names)


def command_line_settings(update_host: str = "") -> list[str]:
    """What the cases state on the xcodebuild command line, which no xcconfig overrides: every
    setting of a local file, empty as in a checkout without the file (the tracked configuration
    leaves each empty), and the update source when a case asks for one. The verdict about the
    tracked configuration is then the same where an ignored local file is present."""
    stated = dict.fromkeys(local_setting_names(), "")
    stated["DEVELOPER_UPDATE_HOST"] = update_host
    stated["DEVELOPER_UPDATE_PATH"] = "/update.json" if update_host else ""
    return [f"{name}={value}" for name, value in sorted(stated.items())]


@functools.cache
def settings(
    target: str, configuration: str, update_host: str = "", stated: tuple[str, ...] = ()
) -> dict[str, str]:
    command = [
        "xcodebuild",
        "-project",
        str(ROOT / PROJECT),
        "-target",
        target,
        "-configuration",
        configuration,
        "-showBuildSettings",
        *command_line_settings(update_host),
        *stated,
    ]
    done = subprocess.run(
        command, check=True, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=180
    )
    found: dict[str, str] = {}
    for line in done.stdout.splitlines():
        name, separator, value = line.strip().partition(" = ")
        if separator or name.endswith(" ="):
            found[name.removesuffix(" =")] = value
    return found


def conditions(found: dict[str, str]) -> list[str]:
    return found["SWIFT_ACTIVE_COMPILATION_CONDITIONS"].split()


def info_plist(found: dict[str, str]) -> str:
    """Info.plist as the preprocessor leaves it for this configuration's definitions."""
    definitions = [f"-D{item}" for item in found["INFOPLIST_PREPROCESSOR_DEFINITIONS"].split()]
    path = Path(found["SRCROOT"]) / found["INFOPLIST_FILE"]
    done = subprocess.run(
        ["cc", "-E", "-P", "-traditional", "-undef", "-x", "c", *definitions, str(path)],
        check=True,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
    )
    return done.stdout


def _and(left: bool | None, right: bool | None) -> bool | None:
    if left is False or right is False:
        return False
    return None if left is None or right is None else True


def _or(left: bool | None, right: bool | None) -> bool | None:
    if left is True or right is True:
        return True
    return None if left is None or right is None else False


def condition_value(text: str) -> bool | None:
    """A compilation condition for the AltStore build: True, False, or None if it depends on more."""
    tokens = re.findall(r"&&|\|\||!|\(|\)|[A-Za-z_]\w*(?:\([^()]*\))?|\S", text)
    position = 0

    def peek() -> str:
        return tokens[position] if position < len(tokens) else ""

    def take() -> str:
        nonlocal position
        position += 1
        return tokens[position - 1]

    def disjunction() -> bool | None:
        value = conjunction()
        while peek() == "||":
            take()
            value = _or(value, conjunction())
        return value

    def conjunction() -> bool | None:
        value = negation()
        while peek() == "&&":
            take()
            value = _and(value, negation())
        return value

    def negation() -> bool | None:
        if peek() == "!":
            take()
            value = negation()
            return None if value is None else not value
        return atom()

    def atom() -> bool | None:
        token = take()
        if token == "(":
            value = disjunction()
            if peek() == ")":
                take()
            return value
        return KNOWN_CONDITIONS.get(token)

    return disjunction()


def as_the_altstore_build_sees(text: str) -> str:
    """The source with the branches of `#if` the AltStore build compiles out removed.

    A condition that depends on more than NO_JIT, NO_BACKGROUND_MODES, ALTSTORE and DEBUG keeps both
    branches.
    """
    kept: list[str] = []
    chain: list[tuple[bool, bool]] = []  # (the enclosing code is compiled, a branch was taken)
    active = True
    for line in text.splitlines():
        directive = re.match(r"\s*#(if|elseif|else|endif)\b(.*)", line)
        if not directive:
            if active:
                kept.append(line)
            continue
        kind, rest = directive.groups()
        if kind == "if":
            value = condition_value(rest)
            chain.append((active, value is True))
            active = active and value is not False
        elif kind == "elseif":
            parent, taken = chain[-1]
            value = condition_value(rest)
            chain[-1] = (parent, taken or value is True)
            active = parent and not taken and value is not False
        elif kind == "else":
            parent, taken = chain[-1]
            active = parent and not taken
        else:
            active, _ = chain.pop()
    return "\n".join(kept)


_STRING_OR_COMMENT = re.compile(
    r'("""(?:\\.|[^\\])*?"""|"(?:\\.|[^"\\\n])*")|//[^\n]*|/\*.*?\*/', re.DOTALL
)


def string_literals_of(text: str) -> list[str]:
    """The string literals of Swift source outside its comments."""
    return [
        found.group(1) for found in _STRING_OR_COMMENT.finditer(text) if found.group(1) is not None
    ]


def code_without_comments_and_strings(text: str) -> str:
    return _STRING_OR_COMMENT.sub(lambda found: '""' if found.group(1) else " ", text)


def resource_files(pattern: str) -> list[Path]:
    """The resources a pattern names among the files Git lists, never an ignored one."""
    return [ROOT / relative for relative in tracked_tree.glob(ROOT, pattern)]


def swift_files(directory: str) -> list[Path]:
    """The Swift sources below a directory among the files Git lists."""
    return [
        ROOT / relative
        for relative in tracked_tree.files(ROOT, directory)
        if relative.suffix == ".swift"
    ]


def shipped_texts(path: Path) -> list[str]:
    """What a resource shows: a catalog's keys and values (its comments are not shipped), a file as written."""
    if path.suffix != ".xcstrings":
        return [path.read_text(encoding="utf-8")]
    texts: list[str] = []

    def walk(node: object) -> None:
        if isinstance(node, dict):
            for key, child in node.items():
                if key == "value" and isinstance(child, str):
                    texts.append(child)
                elif key != "comment":
                    walk(child)
        elif isinstance(node, list):
            for child in node:
                walk(child)

    strings = json.loads(path.read_text(encoding="utf-8")).get("strings", {})
    texts += list(strings)
    walk(strings)
    return texts


def background_type_names() -> set[str]:
    """The types the files of the background modes declare at the top of the file, which no other source the
    AltStore build compiles may use."""
    names: set[str] = set()
    for name in BACKGROUND_FILES:
        text = code_without_comments_and_strings((ROOT / name).read_text())
        names.update(
            re.findall(
                r"^(?:\w+\s+)*?(?:struct|enum|class|actor|protocol)\s+(\w+)", text, re.MULTILINE
            )
        )
    names.update(BACKGROUND_TYPES_IN_SHARED_FILES)
    return names


def unguarded_background_surfaces(path: str, text: str, types: set[str]) -> list[str]:
    """What a source names of the background modes' own paths where the AltStore build compiles it: a type
    one of their files declares, or a framework or system type only they use."""
    code = code_without_comments_and_strings(as_the_altstore_build_sees(text))
    found = [
        f"{path}: uses {name}"
        for name in sorted(types)
        if re.search(rf"\b{re.escape(name)}\b", code)
    ]
    found += [f"{path}: names {word.group(0)}" for word in BACKGROUND_SYSTEM_WORDS.finditer(code)]
    return found


def jit_type_names() -> set[str]:
    """The JIT's own types: the Jit-named ones the files that are guarded as a whole declare."""
    names: set[str] = set()
    for name in JIT_FILES:
        text = (ROOT / name).read_text()
        names.update(
            re.findall(
                r"^\s*(?:\w+\s+)*?(?:struct|enum|class|actor)\s+(Jit\w*)", text, re.MULTILINE
            )
        )
    return names


def unguarded_jit_surfaces(path: str, text: str, types: set[str]) -> list[str]:
    """What a source names of the JIT where the AltStore build compiles it.

    A string literal with a word of the JIT that is not a known inert one, or a use of a type the
    JIT's surface files declare.
    """
    compiled = as_the_altstore_build_sees(text)
    found = [
        f"{path}: {literal}"
        for literal in string_literals_of(compiled)
        if JIT_WORDS.search(literal) and (path, literal) not in INERT_JIT_LITERALS
    ]
    code = code_without_comments_and_strings(compiled)
    found += [
        f"{path}: uses {name}"
        for name in sorted(types)
        if re.search(rf"\b{re.escape(name)}\b", code)
    ]
    return found


@unittest.skipUnless(shutil.which("xcodebuild") and shutil.which("cc"), "needs Xcode")
class AltStoreConfiguration(unittest.TestCase):
    def test_the_project_has_debug_release_and_altstore(self) -> None:
        done = subprocess.run(
            ["xcodebuild", "-list", "-project", str(ROOT / PROJECT)],
            check=True,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=180,
        )
        listing = done.stdout.split("Build Configurations:", 1)[1].split(
            "If no build configuration", 1
        )[0]
        self.assertEqual(sorted(listing.split()), ["AltStore", "Debug", "Release"])

    def test_a_local_file_cannot_change_what_the_cases_resolve(self) -> None:
        # Every local file the tracked configuration includes has its example, and the cases state
        # each setting of those examples on the command line, so a file an ignored checkout holds
        # (the update source's link hosts were the one the cases missed) takes no part.
        examples = local_files()
        self.assertGreaterEqual(len(examples), 4, examples)
        for example in examples:
            with self.subTest(example=example):
                self.assertTrue((ROOT / example).is_file(), f"{example} is not tracked")
        names = local_setting_names()
        for name in (
            "DEVELOPER_UPDATE_HOST",
            "DEVELOPER_UPDATE_PATH",
            "DEVELOPER_UPDATE_LINK_HOSTS",
            "DEVELOPER_X_HANDLE",
            "DEVELOPMENT_TEAM",
            "FEEDBACK_RECEIVER",
        ):
            self.assertIn(name, names)
        for update_host in ("", UPDATE_HOST):
            stated = command_line_settings(update_host)
            for name in names:
                self.assertEqual(sum(item.startswith(f"{name}=") for item in stated), 1, name)
        self.assertIn("DEVELOPER_UPDATE_LINK_HOSTS=", command_line_settings(UPDATE_HOST))
        self.assertIn(f"DEVELOPER_UPDATE_HOST={UPDATE_HOST}", command_line_settings(UPDATE_HOST))
        self.assertIn("DEVELOPER_UPDATE_HOST=", command_line_settings())

    def test_altstore_is_release_with_the_named_differences_and_no_others(self) -> None:
        altstore = settings("Andarium", "AltStore")
        release = settings("Andarium", "Release")
        different = {
            name
            for name in altstore.keys() | release.keys()
            if altstore.get(name, "").replace("AltStore", "Release") != release.get(name, "")
        }
        self.assertEqual(
            different - DIFFERENCES, set(), "AltStore differs from Release in more than it names"
        )
        # And each is a real difference: the configuration is not a copy of Release.
        self.assertEqual(DIFFERENCES - different, set())

    def test_altstore_and_release_differ_in_the_tokens_named_and_no_others(self) -> None:
        altstore = settings("Andarium", "AltStore")
        release = settings("Andarium", "Release")
        for name, (only_altstore, only_release) in TOKEN_DIFFERENCES.items():
            with self.subTest(name):
                a, r = set(altstore.get(name, "").split()), set(release.get(name, "").split())
                self.assertEqual(a - r, only_altstore, f"{name}: what only AltStore has")
                self.assertEqual(r - a, only_release, f"{name}: what only Release has")
        # The other settings that differ are not lists of exclusions or conditions.
        unnamed = DIFFERENCES - TOKEN_DIFFERENCES.keys()
        self.assertEqual(
            unnamed,
            {
                "APP_BUILD_NUMBER",
                "APP_ICON_NAME",
                "ASSETCATALOG_COMPILER_APPICON_NAME",
                "BUNDLE_IDENTIFIER_SUFFIX",
                "CURRENT_PROJECT_VERSION",
                "PRODUCT_BUNDLE_IDENTIFIER",
                "VERSION_INFO_STRING",
            },
        )

    def test_altstores_build_number_is_above_releases(self) -> None:
        numbers = {
            configuration: int(settings("Andarium", configuration)["CURRENT_PROJECT_VERSION"])
            for configuration in ("Debug", "Release", "AltStore")
        }
        self.assertEqual(numbers["Debug"], numbers["Release"])
        self.assertGreater(numbers["AltStore"], numbers["Release"])

    def test_the_bundle_identifier_is_releases_with_pal_appended(self) -> None:
        release = settings("Andarium", "Release")["PRODUCT_BUNDLE_IDENTIFIER"]
        self.assertEqual(settings("Andarium", "Debug")["PRODUCT_BUNDLE_IDENTIFIER"], release)
        self.assertEqual(
            settings("Andarium", "AltStore")["PRODUCT_BUNDLE_IDENTIFIER"], release + ".pal"
        )
        self.assertEqual(
            settings("AndariumPreview", "AltStore")["PRODUCT_BUNDLE_IDENTIFIER"],
            settings("AndariumPreview", "Release")["PRODUCT_BUNDLE_IDENTIFIER"],
        )

    def test_the_altstore_conditions_are_altstores_alone(self) -> None:
        altstore = conditions(settings("Andarium", "AltStore"))
        self.assertIn("ALTSTORE", altstore)
        self.assertIn("NO_JIT", altstore)
        self.assertIn("NO_BACKGROUND_MODES", altstore)
        release = conditions(settings("Andarium", "Release"))
        self.assertEqual([item for item in altstore if item not in ALTSTORE_CONDITIONS], release)
        for target, configuration in (
            ("Andarium", "Debug"),
            ("Andarium", "Release"),
            ("AndariumPreview", "Debug"),
            ("AndariumPreview", "AltStore"),
        ):
            with self.subTest(target=target, configuration=configuration):
                found = conditions(settings(target, configuration))
                for condition in ALTSTORE_CONDITIONS:
                    self.assertNotIn(condition, found)

    def test_one_setting_decides_who_carries_the_main_threads_record(self) -> None:
        def carried(configuration: str, *stated: str) -> bool:
            found = settings("Andarium", configuration, stated=stated)
            answers = {
                "MAIN_THREAD_WATCH" in found.get(name, "").split()
                for name in ("SWIFT_ACTIVE_COMPILATION_CONDITIONS", "GCC_PREPROCESSOR_DEFINITIONS")
            }
            self.assertEqual(len(answers), 1, "Swift and Objective-C++ differ")
            return answers.pop()

        for configuration in ("Release", "AltStore"):
            for value in ("", "MAIN_THREAD_WATCH"):
                with self.subTest(configuration=configuration, value=value):
                    stated = f"MAIN_THREAD_WATCH_CONDITION={value}"
                    self.assertEqual(carried(configuration, stated), value != "")
            with self.subTest(configuration=configuration):
                self.assertTrue(carried(configuration), "Release.xcconfig has the value")
        self.assertFalse(carried("Debug"))

    def test_the_icon_is_duskember_in_altstore_and_duskjade_everywhere_else(self) -> None:
        for target, configuration, icon, other in (
            ("Andarium", "Debug", "DuskJade", "DuskEmber"),
            ("Andarium", "Release", "DuskJade", "DuskEmber"),
            ("Andarium", "AltStore", "DuskEmber", "DuskJade"),
            ("AndariumPreview", "AltStore", "DuskJade", "DuskEmber"),
        ):
            with self.subTest(target=target, configuration=configuration):
                found = settings(target, configuration)
                self.assertEqual(found["APP_ICON_NAME"], icon)
                self.assertEqual(found["ASSETCATALOG_COMPILER_APPICON_NAME"], icon)
                excluded = found["EXCLUDED_SOURCE_FILE_NAMES"].split()
                self.assertIn(f"{other}.icon", excluded)
                self.assertNotIn(f"{icon}.icon", excluded)
                self.assertEqual(found["ASSETCATALOG_COMPILER_INCLUDE_ALL_APPICON_ASSETS"], "NO")

    def test_the_resources_altstore_keeps_are_many_and_hold_no_word_of_the_jit_or_the_modes(
        self,
    ) -> None:
        kept = [
            path
            for pattern in RESOURCE_PATTERNS
            for path in resource_files(pattern)
            if path.name not in LEFT_OUT_FILES
        ]
        self.assertGreater(len(kept), 8)
        for path in kept:
            with self.subTest(path.name):
                self.assertEqual(
                    [text for text in shipped_texts(path) if JIT_RESOURCE_WORDS.search(text)], []
                )
                self.assertEqual(
                    [
                        text
                        for text in shipped_texts(path)
                        if BACKGROUND_RESOURCE_WORDS.search(text)
                    ],
                    [],
                )

    def test_the_files_with_the_words_of_the_jit_and_the_modes_are_left_out_of_altstore_alone(
        self,
    ) -> None:
        for target, configuration, left_out in (
            ("Andarium", "Debug", False),
            ("Andarium", "Release", False),
            ("Andarium", "AltStore", True),
            ("AndariumPreview", "AltStore", False),
        ):
            with self.subTest(target=target, configuration=configuration):
                excluded = settings(target, configuration)["EXCLUDED_SOURCE_FILE_NAMES"].split()
                for name in LEFT_OUT_FILES:
                    self.assertEqual(name in excluded, left_out, name)

    def test_the_jits_words_are_in_the_files_altstore_leaves_out_and_in_no_other_resource(
        self,
    ) -> None:
        carrying: set[str] = set()
        for pattern in RESOURCE_PATTERNS:
            for path in resource_files(pattern):
                if any(JIT_RESOURCE_WORDS.search(text) for text in shipped_texts(path)):
                    carrying.add(path.name)
        self.assertEqual(carrying, set(JIT_WORDS_FILES))

    def test_the_words_of_the_modes_are_in_the_files_altstore_leaves_out_and_in_no_other_resource(
        self,
    ) -> None:
        carrying: set[str] = set()
        for pattern in RESOURCE_PATTERNS:
            for path in resource_files(pattern):
                if any(BACKGROUND_RESOURCE_WORDS.search(text) for text in shipped_texts(path)):
                    carrying.add(path.name)
        self.assertEqual(carrying, set(BACKGROUND_WORDS_FILES))

    def test_only_release_reads_an_update_source(self) -> None:
        release = settings("Andarium", "Release", UPDATE_HOST)
        self.assertEqual(release["UPDATE_SOURCE_HOST"], UPDATE_HOST)
        self.assertIn("UPDATE_NOTICE=1", release["INFOPLIST_PREPROCESSOR_DEFINITIONS"].split())
        for configuration in ("Debug", "AltStore"):
            with self.subTest(configuration=configuration):
                found = settings("Andarium", configuration, UPDATE_HOST)
                self.assertEqual(found.get("UPDATE_SOURCE_HOST", ""), "")
                self.assertEqual(found.get("UPDATE_LINK_HOSTS", ""), "")
                definitions = found["INFOPLIST_PREPROCESSOR_DEFINITIONS"].split()
                self.assertNotIn("UPDATE_NOTICE=1", definitions)
                self.assertIn("UPDATE_OFF=1", definitions)

    def test_altstore_info_plist_has_no_jit_scheme_no_update_scheme_and_no_update_key(self) -> None:
        text = info_plist(settings("Andarium", "AltStore", UPDATE_HOST))
        plistlib.loads(text.encode())  # well formed once the preprocessor is done
        for word in (
            "stikdebug",
            "altstore",
            "sidestore",
            "LSApplicationQueriesSchemes",
            "UpdateSourceHost",
            "UpdateSourcePath",
            "UpdateLinkHosts",
            "UpdateAppIdentifier",
        ):
            self.assertNotIn(word, text)

    def test_altstore_info_plist_declares_no_background_mode_and_release_and_debug_declare_audio(
        self,
    ) -> None:
        altstore = plistlib.loads(
            info_plist(settings("Andarium", "AltStore", UPDATE_HOST)).encode()
        )
        self.assertNotIn("UIBackgroundModes", altstore)
        for configuration in ("Release", "Debug"):
            with self.subTest(configuration=configuration):
                found = plistlib.loads(info_plist(settings("Andarium", configuration)).encode())
                self.assertEqual(found["UIBackgroundModes"], ["audio"])
        # Nothing else of Info.plist is the background modes' business: the keys of the two
        # configurations differ by the ones the update source and the JIT name, and no more.
        release = plistlib.loads(info_plist(settings("Andarium", "Release", UPDATE_HOST)).encode())
        self.assertEqual(
            set(release) - set(altstore),
            {
                "LSApplicationQueriesSchemes",
                "UIBackgroundModes",
                "UpdateAppIdentifier",
                "UpdateLinkHosts",
                "UpdateSourceHost",
                "UpdateSourcePath",
            },
        )
        self.assertEqual(set(altstore) - set(release), set())

    def test_release_info_plist_still_declares_stikdebug_and_the_update_source(self) -> None:
        with_source = info_plist(settings("Andarium", "Release", UPDATE_HOST))
        plistlib.loads(with_source.encode())
        for word in (
            "LSApplicationQueriesSchemes",
            "stikdebug",
            "altstore",
            "sidestore",
            "UpdateSourceHost",
        ):
            self.assertIn(word, with_source)
        # With no source named, Release declares stikdebug alone, as before.
        without = info_plist(settings("Andarium", "Release"))
        self.assertIn("stikdebug", without)
        for word in ("altstore", "sidestore", "UpdateSourceHost"):
            self.assertNotIn(word, without)
        self.assertIn("stikdebug", info_plist(settings("Andarium", "Debug")))

    def test_the_jit_surfaces_leave_their_code_out_under_no_jit(self) -> None:
        for name in JIT_FILES:
            with self.subTest(name):
                lines = [line for line in (ROOT / name).read_text().splitlines() if line.strip()]
                code = [line for line in lines if not line.startswith("//")]
                self.assertEqual(code[0], "#if !NO_JIT")
                self.assertEqual(code[-1], "#endif")
                self.assertEqual(code.count("#if !NO_JIT"), 1, "one block holds the whole file")

    def test_the_files_of_the_background_modes_leave_their_code_out_under_no_background_modes(
        self,
    ) -> None:
        for name in BACKGROUND_FILES:
            with self.subTest(name):
                lines = [line for line in (ROOT / name).read_text().splitlines() if line.strip()]
                code = [line for line in lines if not line.startswith("//")]
                self.assertEqual(code[0], "#if !NO_BACKGROUND_MODES")
                self.assertEqual(code[-1], "#endif")
                self.assertEqual(
                    code.count("#if !NO_BACKGROUND_MODES"), 1, "one block holds the whole file"
                )
        # LiveBackground keeps a class of its name that does nothing: the window is out of the build.
        text = (ROOT / "Andarium/Andarium/Live/LiveBackground.swift").read_text()
        self.assertIn("#if !NO_BACKGROUND_MODES", text)
        compiled = as_the_altstore_build_sees(text)
        self.assertIn("final class LiveBackground", compiled)
        self.assertEqual(
            unguarded_background_surfaces("LiveBackground.swift", text, background_type_names()), []
        )

    def test_no_other_source_names_a_path_of_the_background_modes_where_altstore_compiles_it(
        self,
    ) -> None:
        types = background_type_names()
        self.assertTrue(
            {
                "BackgroundModeRow",
                "BackgroundSection",
                "BackgroundWords",
                "GuestPictureInPicture",
                "GuestPictureInPictureAnchor",
                "LiveCallProbe",
                "MediaChannel",
                "MediaBridgeChannel",
                "NowPlayingCenter",
                *BACKGROUND_TYPES_IN_SHARED_FILES,
            }
            <= types
        )
        found: list[str] = []
        for directory in SURFACE_DIRECTORIES:
            for path in swift_files(directory):
                relative = path.relative_to(ROOT).as_posix()
                found += unguarded_background_surfaces(relative, path.read_text(), types)
        self.assertEqual(
            found, [], "a path of the background modes outside a `#if !NO_BACKGROUND_MODES` guard"
        )

    def test_the_scan_finds_a_use_of_the_window_or_the_card_and_leaves_a_guarded_one(self) -> None:
        types = {"NowPlayingCenter", "GuestPictureInPicture"}
        unguarded = (
            "let center = NowPlayingCenter(sink: sink)\nlet window = GuestPictureInPicture()\n"
        )
        self.assertEqual(
            unguarded_background_surfaces("Run.swift", unguarded, types),
            ["Run.swift: uses GuestPictureInPicture", "Run.swift: uses NowPlayingCenter"],
        )
        for source in (
            "import AVKit\n",
            "import MediaPlayer\n",
            "let controller: AVPictureInPictureController?\n",
            "MPRemoteCommandCenter.shared()\n",
            "info[MPMediaItemPropertyTitle] = title\n",
            "import CallKit\n",
            "let observer = CXCallObserver()\n",
            "import BackgroundTasks\n",
            "BGTaskScheduler.shared.register()\n",
        ):
            with self.subTest(source):
                self.assertNotEqual(unguarded_background_surfaces("Run.swift", source, types), [])
        guarded = f"#if !NO_BACKGROUND_MODES\n{unguarded}import AVKit\n#endif\n"
        self.assertEqual(unguarded_background_surfaces("Run.swift", guarded, types), [])
        # The else branch of the guard is what the AltStore build compiles; comments and strings are no use.
        elsewhere = "#if !NO_BACKGROUND_MODES\nA()\n#else\nNowPlayingCenter()\n#endif\n"
        self.assertEqual(
            unguarded_background_surfaces("Run.swift", elsewhere, types),
            ["Run.swift: uses NowPlayingCenter"],
        )
        words = '// NowPlayingCenter\nText("Picture in Picture")\n'
        self.assertEqual(unguarded_background_surfaces("Run.swift", words, types), [])

    def test_no_other_surface_names_the_jit_where_the_altstore_build_compiles_it(self) -> None:
        types = jit_type_names()
        self.assertTrue({"JitStatusRow", "JitQuestionPanel", "JitRunMark", "JitDebugger"} <= types)
        scanned = 0
        found: list[str] = []
        for directory in SURFACE_DIRECTORIES:
            for path in swift_files(directory):
                relative = path.relative_to(ROOT).as_posix()
                found += unguarded_jit_surfaces(relative, path.read_text(), types)
                scanned += 1
        self.assertGreater(scanned, 100)
        self.assertEqual(found, [], "a surface of the JIT outside a `#if !NO_JIT` guard")
        # The inert ones listed are still in their files: the list does not outlive them.
        for relative, literal in sorted(INERT_JIT_LITERALS):
            self.assertIn(literal, (ROOT / relative).read_text(), relative)

    def test_the_scan_finds_a_new_jit_button_row_or_text_and_leaves_a_guarded_one(self) -> None:
        types = {"JitStatusRow"}
        unguarded = 'VStack {\n    Button("Turn on JIT") { turnOn() }\n}\n'
        self.assertEqual(
            unguarded_jit_surfaces("Home.swift", unguarded, types), ['Home.swift: "Turn on JIT"']
        )
        for source in (
            'Text("Opens when StikDebug is ready.")',
            'Label("Use the JIT", systemImage: "bolt")',
            'String(localized: "Open", table: "JIT")',
            'Text(verbatim: "jit")',
            "JitStatusRow(look: look)",
            "let row = JitStatusRow.self",
        ):
            with self.subTest(source):
                self.assertNotEqual(unguarded_jit_surfaces("Home.swift", source, types), [])
        guarded = f"#if !NO_JIT\n{unguarded}JitStatusRow(look: look)\n#endif\n"
        self.assertEqual(unguarded_jit_surfaces("Home.swift", guarded, types), [])
        # The else branch of the guard is what the AltStore build compiles.
        elsewhere = '#if !NO_JIT\nA()\n#else\nButton("JIT is off") {}\n#endif\n'
        self.assertEqual(
            unguarded_jit_surfaces("Home.swift", elsewhere, types), ['Home.swift: "JIT is off"']
        )
        # A guard in the other sense compiles its code in, and nesting keeps the outer guard.
        inside = '#if NO_JIT\nText("JIT is off")\n#endif\n'
        self.assertEqual(len(unguarded_jit_surfaces("Home.swift", inside, types)), 1)
        nested = '#if !NO_JIT\n#if DEBUG\nText("JIT")\n#else\nText("JIT")\n#endif\n#endif\n'
        self.assertEqual(unguarded_jit_surfaces("Home.swift", nested, types), [])
        # Words in a comment are no surface; a condition that is not the build's keeps both branches.
        commented = '// "Turn on JIT" is not here\n/* Text("JIT") */\nText("Done") // JIT\n'
        self.assertEqual(unguarded_jit_surfaces("Home.swift", commented, types), [])
        undecided = '#if os(iOS)\nText("JIT")\n#endif\n'
        self.assertEqual(len(unguarded_jit_surfaces("Home.swift", undecided, types)), 1)
        debug = '#if DEBUG\nText("JIT")\n#endif\n'
        self.assertEqual(unguarded_jit_surfaces("Home.swift", debug, types), [])

    def test_conditions_are_settled_for_the_altstore_build(self) -> None:
        for text, value in (
            ("NO_JIT", True),
            ("!NO_JIT", False),
            ("NO_BACKGROUND_MODES", True),
            ("!NO_BACKGROUND_MODES", False),
            ("ALTSTORE", True),
            ("DEBUG", False),
            ("!DEBUG", True),
            ("!targetEnvironment(simulator) && !NO_JIT", False),
            ("targetEnvironment(simulator) || NO_JIT", True),
            ("targetEnvironment(simulator)", None),
            ("os(iOS) && !NO_JIT", False),
            ("(DEBUG || os(iOS)) && ALTSTORE", None),
        ):
            with self.subTest(text):
                self.assertIs(condition_value(text), value)

    def test_the_altstore_scheme_profiles_and_archives_altstore_and_the_others_keep_theirs(
        self,
    ) -> None:
        def actions(name: str) -> dict[str, str]:
            tree = ET.parse(ROOT / SCHEMES / name)
            return {
                child.tag: child.get("buildConfiguration", "")
                for child in tree.getroot()
                if child.get("buildConfiguration")
            }

        altstore = actions("AndariumAltStore.xcscheme")
        self.assertEqual(altstore["ArchiveAction"], "AltStore")
        self.assertEqual(altstore["ProfileAction"], "AltStore")
        self.assertEqual(altstore["LaunchAction"], "AltStore")
        self.assertEqual(actions("Andarium.xcscheme")["ArchiveAction"], "Release")
        self.assertEqual(actions("Andarium.xcscheme")["ProfileAction"], "Release")
        # The same application is built: the scheme names the Andarium target and no other.
        text = (ROOT / SCHEMES / "AndariumAltStore.xcscheme").read_text()
        self.assertEqual(set(re.findall(r'BlueprintName = "([^"]*)"', text)), {"Andarium"})


def main() -> int:
    global ROOT
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[3])
    args, rest = parser.parse_known_args()
    ROOT = args.root
    return 0 if unittest.main(argv=[sys.argv[0], *rest], exit=False).result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
