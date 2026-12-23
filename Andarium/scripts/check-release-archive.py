#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check a built Andarium application that is about to be archived.

An archive of the Release or AltStore configuration
(Andarium/README.md#configurations) is the build that is handed out. The build phase "Check embedded artifacts" runs
this script beside scripts/check-embedded-artifacts.py when the action is an
archive, and no other build is checked. The application must:

  - link to the developer's profile on X (Follow developer on X) only with a
    handle of the developer's own: the build writes the handle to Info.plist
    under AndariumFollowXHandle where the ignored local configuration names
    one. No key, or an empty one, is no link. A handle that is not a handle of
    X (1 to 15 letters, digits and underscores), and the placeholder that
    Config/Developer.local.xcconfig.example names, in any letter case, are
    refused: a copy of the example that nobody edited would otherwise ship a
    link to it;
  - offer Send feedback (the email sheet) only to a receiver of the maker's own:
    the build writes the address to Info.plist under AndariumFeedbackAddress
    where the ignored local configuration names one. No key, or an empty one, is
    no Send feedback. An address the mail cannot go to (the shape of
    SendFeedbackMail.isWellFormed), the reserved example domains that
    Config/Feedback.local.xcconfig.example names and the reserved top-level
    domains .example, .invalid, .localhost and .test, in any letter case, are
    refused: a copy of the example that nobody edited would otherwise send the
    mail to it;
  - read the version file of its updates (the update notice) only at the
    maker's own address: the build writes the host, the path and the link
    hosts to Info.plist under UpdateSourceHost, UpdateSourcePath and
    UpdateLinkHosts where the ignored local configuration names a host. No key,
    or an empty host, is no notice. An address the notice cannot read (a host
    or path that is not well formed), the reserved example domains that
    GuestHost/Config/Update.local.xcconfig.example names, in any letter case
    (also as a link host), an original identifier that is not the bundle's own
    (UpdateAppIdentifier) and a bundle that cannot ask the system for AltStore
    and SideStore (LSApplicationQueriesSchemes) are refused: a copy of the
    example that nobody edited would otherwise ship a read of it;
  - keep nothing of the machine that built it in the host code of its
    executable and of each embedded framework: no path under a home
    directory, on a mounted volume or in a temporary build directory, whatever
    the account or volume is called (only a printf conversion, a regular
    expression or a placeholder such as <user> is no name; the guest's own
    sections, which carry a kernel built elsewhere, are not host code), and no
    linker debug map in an embedded framework (the executable's is stripped when
    Xcode archives);
  - carry no test bundle and none of the frameworks and libraries that run
    one (XCTest, XCUIAutomation, Swift Testing, and the other test libraries of
    the SDK's developer directory), embedded or not: a load command of an
    executable or framework that names one is refused as well; and
  - link no test-support library (AndariumCoreTestSupport and its like): the
    code only tests and the probe tools use. Linkage is read from the load
    commands and the symbols and strings of the code; the paths of a debug
    map (a Derived Data directory called after a library) are no evidence.
  - carry no setting that only the Simulator's runtimes read, such as the
    silent audio output a test run asks for (KERNARIUM_AUDIO_OUTPUT): the name
    is in the code of no executable or embedded framework of an archive, which
    holds the device's slices alone.
  - carry no launch setting that only a Debug or measurement build reads
    (ANDARIUM_SPEECH_CHECK, KERNARIUM_COLD_METAL_CACHE): a Release build
    compiles it out.
  - carry nothing of Bluetooth: no usage text (NSBluetoothAlwaysUsageDescription
    or NSBluetoothPeripheralUsageDescription) in Info.plist, no UIBackgroundModes
    entry and no UIRequiredDeviceCapabilities entry that names Bluetooth,
    whether the array lists it or the dictionary sets it true or false, and no
    load command for the system's CoreBluetooth (its install name, strong or
    weak) in any slice of the application's executable, of a dylib beside it
    (where a debug build keeps the code) or of an embedded framework. The
    application's executable must exist and be a Mach-O.
  - carry what Face ID in Android needs, and nothing else of it: the usage text
    (NSFaceIDUsageDescription) in Info.plist is the one the application
    states, and the application's code (its executable, or the dylib beside it
    where a debug build keeps the code) loads the system's LocalAuthentication
    in every slice. Without the text iOS refuses the first check; without
    the framework the text promises a feature the code does not have.

Every slice of a universal binary (either layout) is read with its own guest
sections. A binary this check does not read is refused by name: a static
archive, a 32-bit or byte-swapped Mach-O, a universal binary with a slice
that is not a 64-bit Mach-O or with no arm64 slice, a Mach-O cut short of its
header, and one whose load commands do not fit in it (a command smaller than
its own header or past the end of its commands, or more commands than their
size holds).

An archive and an explicit install of Release or AltStore both run the build
phase (Xcode gives both the action install), and both produce what is handed
out, so both are checked. AltStore has no update notice and no JIT of its own,
so it carries no UpdateSourceHost (no notice is no key) and no stikdebug scheme;
the rules above hold for it unchanged.

AltStore has no background mode of the application either, and the build phase
says which configuration it checks (--configuration "$CONFIGURATION"): an
archive of it must

  - declare none of the keys that keep an application running or waking behind
    the screen (UIBackgroundModes, WKBackgroundModes,
    BGTaskSchedulerPermittedIdentifiers), and ask for no location always
    (NSLocationAlwaysAndWhenInUseUsageDescription,
    NSLocationAlwaysUsageDescription), in any Info.plist of the bundle, the
    application's own, a nested bundle's and an extension's, whatever the key
    holds;
  - load none of AVKit (the Picture in Picture window), MediaPlayer (the Now
    Playing card and the remote commands), CallKit (the call probe of a guest
    kept behind the screen) and BackgroundTasks, by a load command of any
    slice of any Mach-O file of the bundle (the executable, its debug dylib,
    every embedded framework and every other library, found by walking the
    bundle);
  - carry in the host code of any slice of any of those files the name of none
    of the types that make the choice of what Android does behind the screen,
    its window, its card and its call probe (BACKGROUND_CODE_NAMES: the Swift
    type names the binary holds as strings, whatever the build strips of its
    symbols), and none of the system's types a binary names that uses them
    (BACKGROUND_API_NAMES: the Picture in Picture controller, the Now Playing
    center, the remote command center, the remote control events and the
    background task scheduler); and
  - carry none of the words of those surfaces in any string table or
    release-note file of the bundle, whatever the file is called and however
    it is compiled (a property list, or text): the words are the keys of
    Localization/Background.xcstrings and Localization/WhatsNewBackground.xcstrings
    and the ids of Andarium/Shared/WhatsNewBackground.json (--sources names
    another Andarium directory), read from the source tree this script is in,
    and a bundle is refused when they cannot be read. The tables and the file
    that carry them (Background and WhatsNewBackground, as .strings,
    .stringsdict, .loctable, .xcstrings or .json) are refused by name too.

Release carries them, and its Info.plist declares the audio mode: nothing of
this applies to it or to Debug.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import os
import plistlib
import re
import struct
import sys
from collections.abc import Iterator
from pathlib import Path

