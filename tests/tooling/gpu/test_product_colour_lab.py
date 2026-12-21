#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The colour lab switches reach no application a user can start.

The display's colour test options (--display-colour, --offer-scanout-10bit)
and the colour test launcher's `--wide-colour-boot-arg` belong to the colour
test launcher, which nothing installs or packages. The product states wide
colour in one way: the application's wide-colour switch asks the runtime for
KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR, which the runtime grants once
against the boot view's own screen; the granted run tells its guest the
Display P3 gamut and offers it the 10-bit scanout formats together, never the
gamut at 8 bits alone. This checks the repository from its sources, for the
three applications' product builds: Andarium and Kernarium here, and the
runtime and GuestHost sources that Deckarium, a separate repository, builds
from the same way.

  - the application runtime reserves the argument, so that no release's
    kernel command line turns wide colour on for a user's boot;
  - no product file (any text file of the three source trees) names a lab
    switch, the colour test options or the symbols that carry them; the
    word `wide_colour` is the host-feature row's and the release manifest's
    boot option's alone;
  - the product's wide colour reaches the display through the one run option,
    which the runtime sets from the grant;
  - the host offers the 10-bit scanout feature bit only when the product
    constant (false), the lab's option or a wide run says so, and only the
    lab block of the desktop launcher sets the lab's option;
  - the CMake wiring: a COLOUR_TEST launcher is a TEST_ONLY target, only it
    links the colour test options and defines UML_APP_COLOUR_TEST, and the
    sources test that macro only with `#if`;
  - nothing installs, exports or packages anything but the emulator archive
    and the video driver, and no install or package rule names a colour test
    launcher, however many lines it spans or how it reaches the name;
  - no packaging script, project file or preset a package is built with
    turns the integration tests or the colour test launcher on.

The product launchers' own refusal of each option is checked by the built
executables (desktop-launcher-colour-options, android17-launcher-arguments).
"""

from __future__ import annotations

import dataclasses
import functools
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "support"))
import tracked_tree  # noqa: E402

ROOT = pathlib.Path()

PRODUCT_TREES = ("Andarium", "Kernarium", "GuestHost")
# Directories of build output and vendored trees are not the repository's
# source; `linux` and `dependencies` are replay checkouts at the top.
PRUNED_NAMES = {".git", ".build", "DerivedData", "build", "node_modules", "Pods", "__pycache__"}
PRUNED_TOP = {"linux", "dependencies"}

LAB_SWITCHES = re.compile(
    r"wide-colou?r-boot-arg"
    r"|has_wide_color_display"
    r"|UML_APP_COLOUR_TEST"
    r"|UML_ANDROID_COLOUR_TEST_LAUNCHER"
    r"|display-colour"
    r"|offer-scanout-10bit"
    r"|offerScanout10Bit"
    r"|(?i:scanout[-_]?10[-_]?bit)"
    r"|DisplayColourOptions"
    r"|setColourOptions"
    r"|colour_test_options"
    r"|ColourTestOptions"
    r"|ColourCapability"
    r"|colour_capability"
)
# The product's own wide-colour word: the guest's argument and the release
# manifest's boot option. Only the host-feature table composes the argument,
# and only the manifest reader names the option.
WIDE_COLOUR_WORD = re.compile(r"wide_colou?r")
WIDE_COLOUR_FILES = {
    "Kernarium/Runtime/KernariumHostFeatures.hpp",
    "Andarium/AndariumCore/Sources/AndariumCore/ReleaseBootOptions.swift",
}
# A colour test launcher by its name: either spelling of colour and either
# separator.
COLOUR_TEST_NAME = re.compile(r"colou?r[-_]test", re.IGNORECASE)

# The only files that install anything, and what they install.
INSTALLERS = {
    "darwin/emulator/CMakeLists.txt": {"uml_emulator"},
    "tools/video/va-v4l2/CMakeLists.txt": {"uml_drv_video", "virtio_gpu_gbm"},
}
APP_FUNCTION = "uml_add_macos_embedded_kernel_app"
APP_CMAKE = "darwin/app/macos/CMakeLists.txt"
LIBRARY_CMAKE = "darwin/device/gpu/CMakeLists.txt"
LIBRARY_NAMES = ("UML::GpuColourTestOptions", "uml_gpu_colour_test_options")
LAB_MACRO = "UML_APP_COLOUR_TEST"
CODE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp", ".m", ".mm", ".swift"}
# A switch the build is given and must see off.
BUILD_SWITCHES = ("UML_BUILD_INTEGRATION_TESTS", "UML_ANDROID_COLOUR_TEST_LAUNCHER")
OFF_VALUES = {"off", "false", "0", "no", "n"}


# ---------------------------------------------------------------- sources ---


@functools.cache
def listed_files(root: pathlib.Path) -> tuple[pathlib.Path, ...]:
    return tuple(tracked_tree.files(root, pruned_names=PRUNED_NAMES, pruned_top=PRUNED_TOP))


def repository_files() -> list[pathlib.Path]:
    """Every file of the repository's own source, relative to ROOT: the files Git
    lists, never an ignored one (the dependency sources under external/, the
    nested Deckarium clone); the walk of an exported tree has no others."""
    return list(listed_files(ROOT))


def read(relative: pathlib.Path) -> str | None:
    """The file's text, or None for a binary file or a link to a file that a
    checkout does not have (an ignored local file)."""
    if not (ROOT / relative).is_file():
        return None
    data = (ROOT / relative).read_bytes()
    if b"\0" in data:
        return None
    return data.decode("utf-8", errors="replace")


def conditions_by_line(text: str) -> dict[int, list[str]]:
    """The preprocessor conditions that enclose each line of a C++ file, as
    the directive texts, innermost last. An `#else` or `#elif` negates its
    `#if`'s text."""
    stack: list[str] = []
    found: dict[int, list[str]] = {}
    for number, line in enumerate(text.splitlines(), 1):
        directive = re.match(r"\s*#\s*(\w+)\s*(.*)", line)
        if directive:
            word, rest = directive.groups()
            if word in {"if", "ifdef", "ifndef"}:
                stack.append(f"{word} {rest.strip()}")
            elif word == "endif":
                stack.pop()
            elif word == "else":
                stack[-1] = f"not ({stack[-1]})"
            elif word == "elif":
                stack[-1] = f"not ({stack[-1]}) and {rest.strip()}"
        found[number] = list(stack)
    return found


