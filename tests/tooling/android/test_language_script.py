#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The script that starts a new Android guest in the host's language.

overlay/tools/kernarium_language.sh runs inside init's post-fs-data action. This test runs it with
stub tools (getprop, setprop, ls and log are shell functions over a table of properties and a list of
files) and checks each guard on its own: the tag's form (the golden vectors the host's tests read), a
language the guest already holds, and the package database that says Android has run on the data.
Then it breaks the script in ways each guard guards against, and demands that the checks notice.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import importlib.util
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def fail(message: str) -> None:
    raise SystemExit(f"language script test: {message}")


DATABASE = "/data/system/packages.xml"
BACKUP = "/data/system/packages-backup.xml"
RESERVE = "/data/system/packages.xml.reservecopy"
DATABASES = (DATABASE, BACKUP, RESERVE)
STARTED = "log -t kernarium_language -p i a new guest starts in the host's language"
REFUSED = "log -t kernarium_language -p i could not store the host's language"
ABSENT = "No such file or directory"
MUTANT_WORKERS = 4


class Outcome:
    def __init__(self, result: subprocess.CompletedProcess, calls: list[str], locale: str):
        self.result = result
        self.calls = calls
        self.locale = locale

    def sets(self) -> list[str]:
        return [line for line in self.calls if line.startswith("setprop ")]

    def notes(self) -> list[str]:
        return [line for line in self.calls if line.startswith("log ")]


def run(
    script: Path,
    tag: str | None,
    stored: str = "",
    listing: dict[str, str] | None = None,
    store: bool = True,
) -> Outcome:
    """Runs the script once.

    `listing` maps a package database path to what `ls -d` says about it: nothing (the file is there,
    so ls prints its path) or an error text; a path that is not in it is absent. `store` False is a
    property service that accepts nothing."""
    listing = listing or {}
    with tempfile.TemporaryDirectory(prefix="language-script-") as temporary:
        stubs = Path(temporary)
        calls = stubs / "calls"
        properties = stubs / "properties"
        properties.mkdir()
        (properties / "ro.boot.kernarium.language").write_bytes((tag or "").encode() + b"\n")
        (properties / "persist.sys.locale").write_text(stored + "\n")
        answers = "\n".join(
            f"        {path}) printf '%s\\n' {shell_quote(text)} ;;"
            for path, text in listing.items()
        )
        # The stubs are functions of the shell that sources the script: a call costs no process.
        functions = f"""
getprop() {{
    if [ -f {properties}/"$1" ]; then
        IFS= read -r stub_value < {properties}/"$1"
        printf '%s\\n' "$stub_value"
    else
        echo
    fi
}}
setprop() {{
    echo "setprop $*" >> {calls}
    [ {int(store)} -eq 1 ] && echo "$2" > {properties}/"$1"
    return 0
}}
ls() {{
    echo "ls $*" >> {calls}
    case "$2" in
{answers}
        *) echo "ls: $2: {ABSENT}" ;;
    esac
}}
log() {{ echo "log $*" >> {calls}; }}
. "$1"
"""
        result = subprocess.run(
            ["/bin/sh", "-c", functions, "sh", str(script)],
            env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"},
            capture_output=True,
            text=True,
            timeout=30,
        )
        recorded = calls.read_text().splitlines() if calls.exists() else []
        return Outcome(result, recorded, (properties / "persist.sys.locale").read_text().strip())


def shell_quote(text: str) -> str:
    return "'" + text.replace("'", "'\\''") + "'"


def golden(path: Path) -> list[tuple[bool, str]]:
    vectors = []
    for raw in path.read_text(encoding="utf-8").split("\n"):
        if not raw or raw.startswith("#"):
            continue
        verdict, _, tag = raw.partition("\t")
        if verdict not in ("valid", "invalid") or not _:
            fail(f"{path.name}: not a vector: {raw!r}")
        vectors.append((verdict == "valid", tag))
    if len(vectors) < 40:
        fail(f"{path.name} holds only {len(vectors)} vectors")
    return vectors


class Noticed(Exception):
    """The first thing a script does wrong, when only that is asked."""


class FirstOnly(list):
    def append(self, item: str) -> None:
        super().append(item)
        raise Noticed


def problems(script: Path, vectors: list[tuple[bool, str]], first_only: bool = False) -> list[str]:
    """Everything the script does wrong, as one line each; none for the right script. With
    `first_only` the checks stop at the first thing wrong: a mutant is noticed by one."""
    found: list[str] = FirstOnly() if first_only else []
    try:
        check(script, vectors, found)
    except Noticed:
        pass
    return found