# No archive carries Bluetooth: the Info.plist keys of its usage texts and the
# framework that is Core Bluetooth.
BLUETOOTH_USAGE_KEYS = (
    "NSBluetoothAlwaysUsageDescription",
    "NSBluetoothPeripheralUsageDescription",
)
CORE_BLUETOOTH = "CoreBluetooth.framework"
# The install names of the system's framework, which is what a load command of
# the application's code names: a library of any other path that happens to be
# called CoreBluetooth is not the radio.
CORE_BLUETOOTH_INSTALL_NAMES = (
    "/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth",
    "/System/Library/Frameworks/CoreBluetooth.framework/Versions/A/CoreBluetooth",
)

# Face ID in Android: the usage text Info.plist carries (the app target's
# INFOPLIST_KEY_NSFaceIDUsageDescription, which a test holds equal to this one) and
# the install names of the system's framework that asks iOS.
FACE_ID_USAGE_KEY = "NSFaceIDUsageDescription"
FACE_ID_USAGE_TEXT = (
    "Andarium uses Face ID only when you turn on Face ID in Android, "
    "so that apps in the virtual machine can check it's you."
)
LOCAL_AUTHENTICATION = "LocalAuthentication.framework"
LOCAL_AUTHENTICATION_INSTALL_NAMES = (
    "/System/Library/Frameworks/LocalAuthentication.framework/LocalAuthentication",
    "/System/Library/Frameworks/LocalAuthentication.framework/Versions/A/LocalAuthentication",
)
# What an AltStore archive carries of the background modes: none (see the docstring). The keys of an Info.plist
# that keep an application running or waking behind the screen or ask for the location always; the system
# frameworks only the window (AVKit), the card and its remote commands (MediaPlayer), the call probe (CallKit)
# and the task scheduler (BackgroundTasks) load; the Swift types of the surfaces as the code spells them, and the
# system's types a binary that uses them names; and the tables and the release-note file of their words.
BACKGROUND_KEYS = (
    "UIBackgroundModes",
    "WKBackgroundModes",
    "BGTaskSchedulerPermittedIdentifiers",
    "NSLocationAlwaysAndWhenInUseUsageDescription",
    "NSLocationAlwaysUsageDescription",
)
BACKGROUND_FRAMEWORKS = (
    "AVKit.framework",
    "MediaPlayer.framework",
    "CallKit.framework",
    "BackgroundTasks.framework",
)
BACKGROUND_CODE_NAMES = (
    b"AlbumArtImage",
    b"AudioActivityBridge",
    b"AudioCushionLaunch",
    b"AudioSessionObserver",
    b"BackgroundModeRow",
    b"BackgroundModesLaunch",
    b"BackgroundQoSLaunch",
    b"BackgroundSection",
    b"BackgroundWords",
    b"GuestPictureInPicture",
    b"LiveCallProbe",
    b"MediaBridgeChannel",
    b"MediaChannel",
    b"MediaMinuteSync",
    b"NowPlayingCenter",
    b"PictureInPictureFeed",
    b"PictureInPictureWindow",
    b"RemoteCommandSurface",
    b"StoredMediaApps",
    b"SystemNowPlayingInfo",
    b"SystemRemoteCommands",
)
# A binary that uses the system's side of those surfaces names its types and selectors whatever the build strips.
BACKGROUND_API_NAMES = (
    b"AVPictureInPictureController",
    b"BGTaskScheduler",
    b"CXCallObserver",
    b"MPNowPlayingInfoCenter",
    b"MPRemoteCommandCenter",
    b"beginReceivingRemoteControlEvents",
)
# The tables and the release-note file of the surfaces' words, by name, in each form the build or a person may
# leave them in: the catalogs, their compiled tables, the plural tables and the release notes.
BACKGROUND_TABLES = re.compile(
    r"(?:Background\.(?:strings(?:dict)?|xcstrings|loctable)"
    r"|WhatsNewBackground\.(?:strings(?:dict)?|xcstrings|loctable|json))\Z"
)
# The files that hold words, whatever they are called: the words of the surfaces are looked for in these.
BACKGROUND_WORD_FILES = (".strings", ".stringsdict", ".loctable", ".xcstrings", ".json")
# Where the words of the surfaces are kept, below the Andarium directory (the one this script is in).
BACKGROUND_CATALOGS = (
    "Localization/Background.xcstrings",
    "Localization/WhatsNewBackground.xcstrings",
)
BACKGROUND_NOTES = "Andarium/Shared/WhatsNewBackground.json"
CONFIGURATIONS = ("Debug", "Release", "AltStore")

# The Info.plist key the build writes the handle to
# (Andarium/Config/Andarium.xcconfig).
FOLLOW_X_KEY = "AndariumFollowXHandle"
# The shape of a handle of X, the same rules as FollowXProfile.isWellFormed.
FOLLOW_X_HANDLE = re.compile(r"[A-Za-z0-9_]{1,15}")
# What Config/Developer.local.xcconfig.example names, and the handle the tests
# and the screen captures state: no archive links to it.
FOLLOW_X_EXAMPLE = "example_handle"


# The Info.plist key the build writes the Send feedback receiver to
# (Andarium/Config/Andarium.xcconfig), and the shape SendFeedbackMail.isWellFormed
# accepts: a local part of 1 to 64 letters, digits and `. _ % + -` that starts and
# ends with a letter or digit and has no two dots in a row, then dot-separated
# labels of 1 to 63 letters, digits and hyphens (none starts or ends with a
# hyphen), the last of 2 or more letters; 254 bytes at most.
FEEDBACK_KEY = "AndariumFeedbackAddress"
FEEDBACK_ADDRESS = re.compile(
    r"[A-Za-z0-9](?:[A-Za-z0-9._%+-]{0,62}[A-Za-z0-9])?@"
    r"(?:[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\.)+[A-Za-z]{2,63}"
)


# The Info.plist keys the build writes the update notice's address to
# (GuestHost/Config/Update.xcconfig, GuestHost/Core's UpdateConfiguration).
UPDATE_HOST_KEY = "UpdateSourceHost"
UPDATE_PATH_KEY = "UpdateSourcePath"
UPDATE_LINK_HOSTS_KEY = "UpdateLinkHosts"
UPDATE_IDENTIFIER_KEY = "UpdateAppIdentifier"
UPDATE_SCHEMES_KEY = "LSApplicationQueriesSchemes"
# The sideloading apps the notice asks the system about.
UPDATE_SCHEMES = ("altstore", "sidestore")
# What Update.local.xcconfig.example names: the domains RFC 2606 reserves.
UPDATE_EXAMPLE_DOMAINS = ("example.com", "example.org", "example.net")
# The top-level domains RFC 2606 and RFC 6761 reserve: no mailbox is at one, so
# a receiver there is a placeholder whatever its name.
PLACEHOLDER_TLDS = ("example", "invalid", "localhost", "test")


