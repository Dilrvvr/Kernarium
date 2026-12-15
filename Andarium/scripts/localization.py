#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The String Catalogs of Andarium: check them, and bring them up to date with the code.

Andarium is localized in Simplified Chinese (zh-Hans), Traditional Chinese
(zh-Hant), Japanese (ja) and Spanish as spoken in Spain (es, the informal tú).
English is the development language and its text is the key. The strings live in:

  Andarium/Localization/Localizable.xcstrings   the application's screens
  Andarium/Localization/InfoPlist.xcstrings     the permission explanations
  Andarium/Localization/WhatsNew.xcstrings      the release notes, Shared/WhatsNew.json
  Andarium/Localization/WhatsNewJIT.xcstrings   the release notes about the JIT, Shared/WhatsNewJIT.json (table "WhatsNewJIT")
  Andarium/Localization/JIT.xcstrings           the JIT texts (table "JIT")
  Andarium/Localization/Feedback.xcstrings      the texts of Send feedback (table "Feedback"), carried by the builds that name a receiver only
  Andarium/Localization/FollowX.xcstrings       the text of Follow developer on X (table "FollowX"), carried by the builds that name a handle only
  Andarium/Localization/AppShortcuts.xcstrings  the phrases Siri and Search understand for Add to Home Screen (table "AppShortcuts")
  Andarium/AndariumCore/Sources/AndariumCore/Resources/Localizable.xcstrings
                                                the words the model says
  GuestHost/Core/Sources/GuestHostCore/Resources/Localizable.xcstrings
                                                the words both applications say the same way (the update notice)

    localization.py check [--root DIR]
    localization.py sync --stringsdata DIR [--stringsdata DIR ...] [--check] [--root DIR]