def check(script: Path, vectors: list[tuple[bool, str]], found: list[str]) -> None:
    def expect(condition: bool, text: str) -> None:
        if not condition:
            found.append(text)

    # A new guest: no language stored, no package database. The tag form decides, and the golden
    # vectors are the host's.
    for valid, tag in vectors:
        outcome = run(script, tag)
        if outcome.result.returncode != 0:
            found.append(f"{tag!r}: the script failed ({outcome.result.stderr.strip()})")
            continue
        if valid:
            expect(
                outcome.sets() == [f"setprop persist.sys.locale {tag}"], f"valid {tag!r} not stored"
            )
            expect(outcome.locale == tag, f"valid {tag!r} not in the property")
            expect(outcome.notes() == [STARTED], f"valid {tag!r}: the note is {outcome.notes()}")
        else:
            expect(not outcome.sets(), f"invalid {tag!r} stored")
            expect(
                not any(
                    tag.strip() in line.split(" -p i ", 1)[1]
                    and tag.strip() not in "ignoring the host's language: not a language tag"
                    for line in outcome.notes()
                    if tag.strip()
                ),
                f"invalid {tag!r} is in the log",
            )
    # Characters the golden file cannot hold, or holds differently.
    for tag in ("\ten", "ja\r", "日本語", "e\u0301n"):
        outcome = run(script, tag)
        expect(outcome.result.returncode == 0 and not outcome.sets(), f"control {tag!r} stored")
    # Nothing was given: an older host application, a recovery boot, a set-up guest.
    outcome = run(script, None)
    expect(outcome.result.returncode == 0 and not outcome.calls, "an absent tag did something")
    outcome = run(script, "")
    expect(outcome.result.returncode == 0 and not outcome.calls, "an empty tag did something")

    # A language the guest holds is kept, whatever the host says.
    for stored in ("en-US", "ja", "ar-EG", "zh-Hans-CN", "x"):
        outcome = run(script, "de-DE", stored=stored)
        expect(
            outcome.result.returncode == 0 and not outcome.sets() and outcome.locale == stored,
            f"the stored language {stored!r} was replaced",
        )
        expect(len(outcome.notes()) == 1 and "de-DE" not in outcome.notes()[0], f"{stored!r}: note")
    # The same tag stored again is not an error, and not a write.
    outcome = run(script, "de-DE", stored="de-DE")
    expect(not outcome.sets(), "the language already stored was written again")

    # Android has run on the data when any of its package databases exists, and the script says so to
    # the log.
    for listing in (
        {DATABASE: DATABASE},
        {BACKUP: BACKUP},
        {RESERVE: RESERVE},
        {DATABASE: DATABASE, BACKUP: BACKUP, RESERVE: RESERVE},
    ):
        outcome = run(script, "ja", listing=listing)
        expect(
            outcome.result.returncode == 0 and not outcome.sets() and outcome.locale == "",
            f"a package database ({sorted(listing)}) did not stop the script",
        )
        expect(
            len(outcome.notes()) == 1 and "Android has run" in outcome.notes()[0],
            f"{listing}: note",
        )
    # Anything but the system's own "no such file" is a database that cannot be told absent.
    for text in (
        f"ls: {DATABASE}: Permission denied",
        f"ls: {DATABASE}: Not a directory",
        f"ls: {DATABASE}: Input/output error",
        "ls: not found",
        "",
        "ls: unknown error",
    ):
        for path in DATABASES:
            outcome = run(script, "ja", listing={path: text})
            expect(
                outcome.result.returncode == 0 and not outcome.sets(),
                f"{text!r} for {path} counted as absent",
            )
    # One of them absent is not enough: all must be.
    for path in DATABASES:
        outcome = run(script, "ja", listing={path: ABSENT})
        expect(
            len(outcome.sets()) == 1 and outcome.locale == "ja", f"an absent {path} is not absent"
        )
    outcome = run(script, "ja", listing={path: f"ls: {path}: {ABSENT}" for path in DATABASES})
    expect(outcome.locale == "ja", "three absent databases did not leave the guest new")
    # The script looks at each file by its own name.
    outcome = run(script, "ja")
    expect(
        [line for line in outcome.calls if line.startswith("ls ")]
        == [f"ls -d {path}" for path in DATABASES],
        f"the script's look at the databases: {outcome.calls}",
    )

    # A property service that stores nothing: the script says so.
    outcome = run(script, "ja", store=False)
    expect(
        outcome.result.returncode == 0 and outcome.locale == "" and outcome.notes() == [REFUSED],
        f"a refused property: {outcome.notes()}",
    )
    # The script logs what came of the tag and never the language: a bug report carries the log, and
    # the tag is the person's own. The line is the same for every tag, stored or refused.
    valid_tags = [tag for valid, tag in vectors if valid]
    for tag in valid_tags:
        expect(run(script, tag).notes() == [STARTED], f"{tag!r}: the note changes with the tag")
        expect(
            run(script, tag, store=False).notes() == [REFUSED],
            f"{tag!r}: the refusal changes with the tag",
        )


