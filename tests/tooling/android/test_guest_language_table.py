#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The tool that makes the table of languages a new Android guest can start in.

android/lineage-24/tools/guest_language_table.py reads a release's framework resources and Setup
Wizard, with synthetic resource tables here: the language list `supported_locales`, the languages
the framework has resources for, and the languages the wizard's Welcome string is translated in.
A language stays only when all three agree; scripts, regions, legacy codes and pseudo-locales are
resolved as Android's own picker does. Each entry layout aapt2 writes reads the same.
"""

from __future__ import annotations

import argparse
import importlib.util
import subprocess
import sys
import tempfile
from pathlib import Path

from arsc_fixture import Entry, apk, resource_table

WELCOME = "setup_welcome_message"


def fail(message: str) -> None:
    raise SystemExit(f"guest language table test: {message}")


def load(tool: Path):
    spec = importlib.util.spec_from_file_location("guest_language_table", tool)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def framework(
    supported: list[str], configs: list[tuple[str, str, str]], layout: str = "u32"
) -> bytes:
    """A framework resource table: the default-configuration `supported_locales`, an array of the
    same name in German that must be ignored, and a string in each configuration."""
    arrays = [
        (("de", "", ""), [Entry("supported_locales", ["xx-YY"])]),
        (("", "", ""), [Entry("supported_locales", supported)]),
    ]
    strings = [(config, [Entry("app_name", "x")]) for config in [("", "", ""), *configs]]
    return resource_table(strings=strings, arrays=arrays, layout=layout)


def wizard(
    welcome: list[tuple[str, str, str]],
    other: list[tuple[str, str, str]] = (),
    layout: str = "u32",
    compact: bool = False,
    default: bool = True,
) -> bytes:
    """A Setup Wizard resource table: the Welcome string in the configurations `welcome`, and a
    different string in the configurations `other`."""
    strings = [
        (config, [Entry(WELCOME, "w", compact)]) for config in ([("", "", "")] if default else [])
    ]
    strings += [(config, [Entry(WELCOME, "w", compact)]) for config in welcome]
    strings += [(config, [Entry("other", "o", compact)]) for config in other]
    return resource_table(strings=strings, layout=layout)


def rows(tool, framework_table: bytes, wizard_table: bytes) -> dict[str, list[str]]:
    return dict(tool.rows(framework_table, wizard_table))


def expect(found, wanted, what: str) -> None:
    if found != wanted:
        fail(f"{what}: wanted {wanted}, got {found}")


def expect_error(tool, what: str, text: str, framework_table: bytes, wizard_table: bytes) -> None:
    try:
        tool.rows(framework_table, wizard_table)
    except tool.TableError as error:
        if text not in str(error):
            fail(f"{what}: the error says {str(error)!r}, not {text!r}")
        return
    fail(f"{what}: no error")


def cases(tool) -> int:
    count = 0

    def check(what, supported, framework_configs, welcome, wanted, other=(), **options) -> None:
        nonlocal count
        count += 1
        found = rows(
            tool,
            framework(supported, framework_configs, options.get("layout", "u32")),
            wizard(welcome, other, **options),
        )
        expect(found, wanted, what)

    de, fr, ja = ("de", "", ""), ("fr", "", ""), ("ja", "", "")
    # The three agree: listed, in the framework, and a Welcome string in the wizard.
    listed = ["en-US", "de-DE", "de-AT", "fr-FR", "ja-JP", "fi-FI", "ga-IE", "ko-KR"]
    check(
        "the languages all three have",
        listed,
        [de, fr, ja, ("fi", "", ""), ("ga", "", "")],
        [de, fr, ja],
        {"de": ["DE", "AT"], "en": ["US"], "fr": ["FR"], "ja": ["JP"]},
        # Finnish has wizard strings, but not the Welcome page: it opens in English.
        other=[("fi", "", ""), ("ko", "", "")],
    )
    check(
        "a language the wizard has and the framework lacks",
        ["ja-JP", "de-DE"],
        [de],
        [de, ja],
        {"de": ["DE"]},
    )
    check(
        "a language the framework has and the wizard lacks",
        ["ja-JP", "de-DE"],
        [de, ja],
        [de],
        {"de": ["DE"]},
    )
    check("a language the list lacks", ["de-DE"], [de, fr], [de, fr], {"de": ["DE"]})
    check("a list without English has none", ["de-DE"], [de], [de], {"de": ["DE"]})

    # A resource configuration for one region is for the language; regions are the list's.
    check(
        "a language only the resources of one region have",
        ["ast-ES", "ast-AD"],
        [("ast", "", "ES")],
        [("ast", "", "ES")],
        {"ast": ["ES", "AD"]},
    )
    check(
        "the regions of the list in its order, once each",
        ["pt-PT", "pt-BR", "pt-PT", "pt-AO"],
        [("pt", "", "BR")],
        [("pt", "", "BR"), ("pt", "", "PT")],
        {"pt": ["PT", "BR", "AO"]},
    )

    # Scripts follow the resources' defaults, and a region can change them.
    scripted = [
        "sr-Cyrl-RS", "sr-Latn-RS", "sr-Latn-ME", "zh-Hans-CN", "zh-Hans-SG", "zh-Hant-TW", "zh-Hant-HK",
        "pa-Guru-IN", "pa-Arab-PK", "uz-Latn-UZ", "uz-Cyrl-UZ", "az-Latn-AZ", "az-Cyrl-AZ",
    ]  # fmt: skip
    sr, zh_cn, zh_tw, zh_hk = ("sr", "", ""), ("zh", "", "CN"), ("zh", "", "TW"), ("zh", "", "HK")
    configs = [sr, zh_cn, zh_tw, zh_hk, ("pa", "", ""), ("uz", "Latn", ""), ("az", "", "")]
    check(
        "a resource configuration without a script means the language's usual one",
        scripted,
        configs,
        configs,
        {
            "az-Latn": ["AZ"],
            "pa-Guru": ["IN"],
            "sr-Cyrl": ["RS"],
            "uz-Latn": ["UZ"],
            "zh-Hans": ["CN", "SG"],
            "zh-Hant": ["TW", "HK"],
        },
    )
    check(
        "a script of the configuration is the script",
        scripted,
        [("sr", "Latn", ""), ("uz", "Cyrl", "")],
        [("sr", "Latn", ""), ("uz", "Cyrl", "")],
        {"sr-Latn": ["RS", "ME"], "uz-Cyrl": ["UZ"]},
    )
    check(
        "Traditional Chinese alone, by its region",
        scripted,
        [zh_tw],
        [zh_tw],
        {"zh-Hant": ["TW", "HK"]},
    )
    check("Hong Kong is Traditional", scripted, [zh_hk], [zh_hk], {"zh-Hant": ["TW", "HK"]})
    check(
        "the script the wizard lacks is left out",
        scripted,
        [zh_cn, zh_tw],
        [zh_cn],
        {"zh-Hans": ["CN", "SG"]},
    )
    check(
        "Montenegrin is Latin",
        ["sr-Cyrl-RS", "sr-Latn-ME"],
        [("sr", "", "ME")],
        [("sr", "", "ME")],
        {"sr-Latn": ["ME"]},
    )

    # The codes Java dropped, the pseudo-locales and numbering systems.
    modern = ["id-ID", "he-IL", "fil-PH"]
    legacy = [("in", "", ""), ("iw", "", ""), ("tl", "", "")]
    check(
        "legacy codes in the resources",
        modern,
        legacy,
        legacy,
        {"fil": ["PH"], "he": ["IL"], "id": ["ID"]},
    )
    check(
        "legacy codes in the list",
        ["in-ID", "iw-IL", "tl-PH"],
        legacy,
        legacy,
        {"fil": ["PH"], "he": ["IL"], "id": ["ID"]},
    )
    check(
        "pseudo-locales are no language",
        ["en-US", "en-XA", "ar-XB", "ar-EG"],
        [("en", "", "XA"), ("ar", "", "XB")],
        [("en", "", "XA"), ("ar", "", "XB")],
        {"en": ["US"]},
    )
    check(
        "a numbering system is the language's region",
        ["ar-EG", "ar-EG-u-nu-latn", "ar-AE-u-nu-arab"],
        [("ar", "", "")],
        [("ar", "", "")],
        {"ar": ["EG"]},
    )
    check(
        "an entry without a region is not listed",
        ["de", "fr-FR"],
        [de, fr],
        [de, fr],
        {"fr": ["FR"]},
    )

    # Every entry layout aapt2 writes.
    for layout in ("u32", "u16", "sparse"):
        for compact in (False, True):
            check(
                f"{layout} offsets, compact {compact}",
                ["en-US", "de-DE", "fr-FR"],
                [de, fr],
                [de],
                {"de": ["DE"], "en": ["US"]},
                other=[fr],
                layout=layout,
                compact=compact,
            )
    return count


def errors(tool) -> int:
    supported = ["en-US", "de-DE"]
    good = framework(supported, [("de", "", "")])
    welcome = wizard([("de", "", "")])
    expect_error(
        tool,
        "a script nothing lists",
        "has the script xx-Xxxx",
        framework(supported, [("xx", "Xxxx", "")]),
        wizard([("xx", "Xxxx", "")]),
    )
    expect_error(
        tool,
        "a language with scripts and no usual one",
        "no script the language list gives",
        framework(["zz-Latn-AA", "zz-Cyrl-AA"], [("zz", "", "")]),
        wizard([("zz", "", "")]),
    )
    expect_error(
        tool,
        "no Welcome string",
        WELCOME,
        good,
        resource_table(strings=[(("", "", ""), [Entry("a", "b")])]),
    )
    expect_error(
        tool,
        "no language list",
        "supported_locales",
        resource_table(strings=[(("", "", ""), [Entry("a", "b")])]),
        welcome,
    )
    expect_error(tool, "no resource table", "not a resource table", b"not a table at all", welcome)
    expect_error(tool, "a cut table", "", good[: len(good) // 2], welcome)
    return 6


def command_line(tool_path: Path, directory: Path, tool) -> int:
    (directory / "framework-res.apk").write_bytes(
        apk(framework(["en-US", "de-DE"], [("de", "", "")]))
    )
    (directory / "wizard.apk").write_bytes(apk(wizard([("de", "", "")])))
    table = directory / "GuestLanguageTable.swift"

    def run(*extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [
                sys.executable,
                "-I",
                str(tool_path),
                "--framework-res",
                str(directory / "framework-res.apk"),
                "--setup-wizard",
                str(directory / "wizard.apk"),
                "--table",
                str(table),
                *extra,
            ],  # fmt: skip
            capture_output=True,
            text=True,
            timeout=60,
        )

    printed = run()
    if printed.returncode != 0 or "        de:DE\n        en:US\n" not in printed.stdout:
        fail(f"printing the table failed: {printed.stdout!r} {printed.stderr!r}")
    if table.exists():
        fail("printing the table wrote the file")
    missing = run("--check")
    if missing.returncode == 0:
        fail("--check accepted a missing table")
    if run("--write").returncode != 0 or table.read_text(encoding="utf-8") != printed.stdout:
        fail("--write did not write what is printed")
    if run("--check").returncode != 0:
        fail("--check refused the table it just wrote")
    table.write_text(printed.stdout.replace("de:DE", "de:AT"), encoding="utf-8")
    stale = run("--check")
    if stale.returncode != 1 or "is not this release's table" not in stale.stderr:
        fail(f"--check accepted a table of another release: {stale.returncode} {stale.stderr!r}")
    (directory / "wizard.apk").write_bytes(b"not an archive")
    unreadable = run("--check")
    if unreadable.returncode != 1 or "no readable resource table" not in unreadable.stderr:
        fail(
            f"an unreadable wizard was not reported: {unreadable.returncode} {unreadable.stderr!r}"
        )
    if tool.swift_source([("de", ["DE", "AT"])]).count("\n") < 8:
        fail("the Swift source is too short")
    return 6


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, required=True)
    arguments = parser.parse_args()
    tool_path = arguments.source_root.resolve() / "android/lineage-24/tools/guest_language_table.py"
    tool = load(tool_path)
    checked = cases(tool) + errors(tool)
    with tempfile.TemporaryDirectory(prefix="language-table-") as temporary:
        checked += command_line(tool_path, Path(temporary), tool)
    print(f"guest language table: {checked} cases held")


if __name__ == "__main__":
    sys.exit(main())