# What a path names about the machine that built the code: the account whose
# home directory held the checkout, the volume that held the checkout or the
# dependency prefixes, and the build's temporary directories. A bare
# "/Volumes/" or a format such as "/Volumes/%s" is no path of a build and does
# not match.
# The name of an account or a volume is any run of the characters a path
# component can hold (spaces, brackets, parentheses and non-ASCII bytes
# included), up to the limit of a component, that does not start with a blank.
# A literal name is a path wherever it begins: a disk called "[CI] Build SSD" is
# a build location. What is no name is what a tool carries as a pattern or a
# template, and only what is recognizable as one:
#   - a printf conversion: %s, %@, %1$s, %-8.3ld;
#   - a regular expression: a character class that is negated or has a
#     quantifier ([^/\s"']+, [a-z]+, [0-9]{1,3}), a group that holds an escape
#     class or a wildcard ((\w+), (.*)), an escape class or a wildcard with a
#     quantifier (\w+, .*);
#   - a placeholder: <user>, {volume}, $USER, ${HOME}, one of a few words in
#     any letter case, and the whole name.
# The application's own redaction (SessionRecord) carries /Users/[^/\s"']+.
_QUANTIFIER = rb"(?:[+*?]|\{[0-9]+(?:,[0-9]*)?\})"
_PLACEHOLDER = rb"(?:user|username|account|name|volume|disk|home|id|uuid|path|dir|directory|prefix)"
NOT_A_NAME = (
    rb"%(?:[0-9]+\$)?[0-9.*lhzjtqL-]*[A-Za-z@]"
    rb"|\[\^[^\]\x00]{1,64}\]"
    rb"|\[[^\]\x00]{1,64}\]"
    + _QUANTIFIER
    + rb"|\((?:\?:)?[^)\x00]{0,64}(?:\\[wWsSdD]|\.[*+]|\[\^)[^)\x00]{0,64}\)"
    rb"|\\[wWsSdD]" + _QUANTIFIER + rb"|\.[*+?]"
    rb"|(?i:<"
    + _PLACEHOLDER
    + rb">|\{"
    + _PLACEHOLDER
    + rb"\}|\$\{?"
    + _PLACEHOLDER
    + rb"\}?)(?=/)"
)
NAME = rb"(?!" + NOT_A_NAME + rb")[^\x00-\x1f\x7f/ ][^\x00-\x1f\x7f/]{0,254}"
HOST_PATHS = (
    ("a path under a home directory", re.compile(rb"/Users/" + NAME + rb"/[\x21-\x7e\x80-\xff]*")),
    ("a path on a mounted volume", re.compile(rb"/Volumes/" + NAME + rb"/[\x21-\x7e\x80-\xff]*")),
    (
        "a path in a temporary build directory",
        re.compile(rb"/(?:private/)?var/folders/[\x21-\x7e]+"),
    ),
)
# Sections that hold the guest, not the host: the Linux kernel image a runtime
# carries, and the boot files of a Linux runtime.
GUEST_SECTIONS = {
    ("__TEXT", "__uml_elf"),
    ("__TEXT", "__uml_boot_base"),
    ("__TEXT", "__uml_boot_init"),
}

# What runs tests: a test bundle, and the frameworks and libraries that load it
# (XCTest, XCUIAutomation and the rest, Swift Testing), and a library of test
# support. They are in an application that `xcodebuild test` hosted.
TEST_SUPPORT = re.compile(
    r"^(?:.*\.xctest|XC[A-Za-z]*\.framework|libXC[A-Za-z]*\.dylib"
    r"|_?Testing(?:_[A-Za-z0-9]+)?\.framework|lib_?Testing[A-Za-z0-9_]*\.dylib"
    # The other frameworks of the SDK's developer directory, which holds no
    # library an application ships.
    r"|(?:AppIntentsTesting|Evaluations|StoreKitTest)\.framework"
    r"|[A-Za-z0-9_]*TestSupport[A-Za-z0-9_]*\.framework|lib[A-Za-z0-9_]*TestSupport[A-Za-z0-9_]*\.dylib)$"
)
# Where a platform keeps its developer libraries: no application loads one from
# there, whatever its name.
DEVELOPER_LIBRARIES = re.compile(r"/Developer/(?:Library/(?:Private)?Frameworks|usr/lib)/")
# Test-support modules used only by tests and probes, as named in linked
# code: in Swift's mangled names and in plain text.
TEST_SUPPORT_LIBRARIES = (b"AndariumCoreTestSupport", b"GuestHostCoreTestSupport")
# The names of the settings that the iOS Simulator's runtimes read and no device
# runtime does (Kernarium/README.md): the silent audio output.
SIMULATOR_ONLY_SETTINGS = (b"KERNARIUM_AUDIO_OUTPUT",)
# The names of the launch settings that a Release build of the application
# compiles out: a Debug build reads both, and a build for a shader compile
# measurement the second (Andarium/Live/LaunchEnvironment.swift,
# GuestHost/Sources/MetalShaderCache.swift).
DEBUG_ONLY_SETTINGS = (b"ANDARIUM_SPEECH_CHECK", b"KERNARIUM_COLD_METAL_CACHE")

MACHO_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
CPU_TYPE_ARM64 = 0x0100000C
# The most architectures of a universal binary this check reads.
MAX_ARCHITECTURES = 16
# What else begins like a Mach-O container and is not one this check reads, by
# the first four bytes of the file. A file that is one of these is refused by
# name: a name or path in a part of it that was never scanned would pass.
UNREAD_CONTAINERS = {
    bytes.fromhex("cefaedfe"): "a 32-bit Mach-O",
    bytes.fromhex("feedface"): "a 32-bit Mach-O of the other byte order",
    bytes.fromhex("feedfacf"): "a 64-bit Mach-O of the other byte order",
    bytes.fromhex("bebafeca"): "a universal binary of the other byte order",
    bytes.fromhex("bfbafeca"): "a 64-bit universal binary of the other byte order",
}
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
# The size of a 64-bit Mach-O header, where its load commands begin.
HEADER_SIZE = 32
# The smallest load command: its command and its size.
LOAD_COMMAND_HEADER = 8
CPU_TYPE_X86_64 = 0x01000007
# The load commands that name a library the code needs: load, weak, re-export,
# upward and lazy.
LOAD_DYLIB_COMMANDS = {0xC, 0x80000018, 0x8000001F, 0x80000023, 0x20}
N_STAB = 0xE0
N_OSO = 0x66
# The header flag of an image linked in the two-level namespace, in which every
# import names the library that exports it, and the library ordinal an
# undefined symbol of such an image carries (the high byte of n_desc) for an
# import dyld looks up in every loaded image.
MH_TWOLEVEL = 0x80
N_TYPE = 0x0E
N_UNDF = 0x0
DYNAMIC_LOOKUP_ORDINAL = 0xFE
# The stabs whose strings name a function or a variable: the linker shares the
# string with the symbol of the same name, so it is evidence of what is linked
# and no part of a debug map's paths.
SYMBOL_STABS = frozenset({0x20, 0x24, 0x26, 0x28, 0x4E})


def emit(text: str, error: bool = False) -> None:
    print(text, file=sys.stderr if error else sys.stdout, flush=True)


def follow_x_problems(info: dict) -> list[str]:
    """What is wrong with the profile link the build names; nothing for no link."""
    if FOLLOW_X_KEY not in info:
        return []
    handle = info[FOLLOW_X_KEY]
    if handle == "":
        return []
    if not isinstance(handle, str) or not FOLLOW_X_HANDLE.fullmatch(handle):
        shown = repr(handle)[:40]
        return [
            f"Info.plist: {FOLLOW_X_KEY} is {shown}, not a handle of X "
            "(1 to 15 letters, digits and underscores)"
        ]
    if handle.lower() == FOLLOW_X_EXAMPLE:
        return [
            f"Info.plist: {FOLLOW_X_KEY} is the example handle of "
            "Developer.local.xcconfig.example; name the developer's own, or none"
        ]
    return []