# Each mutant breaks one guard; the checks above must notice every one.
def mutants(text: str) -> list[tuple[str, str]]:
    def swap(old: str, new: str) -> str:
        if text.count(old) != 1:
            fail(f"the script lacks exactly one '{old}'")
        return text.replace(old, new)

    return [
        ("no-form-check", swap('if ! valid_tag "$language"; then', "if false; then")),
        (
            "four-letter-language-script",
            swap(
                "[a-z][a-z][a-z]-*) rest=${1#???-} ;;", "[a-z][a-z][a-z][a-z]-*) rest=${1#????-} ;;"
            ),
        ),
        (
            "lowercase-script",
            swap("[A-Z][a-z][a-z][a-z]) return 0 ;;", "[a-zA-Z][a-z][a-z][a-z]) return 0 ;;"),
        ),
        (
            "lowercase-region",
            swap(
                "[A-Z][A-Z] | [0-9][0-9][0-9]) return 0 ;;",
                "[a-zA-Z][a-zA-Z] | [0-9][0-9][0-9]) return 0 ;;",
            ),
        ),
        (
            "two-digit-region",
            swap(
                "[A-Z][A-Z] | [0-9][0-9][0-9]) return 0 ;;", "[A-Z][A-Z] | [0-9][0-9]) return 0 ;;"
            ),
        ),
        ("script-without-region-only", swap("        [A-Z][a-z][a-z][a-z]) return 0 ;;\n", "")),
        (
            "no-stored-check",
            swap('if [ -n "$(getprop persist.sys.locale)" ]; then', "if false; then"),
        ),
        (
            "replaces-stored",
            swap(
                'note "keeping the language stored in the guest"\n    exit 0',
                'note "keeping the language stored in the guest"',
            ),
        ),
        (
            "no-database-check",
            swap(
                "for database in /data/system/packages.xml /data/system/packages-backup.xml",
                "for database in /data/system/packages-backup.xml",
            ),
        ),
        (
            "no-backup-check",
            swap(
                " /data/system/packages-backup.xml \\\n    /data/system/packages.xml.reservecopy",
                " \\\n    /data/system/packages.xml.reservecopy",
            ),
        ),
        (
            "no-reserve-copy-check",
            swap(" \\\n    /data/system/packages.xml.reservecopy; do", "; do"),
        ),
        (
            "denied-is-absent",
            swap(
                '        *"No such file or directory"*) ;;\n        *)',
                '        *)  ;;\n        *"No such file or directory"*)',
            ),
        ),
        (
            "runs-on-database",
            swap("            exit 0\n            ;;\n    esac", "            ;;\n    esac"),
        ),
        ("no-set", swap('setprop persist.sys.locale "$language"', "true")),
        (
            "sets-wrong-property",
            swap(
                'setprop persist.sys.locale "$language"', 'setprop persist.sys.language "$language"'
            ),
        ),
        (
            "no-verify",
            swap('if [ "$(getprop persist.sys.locale)" = "$language" ]; then', "if true; then"),
        ),
        (
            "fails-the-boot",
            swap(
                '    note "could not store the host\'s language"\nfi\nexit 0',
                '    note "could not store the host\'s language"\nfi\nexit 1',
            ),
        ),
        (
            "logs-the-language",
            swap(
                'note "a new guest starts in the host\'s language"',
                'note "a new guest starts in the host\'s language $language"',
            ),
        ),
        (
            "logs-the-language-refused",
            swap(
                'note "could not store the host\'s language"',
                'note "could not store the host\'s language=$language"',
            ),
        ),
        (
            "logs-an-invalid-tag",
            swap(
                'note "ignoring the host\'s language: not a language tag"',
                'note "ignoring the host\'s language $language: not a language tag"',
            ),
        ),
    ]