def is_test_path(relative: pathlib.Path) -> bool:
    # A test target's own folder (AndariumTests, KernariumTests, ...) is not
    # what a user starts.
    return any(part.endswith(("Tests", "UITests")) for part in relative.parts[:-1])


def product_files() -> list[pathlib.Path]:
    """Every text file of the three source trees that a product is built from."""
    return [
        path
        for path in repository_files()
        if path.parts[0] in PRODUCT_TREES
        and path.suffix != ".md"
        and not is_test_path(path)
        and read(path) is not None
    ]


def packaging_files() -> list[pathlib.Path]:
    """What builds, stages and packages a product: the repository's scripts,
    the CI definitions, and the product trees' own files."""
    return sorted(
        {
            path
            for path in repository_files()
            if path.suffix != ".md"
            and not is_test_path(path)
            and (path.parts[0] in {"scripts", ".github"} or path.parts[0] in PRODUCT_TREES)
            and read(path) is not None
        }
    )


# ------------------------------------------------------------------ cmake ---


@dataclasses.dataclass(frozen=True)
class Command:
    name: str  # lower case
    arguments: tuple[str, ...]  # unquoted; parentheses are their own tokens
    line: int
    path: str = ""

    @property
    def text(self) -> str:
        return " ".join(self.arguments)