def is_feedback_address(address: object) -> bool:
    return (
        isinstance(address, str)
        and len(address.encode("utf-8")) <= 254
        and FEEDBACK_ADDRESS.fullmatch(address) is not None
        and ".." not in address.split("@")[0]
    )


def feedback_problems(info: dict) -> list[str]:
    """What is wrong with the receiver of Send feedback; nothing for no Send feedback."""
    if FEEDBACK_KEY not in info:
        return []
    address = info[FEEDBACK_KEY]
    if address == "":
        return []
    if not is_feedback_address(address):
        return [
            f"Info.plist: {FEEDBACK_KEY} is not an address the mail can go to "
            "(a local part, @, then dot-separated labels)"
        ]
    domain = address.rpartition("@")[2].lower()
    if is_example_domain(domain) or domain.rpartition(".")[2] in PLACEHOLDER_TLDS:
        return [
            f"Info.plist: {FEEDBACK_KEY} is a placeholder address, the example one of "
            "Feedback.local.xcconfig.example or one at a domain reserved for examples; "
            "name the maker's own receiver, or none"
        ]
    return []


def is_host_name(name: str) -> bool:
    """A host name as UpdateHostRule reads one: lowercase letters, digits, hyphens and dots."""
    if not 1 <= len(name) <= 253:
        return False
    return all(
        1 <= len(label) <= 63
        and not label.startswith("-")
        and not label.endswith("-")
        and re.fullmatch(r"[0-9a-z-]+", label) is not None
        for label in name.split(".")
    )


def is_example_domain(name: str) -> bool:
    name = name.lower()
    return any(name == domain or name.endswith("." + domain) for domain in UPDATE_EXAMPLE_DOMAINS)


def update_problems(info: dict) -> list[str]:
    """What is wrong with the update notice's address; nothing for no notice."""
    host = info.get(UPDATE_HOST_KEY)
    if host is None or host == "":
        return []
    problems = []
    if not isinstance(host, str) or "." not in host or not is_host_name(host):
        problems.append(
            f"Info.plist: {UPDATE_HOST_KEY} is {repr(host)[:40]}, not a host name the update notice reads "
            "(lowercase letters, digits and hyphens in dot-separated labels, no port)"
        )
    elif is_example_domain(host):
        problems.append(
            f"Info.plist: {UPDATE_HOST_KEY} is the example address of "
            "Update.local.xcconfig.example; name the maker's own host, or none"
        )
    path = info.get(UPDATE_PATH_KEY)
    if (
        not isinstance(path, str)
        or not path.startswith("/")
        or len(path) > 512
        or any(ord(c) <= 0x20 or ord(c) >= 0x7F or c in "?#" for c in path)
    ):
        problems.append(
            f"Info.plist: {UPDATE_PATH_KEY} is {repr(path)[:40]}, not a path the update notice reads "
            "(it starts with / and holds no space, query or fragment)"
        )
    hosts = info.get(UPDATE_LINK_HOSTS_KEY, "")
    if not isinstance(hosts, str):
        problems.append(
            f"Info.plist: {UPDATE_LINK_HOSTS_KEY} is {repr(hosts)[:40]}, not a list of host names"
        )
    else:
        for entry in hosts.split():
            name = entry.lower().removeprefix("*.")
            if not is_host_name(name):
                problems.append(
                    f"Info.plist: {UPDATE_LINK_HOSTS_KEY} names {entry[:40]!r}, no host name or *. pattern"
                )
            elif is_example_domain(name):
                problems.append(
                    f"Info.plist: {UPDATE_LINK_HOSTS_KEY} names the example domain {entry[:40]!r} of "
                    "Update.local.xcconfig.example"
                )
    identifier = info.get(UPDATE_IDENTIFIER_KEY)
    if not isinstance(identifier, str) or identifier != info.get("CFBundleIdentifier"):
        problems.append(
            f"Info.plist: {UPDATE_IDENTIFIER_KEY} is {repr(identifier)[:60]}, not the bundle's own identifier "
            "(the build copies PRODUCT_BUNDLE_IDENTIFIER)"
        )
    schemes = info.get(UPDATE_SCHEMES_KEY)
    if not isinstance(schemes, list) or not all(scheme in schemes for scheme in UPDATE_SCHEMES):
        problems.append(
            f"Info.plist: {UPDATE_SCHEMES_KEY} must list {' and '.join(UPDATE_SCHEMES)}, "
            "or the notice never learns which sideloading app is installed"
        )
    return problems


def face_id_problems(info: dict) -> list[str]:
    """The Face ID usage text an Info.plist must carry, and carry as the application states it."""
    text = info.get(FACE_ID_USAGE_KEY)
    if text is None:
        return [f"has no {FACE_ID_USAGE_KEY}, so iOS refuses the first Face ID check"]
    if text != FACE_ID_USAGE_TEXT:
        return [f"{FACE_ID_USAGE_KEY} is not the text the application states for Face ID"]
    return []


class UnsupportedContainer(Exception):
    """A binary this check cannot read as a whole, with what it is."""


def bluetooth_problems(info: dict) -> list[str]:
    """The Bluetooth usage texts, background modes and required capabilities an Info.plist carries."""
    problems = [
        f"has {key}, but the application carries no Bluetooth"
        for key in BLUETOOTH_USAGE_KEYS
        if key in info
    ]
    modes = info.get("UIBackgroundModes")
    problems.extend(
        f"UIBackgroundModes names {mode}, but the application has no Bluetooth use"
        for mode in (modes if isinstance(modes, list) else [])
        if isinstance(mode, str) and "bluetooth" in mode.lower()
    )
    capabilities = info.get("UIRequiredDeviceCapabilities")
    # An array lists the capabilities the device must have; a dictionary names each with whether the device must
    # have it (true) or must not (false). Either way a Bluetooth name is a requirement on the hardware.
    named = list(capabilities) if isinstance(capabilities, (list, dict)) else []
    problems.extend(
        f"UIRequiredDeviceCapabilities names {name}, but no device may be required to have Bluetooth or to lack it"
        for name in named
        if isinstance(name, str) and "bluetooth" in name.lower()
    )
    return problems