def verify_wiring(android_root: Path) -> None:
    """The script, its init file and its domain are in the overlay, the product and the producer's checks."""
    tools = android_root / "overlay/tools"
    sepolicy = android_root / "overlay/sepolicy/system_ext/private"
    policy = (sepolicy / "kernarium_language.te").read_text()
    for needle in (
        "type kernarium_language, domain;",
        "typeattribute kernarium_language coredomain;",
        "type kernarium_language_exec, exec_type, system_file_type, file_type;",
        "init_daemon_domain(kernarium_language)",
        "allow kernarium_language shell_exec:file rx_file_perms;",
        "allow kernarium_language toolbox_exec:file rx_file_perms;",
        "set_prop(kernarium_language, locale_prop)",
        "system_internal_prop(kernarium_language_boot_prop)",
        "get_prop(kernarium_language, kernarium_language_boot_prop)",
    ):
        if needle not in policy:
            fail(f"the language domain lacks '{needle}'")
    if len(re.findall(r"^set_prop\(", policy, re.M)) != 1:
        fail("the language domain sets a property besides the language")
    properties = [
        line.split()
        for line in (sepolicy / "property_contexts").read_text().splitlines()
        if line.strip() and not line.startswith("#")
    ]
    if [
        "ro.boot.kernarium.language",
        "u:object_r:kernarium_language_boot_prop:s0",
        "exact",
        "string",
    ] not in properties:
        fail("the property contexts do not give the host's language a label of its own")
    contexts = (sepolicy / "file_contexts").read_text()
    if (
        r"/(system_ext|system/system_ext)/bin/kernarium_language\.sh  "
        "u:object_r:kernarium_language_exec:s0"
    ) not in contexts:
        fail("the system_ext file contexts do not label the language script")
    blueprint = (tools / "Android.bp").read_text()
    for needle in (
        'name: "kernarium_language_script"',
        'src: "kernarium_language.sh"',
        'init_rc: ["kernarium_language.rc"]',
    ):
        if needle not in blueprint:
            fail(f"overlay/tools/Android.bp lacks {needle}")
    product = (android_root / "overlay/lineage_andarium.mk").read_text()
    if len(re.findall(r"^PRODUCT_PACKAGES \+= kernarium_language_script$", product, re.M)) != 1:
        fail(
            "lineage_andarium.mk does not add the language script to PRODUCT_PACKAGES exactly once"
        )
    producer = (android_root / "build/build-aosp.sh").read_text()
    if '*" kernarium_language_script "*' not in producer:
        fail("build-aosp.sh does not assert that the language script is installed")
    # The script file is executable, as init runs it.
    if not (tools / "kernarium_language.sh").stat().st_mode & 0o111:
        fail("kernarium_language.sh is not executable")
    # The target-files verifier accepts the tracked files.
    spec = importlib.util.spec_from_file_location(
        "verify_target_files", android_root / "tools/verify-target-files.py"
    )
    verifier = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(verifier)
    verifier.check_language(
        (tools / "kernarium_language.rc").read_text(),
        (tools / "kernarium_language.sh").read_bytes(),
    )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-root", type=Path, required=True)
    arguments = parser.parse_args()
    root = arguments.source_root.resolve()
    android_root = root / "android/lineage-24"
    script = android_root / "overlay/tools/kernarium_language.sh"
    vectors = golden(root / "tests/unit/andarium/fixtures/language-tags.txt")

    verify_wiring(android_root)
    found = problems(script, vectors)
    if found:
        fail("the script is wrong: " + "; ".join(found[:5]))

    original = script.read_text()
    broken_scripts = mutants(original)
    with tempfile.TemporaryDirectory(prefix="language-mutants-") as temporary:
        paths = []
        for number, (title, text) in enumerate(broken_scripts):
            if text == original:
                fail(f"the mutation '{title}' changed nothing")
            path = Path(temporary) / f"{number}.sh"
            path.write_text(text)
            paths.append(path)
        # Each mutant is its own script run by its own shells: the checks of different mutants
        # share nothing, and one problem is enough to notice one.
        with concurrent.futures.ThreadPoolExecutor(max_workers=MUTANT_WORKERS) as pool:
            noticed = list(pool.map(lambda path: problems(path, vectors, first_only=True), paths))
    for (title, _), found_by_mutant in zip(broken_scripts, noticed, strict=True):
        if not found_by_mutant:
            fail(f"the checks did not notice the mutation '{title}'")
    checked = len(broken_scripts)
    print(
        f"language script: {len(vectors)} golden tags and the guards held; {checked} mutants noticed"
    )


if __name__ == "__main__":
    sys.exit(main())