_BRACKET = re.compile(r"\[(=*)\[")
_COMMAND = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(")


def _bracket_end(text: str, start: int) -> int:
    """The end of a bracket argument or comment opening at `start`, or -1."""
    opening = _BRACKET.match(text, start)
    if not opening:
        return -1
    close = "]" + opening.group(1) + "]"
    end = text.find(close, opening.end())
    return len(text) if end < 0 else end + len(close)


def _line_end(text: str, start: int) -> int:
    end = text.find("\n", start)
    return len(text) if end < 0 else end


class _Arguments:
    """The tokens of one command's argument list as the scanner reads it."""

    def __init__(self) -> None:
        self.tokens: list[str] = []
        self.word: list[str] = []
        self.quoted = False

    def end_word(self) -> None:
        if self.word or self.quoted:
            self.tokens.append("".join(self.word))
        self.word, self.quoted = [], False


def parse_cmake(text: str, path: str = "") -> list[Command]:
    """The commands of a CMake file, comments removed, however many lines
    each spans."""
    commands: list[Command] = []
    i, n = 0, len(text)
    while i < n:
        if text[i] == "#":
            end = _bracket_end(text, i + 1)
            i = _line_end(text, i) if end < 0 else end
            continue
        opening = _COMMAND.match(text, i)
        if not opening:
            i += 1
            continue
        line = text.count("\n", 0, i) + 1
        i = opening.end()
        depth = 1
        arguments = _Arguments()
        while i < n and depth:
            c = text[i]
            if c == '"':
                i += 1
                arguments.quoted = True
                while i < n and text[i] != '"':
                    if text[i] == "\\" and i + 1 < n:
                        i += 1
                    arguments.word.append(text[i])
                    i += 1
                i += 1
            elif c == "#":
                arguments.end_word()
                end = _bracket_end(text, i + 1)
                i = _line_end(text, i) if end < 0 else end
            elif c == "[" and _BRACKET.match(text, i):
                end = _bracket_end(text, i)
                arguments.word.append(text[i:end])
                i = end
            elif c in "()":
                arguments.end_word()
                if c == "(":
                    depth += 1
                    arguments.tokens.append("(")
                else:
                    depth -= 1
                    if depth:
                        arguments.tokens.append(")")
                i += 1
            elif c.isspace():
                arguments.end_word()
                i += 1
            else:
                arguments.word.append(c)
                i += 1
        arguments.end_word()
        commands.append(Command(opening.group(1).lower(), tuple(arguments.tokens), line, path))
    return commands


def cmake_commands(*, tests: bool = True) -> list[Command]:
    """Every command of every first-party CMake file."""
    commands = []
    for path in repository_files():
        if path.name != "CMakeLists.txt" and path.suffix != ".cmake":
            continue
        if not tests and path.parts[0] == "tests":
            continue
        text = read(path)
        if text is not None:
            commands.extend(parse_cmake(text, path.as_posix()))
    return commands


def guarded(
    commands: list[Command],
) -> list[tuple[Command, tuple[tuple[str, tuple[str, ...]], ...]]]:
    """Each command with the `if` blocks it sits in. A branch of an `else` or
    `elseif` is not the `if` branch, and says so."""
    result = []
    stack: list[tuple[str, tuple[str, ...]]] = []
    for command in commands:
        if command.name == "if":
            stack.append(("if", command.arguments))
        elif command.name == "elseif":
            stack[-1] = ("elseif", command.arguments)
        elif command.name == "else":
            stack[-1] = ("else", stack[-1][1])
        elif command.name == "endif":
            stack.pop()
        else:
            result.append((command, tuple(stack)))
    return result


def in_branch_of(blocks, variable: str, *, negated: bool = False) -> bool:
    """Whether the blocks hold an `if` branch that only runs with `variable`
    set (or, negated, with it unset)."""
    for kind, condition in blocks:
        if kind != "if" or "OR" in condition or "(" in condition:
            continue
        if variable not in condition:
            continue
        before = condition[condition.index(variable) - 1] if condition.index(variable) else ""
        if (before == "NOT") == negated:
            return True
    return False


def all_off(value: str) -> bool:
    return value.strip().strip("\"'").lower() in OFF_VALUES


# ------------------------------------------------------------------ tests ---


class ProductColourLabTests(unittest.TestCase):
    def test_the_product_trees_are_found(self) -> None:
        names = {path.parts[0] for path in product_files()}
        self.assertEqual(names, set(PRODUCT_TREES))

    def test_the_runtime_reserves_the_wide_colour_argument(self) -> None:
        runtime = (ROOT / "Kernarium/Runtime/KernariumRuntime.mm").read_text()
        match = re.search(r"launcherPrefixes\s*\{(.*?)\};", runtime, re.S)
        self.assertIsNotNone(match, "the runtime's launcher prefix list is gone")
        self.assertIn("uml::android::wideColourPrefix", match.group(1))
        header = (ROOT / "darwin/device/block/android_boot.hpp").read_text()
        self.assertIn('wideColourPrefix{\n\t"androidboot.kernarium.wide_colour="}', header)

    def test_only_the_wide_colour_row_makes_the_argument(self) -> None:
        features = (ROOT / "Kernarium/Runtime/KernariumHostFeatures.hpp").read_text()
        rows = re.findall(
            r"\{\s*\"([a-z-]+)\",\s*(KERNARIUM_RUNTIME_ANDROID_HOST_\w+),\s*(\w+|\"[^\"]*\"),\s*\"([^\"]*)\"\s*\}",
            features,
        )
        self.assertGreaterEqual(len(rows), 7, "the feature rows were not found")
        named = [row for row in rows if "wide_colour" in row[2]]
        self.assertEqual(
            named,
            [
                (
                    "wide-colour",
                    "KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR",
                    '"androidboot.kernarium.wide_colour="',
                    "1",
                )
            ],
        )
        # The argument is the one the runtime and every launcher reserve.
        header = (ROOT / "darwin/device/block/android_boot.hpp").read_text()
        self.assertIn('wideColourPrefix{\n\t"androidboot.kernarium.wide_colour="}', header)
        # The release's kernel command line cannot state it: the table's
        # prefixes are reserved too (launcherPrefixes).
        self.assertIn(
            "kernarium::hostfeatures::launcherPrefixes()",
            (ROOT / "Kernarium/Runtime/KernariumRuntime.mm").read_text(),
        )

    def test_the_runtime_grants_wide_colour_once_against_the_screen(self) -> None:
        runtime = (ROOT / "Kernarium/Runtime/KernariumRuntime.mm").read_text()
        # The grant is the display's own answer for the boot view, and the one
        # place that sets the run option is the grant's result.
        self.assertEqual(runtime.count("NativeDisplay::grantedWideColour("), 1)
        self.assertRegex(
            runtime,
            r"grantedWideColour\s*=\s*uml::gpu::NativeDisplay::grantedWideColour\(\s*\(__bridge void\*\)view\)",
        )
        # The grant does not look at the boot mode: the run asks once and each
        # boot's mark says what that boot has (hostfeatures::forBoot).
        grant = runtime[runtime.index("grantedWideColour =") :][:600]
        self.assertNotIn("recovery", grant.lower())
        self.assertEqual(len(re.findall(r"\.wideColour\s*=", runtime)), 1)
        self.assertRegex(runtime, r"\.wideColour\s*=\s*grantedWideColour\b")
        # A refusal drops the bit, so that the argument is never composed for a
        # run the display did not grant.
        self.assertRegex(
            runtime,
            r"request\.hostFeatures\s*=\s*kernarium::hostfeatures::afterWideColourGrant\(\s*request\.hostFeatures,\s*grantedWideColour\s*\)",
        )
        for path in product_files():
            if path.as_posix() == "Kernarium/Runtime/KernariumRuntime.mm":
                continue
            self.assertNotRegex(
                read(path),
                r"InProcessGpuOptions",
                f"{path} reaches the display's wide run",
            )

    def test_no_product_code_follows_the_gamut_of_the_screen_a_window_is_on(self) -> None:
        # The run's display is fixed at the start, against the boot view's own
        # screen: the one place that reads a screen's gamut is the grant. A
        # window that moves to a standard screen is shown by the system, which
        # maps the Display P3 frames the glass tags (at ten bits as at eight),
        # so nothing in the glass, the mirror or the runtime reads it again.
        readers = {}
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES | {".inc"} or path.parts[0] in {"tests", "docs"}:
                continue
            count = len(re.findall(r"traitCollection\.displayGamut\b", read(path) or ""))
            if count:
                readers[path.as_posix()] = count
        self.assertEqual(
            readers,
            {
                "Andarium/Andarium/Shared/AndariumApp.swift": 2,
                "Andarium/Andarium/Shared/Resolution.swift": 1,
                "darwin/device/gpu/native_display_ios.mm": 1,
            },
            "a file reads the gamut of a screen",
        )

    def test_the_wide_run_is_the_one_option_that_offers_the_gamut_with_the_ten_bit_formats(
        self,
    ) -> None:
        setters = {}
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES | {".inc"} or path.parts[0] in {"tests", "docs"}:
                continue
            for line in (read(path) or "").splitlines():
                if re.search(r"\.?wideRun\s*=[^=]|wideRunColourOptions\(\)", line):
                    setters.setdefault(path.as_posix(), []).append(line.strip())
        self.assertEqual(
            sorted(setters),
            [
                "darwin/device/gpu/colour_capability.hpp",
                "darwin/device/gpu/display.hpp",
                "darwin/device/gpu/in_process_service.cpp",
            ],
        )
        self.assertEqual(
            setters["darwin/device/gpu/display.hpp"], [".wideRun = (word & 64U) != 0,"]
        )
        service = (ROOT / "darwin/device/gpu/in_process_service.cpp").read_text()
        self.assertRegex(
            " ".join(service.split()),
            r"options_\.wideColour \? wideRunColourOptions\(\) : options_\.colour",
        )
        # The run states the gamut and the 10-bit formats together: its
        # options are the capability W and the run flag, and nothing else.
        header = (ROOT / "darwin/device/gpu/colour_capability.hpp").read_text()
        self.assertRegex(
            " ".join(header.split()),
            r"return \{\.capability = \{\.wide = true\}, \.test = \{\}, \.wideRun = true\};",
        )

    def test_no_product_file_names_a_lab_switch(self) -> None:
        files = product_files()
        self.assertGreater(len(files), 500)
        # The project files, scripts and string catalogues are product files
        # too: the scan covers every text file, not a list of suffixes.
        suffixes = {path.suffix for path in files}
        for suffix in (".swift", ".xcproj", ".pbxproj", ".xcconfig", ".sh", ".py", ".plist"):
            self.assertIn(suffix, suffixes)
        for path in files:
            found = LAB_SWITCHES.search(read(path))
            self.assertIsNone(
                found,
                f"{path} names the colour lab switch {found and found.group(0)!r}",
            )
            if path.as_posix() not in WIDE_COLOUR_FILES:
                found = WIDE_COLOUR_WORD.search(read(path))
                self.assertIsNone(
                    found,
                    f"{path} names the wide-colour word {found and found.group(0)!r}",
                )
        for name in sorted(WIDE_COLOUR_FILES):
            self.assertIn(pathlib.Path(name), files, f"{name} is no product file")

    # ---- the CMake wiring -------------------------------------------------

    def test_only_a_test_only_launcher_is_built_for_colour_testing(self) -> None:
        launchers = []
        for command in cmake_commands():
            if command.name == APP_FUNCTION and "COLOUR_TEST" in command.arguments[3:]:
                launchers.append(command.arguments[0])
                self.assertIn(
                    "TEST_ONLY",
                    command.arguments[3:],
                    f"{command.path}:{command.line}: a COLOUR_TEST launcher is not TEST_ONLY",
                )
        self.assertEqual(launchers, ["uml-darwin-android17-colour-test"])

    def test_the_launcher_function_refuses_colour_test_without_test_only(self) -> None:
        text = (ROOT / APP_CMAKE).read_text()
        commands = parse_cmake(text, APP_CMAKE)
        refused = [
            (index, command)
            for index, command in enumerate(commands)
            if command.name == "if"
            and command.arguments == ("_uml_app_COLOUR_TEST", "AND", "NOT", "_uml_app_TEST_ONLY")
        ]
        self.assertEqual(len(refused), 1)
        index = refused[0][0]
        following = commands[index + 1]
        self.assertEqual(following.name, "message")
        self.assertEqual(following.arguments[0], "FATAL_ERROR")
        # Only a product launcher is a macOS app target.
        listed = [
            blocks
            for command, blocks in guarded(commands)
            if command.name == "set_property" and "UML_MACOS_APP_TARGETS" in command.arguments
        ]
        self.assertEqual(len(listed), 1)
        self.assertTrue(in_branch_of(listed[0], "_uml_app_TEST_ONLY", negated=True))

    def test_only_a_colour_test_launcher_links_the_colour_test_options(self) -> None:
        linked = []
        for command, blocks in guarded(cmake_commands(tests=False)):
            if not any(name in command.text for name in LIBRARY_NAMES):
                continue
            where = f"{command.path}:{command.line}"
            if command.path == LIBRARY_CMAKE:
                # Its definition: the library, its alias and its compile setup.
                self.assertIn(command.name, {"add_library", "uml_configure_gpu_component"}, where)
            else:
                self.assertEqual(command.path, APP_CMAKE, f"{where}: {command.text}")
                self.assertEqual(command.name, "target_link_libraries", where)
                self.assertTrue(
                    in_branch_of(blocks, "_uml_app_COLOUR_TEST"),
                    f"{where}: the colour test options are linked outside `if(_uml_app_COLOUR_TEST)`",
                )
                linked.append(command)
        self.assertEqual(len(linked), 1)

    def test_only_a_colour_test_launcher_defines_the_lab_macro(self) -> None:
        defined = []
        for command in cmake_commands():
            if LAB_MACRO in command.text:
                defined.append(command)
        self.assertEqual(len(defined), 1, [f"{c.path}:{c.line}" for c in defined])
        command = defined[0]
        self.assertEqual(command.path, APP_CMAKE)
        self.assertEqual(command.name, "target_compile_definitions")
        self.assertIn("UML_APP_COLOUR_TEST=$<BOOL:${_uml_app_COLOUR_TEST}>", command.arguments)
        # The variable is the function's own parsed option: nothing sets it.
        for command in cmake_commands():
            if command.name in {"set", "unset", "list", "option"}:
                self.assertNotIn("_uml_app_COLOUR_TEST", command.arguments, command.path)
        options = [
            command.arguments
            for command in cmake_commands()
            if command.name == "cmake_parse_arguments" and command.arguments[0] == "_uml_app"
        ]
        self.assertEqual(
            [arguments[1] for arguments in options],
            ["TEST_ONLY;EDGE_TEST;GNSS_TEST_SOURCE;INPUT_SCRIPT;COLOUR_TEST"],
        )

    def test_the_sources_test_the_lab_macro_only_with_if(self) -> None:
        allowed = re.compile(
            rf"^\s*#\s*(?:el)?if\s+!?\s*{LAB_MACRO}\s*(?://.*|/\*.*)?$"
            rf"|\b{LAB_MACRO}\s*(?:!=|==)\s*0\b"
        )
        seen = set()
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES or path.parts[0] == "tests":
                continue
            lines = (read(path) or "").splitlines()
            for number, line in enumerate(lines, 1):
                if LAB_MACRO not in line:
                    continue
                seen.add(path.as_posix())
                self.assertRegex(
                    line,
                    allowed,
                    f"{path}:{number}: {LAB_MACRO} is not tested with `#if` (the build "
                    "defines it as 0 for a product, so #ifdef and defined() are always true)",
                )
        self.assertEqual(seen, {"darwin/app/macos/main.cpp", "darwin/app/macos/android17_main.cpp"})

    def test_only_a_lab_block_of_a_launcher_includes_the_colour_test_options(self) -> None:
        includers = set()
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES | {".inc"} or path.parts[0] == "tests":
                continue
            lines = (read(path) or "").splitlines()
            conditions: list[str] = []
            for number, line in enumerate(lines, 1):
                directive = re.match(r"\s*#\s*(\w+)\s*(.*)", line)
                if directive:
                    word, rest = directive.groups()
                    if word in {"if", "ifdef", "ifndef"}:
                        conditions.append(f"{word} {rest.strip()}")
                    elif word == "endif":
                        conditions.pop()
                    elif word in {"else", "elif"}:
                        conditions[-1] = f"{word} {rest.strip()}"
                    elif word == "include" and "colour_test_options.hpp" in rest:
                        includers.add(path.as_posix())
                        if path.parts[:3] != ("darwin", "device", "gpu"):
                            self.assertEqual(
                                conditions,
                                [f"if {LAB_MACRO}"],
                                f"{path}:{number} includes the colour test options "
                                f"outside `#if {LAB_MACRO}`",
                            )
        self.assertEqual(
            includers,
            {"darwin/app/macos/main.cpp", "darwin/device/gpu/colour_test_options.cpp"},
        )

    # ---- the 10-bit scanout's offer ----------------------------------------

    def test_the_product_offers_no_ten_bit_scanout(self) -> None:
        protocol = (ROOT / "darwin/device/gpu/protocol.hpp").read_text()
        self.assertRegex(
            protocol,
            r"constexpr\s+bool\s+productOffersScanout10Bit\s*=\s*false\s*;",
        )
        device = (ROOT / "darwin/device/gpu/virtio_gpu_device.cpp").read_text()
        match = re.search(
            r"VirtioGpuDevice::offersScanout10Bit\(\)\s*const\s*noexcept\s*\{(.*?)\}",
            device,
            re.S,
        )
        self.assertIsNotNone(match, "the offer's one function is gone")
        self.assertEqual(
            " ".join(match.group(1).split()),
            "const auto colour = UML_GPU_DISPLAY.colourOptions(); "
            "return protocol::productOffersScanout10Bit || "
            "colour.test.offerScanout10Bit || colour.wideRun;",
        )
        # Nothing else of the host reads the constant or the option to decide
        # the offer: the one function is the only way to the feature bit.
        readers = {}
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES or path.parts[0] in {"tests", "docs"}:
                continue
            for number, line in enumerate((read(path) or "").splitlines(), 1):
                if "productOffersScanout10Bit" in line:
                    readers.setdefault(path.as_posix(), []).append(number)
        self.assertEqual(
            sorted(readers),
            [
                "darwin/device/gpu/protocol.hpp",
                "darwin/device/gpu/virtio_gpu_device.cpp",
                "darwin/device/gpu/virtio_gpu_device.hpp",
            ],
        )

    def test_the_ten_bit_feature_bit_is_offered_only_by_that_function(self) -> None:
        naming = set()
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES or path.parts[0] in {"tests", "docs"}:
                continue
            if "virtioGpuFeatureUmlScanout10Bit" in (read(path) or ""):
                naming.add(path.as_posix())
        self.assertEqual(
            naming,
            {
                "darwin/device/gpu/protocol.hpp",
                "darwin/device/gpu/virtio_gpu_device.cpp",
                "darwin/device/gpu/gpu_vhost_user_server.cpp",
            },
        )
        server = (ROOT / "darwin/device/gpu/gpu_vhost_user_server.cpp").read_text()
        self.assertEqual(server.count("virtioGpuFeatureUmlScanout10Bit"), 1)
        self.assertRegex(
            server,
            r"gpu_\.offersScanout10Bit\(\)\s*\?\s*protocol::virtioGpuFeatureUmlScanout10Bit\s*:\s*0U",
        )

    def test_only_the_lab_block_of_the_desktop_launcher_sets_the_ten_bit_option(self) -> None:
        setters = {}
        for path in repository_files():
            if path.suffix not in CODE_SUFFIXES | {".inc"} or path.parts[0] in {"tests", "docs"}:
                continue
            text = read(path) or ""
            if "offerScanout10Bit" not in text:
                continue
            conditions = conditions_by_line(text)
            for number, line in enumerate(text.splitlines(), 1):
                # An assignment, not a read; a designated initialiser too.
                if re.search(r"offerScanout10Bit\s*=[^=]", line):
                    setters.setdefault(path.as_posix(), []).append((number, conditions[number]))
        self.assertEqual(
            sorted(setters),
            ["darwin/app/macos/main.cpp", "darwin/device/gpu/display.hpp"],
        )
        for number, conditions in setters["darwin/app/macos/main.cpp"]:
            self.assertEqual(
                conditions,
                [f"if {LAB_MACRO}"],
                f"darwin/app/macos/main.cpp:{number} sets the option outside the lab block",
            )
        # The display's own word carries the option to the helper process
        # that the colour test launcher starts; it only decodes it.
        self.assertEqual(
            [
                line.strip()
                for line in (ROOT / "darwin/device/gpu/display.hpp").read_text().splitlines()
                if re.search(r"offerScanout10Bit\s*=[^=]", line)
            ],
            [".offerScanout10Bit = (word & 4U) != 0,"],
        )
        # Every other launcher refuses the argument: the only lines that name
        # it are the lab's setter and the refusal in the `#else` branch.
        main = (ROOT / "darwin/app/macos/main.cpp").read_text()
        conditions = conditions_by_line(main)
        seen = set()
        for number, line in enumerate(main.splitlines(), 1):
            if "offer-scanout-10bit" in line:
                seen.add(tuple(conditions[number]))
        self.assertEqual(seen, {(f"if {LAB_MACRO}",), (f"not (if {LAB_MACRO})",)})

    # ---- install and package rules ---------------------------------------

    def test_nothing_installs_or_packages_a_colour_test_launcher(self) -> None:
        commands = cmake_commands()
        names = set()
        for command in commands:
            if command.name == APP_FUNCTION and "COLOUR_TEST" in command.arguments[3:]:
                names.add(command.arguments[0])
        self.assertTrue(names)
        installing = [command for command in commands if self.installs(command)]
        # The rules that exist, so that a test that finds none cannot pass.
        self.assertGreaterEqual(len(installing), 3)
        for command in installing:
            where = f"{command.path}:{command.line}: {command.name}({command.text})"
            self.assertIn(command.path, INSTALLERS, f"{where} installs outside the known files")
            self.assertFalse(COLOUR_TEST_NAME.search(command.text), where)
            for name in names:
                self.assertNotIn(name, command.arguments, where)
            if command.name == "install" and command.arguments[0] == "TARGETS":
                targets = []
                for argument in command.arguments[1:]:
                    if argument.isupper():
                        break
                    targets.append(argument)
                self.assertLessEqual(set(targets), INSTALLERS[command.path], where)
            elif command.name == "install":
                self.assertIn(command.arguments[0], {"FILES"}, where)

    @staticmethod
    def installs(command: Command) -> bool:
        if command.name in {"install", "export"} or command.name.startswith(("cpack", "install_")):
            return True
        if command.name == "include" and command.arguments[:1] in (
            ("CPack",),
            ("InstallRequiredSystemLibraries",),
        ):
            return True
        if (
            command.name == "set"
            and command.arguments[:1]
            and command.arguments[0].upper().startswith("CPACK_")
        ):
            return True
        if (
            command.name == "file"
            and command.arguments[:1]
            and command.arguments[0].upper() == "INSTALL"
        ):
            return True
        return False

    # ---- packaging ---------------------------------------------------------

    def test_no_packaging_file_names_the_lab(self) -> None:
        files = packaging_files()
        self.assertTrue({"scripts/build-xcframework.sh"} <= {path.as_posix() for path in files})
        for path in files:
            text = read(path)
            for pattern in (LAB_SWITCHES, COLOUR_TEST_NAME):
                found = pattern.search(text)
                self.assertIsNone(
                    found, f"{path} names the colour test {found and found.group(0)!r}"
                )

    def test_no_package_is_built_with_the_integration_tests_or_the_lab_launcher(self) -> None:
        seen = {}
        for path in packaging_files():
            text = read(path)
            for switch in BUILD_SWITCHES:
                for match in re.finditer(rf"{switch}(?::\w+)?\s*[=:]?\s*([^\s\\\"';,)]*)", text):
                    seen.setdefault(path.as_posix(), []).append(match.group(1))
                    self.assertTrue(
                        all_off(match.group(1)),
                        f"{path}: {switch} is given {match.group(1)!r}, not off",
                    )
        self.assertEqual(seen.get("scripts/build-xcframework.sh"), ["OFF"])

    def test_the_presets_a_package_is_built_with_leave_the_lab_off(self) -> None:
        presets = {
            preset["name"]: preset
            for preset in json.loads((ROOT / "CMakePresets.json").read_text())["configurePresets"]
        }

        def resolved(name: str, variable: str):
            preset = presets[name]
            if variable in preset.get("cacheVariables", {}):
                return preset["cacheVariables"][variable]
            inherits = preset.get("inherits", [])
            for parent in [inherits] if isinstance(inherits, str) else inherits:
                value = resolved(parent, variable)
                if value is not None:
                    return value
            return None

        used = set()
        for path in packaging_files():
            text = read(path)
            used.update(re.findall(r"--preset[= ]\"?([A-Za-z][A-Za-z0-9_.-]*)", text))
            used.update(re.findall(r"\bPRESET=([A-Za-z][A-Za-z0-9_.-]*)", text))
        used |= {name for name in presets if name.startswith(("ios-", "kernarium-"))}
        used &= set(presets)
        self.assertIn("kernarium-ios-device-android", used)
        self.assertIn("ios-simulator", used)
        for name in sorted(used):
            for variable in BUILD_SWITCHES:
                value = resolved(name, variable)
                self.assertTrue(
                    value is None or all_off(str(value)),
                    f"preset {name} sets {variable} to {value!r}",
                )


class CMakeScannerTests(unittest.TestCase):
    """The scanner the checks stand on reads what a rule can be hidden in."""

    def test_a_command_over_several_lines_with_comments_and_quotes(self) -> None:
        text = (
            "install( # comment ( with a paren\n"
            "    TARGETS\n"
            "    # another)\n"
            "    colour-test  #[[ bracket\n comment ]] second\n"
            '    "quoted ) arg"\n'
            "    DESTINATION bin\n"
            ")\n"
            "# endif()\n"
            "set(x [==[ raw ) text ]==] y)\n"
        )
        first, second = parse_cmake(text)
        self.assertEqual(first.name, "install")
        self.assertEqual(
            first.arguments,
            ("TARGETS", "colour-test", "second", "quoted ) arg", "DESTINATION", "bin"),
        )
        self.assertEqual(first.line, 1)
        self.assertEqual(second.name, "set")
        self.assertEqual(second.arguments, ("x", "[==[ raw ) text ]==]", "y"))
        self.assertEqual(second.line, 10)

    def test_nested_parentheses_and_case(self) -> None:
        (command,) = parse_cmake("IF(a AND (b OR c))\n")
        self.assertEqual(command.name, "if")
        self.assertEqual(command.arguments, ("a", "AND", "(", "b", "OR", "c", ")"))

    def test_a_branch_of_an_else_is_not_the_if_branch(self) -> None:
        commands = parse_cmake(
            "if(A)\n  one()\nelse()\n  two()\nendif()\n"
            "if(NOT A)\n  three()\nendif()\n"
            "if(A OR B)\n  four()\nendif()\n"
        )
        by_name = {command.name: blocks for command, blocks in guarded(commands)}
        self.assertTrue(in_branch_of(by_name["one"], "A"))
        self.assertFalse(in_branch_of(by_name["two"], "A"))
        self.assertTrue(in_branch_of(by_name["three"], "A", negated=True))
        self.assertFalse(in_branch_of(by_name["three"], "A"))
        self.assertFalse(in_branch_of(by_name["four"], "A"))

    def test_the_conditions_of_a_line(self) -> None:
        found = conditions_by_line(
            "a\n#if X\nb\n#if defined(Y)\nc\n#endif\nd\n#else\ne\n#endif\nf\n"
        )
        self.assertEqual(found[1], [])
        self.assertEqual(found[3], ["if X"])
        self.assertEqual(found[5], ["if X", "if defined(Y)"])
        self.assertEqual(found[7], ["if X"])
        self.assertEqual(found[9], ["not (if X)"])
        self.assertEqual(found[11], [])

    def test_values_that_are_off(self) -> None:
        for value in ("OFF", "off", "false", "0", '"OFF"', "NO"):
            self.assertTrue(all_off(value), value)
        for value in ("ON", "true", "1", "$flag", "${X}", ""):
            self.assertFalse(all_off(value), value)


class ListedFilesTests(unittest.TestCase):
    """The checks judge the files Git lists: a checkout that also holds ignored
    ones (dependency sources, a nested clone) gives the verdict of a clean one."""

    def test_an_ignored_file_is_never_a_file_of_the_repository(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            git = ["git", "-C", scratch]
            subprocess.run([*git, "init", "-q"], check=True, stdin=subprocess.DEVNULL)
            (root / ".gitignore").write_text("/external/*\n", encoding="utf-8")
            for name in ("darwin/CMakeLists.txt", "external/sources/dwarves/CMakeLists.txt"):
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text("install(TARGETS codiff)\n", encoding="utf-8")
            subprocess.run([*git, "add", "darwin"], check=True, stdin=subprocess.DEVNULL)
            listed_files.cache_clear()
            try:
                with mock.patch.object(sys.modules[__name__], "ROOT", root):
                    self.assertEqual(
                        [
                            path.as_posix()
                            for path in repository_files()
                            if path.name != ".gitignore"
                        ],
                        ["darwin/CMakeLists.txt"],
                    )
                    self.assertEqual(
                        [command.path for command in cmake_commands()], ["darwin/CMakeLists.txt"]
                    )
            finally:
                listed_files.cache_clear()


if __name__ == "__main__":
    ROOT = pathlib.Path(sys.argv.pop(1))
    unittest.main()