def mach_o_slices(data: bytes) -> tuple[int, list[tuple[int, int]]] | None:
    """The offset of the slice that is checked as the code (the only one of a
    thin file, the first arm64 one of a universal file) and the offset and end
    of every slice, for a file that is a Mach-O; None for any other file. A
    universal file in either of its two layouts is read one architecture at a
    time. A container this check does not read, a slice that is not a 64-bit
    little-endian Mach-O, and a Mach-O cut short of its header, is an
    UnsupportedContainer."""
    if len(data) < 4:
        return None
    head = data[:4]
    if struct.unpack_from("<I", data, 0)[0] == MACHO_64:
        if len(data) < HEADER_SIZE:
            raise UnsupportedContainer("a Mach-O cut short of its header")
        return 0, [(0, len(data))]
    if struct.unpack_from(">I", data, 0)[0] not in (FAT_MAGIC, FAT_MAGIC_64):
        if data[:8] == b"!<arch>\n":
            raise UnsupportedContainer("a static library archive")
        if head in UNREAD_CONTAINERS:
            raise UnsupportedContainer(UNREAD_CONTAINERS[head])
        return None
    if len(data) < 8:
        raise UnsupportedContainer("a universal binary cut short of its header")
    wide = struct.unpack_from(">I", data, 0)[0] == FAT_MAGIC_64
    count = struct.unpack_from(">I", data, 4)[0]
    if not 1 <= count <= MAX_ARCHITECTURES:
        raise UnsupportedContainer(f"a universal binary of {count} architectures")
    entry = 32 if wide else 20
    if 8 + entry * count > len(data):
        raise UnsupportedContainer("a universal binary whose architecture table is cut short")
    slices = []
    code = None
    for index in range(count):
        if wide:
            cpu, _sub, offset, size, _align, _reserved = struct.unpack_from(
                ">IIQQII", data, 8 + entry * index
            )
        else:
            cpu, _sub, offset, size, _align = struct.unpack_from(">IIIII", data, 8 + entry * index)
        if size < HEADER_SIZE or offset + size > len(data):
            raise UnsupportedContainer(
                f"a universal binary whose architecture {index} lies outside the file"
            )
        if struct.unpack_from("<I", data, offset)[0] != MACHO_64:
            raise UnsupportedContainer(
                f"a universal binary whose architecture {index} is not a 64-bit Mach-O"
            )
        slices.append((offset, offset + size))
        if code is None and cpu == CPU_TYPE_ARM64:
            code = offset
    if code is None:
        raise UnsupportedContainer("a universal binary with no arm64 architecture")
    return code, slices


def load_commands(data: bytes, base: int, end: int | None = None) -> Iterator[tuple[int, int, int]]:
    """The (command, position, size) of each load command of the Mach-O whose header is at `base` and whose
    slice ends at `end` (the end of the file by default). A header that holds no room for its commands, more
    commands than their size can hold (each is at least its own header), and a command that is smaller than its
    header or runs past the commands are an UnsupportedContainer, so that a walk always ends."""
    end = len(data) if end is None else end
    if base + HEADER_SIZE > end:
        raise UnsupportedContainer("a Mach-O cut short of its header")
    count, total = struct.unpack_from("<II", data, base + 16)
    commands_end = base + HEADER_SIZE + total
    if commands_end > end:
        raise UnsupportedContainer(
            f"a Mach-O whose {total} bytes of load commands run past its slice"
        )
    if count * LOAD_COMMAND_HEADER > total:
        raise UnsupportedContainer(f"a Mach-O that claims {count} load commands in {total} bytes")
    position = base + HEADER_SIZE
    for index in range(count):
        if position + LOAD_COMMAND_HEADER > commands_end:
            raise UnsupportedContainer(
                f"a Mach-O whose load command {index} lies past its load commands"
            )
        command, size = struct.unpack_from("<II", data, position)
        if size < LOAD_COMMAND_HEADER or position + size > commands_end:
            raise UnsupportedContainer(
                f"a Mach-O whose load command {index} has size {size}, outside its load commands"
            )
        yield command, position, size
        position += size


def guest_ranges(data: bytes, base: int, end: int | None = None) -> list[tuple[int, int]]:
    """File ranges of the sections that hold the guest."""
    found = []
    for command, position, size in load_commands(data, base, end):
        if command != LC_SEGMENT_64:
            continue
        sections = struct.unpack_from("<I", data, position + 64)[0]
        if 72 + 80 * sections > size:
            raise UnsupportedContainer(
                f"a Mach-O with a segment of {sections} sections that its command cannot hold"
            )
        entry = position + 72
        for _ in range(sections):
            name = data[entry : entry + 16].rstrip(b"\0").decode()
            segment = data[entry + 16 : entry + 32].rstrip(b"\0").decode()
            length, offset = struct.unpack_from("<QI", data, entry + 40)
            if (segment, name) in GUEST_SECTIONS:
                found.append((base + offset, base + offset + length))
            entry += 80
    return found


def host_image(path: Path) -> tuple[bytes, int, list[tuple[int, int]]] | None:
    """The bytes of one Mach-O file with the guest's sections of every slice
    blanked, the offset of the slice that is checked as the code, and the
    offset and end of every slice; None for a file that is not a Mach-O.
    Raises UnsupportedContainer for a file this check cannot read as a whole."""
    data = path.read_bytes()
    found = mach_o_slices(data)
    if found is None:
        return None
    base, slices = found
    buffer = bytearray(data)
    for offset, end in slices:
        try:
            ranges = guest_ranges(data, offset, end)
        except (struct.error, UnicodeDecodeError) as error:
            raise UnsupportedContainer(
                f"a Mach-O whose load commands at {offset} cannot be read ({error})"
            ) from error
        for start, end in ranges:
            buffer[start:end] = bytes(end - start)
    return bytes(buffer), base, slices


def host_code(path: Path) -> tuple[bytes, int] | None:
    """The bytes of one Mach-O file with the guest's sections of every slice
    blanked, and the offset of the slice that is checked as the code; None for
    a file that is not a Mach-O. Raises UnsupportedContainer for a file this
    check cannot read as a whole."""
    image = host_image(path)
    return None if image is None else image[:2]


def symbol_table(data: bytes, base: int) -> tuple[int, int, int, int] | None:
    """The symbol table of a Mach-O: the offset and count of its struct
    nlist_64 entries, and the offset and size of its string table."""
    for command, position, _size in load_commands(data, base):
        if command == LC_SYMTAB:
            offset, symbols, strings, strings_size = struct.unpack_from("<IIII", data, position + 8)
            return base + offset, symbols, base + strings, strings_size
    return None


def debug_stabs(data: bytes, base: int) -> tuple[int, int]:
    """The debug stabs in a Mach-O's symbol table, and how many of them are
    N_OSO, each of which names an object file."""
    table = symbol_table(data, base)
    if table is None:
        return 0, 0
    offset, symbols, _strings, _size = table
    # struct nlist_64 is 16 bytes and n_type is its fifth.
    kinds = data[offset + 4 : offset + 16 * symbols : 16]
    return sum(1 for kind in kinds if kind & N_STAB), kinds.count(N_OSO)


def without_debug_map(data: bytes, base: int, keep: frozenset[int] = frozenset()) -> bytes:
    """The Mach-O with the strings of its debug stabs blanked: the names of the
    objects, sources and functions the linker recorded. A framework that
    carries them fails for that, and Xcode strips them from the application's
    own executable when it archives, so neither is a path the build host left
    in the code. `keep` names stab types whose strings stay (SYMBOL_STABS: the
    symbol the code carries shares its string)."""
    table = symbol_table(data, base)
    if table is None:
        return data
    offset, symbols, strings, size = table
    buffer = bytearray(data)
    for entry in range(symbols):
        string, kind = struct.unpack_from("<IB", data, offset + 16 * entry)
        if kind & N_STAB and kind not in keep and 0 < string < size:
            end = data.find(b"\0", strings + string, strings + size)
            if end > 0:
                buffer[strings + string : end] = bytes(end - strings - string)
    return bytes(buffer)