`check` fails on anything a person would see as a defect in a translation: a
key with no value, or a value that is not marked translated, in a language; a
stale key; a format specifier (compared by argument position) or plural category
that does not fit the source or the language, or a plural that lacks a category
its language has (Spanish: one and other, and it may add many) or holds none
as text, in any device branch it lies in, or that the English has and the
language leaves out; an unescaped `%` (in the What's New table, whose notes are
shown as written, an escaped one instead); a Google name, but for the notice that
Android has no Google apps, which names Google and Google Play services (below);
the feedback line "That's on purpose. Why", which in every language is the first
words, nothing but spacing or punctuation (never a letter, a digit or a symbol),
and then the table's own "Why" (the code colours that word), and is in the
Feedback table; a language the project lists or a catalog carries that the
application does not have, or one it has that the project does not list (its
catalogs are never read), or a catalog file under Andarium that this script does
not list; a leaf (a plural form and an Info.plist value included) left as one
of the English forms of its key, or different from one only in case, without the
key being on the list in Localization/english-only.json; a language that does
not keep, as the English writes it, a text that list names under `required` (the
label Root, the unit dpi, Apple's capability names), as a whole word, in each
variation whose English holds it, or unchanged where the English is that label
itself; a localized
application name, as supplied, that is empty or not the name; a word the
glossary retired, in any capitalization (the guest is 虚拟机 and 虛擬機器, never
客户机 or 客體; Chinese says 你, never 您; Spanish says ordenador, never
computador or computadora, tú, never usted, and never calls the guest invitado
or huésped); a space between Chinese or Japanese text and a Latin word or
number (iOS writes none);
a half-width question mark, exclamation mark or comma after Chinese or
Japanese text; an Info.plist permission text, or a note of either What's New
file, without a catalog entry. A key is its English text, or a name with the English
text as its `en` value.

The list in english-only.json records decisions, not a census: `identical`
names the keys a catalog translates to their own English text on purpose, and
`english` names texts that stay English in the code and why. An entry of the
list that is malformed (not an object, a term that is no text) is reported and
left out of every check. A string that is nowhere on it and is not translated is
found by the pseudo-language run (Andarium/README.md#languages), which no list
can replace.

`sync` is Xcode's catalog update, for a build that did not run in the editor:
it merges the strings the Swift compiler extracted (`*.stringsdata`, found
under each DIR after a build with `SWIFT_EMIT_LOC_STRINGS`) into the
catalogs, adding a new key in the state `new` and marking a key no code uses
`stale`. Give it the output of every target that shares a catalog. With
`--check` it changes nothing and fails when a catalog would change. A key of
no text (a title written as a literal "") is refused with its place and syncs
nothing.

Send feedback (Andarium/README.md#send-feedback) has its own Feedback table,
built only where the build names a receiver: a check needs
`FEEDBACK_ADDRESS=feedback@example.com` on the `xcodebuild` line and fails on a
build that extracted no string of the table, as the keys of code compiled out
would read as stale.

Follow developer on X (Andarium/README.md#follow-developer-on-x) has its own
FollowX table, built only where the build names a handle: a check needs
`FOLLOW_X_HANDLE=example_handle` on the `xcodebuild` line and fails on a build
that extracted no string of the table.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import collections
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import typing
import unicodedata

# The languages of an application's catalogs, besides English: each application has its own set. The default is the
# set of Deckarium's catalog (Kernarium has no catalog of its own); Andarium adds Spanish, and `check` holds its
# catalogs to that set.
LANGUAGES = ("ja", "zh-Hans", "zh-Hant")
ANDARIUM_LANGUAGES = LANGUAGES + ("es",)
SOURCE_LANGUAGE = "en"
# The plural categories each language (CLDR) must write wherever it varies by plural: Japanese and Chinese have only
# "other"; Spanish has "one" and "other".
PLURAL_CATEGORIES = {
    "en": {"one", "other"},
    "ja": {"other"},
    "zh-Hans": {"other"},
    "zh-Hant": {"other"},
    "es": {"one", "other"},
}
# What a language may also write, never has to: Spanish has "many" (for millions), which Xcode may write beside
# "one" and "other".
OPTIONAL_PLURAL_CATEGORIES = {"es": {"many"}}

CORE_CATALOG = "Andarium/AndariumCore/Sources/AndariumCore/Resources/Localizable.xcstrings"
GUEST_HOST_CATALOG = "GuestHost/Core/Sources/GuestHostCore/Resources/Localizable.xcstrings"
CATALOGS = {
    "Localizable": "Andarium/Localization/Localizable.xcstrings",
    "InfoPlist": "Andarium/Localization/InfoPlist.xcstrings",
    "WhatsNew": "Andarium/Localization/WhatsNew.xcstrings",
    "WhatsNewJIT": "Andarium/Localization/WhatsNewJIT.xcstrings",
    "JIT": "Andarium/Localization/JIT.xcstrings",
    "Feedback": "Andarium/Localization/Feedback.xcstrings",
    "FollowX": "Andarium/Localization/FollowX.xcstrings",
    "AppShortcuts": "Andarium/Localization/AppShortcuts.xcstrings",
    "AndariumCore": CORE_CATALOG,
    "GuestHostCore": GUEST_HOST_CATALOG,
}
ENGLISH_ONLY = "Andarium/Localization/english-only.json"
# The release notes each What's New table holds. The JIT's are a file and a table of their own, which the
# AltStore configuration leaves out with the rest of the JIT.
NOTE_FILES = {
    "WhatsNew": "Andarium/Andarium/Shared/WhatsNew.json",
    "WhatsNewJIT": "Andarium/Andarium/Shared/WhatsNewJIT.json",
}
PROJECT = "Andarium/Andarium.xcodeproj/project.xcproj"
# Where Andarium's catalogs are: every `.xcstrings` file under these is in CATALOGS. The shared catalog of the
# GuestHost core is Andarium's too, as it ships in it.
CATALOG_ROOTS = ("Andarium", "GuestHost/Core")
# A directory a build wrote: its copies of a catalog are not sources.
BUILD_DIRECTORIES = {"build", "DerivedData", "node_modules"}
# The tables whose texts are looked up by their text and shown as written, never formatted: a `%` in
# them is a percent sign, `%%` would be shown as two, and nothing in them is a format specifier.
UNFORMATTED_TABLES = tuple(NOTE_FILES)
# The target of the application: its settings name the permission texts.
APPLICATION_TARGET = "Andarium"
# The name no language translates: a localized bundle name is this text, or none.
APPLICATION_NAME = "Andarium"

# The feedback line that collapses the no-Google-apps note: its first words and then the word that opens the answer,
# which the code colours. The line must be those two texts, in this order, in every language.
WHY_CUE_CATALOG = "Feedback"
WHY_CUE_LINE = "That\u2019s on purpose. Why"
WHY_CUE_FIRST_WORDS = "That\u2019s on purpose."
WHY_CUE_WORD = "Why"

# The tables of the features that are compiled in only where the build names their value, and how a development
# build names it.
FEATURE_TABLES = {
    "Feedback": "FEEDBACK_ADDRESS=feedback@example.com to compile Send feedback in",
    "FollowX": "FOLLOW_X_HANDLE=example_handle to compile Follow developer on X in",
}

# Where the compiler-extracted strings of each source tree belong.
SYNC_SOURCES = {
    "Localizable": ("Andarium/Andarium/", "GuestHost/Sources/", "GuestHost/UI/"),
    "JIT": ("Andarium/Andarium/",),
    "Feedback": ("Andarium/Andarium/",),
    "FollowX": ("Andarium/Andarium/",),
    "AppShortcuts": ("Andarium/Andarium/",),
    "AndariumCore": ("Andarium/AndariumCore/Sources/AndariumCore/",),
    "GuestHostCore": ("GuestHost/Core/Sources/GuestHostCore/",),
}

# Names the interface never carries. A guest's apps are the guest's own; the
# words of Andarium do not name another company's products.
GOOGLE_NAMES = re.compile(
    r"google|gboard|gmail|youtube|play\s*(?:store|services|protect)|\bgms\b|\bpixel\b|chromecast|"
    r"グーグル|ググ|谷歌|古狗",
    re.IGNORECASE,
)

# The one exception to that rule: the notice that Android has no Google apps, on
# purpose (the boot screen's panel and Send feedback's line,
# Andarium/README.md#runtime) names Google and Google Play services. Only
# these keys may, and only by these two names, in Latin letters in every
# language: "Google" not followed by another name ("Google Maps", "GoogleTV")
# and "Google Play" followed by the word for services in the language. The rule
# runs on what is left, so a Play Store, a Gmail, a "Google Play Store", a
# "Google Play商店" or a 谷歌 in them is still a problem.
GOOGLE_NOTICE_KEYS = {
    "Localizable": {
        "No Google apps",
        "Google licenses them only to makers of certified devices. "
        "Install apps from files; many work without them.",
    },
    "Feedback": {
        "Missing Google apps?",
        "Dismiss Google apps note",
        "Google licenses them only to makers of certified devices. "
        "Install apps from files; many work without them.",
    },
}
GOOGLE_NOTICE_NAMES = re.compile(
    r"Google Play(?: services|服务|服務|開発者サービス)|Google(?! ?[A-Z])"
)


def names_google(text: str, notice: bool) -> bool:
    """Whether `text` names a Google product; a key of the notice may name Google and Google Play services."""
    if notice:
        text = GOOGLE_NOTICE_NAMES.sub("", text)
    return bool(GOOGLE_NAMES.search(text))


# Words the glossary retired, by language, and the person's pronoun: the app says 你 and tú, as iOS does. Spanish is
# the Spanish of Spain: ordenador, not the Latin American computador or computadora.
RETIRED_TERMS = {
    "zh-Hans": ("客户机", "您"),
    "zh-Hant": ("客體", "您"),
    "ja": ("ゲスト",),
    "es": ("computador", "invitado", "huésped", "usted"),
}
# What an Info.plist catalog may also hold: the names of the application, which no language translates.
INFO_PLIST_NAMES = ("CFBundleName", "CFBundleDisplayName")
CJK = r"\u3040-\u30ff\u3400-\u4dbf\u4e00-\u9fff\uf900-\ufaff"
CJK_LATIN_SPACE = re.compile(rf"[{CJK}] +[A-Za-z0-9%]|[A-Za-z0-9%@] +[{CJK}]")
CJK_ASCII_PUNCTUATION = re.compile(rf"[{CJK}][?!,;]")

SPECIFIER = re.compile(
    r"%(?:(?P<position>\d+)\$)?[-+ 0#]*(?:\d+|\*)?(?:\.\d+)?(?P<conversion>(?:hh|h|ll|l|q|L|z|t|j)?[@diuoxXfFeEgGcsSpaA])"
)


class Problems:
    def __init__(self) -> None:
        self.items: list[str] = []

    def add(self, where: str, message: str) -> None:
        self.items.append(f"{where}: {message}")


def read_json(path: pathlib.Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def specifiers(text: str) -> tuple[list[str], list[int] | None]:
    """The conversions of a format string in the order the arguments are given, and the explicit positions, if any.
    `%%` is not a conversion."""
    # A substitution (`%#@name@`) stands for another string of the entry, which is checked on its own.
    stripped = re.sub(r"%#@\w+@", "", text.replace("%%", ""))
    found = [match for match in SPECIFIER.finditer(stripped)]
    conversions = [match["conversion"] for match in found]
    positions = [int(match["position"]) for match in found if match["position"]]
    if positions and len(positions) != len(found):
        return conversions, [0]  # mixed positional and plain: never valid
    return conversions, positions or None


def in_argument_order(conversions: list[str], positions: list[int] | None) -> list[str] | None:
    """The conversions by argument slot: a format string with positions gives each conversion the slot it names. None
    when the positions are not 1 to the number of conversions."""
    if positions is None:
        return conversions
    if sorted(positions) != list(range(1, len(conversions) + 1)):
        return None
    ordered = [""] * len(conversions)
    for position, conversion in zip(positions, conversions):
        ordered[position - 1] = conversion
    return ordered


def format_problem(source: str, translation: str) -> str | None:
    """Why `translation` cannot be formatted with the arguments of `source`; None when it can. The arguments are
    compared by slot: the caller's first argument is the one a translation's `%1$` names, whatever its type."""
    want, want_positions = specifiers(source)
    have, positions = specifiers(translation)
    if positions == [0]:
        return "mixes positional and plain format specifiers"
    want = in_argument_order(want, None if want_positions == [0] else want_positions) or want
    if positions is not None:
        have = in_argument_order(have, positions)
        if have is None:
            return f"its positions {sorted(positions)} are not 1 to {len(positions)}"
        if have != want:
            return f"its specifiers {have} (by position) are not those of the source {want}"
        return None
    if have != want and sorted(have) != sorted(want):
        return f"its specifiers {have} are not those of the source {want}"
    if have != want:
        return f"its specifiers {have} are in another order than the source's {want}; give them positions (%1$@)"
    return None


def text_of(unit: dict) -> str | None:
    """The text of a string unit; None when its value is no text (a JSON null or a number). A unit with no value
    has the empty text."""
    value = unit.get("value", "")
    return value if isinstance(value, str) else None


def substitution_identity(name: str, substitution: dict) -> tuple:
    """What a substitution counts, whatever its local name: the argument and the way it formats it; the name only
    when it states neither."""
    if isinstance(substitution, dict) and (
        "argNum" in substitution or "formatSpecifier" in substitution
    ):
        return (str(substitution.get("argNum")), str(substitution.get("formatSpecifier")))
    return (name,)


def walk(localization: dict, place: str = "", path: tuple = ()):
    """Every string unit of one language's localization: (where, unit, plural category or None, its path). The path
    is canonical: a segment per device branch, plural case and substitution (by what it counts) down to the unit, so
    that two localizations are compared place by place."""
    if "stringUnit" in localization:
        yield place, localization["stringUnit"], None, path
    # An App Shortcut's phrases: one unit for each, in the state of the set.
    string_set = localization.get("stringSet", {})
    for index, value in enumerate(string_set.get("values", []), start=1):
        yield (
            f"{place}/phrase {index}",
            {"state": string_set.get("state"), "value": value},
            None,
            path + (("phrase", str(index)),),
        )
    for name, substitution in localization.get("substitutions", {}).items():
        segment = ("substitution", substitution_identity(name, substitution))
        yield from walk(substitution, f"{place}/substitution {name}", path + (segment,))
    for kind, cases in localization.get("variations", {}).items():
        for case, inner in cases.items():
            for where, unit, category, inner_path in walk(
                inner, f"{place}/{kind} {case}", path + ((kind, case),)
            ):
                yield (
                    where,
                    unit,
                    case if kind == "plural" and category is None else category,
                    inner_path,
                )


def leaves(localization: dict):
    """Every string unit of one language's localization: (where, unit, plural category or None)."""
    for where, unit, category, _ in walk(localization):
        yield where, unit, category


class Shape(typing.NamedTuple):
    """Where a localization varies by plural: how to say so, and each case it has with whether it holds a string unit."""

    shown: str
    cases: dict[str, bool]


def plural_shapes(localization: dict) -> dict[tuple, Shape]:
    """Every place a localization varies by plural, by the branches that place lies in (the device branches and the
    substitutions, by what they count, in the order they nest, whichever of device or plural is outside). A plural
    object with no case is a place with no case; a case with no string unit under it is a case that holds none."""
    shapes: dict[tuple, Shape] = {}

    def visit(node: dict, context: tuple, shown: str, case: str | None) -> None:
        if case is not None and ("stringUnit" in node or "stringSet" in node):
            shapes.setdefault(context, Shape(shown, {})).cases[case] = True
        for name, substitution in node.get("substitutions", {}).items():
            segment = ("substitution", substitution_identity(name, substitution))
            visit(substitution, context + (segment,), f"{shown}/substitution {name}", None)
        for kind, cases in node.get("variations", {}).items():
            if kind == "plural":
                if not cases:
                    shapes.setdefault(context, Shape(shown, {}))
                for branch, inner in cases.items():
                    if not any(True for _ in walk(inner)):
                        shapes.setdefault(context, Shape(shown, {})).cases.setdefault(branch, False)
                    visit(inner, context, shown, branch)
            else:
                for branch, inner in cases.items():
                    visit(inner, context + ((kind, branch),), f"{shown}/{kind} {branch}", case)

    visit(localization, (), "", None)
    return shapes


def without_devices(context: tuple) -> tuple:
    """A plural's place with the device branches it lies in set aside: what the English and a language share when only
    one of them varies by device."""
    return tuple(segment for segment in context if segment[0] != "device")


def lone_percent(text: str) -> bool:
    """A `%` that is neither part of a format specifier nor `%%`: formatting the string would misread it."""
    stripped = re.sub(r"%#@\w+@", "", text.replace("%%", ""))
    stripped = SPECIFIER.sub("", stripped)
    return "%" in stripped


def source_text(key: str, english: dict | None) -> str:
    """The text a translation's specifiers are checked against: the key, or, for a named key, its English value."""
    if english is not None:
        values = [text_of(unit) or "" for _, unit, _ in leaves(english)]
        if values and not SPECIFIER.search(key):
            return values[-1]
    return key


def english_forms(key: str, english: dict | None) -> list[str]:
    """Every form the English text takes: the key and each leaf of its English localization."""
    forms = [key]
    if english is not None:
        forms += [text_of(unit) or "" for _, unit, _ in leaves(english)]
    return [form for form in dict.fromkeys(forms) if form.strip()]


def english_counterpart(path: tuple, texts: dict[tuple, str], key: str) -> str:
    """The English text a translated leaf answers: the English leaf at its path, or at its path without the device
    branches that the English does not vary by; with no such leaf, the plain English text: the English plain string
    unit, else the key."""
    if path in texts:
        return texts[path]
    bare = tuple(segment for segment in path if segment[0] != "device")
    return texts[bare] if bare in texts else texts.get((), key)


# A letter, digit or underscore that is not Chinese or Japanese: what a term must not touch. iOS writes no space
# between Chinese or Japanese text and a Latin word, so a term may stand against that text.
WORD_CHARACTER = rf"[^\W{CJK}]"


def holds_term(term: str, text: str) -> bool:
    """Whether `text` holds `term` as the English writes it, as a whole word: no letter, digit or underscore touches
    either end (Rootear and `%lld dpix` hold neither Root nor dpi)."""
    return (
        re.search(rf"(?<!{WORD_CHARACTER}){re.escape(term)}(?!{WORD_CHARACTER})", text) is not None
    )


def required_terms(rules: list[dict], catalog: str, key: str, english_text: str) -> list[str]:
    """The terms of the `required` list that a value must keep: those of its key, and those a term-free rule names
    that the English text of the value's own variation holds."""
    terms: list[str] = []
    for rule in rules:
        if "key" in rule:
            applies = rule.get("catalog") == catalog and rule["key"] == key
        else:
            applies = holds_term(rule["term"], english_text)
        if applies and rule["term"] not in terms:
            terms.append(rule["term"])
    return terms


def has_words(text: str) -> bool:
    """Whether a text has at least one run of three Latin letters outside its format specifiers."""
    return bool(re.search(r"[A-Za-z]{3}", SPECIFIER.sub("", text)))


def check_value(
    tag: str,
    language: str,
    key: str,
    source: str,
    forms: list[str],
    category: str | None,
    value: str,
    allowed_identical: set[str],
    used_identical: set[str],
    problems: Problems,
    notice: bool = False,
    unformatted: bool = False,
) -> None:
    if category is not None and category not in PLURAL_CATEGORIES[
        language
    ] | OPTIONAL_PLURAL_CATEGORIES.get(language, set()):
        problems.add(tag, f"uses the plural category {category!r}, which {language} does not have")
    if names_google(value, notice):
        problems.add(tag, "names a Google product; no string of Andarium does")
    problem = None if unformatted else format_problem(source, value)
    if problem:
        problems.add(tag, problem)
    if unformatted:
        if "%%" in value:
            problems.add(tag, "has `%%` in a table that is shown as written; write `%`")
    elif lone_percent(value):
        problems.add(tag, "has a `%` that is not a format specifier; write `%%`")
    for term in RETIRED_TERMS[language]:
        if term.casefold() in value.casefold():
            problems.add(tag, f"says {term}, which the glossary retired")
    if CJK_LATIN_SPACE.search(value):
        problems.add(
            tag,
            "has a space between Chinese or Japanese text and a Latin word or number; iOS writes none",
        )
    if CJK_ASCII_PUNCTUATION.search(value):
        problems.add(
            tag,
            "has a half-width ? ! , or ; after Chinese or Japanese text; use the full-width mark",
        )
    stripped = value.strip()
    for form in forms:
        if stripped == form.strip():
            if key in allowed_identical:
                used_identical.add(key)
            elif has_words(form):
                problems.add(
                    tag,
                    f"is an English form of the key; translate it, or list the key in {ENGLISH_ONLY}",
                )
            break
        if has_words(form) and stripped.lower() == form.strip().lower():
            problems.add(tag, f"differs from the English text {form!r} only in case")
            break


def categories(missing: set[str]) -> str:
    return ", ".join(repr(category) for category in sorted(missing))


def check_plural_cases(tag: str, language: str, shape: Shape, problems: Problems) -> None:
    """One place that varies by plural has every case its language has, and each case holds a string unit."""
    missing = PLURAL_CATEGORIES[language] - set(shape.cases)
    if missing:
        problems.add(tag, f"has plural variations without {categories(missing)}")
    empty = {case for case, holds in shape.cases.items() if not holds}
    if empty:
        problems.add(tag, f"has the plural {categories(empty)} with no string value")


def check_catalog(
    name: str,
    path: pathlib.Path,
    english_only: dict,
    problems: Problems,
    languages: tuple[str, ...] = LANGUAGES,
) -> set[str]:
    """One catalog's rules, for the languages of its application; the keys it holds."""
    where = path.name if name == "Localizable" else f"{name} ({path.name})"
    try:
        catalog = read_json(path)
    except (OSError, ValueError) as error:
        problems.add(where, f"cannot be read: {error}")
        return set()
    if catalog.get("sourceLanguage") != SOURCE_LANGUAGE:
        problems.add(
            where,
            f"the source language is {catalog.get('sourceLanguage')!r}, not {SOURCE_LANGUAGE!r}",
        )
    allowed_identical = {
        entry["key"] for entry in english_only.get("identical", []) if entry.get("catalog") == name
    }
    used_identical: set[str] = set()
    keys = set(catalog.get("strings", {}))
    unformatted = name in UNFORMATTED_TABLES
    for key, entry in catalog.get("strings", {}).items():
        label = f"{where}: {key!r}"
        notice = key in GOOGLE_NOTICE_KEYS.get(name, ())
        if names_google(key, notice):
            problems.add(label, "names a Google product; no string of Andarium does")
        if unformatted:
            if "%%" in key:
                problems.add(label, "has `%%` in a table that is shown as written; write `%`")
        elif lone_percent(key):
            problems.add(label, "has a `%` that is not a format specifier; write `%%`")
        if entry.get("extractionState") == "stale":
            problems.add(label, "is stale: no code uses it")
        for language in entry.get("localizations", {}):
            if language != SOURCE_LANGUAGE and language not in languages:
                problems.add(
                    label,
                    f"has a {language} translation, which the application does not list "
                    f"({', '.join(languages)}); its catalogs are never read",
                )
        if name == "InfoPlist" and key in INFO_PLIST_NAMES:
            # The application's name: no language translates it. A language may leave it out, but not empty or change it.
            # The value is read as supplied: a space around the name is a different text.
            for language, localization in entry.get("localizations", {}).items():
                for place, unit, _ in leaves(localization):
                    if text_of(unit) != APPLICATION_NAME:
                        problems.add(
                            f"{label} ({language}{place})",
                            f"is {unit.get('value', '')!r}, not the name {APPLICATION_NAME!r}",
                        )
            continue
        if entry.get("shouldTranslate") is False:
            if key not in allowed_identical:
                problems.add(label, f"is not translated but is not on the list in {ENGLISH_ONLY}")
            used_identical.add(key)
            continue
        localizations = entry.get("localizations", {})
        english = localizations.get(SOURCE_LANGUAGE)
        english_texts: dict[tuple, str] = {}
        if english is not None:
            for place, unit, category, route in walk(english):
                if category is not None and category not in PLURAL_CATEGORIES[SOURCE_LANGUAGE]:
                    problems.add(
                        label,
                        f"English has the plural category {category!r}, which English does not use",
                    )
                text = text_of(unit)
                if text is None:
                    problems.add(
                        f"{label} (en{place})",
                        f"has a value that is not text: {unit.get('value')!r}",
                    )
                    continue
                english_texts[route] = text
                problem = format_problem(key, text)
                if problem and SPECIFIER.search(key) and not unformatted:
                    problems.add(f"{label} (en{place})", problem)
        english_plurals = plural_shapes(english) if english is not None else {}
        for context, shape in english_plurals.items():
            check_plural_cases(f"{label} (en{shape.shown})", SOURCE_LANGUAGE, shape, problems)
        source = source_text(key, english)
        forms = english_forms(key, english)
        for language in languages:
            localization = localizations.get(language)
            if localization is None:
                problems.add(label, f"has no {language} translation")
                continue
            values = list(walk(localization))
            if not values:
                problems.add(label, f"{language} has no value")
            for place, unit, category, route in values:
                tag = f"{label} ({language}{place})"
                if unit.get("state") != "translated":
                    problems.add(tag, f"is in the state {unit.get('state')!r}, not 'translated'")
                value = text_of(unit)
                if value is None:
                    problems.add(tag, f"has a value that is not text: {unit.get('value')!r}")
                    continue
                if not value.strip():
                    problems.add(tag, "is empty")
                    continue
                check_value(
                    tag,
                    language,
                    key,
                    source,
                    forms,
                    category,
                    value,
                    allowed_identical,
                    used_identical,
                    problems,
                    notice,
                    unformatted,
                )
                # What the value of a variation keeps is what the English of that variation holds, not the English of
                # its siblings.
                counterpart = english_counterpart(route, english_texts, key)
                for term in required_terms(
                    english_only.get("required", []), name, key, counterpart
                ):
                    if counterpart.strip() == term:
                        if value != term:
                            problems.add(
                                tag,
                                f"does not keep {term!r} as the English writes it: the English is that label "
                                f"itself, so the value is it unchanged (the `required` list of {ENGLISH_ONLY})",
                            )
                    elif not holds_term(term, value):
                        problems.add(
                            tag,
                            f"does not keep {term!r} as the English writes it, as a whole word "
                            f"(the `required` list of {ENGLISH_ONLY})",
                        )
            # A plural carries every category its language has, in each of its device branches; and where the English
            # varies by "one" and the language has a "one" form, the language varies too (a plain string says
            # "1 instantáneas").
            places = plural_shapes(localization)
            for context, shape in places.items():
                check_plural_cases(f"{label} ({language}{shape.shown})", language, shape, problems)
            if "one" in PLURAL_CATEGORIES[language]:
                varied = {without_devices(context) for context in places}
                for context, shape in english_plurals.items():
                    if "one" in shape.cases and without_devices(context) not in varied:
                        problems.add(
                            f"{label} ({language}{shape.shown})",
                            f"has no plural variations, as the English has; {language} has a 'one' form",
                        )
    for key in sorted(allowed_identical - used_identical - keys):
        problems.add(
            where, f"the list in {ENGLISH_ONLY} names {key!r}, which is not a key of this catalog"
        )
    for entry in english_only.get("required", []):
        if "key" in entry and entry.get("catalog") == name and entry["key"] not in keys:
            problems.add(
                where,
                f"the `required` list in {ENGLISH_ONLY} names {entry.get('key')!r}, which is not a key of this catalog",
            )
    if name == WHY_CUE_CATALOG:
        check_why_cue(where, catalog.get("strings", {}), languages, problems)
    return keys


def language_value(strings: dict, key: str, language: str) -> str | None:
    """The text of a key's plain string unit in a language, None when it has none as text; English is the key itself
    unless it has a value of its own."""
    entry = strings.get(key)
    if entry is None:
        return None
    localization = entry.get("localizations", {}).get(language)
    if localization is None:
        return key if language == SOURCE_LANGUAGE else None
    value = localization.get("stringUnit", {}).get("value")
    return value if isinstance(value, str) else None


def spacing_or_punctuation(character: str) -> bool:
    """A character of a language's own spacing or punctuation (Unicode categories Z and P, and any whitespace): a
    letter, a digit or a symbol, an emoji included, is not."""
    return character.isspace() or unicodedata.category(character)[0] in "PZ"


def check_why_cue(
    where: str, strings: dict, languages: tuple[str, ...], problems: Problems
) -> None:
    """The feedback line is the first words, nothing but the language's own spacing or punctuation, and the "Why" of
    the table, in every language: the code colours the last word, so a line that ends otherwise colours something else
    (or nothing). The line is in the table: without it the check has nothing to hold."""
    if WHY_CUE_LINE not in strings:
        problems.add(where, f"has no {WHY_CUE_LINE!r} line, which the application shows collapsed")
        return
    for language in (SOURCE_LANGUAGE, *languages):
        line = language_value(strings, WHY_CUE_LINE, language)
        first = language_value(strings, WHY_CUE_FIRST_WORDS, language)
        word = language_value(strings, WHY_CUE_WORD, language)
        label = f"{where}: {WHY_CUE_LINE!r} ({language})"
        if line is None or first is None or word is None:
            problems.add(
                label,
                f"needs {WHY_CUE_FIRST_WORDS!r} and {WHY_CUE_WORD!r} in the same language to be checked",
            )
        elif not (line.startswith(first) and line.endswith(word)) or len(line) < len(first) + len(
            word
        ):
            problems.add(
                label,
                f"is not its first words {first!r} and its {WHY_CUE_WORD!r} {word!r}: {line!r}",
            )
        else:
            stray = [
                character
                for character in line[len(first) : len(line) - len(word)]
                if not spacing_or_punctuation(character)
            ]
            if stray:
                problems.add(
                    label,
                    f"has {''.join(stray)!r} between its first words {first!r} and its {WHY_CUE_WORD!r} "
                    f"{word!r}, where only spacing and punctuation may lie: {line!r}",
                )


def check_project_languages(root: pathlib.Path, problems: Problems) -> None:
    """The project's languages are the application's: it lists every language of Andarium, none besides, and the
    development language is English. A catalog of a language it does not list is never read."""
    path = root / PROJECT
    if not path.is_file():
        return
    match = re.search(r'"localizations":\s*\{(?P<body>[^}]*)\}', path.read_text(encoding="utf-8"))
    supported = re.search(r'"supported":\s*\[(?P<items>[^\]]*)\]', match["body"]) if match else None
    if supported is None:
        problems.add(PROJECT, 'has no "localizations" with a "supported" list')
        return
    development = re.search(r'"development":\s*"(?P<language>[^"]*)"', match["body"])
    if development is None or development["language"] != SOURCE_LANGUAGE:
        problems.add(
            PROJECT,
            f"does not have {SOURCE_LANGUAGE!r} as its development language: "
            f"{development['language'] if development else None!r}",
        )
    # "Base" is Xcode's own region, and the development language is named by "development".
    listed = set(re.findall(r'"([^"]+)"', supported["items"])) - {"Base", SOURCE_LANGUAGE}
    for language in ANDARIUM_LANGUAGES:
        if language not in listed:
            problems.add(
                PROJECT,
                f"does not list {language} among its supported localizations; its catalogs are never read",
            )
    for language in sorted(listed - set(ANDARIUM_LANGUAGES)):
        problems.add(
            PROJECT,
            f"lists {language} among its supported localizations, which is no language of Andarium "
            f"({', '.join(ANDARIUM_LANGUAGES)}); add its catalogs and the language to this script first",
        )


def check_catalog_inventory(root: pathlib.Path, problems: Problems) -> None:
    """Every String Catalog under Andarium's directories is one this script checks: a file it does not list would
    ship unchecked."""
    listed = {(root / relative).resolve() for relative in CATALOGS.values()}
    for directory in CATALOG_ROOTS:
        for current, names, files in os.walk(root / directory):
            names[:] = sorted(
                name for name in names if not name.startswith(".") and name not in BUILD_DIRECTORIES
            )
            for file in sorted(files):
                path = pathlib.Path(current) / file
                if path.suffix == ".xcstrings" and path.resolve() not in listed:
                    problems.add(
                        str(path.relative_to(root)),
                        "is a String Catalog that this script does not list in CATALOGS; "
                        "add it there, or it ships unchecked",
                    )


def rule_entries(data: dict, name: str, problems: Problems) -> list:
    """The entries of one list of english-only.json that are objects. A list that is no list, and an entry that is no
    object, are reported and left out."""
    entries = data.get(name, [])
    if not isinstance(entries, list):
        problems.add(ENGLISH_ONLY, f"the {name!r} list is not a list: {entries!r}")
        return []
    objects = []
    for entry in entries:
        if isinstance(entry, dict):
            objects.append(entry)
        else:
            problems.add(ENGLISH_ONLY, f"an entry of the {name!r} list is not an object: {entry!r}")
    return objects


def is_text(value: object) -> bool:
    return isinstance(value, str) and bool(value)


def is_catalog(value: object) -> bool:
    return isinstance(value, str) and value in CATALOGS


def check_english_only(root: pathlib.Path, problems: Problems) -> dict:
    """The list of decisions, with every malformed rule reported and left out: what is returned is what the checks
    may match against."""
    path = root / ENGLISH_ONLY
    if not path.is_file():
        problems.add(ENGLISH_ONLY, "is missing")
        return {}
    try:
        data = read_json(path)
    except ValueError as error:
        problems.add(ENGLISH_ONLY, f"cannot be read: {error}")
        return {}
    if not isinstance(data, dict):
        problems.add(ENGLISH_ONLY, f"is not a JSON object: {data!r}")
        return {}
    rules: dict[str, list] = {}
    rules["identical"] = []
    for entry in rule_entries(data, "identical", problems):
        if (
            not {"catalog", "key", "reason"} <= set(entry)
            or not is_catalog(entry["catalog"])
            or not is_text(entry["key"])
        ):
            problems.add(
                ENGLISH_ONLY,
                f"an 'identical' entry needs a catalog (one of {sorted(CATALOGS)}), a key and a reason: {entry}",
            )
        else:
            rules["identical"].append(entry)
    rules["required"] = []
    for entry in rule_entries(data, "required", problems):
        # A term every language keeps as the English writes it: in one key of a catalog, or, with no key, in every
        # value whose English text holds it.
        valid = {"term", "reason"} <= set(entry) and is_text(entry["term"])
        if "key" in entry:
            valid = valid and is_text(entry["key"]) and is_catalog(entry.get("catalog"))
        if valid:
            rules["required"].append(entry)
        else:
            problems.add(
                ENGLISH_ONLY,
                f"a 'required' entry needs a term and a reason, and with a key a catalog "
                f"(one of {sorted(CATALOGS)}): {entry}",
            )
    rules["english"] = []
    for entry in rule_entries(data, "english", problems):
        if (
            {"text", "file", "reason"} <= set(entry)
            and is_text(entry["text"])
            and is_text(entry["file"])
        ):
            rules["english"].append(entry)
        else:
            problems.add(ENGLISH_ONLY, f"an 'english' entry needs text, file and reason: {entry}")
    return rules


def check_english_texts(
    root: pathlib.Path, english_only: dict, all_keys: dict[str, set[str]], problems: Problems
) -> None:
    """The user-visible strings decided to stay English: each is still in its file, and none is translated.
    The notes' table holds the release notes' texts, which no code looks up, so it translates none of them."""
    translated = (
        set().union(*(keys for name, keys in all_keys.items() if name not in NOTE_FILES))
        if all_keys
        else set()
    )
    for entry in english_only.get("english", []):
        text = entry.get("text", "")
        source = root / entry.get("file", "")
        if not source.is_file():
            problems.add(ENGLISH_ONLY, f"{entry.get('file')!r} for {text!r} does not exist")
        elif text not in source.read_text(encoding="utf-8", errors="replace"):
            problems.add(
                ENGLISH_ONLY, f"{text!r} is no longer in {entry['file']}; remove the entry"
            )
        if text in translated:
            problems.add(
                ENGLISH_ONLY, f"{text!r} is listed as staying English, and a catalog translates it"
            )


def application_permission_texts(root: pathlib.Path) -> dict[str, list[str]]:
    """INFOPLIST_KEY_NS*UsageDescription of the application target, from the project: every text a key has, whether
    it is set for every configuration or only for one (`[config=Debug]`)."""
    path = root / PROJECT
    if not path.is_file():
        return {}
    text = path.read_text(encoding="utf-8")
    # A target starts at its name and its id; the next target ends its settings.
    markers = [
        (match.start(), match["name"])
        for match in re.finditer(r'"name": "(?P<name>\w+)",\s*"id": "', text)
    ]
    block = ""
    for index, (start, name) in enumerate(markers):
        if name == APPLICATION_TARGET:
            end = markers[index + 1][0] if index + 1 < len(markers) else len(text)
            block = text[start:end]
    texts: dict[str, list[str]] = {}
    for match in re.finditer(
        r'"INFOPLIST_KEY_(?P<key>NS\w+UsageDescription)(?:\[config=\w+\])?": "(?P<value>(?:[^"\\]|\\.)*)"',
        block,
    ):
        texts.setdefault(match["key"], []).append(json.loads(f'"{match["value"]}"'))
    return texts


def check_info_plist(root: pathlib.Path, info_keys: set[str], problems: Problems) -> None:
    expected = application_permission_texts(root)
    path = root / CATALOGS["InfoPlist"]
    if not path.is_file():
        return
    catalog = read_json(path)
    for key, values in expected.items():
        entry = catalog.get("strings", {}).get(key)
        if entry is None:
            problems.add(
                "InfoPlist.xcstrings", f"has no entry for {key}, the permission text of the project"
            )
            continue
        english = (
            entry.get("localizations", {})
            .get(SOURCE_LANGUAGE, {})
            .get("stringUnit", {})
            .get("value")
        )
        for value in values:
            if english is not None and english != value:
                problems.add(
                    "InfoPlist.xcstrings",
                    f"{key} differs from the project's text; the catalog's English is {english!r}",
                )
    for key in sorted(info_keys - set(expected) - set(INFO_PLIST_NAMES)):
        problems.add(
            "InfoPlist.xcstrings",
            f"{key} is not a permission text of the {APPLICATION_TARGET} target",
        )


def whats_new_texts(root: pathlib.Path, relative: str) -> set[str]:
    """The notes of a file; none if it is missing (`check_whats_new` says so)."""
    path = root / relative
    if not path.is_file():
        return set()
    texts: set[str] = set()
    for release in read_json(path):
        for entry in release.get("entries", []):
            for field in ("title", "text"):
                if entry.get(field):
                    texts.add(entry[field])
            texts.update(entry.get("points", []))
    return texts


def check_whats_new(root: pathlib.Path, table: str, keys: set[str], problems: Problems) -> None:
    """The table holds the notes of its file: each has an entry, and every entry is a note."""
    relative = NOTE_FILES[table]
    if not (root / relative).is_file():
        problems.add(relative, "is missing")
    texts = whats_new_texts(root, relative)
    for text in sorted(texts - keys):
        problems.add(f"{table}.xcstrings", f"has no entry for the note {text!r} of {relative}")
    for key in sorted(keys - texts):
        problems.add(f"{table}.xcstrings", f"{key!r} is no note of {relative}")


def check_whats_new_places(root: pathlib.Path, problems: Problems) -> None:
    """The entry an addition follows or replaces is one of its release, as the notes stand when it is added."""
    notes, additions = root / NOTE_FILES["WhatsNew"], root / NOTE_FILES["WhatsNewJIT"]
    if not notes.is_file() or not additions.is_file():
        return
    ids = {
        release.get("build"): {entry.get("id") for entry in release.get("entries", [])}
        for release in read_json(notes)
    }
    for addition in read_json(additions):
        build = addition.get("build")
        held = ids.setdefault(build, set())
        for field in ("after", "replaces"):
            named = addition.get(field)
            if named is not None and named not in held:
                problems.add(
                    NOTE_FILES["WhatsNewJIT"],
                    f"`{field}` names {named!r}, no entry of build {build}",
                )
        held.discard(addition.get("replaces"))
        held.update(entry.get("id") for entry in addition.get("entries", []))


def check(root: pathlib.Path) -> list[str]:
    problems = Problems()
    english_only = check_english_only(root, problems)
    all_keys: dict[str, set[str]] = {}
    for name, relative in CATALOGS.items():
        path = root / relative
        if not path.is_file():
            problems.add(relative, "is missing")
            continue
        all_keys[name] = check_catalog(name, path, english_only, problems, ANDARIUM_LANGUAGES)
    check_project_languages(root, problems)
    check_catalog_inventory(root, problems)
    check_info_plist(root, all_keys.get("InfoPlist", set()), problems)
    for table in NOTE_FILES:
        check_whats_new(root, table, all_keys.get(table, set()), problems)
    check_whats_new_places(root, problems)
    check_english_texts(root, english_only, all_keys, problems)
    return problems.items


# MARK: sync


def stringsdata_files(directories: list[pathlib.Path]) -> list[pathlib.Path]:
    files: list[pathlib.Path] = []
    for directory in directories:
        files.extend(sorted(directory.rglob("*.stringsdata")))
    return files


def partition(files: list[pathlib.Path], root: pathlib.Path) -> dict[str, list[pathlib.Path]]:
    """The extracted files by the catalog their source belongs to."""
    parts: dict[str, list[pathlib.Path]] = {name: [] for name in SYNC_SOURCES}
    for file in files:
        try:
            source = json.loads(file.read_text(encoding="utf-8")).get("source", "")
        except (OSError, ValueError):
            continue
        try:
            relative = str(pathlib.Path(source).resolve().relative_to(root.resolve()))
        except ValueError:
            continue
        for name, prefixes in SYNC_SOURCES.items():
            if any(relative.startswith(prefix) for prefix in prefixes):
                parts[name].append(file)
    return parts


def extracted_tables(files: list[pathlib.Path]) -> set[str]:
    """The tables the compiler extracted strings of."""
    tables: set[str] = set()
    for file in files:
        try:
            data = json.loads(file.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        tables.update(name for name, entries in data.get("tables", {}).items() if entries)
    return tables


def empty_keys(files: list[pathlib.Path], root: pathlib.Path) -> list[str]:
    """Where the compiler extracted a key of no text, as `path:line`. A title written as a literal "" (a TextField's
    or a Text's) is one: it is nothing to translate, and a sync would add it to the catalog."""
    found: set[str] = set()
    for file in files:
        try:
            data = json.loads(file.read_text(encoding="utf-8"))
            source = pathlib.Path(data.get("source", "")).resolve().relative_to(root.resolve())
        except (OSError, ValueError):
            continue
        for entries in data.get("tables", {}).values():
            found.update(
                f"{source}:{entry.get('location', {}).get('startingLine', 0)}"
                for entry in entries
                if entry.get("key") == ""
            )
    return sorted(found)


def sync(root: pathlib.Path, directories: list[pathlib.Path], check_only: bool) -> list[str]:
    files = stringsdata_files(directories)
    parts = partition(files, root)
    problems = Problems()
    if not any(parts.values()):
        problems.add(
            "sync",
            "no .stringsdata of the application or the package found: build with SWIFT_EMIT_LOC_STRINGS=YES first",
        )
        return problems.items
    empties = empty_keys([file for data in parts.values() for file in data], root)
    if empties:
        # Nothing is synced, so that no catalog gets the empty key.
        problems.add(
            "sync",
            f"the code extracts an empty string key at {', '.join(empties)}: write that title without a "
            'literal "" (a label closure with Text(verbatim: "")) so no empty key reaches a catalog',
        )
        return problems.items
    # A feature is compiled in where the build names its receiver, identifiers or page: without its strings the
    # catalog cannot be compared.
    extracted = extracted_tables(files)
    for table, arrangement in FEATURE_TABLES.items():
        if table not in extracted:
            parts[table] = []
            problems.add(table, f"has no extracted strings: build with {arrangement}")
    with tempfile.TemporaryDirectory() as scratch:
        for name, data in parts.items():
            if not data:
                continue
            catalog = root / CATALOGS[name]
            target = pathlib.Path(scratch) / catalog.name if check_only else catalog
            if check_only:
                shutil.copy2(catalog, target)
            run = subprocess.run(
                ["xcrun", "xcstringstool", "sync", str(target), "--stringsdata", *map(str, data)],
                check=False,
                capture_output=True,
                text=True,
                stdin=subprocess.DEVNULL,
                timeout=300,
            )
            if run.returncode != 0:
                problems.add(name, f"xcstringstool sync failed: {run.stderr.strip()}")
                continue
            if check_only and read_json(target) != read_json(catalog):
                before, after = read_json(catalog)["strings"], read_json(target)["strings"]
                added = sorted(set(after) - set(before))
                removed = sorted(set(before) - set(after))
                changed = sorted(
                    key for key in set(before) & set(after) if before[key] != after[key]
                )
                problems.add(
                    name,
                    f"is out of step with the code: {len(added)} to add {added[:5]}, {len(removed)} to remove {removed[:5]}, "
                    f"{len(changed)} changed {changed[:5]}",
                )
    return problems.items


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument(
        "--root",
        type=pathlib.Path,
        default=pathlib.Path(__file__).resolve().parents[2],
        help="the repository (default: the one this script is in)",
    )
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("check", parents=[common], help="check the catalogs")
    sync_parser = commands.add_parser(
        "sync", parents=[common], help="merge the compiler's extracted strings into the catalogs"
    )
    sync_parser.add_argument(
        "--stringsdata", type=pathlib.Path, action="append", required=True, metavar="DIR"
    )
    sync_parser.add_argument(
        "--check", action="store_true", help="change nothing; fail when a catalog would change"
    )
    args = parser.parse_args(argv)
    if args.command == "check":
        problems = check(args.root)
        what = "the String Catalogs are complete"
    else:
        problems = sync(args.root, args.stringsdata, args.check)
        what = (
            "the String Catalogs match the code"
            if args.check
            else "the String Catalogs are updated"
        )
    for problem in problems:
        print(f"localization.py: {problem}", file=sys.stderr)
    if problems:
        print(f"localization.py: {len(problems)} problem(s)", file=sys.stderr)
        return 1
    print(f"localization.py: {what}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