def build_host_traces(path: Path, debug_map: bool) -> list[str]:
    """What one Mach-O file keeps of the machine that built it. `debug_map`
    says whether its debug stabs count: they do for a framework, whose binary
    ships as linked. The strings of the stabs are never searched for a path: a
    framework with a debug map fails on the map, and the application's own
    executable loses it when Xcode archives."""
    code = host_code(path)
    if code is None:
        return []
    data, base = code
    found = []
    stabs, objects = debug_stabs(data, base) if debug_map else (0, 0)
    if stabs:
        found.append(
            f"carries the linker's debug map ({stabs} stabs, {objects} N_OSO "
            "object paths); strip -S it after dsymutil"
        )
    data = without_debug_map(data, base)
    for label, pattern in HOST_PATHS:
        # A path of the build host may not be UTF-8: it is named with escapes, never a traceback.
        paths = sorted(
            {match.decode("utf-8", "backslashreplace") for match in pattern.findall(data)}
        )
        if paths:
            found.append(
                f"names {label} ({len(paths)}): {paths[0][:80]}{' ...' if len(paths) > 1 else ''}"
            )
    return found


def loaded_libraries(data: bytes, base: int) -> list[str]:
    """The install names of the libraries the load commands of a Mach-O name. A command whose library name lies
    outside it is an UnsupportedContainer."""
    names = []
    for command, position, size in load_commands(data, base):
        if command in LOAD_DYLIB_COMMANDS:
            if size < 24:
                raise UnsupportedContainer(
                    "a Mach-O with a library load command too small to name a library"
                )
            offset = struct.unpack_from("<I", data, position + 8)[0]
            if not 24 <= offset < size:
                raise UnsupportedContainer(
                    "a Mach-O with a load command that names a library outside itself"
                )
            end = data.find(b"\0", position + offset, position + size)
            raw = data[position + offset : end if end > 0 else position + size]
            names.append(raw.decode("utf-8", "replace"))
    return names


def flat_namespace_binds(path: Path) -> list[str]:
    """How one Mach-O file binds imports by search: the file is linked in the
    flat namespace (no MH_TWOLEVEL), or it has undefined symbols that dyld
    looks up in every loaded image (library ordinal 0xFE), the first of which
    is named. Either makes dyld search the export table of every loaded image
    for each import when the file loads, which costs a start of the
    application hundreds of milliseconds for a few thousand of them; an
    embedded framework built before the imports were bound to their libraries
    does it."""
    code = host_code(path)
    if code is None:
        return []
    data, base = code
    if not struct.unpack_from("<I", data, base + 24)[0] & MH_TWOLEVEL:
        return [
            "is linked in the flat namespace (no MH_TWOLEVEL), so dyld searches every loaded image for each import"
        ]
    table = symbol_table(data, base)
    if table is None:
        return []
    offset, symbols, strings, size = table
    count = 0
    first = None
    for entry in range(symbols):
        string, kind, _section, description = struct.unpack_from("<IBBH", data, offset + 16 * entry)
        if kind & N_STAB or kind & N_TYPE != N_UNDF or description >> 8 != DYNAMIC_LOOKUP_ORDINAL:
            continue
        count += 1
        if first is None:
            end = data.find(b"\0", strings + string, strings + size) if 0 <= string < size else -1
            first = (
                data[strings + string : end].decode("utf-8", "replace")
                if end > 0
                else f"<string {string}>"
            )
    if not count:
        return []
    return [
        f"binds {count} imports by dynamic lookup, first: {first}, so dyld searches every loaded image for each"
    ]


def is_test_library(install_name: str) -> bool:
    """Whether a library is one that only tests load: by a component of its
    install name, or by the developer directory it is loaded from."""
    return bool(DEVELOPER_LIBRARIES.search(install_name)) or any(
        TEST_SUPPORT.match(part) for part in install_name.split("/")
    )


def test_support_links(path: Path) -> list[str]:
    """How one Mach-O file links test support: a load command that names a test
    library, and a test-support library whose code is in the file. The strings
    of a debug map's paths are no evidence, only the load commands and what
    the code and its symbols carry."""
    code = host_code(path)
    if code is None:
        return []
    data, base = code
    found = [
        f"loads {name}, which only tests load"
        for name in loaded_libraries(data, base)
        if is_test_library(name)
    ]
    data = without_debug_map(data, base, keep=SYMBOL_STABS)
    found.extend(
        f"links {name.decode()}, which only tests link"
        for name in TEST_SUPPORT_LIBRARIES
        if name in data
    )
    return found


def slice_name(data: bytes, base: int) -> str:
    """What the slice at `base` is, by its CPU type and subtype in the header."""
    cpu, subtype = struct.unpack_from("<iI", data, base + 4)
    if cpu == CPU_TYPE_ARM64:
        return "arm64e" if subtype & 0xFFFFFF == 2 else "arm64"
    return "x86_64" if cpu == CPU_TYPE_X86_64 else f"cpu {cpu:#x}"


def where(data: bytes, base: int, slices: list[tuple[int, int]]) -> str:
    """Which slice a message is about, for a universal file."""
    return f" in its {slice_name(data, base)} slice" if len(slices) > 1 else ""


def core_bluetooth_links(path: Path) -> list[str]:
    """What each slice of a Mach-O file that loads the system's CoreBluetooth, strong or weak, by its install name,
    says about it; nothing for a file that is no Mach-O."""
    data = path.read_bytes()
    found = mach_o_slices(data)
    if found is None:
        return []
    return [
        f"loads {CORE_BLUETOOTH}{where(data, base, found[1])}, but the application carries no Bluetooth"
        for base, _end in found[1]
        if any(name in CORE_BLUETOOTH_INSTALL_NAMES for name in loaded_libraries(data, base))
    ]


def loads_local_authentication(path: Path) -> bool:
    """Whether every slice of a Mach-O file loads the system's LocalAuthentication, strong or weak, by its install
    name. A file that is no Mach-O is no answer: UnsupportedContainer."""
    data = path.read_bytes()
    found = mach_o_slices(data)
    if found is None or not found[1]:
        raise UnsupportedContainer("a file that is no Mach-O")
    return all(
        any(name in LOCAL_AUTHENTICATION_INSTALL_NAMES for name in loaded_libraries(data, base))
        for base, _end in found[1]
    )


def local_authentication_problems(app: Path, info: dict) -> list[str]:
    """The application's code (the executable its Info.plist names, and a dylib beside it where a debug build keeps
    the code) must load LocalAuthentication. A file this check cannot read is reported by the other checks."""
    name = info.get("CFBundleExecutable")
    if not isinstance(name, str) or not name or "/" in name or not (app / name).is_file():
        return []
    for binary in [app / name, *sorted(app.glob("*.dylib"))]:
        try:
            if loads_local_authentication(binary):
                return []
        except (OSError, struct.error, UnsupportedContainer):
            return []
    return [
        f"the application's code does not load {LOCAL_AUTHENTICATION}, but the application carries Face ID"
    ]


def application_problems(app: Path, info: dict) -> list[str]:
    """What keeps the application's own code from being read: the executable its Info.plist names must exist and be
    a Mach-O. A container this check cannot read is reported by the other checks."""
    name = info.get("CFBundleExecutable")
    if not isinstance(name, str) or not name or "/" in name:
        return [
            "has no CFBundleExecutable in its Info.plist, so there is no application code to check"
        ]
    binary = app / name
    if not binary.is_file():
        return [f"{name}: the executable that CFBundleExecutable names is not in the bundle"]
    try:
        if mach_o_slices(binary.read_bytes()) is None:
            return [f"{name}: is no Mach-O executable"]
    except (OSError, struct.error, UnsupportedContainer):
        pass
    return []


def background_key_problems(relative: Path, info: dict) -> list[str]:
    """What one AltStore Info.plist declares of the background modes and of the location always: each of
    BACKGROUND_KEYS, whatever it holds."""
    return [
        f"{relative}: declares {key} ({info[key]!r}), but the AltStore build has no background mode "
        "(the NO_BACKGROUND_MODES condition of Andarium/Config/AltStore.xcconfig leaves it out of Info.plist)"
        for key in BACKGROUND_KEYS
        if key in info
    ]


def background_plist_problems(app: Path) -> list[str]:
    """The background keys of every Info.plist of the bundle: the application's own, those of its frameworks,
    nested bundles and extensions. One that cannot be read as a property list is a finding."""
    problems = []
    for directory, directories, files in os.walk(app):
        directories.sort()
        if "Info.plist" not in files or Path(directory, "Info.plist").is_symlink():
            continue
        path = Path(directory, "Info.plist")
        relative = path.relative_to(app)
        try:
            with path.open("rb") as handle:
                info = plistlib.load(handle)
        except (OSError, plistlib.InvalidFileException, ValueError, struct.error) as error:
            problems.append(
                f"{relative}: cannot be read as a property list ({getattr(error, 'strerror', None) or error})"
            )
            continue
        if isinstance(info, dict):
            problems.extend(background_key_problems(relative, info))
    return problems


def bundle_binaries(app: Path) -> list[Path]:
    """Every file of the bundle that begins like a Mach-O or a container of them (a universal binary, a static
    archive, and the other forms of UNREAD_CONTAINERS), found by walking the bundle and reading the first bytes
    of each file, so that a library in a nested bundle, an extension or a folder of no name this check knows is
    found. A file that cannot be read is listed too, and reported when it is read."""
    found = []
    for directory, directories, files in os.walk(app):
        directories.sort()
        for name in sorted(files):
            path = Path(directory, name)
            if path.is_symlink():
                continue
            try:
                with path.open("rb") as handle:
                    head = handle.read(8)
            except OSError:
                found.append(path)
                continue
            if (
                struct.unpack_from(">I", head.ljust(4, b"\0"))[0] in (FAT_MAGIC, FAT_MAGIC_64)
                or struct.unpack_from("<I", head.ljust(4, b"\0"))[0] == MACHO_64
                or head[:4] in UNREAD_CONTAINERS
                or head == b"!<arch>\n"
            ):
                found.append(path)
    return found


def background_binary_findings(path: Path) -> list[str]:
    """What one Mach-O file of an AltStore bundle carries of the background modes: a load command, in any slice,
    for a framework of BACKGROUND_FRAMEWORKS (by the framework's name in the install name, strong, weak or
    re-exported), and the names of BACKGROUND_CODE_NAMES and BACKGROUND_API_NAMES in its host code (the guest's
    sections and a debug map's paths are not, in any slice); an empty list for a file that is no Mach-O."""
    image = host_image(path)
    if image is None:
        return []
    data, _base, slices = image
    found = []
    for base, _end in slices:
        for name in loaded_libraries(data, base):
            if any(part in BACKGROUND_FRAMEWORKS for part in name.split("/")):
                found.append(
                    f"loads {name}{where(data, base, slices)}, which only the background modes need"
                )
    # The debug map of every slice, not of the first one alone: its paths are no evidence of a name.
    for base, _end in slices:
        data = without_debug_map(data, base, keep=SYMBOL_STABS)
    found.extend(
        f"carries the type {name.decode()} of the background modes"
        for name in BACKGROUND_CODE_NAMES
        if name in data
    )
    found.extend(
        f"carries {name.decode()}, the system's side of the background modes"
        for name in BACKGROUND_API_NAMES
        if name in data
    )
    return found


def background_tables(app: Path) -> list[str]:
    """The string tables and the release-note file of the background modes' words anywhere in the bundle, by
    their names."""
    return sorted(
        str(path.relative_to(app))
        for path in app.rglob("*")
        if BACKGROUND_TABLES.match(path.name) and path.is_file()
    )


def background_words(sources: Path) -> tuple[set[str], list[str]]:
    """The words of the background modes: the keys of their two string catalogs and the ids and texts of their
    release-note file, read below the Andarium directory `sources`; and what could not be read of them (each
    file of them must be)."""
    import json  # a module-level import after the bytecode setting above would be one more E402 finding

    words: set[str] = set()
    problems = []
    for relative in (*BACKGROUND_CATALOGS, BACKGROUND_NOTES):
        path = sources / relative
        try:
            document = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            problems.append(
                f"{relative}: cannot be read ({getattr(error, 'strerror', None) or error}), so the words of the "
                "background modes cannot be looked for in the bundle's tables"
            )
            continue
        if relative.endswith(".xcstrings"):
            table = document.get("strings") if isinstance(document, dict) else None
            if not isinstance(table, dict) or not table:
                problems.append(
                    f"{relative}: holds no strings, so the words of the background modes are not known"
                )
                continue
            words.update(key for key in table if isinstance(key, str) and key)
        else:
            entries = [
                entry
                for release in document
                if isinstance(document, list) and isinstance(release, dict)
                for entry in release.get("entries", [])
                if isinstance(entry, dict)
            ]
            # The words of an entry: its id, its title and its text. The other fields (the build it joins and the
            # entry it follows) are the release notes' own.
            before = len(words)
            words.update(
                entry[field]
                for entry in entries
                for field in ("id", "title", "text")
                if isinstance(entry.get(field), str) and entry[field]
            )
            if len(words) == before:
                problems.append(
                    f"{relative}: holds no entries, so the words of the background modes are not known"
                )
    # The two keys a table of an Info.plist may carry, to ask for the location always.
    words.update(key for key in BACKGROUND_KEYS if key.startswith("NSLocation"))
    return words, problems


def strings_in(value: object, keys: bool = True) -> Iterator[str]:
    """Every string of a parsed table at any depth: the values, and the keys unless `keys` is False (a table of
    words keys its entries by their words; the keys of a JSON document are its fields)."""
    if isinstance(value, str):
        yield value
    elif isinstance(value, dict):
        for key, item in value.items():
            if keys:
                yield from strings_in(key, keys)
            yield from strings_in(item, keys)
    elif isinstance(value, (list, tuple)):
        for item in value:
            yield from strings_in(item, keys)


QUOTED = re.compile(r'"((?:[^"\\]|\\.)*)"')


def table_strings(data: bytes) -> set[str]:
    """The strings of one table of words, whatever form it is in: a property list (the compiled .strings,
    .stringsdict and .loctable), JSON, or text (a .strings source, in UTF-8 or UTF-16): the quoted strings of
    the text are its strings."""
    import json

    try:
        return set(strings_in(plistlib.loads(data)))
    except Exception:  # noqa: BLE001 - whatever a table that is no property list makes the parser say
        pass
    for encoding in ("utf-8-sig", "utf-16"):
        try:
            text = data.decode(encoding)
        except UnicodeDecodeError:
            continue
        try:
            return set(strings_in(json.loads(text), keys=False))
        except (ValueError, RecursionError):
            return set(QUOTED.findall(text))
    return set()


def background_word_problems(app: Path, words: set[str]) -> list[str]:
    """The tables and release-note files of the bundle (BACKGROUND_WORD_FILES) that hold one of `words` as a
    whole string, by their contents and not by their names."""
    problems = []
    for directory, directories, files in os.walk(app):
        directories.sort()
        for name in sorted(files):
            path = Path(directory, name)
            if path.suffix not in BACKGROUND_WORD_FILES or path.is_symlink():
                continue
            relative = path.relative_to(app)
            try:
                data = path.read_bytes()
            except OSError as error:
                problems.append(f"{relative}: cannot be read ({error.strerror or error})")
                continue
            held = sorted(table_strings(data) & words)
            if held:
                problems.append(
                    f"{relative}: holds words of the background modes ({held[0][:48]!r}"
                    f"{f' and {len(held) - 1} more' if len(held) > 1 else ''}), which the AltStore build leaves out"
                )
    return problems


def background_problems(app: Path, sources: Path) -> list[str]:
    """What an AltStore archive carries of the background modes (see the module docstring)."""
    problems = background_plist_problems(app)
    for binary in bundle_binaries(app):
        problems.extend(_guard(binary, app, background_binary_findings))
    problems.extend(
        f"{path}: a string table or release-note file of the background modes, which the AltStore build leaves out"
        for path in background_tables(app)
    )
    words, unread = background_words(sources)
    problems.extend(unread)
    problems.extend(background_word_problems(app, words))
    return problems


def _guard(binary: Path, app: Path, read) -> list[str]:
    """What `read` finds in one binary, each as `<path>: <finding>`; a file this check cannot read is a finding."""
    name = binary.relative_to(app)
    try:
        return [f"{name}: {found}" for found in read(binary)]
    except UnsupportedContainer as error:
        return [f"{name}: is {error}, which this check does not read"]
    except (OSError, struct.error) as error:
        return [f"{name}: cannot be read ({getattr(error, 'strerror', None) or error})"]


def names_in_host_code(path: Path, names: tuple[bytes, ...]) -> list[bytes] | None:
    """Which of `names` the host code of one Mach-O file carries (the guest's
    sections of every slice, and a debug map's paths, are not host code); None
    for a file that is no Mach-O. scripts/check-host-name.py asks this of the
    packaged frameworks."""
    code = host_code(path)
    if code is None:
        return None
    data, base = code
    data = without_debug_map(data, base, keep=SYMBOL_STABS)
    return [name for name in names if name in data]


def simulator_only_settings(path: Path) -> list[str]:
    """The settings of the Simulator's runtimes whose names the code of one
    Mach-O file carries."""
    return [
        f"carries {name.decode()}, which only a Simulator runtime reads"
        for name in names_in_host_code(path, SIMULATOR_ONLY_SETTINGS) or []
    ]


def debug_only_settings(path: Path) -> list[str]:
    """The settings of a Debug build whose names the code of one Mach-O file
    carries."""
    return [
        f"carries {name.decode()}, which only a Debug or measurement build reads"
        for name in names_in_host_code(path, DEBUG_ONLY_SETTINGS) or []
    ]


def executables_of(bundle: Path) -> list[Path]:
    """The executable of one bundle, if its Info.plist names one."""
    try:
        with (bundle / "Info.plist").open("rb") as handle:
            name = plistlib.load(handle).get("CFBundleExecutable")
    except (OSError, plistlib.InvalidFileException, ValueError):
        return []
    return [bundle / name] if isinstance(name, str) and (bundle / name).is_file() else []


def executables(app: Path) -> list[Path]:
    """The executables of the application and of its embedded frameworks."""
    return [
        binary
        for bundle in [app, *sorted((app / "Frameworks").glob("*.framework"))]
        for binary in executables_of(bundle)
    ]


def test_support(app: Path) -> list[str]:
    """The test bundles, test frameworks and test-support libraries anywhere in
    the application."""
    found = []
    for directory, directories, files in os.walk(app):
        for name in list(directories):
            if TEST_SUPPORT.match(name):
                found.append(str((Path(directory) / name).relative_to(app)))
                directories.remove(name)
        found.extend(
            str((Path(directory) / name).relative_to(app))
            for name in files
            if TEST_SUPPORT.match(name)
        )
    return sorted(found)


def main() -> int:
    # A path of the build host may be in any script.
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(errors="backslashreplace")
    parser = argparse.ArgumentParser()
    parser.add_argument("app", type=Path, help="the built application bundle")
    parser.add_argument(
        "--configuration",
        choices=CONFIGURATIONS,
        default="Release",
        help="the configuration the bundle was built with (default Release): AltStore has no background mode",
    )
    parser.add_argument(
        "--sources",
        type=Path,
        default=Path(__file__).resolve().parent.parent,
        help="the Andarium directory whose catalogs hold the words of the background modes, which an AltStore "
        "bundle's tables must not carry (default: the one this script is in)",
    )
    options = parser.parse_args()
    app = options.app

    try:
        with (app / "Info.plist").open("rb") as handle:
            info = plistlib.load(handle)
    except (OSError, plistlib.InvalidFileException, ValueError):
        emit(f"{app}: has no readable Info.plist", error=True)
        return 1

    problems = [
        f"{app.name}: {problem}"
        for problem in follow_x_problems(info)
        + feedback_problems(info)
        + update_problems(info)
        + bluetooth_problems(info)
        + face_id_problems(info)
    ]
    for binary in executables(app):
        name = binary.relative_to(app)
        try:
            # The application's own executable is stripped when Xcode archives it.
            problems.extend(
                f"{name}: {trace}"
                for trace in build_host_traces(binary, debug_map=binary.parent != app)
            )
            problems.extend(f"{name}: {link}" for link in test_support_links(binary))
            problems.extend(f"{name}: {setting}" for setting in simulator_only_settings(binary))
            problems.extend(f"{name}: {setting}" for setting in debug_only_settings(binary))
            problems.extend(f"{name}: {bind}" for bind in flat_namespace_binds(binary))
            problems.extend(f"{name}: {link}" for link in core_bluetooth_links(binary))
        except UnsupportedContainer as error:
            problems.append(f"{name}: is {error}, which this check does not read")
        except (OSError, struct.error) as error:
            problems.append(f"{name}: cannot be read ({getattr(error, 'strerror', None) or error})")
    problems.extend(application_problems(app, info))
    problems.extend(
        f"{app.name}: {problem}" for problem in local_authentication_problems(app, info)
    )
    if options.configuration == "AltStore":
        problems.extend(
            f"{app.name}: {problem}" for problem in background_problems(app, options.sources)
        )
    # A debug build keeps the application's code in a dylib beside the executable, which loads what the code uses.
    for binary in sorted(app.glob("*.dylib")):
        try:
            problems.extend(f"{binary.name}: {bind}" for bind in flat_namespace_binds(binary))
            problems.extend(f"{binary.name}: {link}" for link in core_bluetooth_links(binary))
        except (OSError, struct.error, UnsupportedContainer) as error:
            problems.append(
                f"{binary.name}: cannot be read ({getattr(error, 'strerror', None) or error})"
            )
    problems.extend(
        f"{path}: a test bundle or test framework; archive the application without its tests"
        for path in test_support(app)
    )
    for problem in problems:
        emit(problem, error=True)
    if problems:
        return 1
    emit(f"{app.name}: ready to archive")
    return 0


if __name__ == "__main__":
    sys.exit(main())
