#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Java tooling tests run on the JDK that jdk_requirement chooses, and fail where there is none.

Fake JDKs stand in for the host's: each fake javac answers the version probe, and every other call of a fake tool
leaves a mark and fails. The checks hold which JDK is chosen and which are refused and with what line, that every
runner and row that needs a JDK fails without one (none skips, and none goes on to compile), and that no such test
declares a status CTest would count as a skip.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import mutation_shards

HERE = Path(__file__).resolve().parent
PREREQUISITE = HERE / "test_jdk_prerequisite.py"

# The registered tests that need a JDK, each with its runner and the arguments that select what needs it: the whole
# run of a script, or the rows of a unittest file that use the tools. An argument may be several (a tuple). The
# tests that run as shards (mutation_shards.MODULES) are added from CTest's registration: each shard needs one.
RUNNERS = {
    "android17-app-shortcuts-runner": ("test_app_shortcuts_runner.py", ()),
    "android17-camera-front-runner": (
        "test_camera_front_runner.py",
        ("Package.test_the_probe_package_is_signed_and_has_a_valid_dex",),
    ),
    "android17-edges-helper": ("test_edges_helper.py", ()),
    "android17-getdents-runner": (
        "test_getdents_runner.py",
        ("ProbePackageTests.test_the_package_holds_the_code_and_one_32_bit_library",),
    ),
    "android17-installation-identity-runner": (
        "test_installation_identity_runner.py",
        (
            "PropertyProbeApplicationTests.test_the_package_holds_the_manifest_and_the_code_and_is_signed",
        ),
    ),
    "android17-media-bridge": ("test_media_bridge.py", ()),
    "android17-oldapp-runner": (
        "test_oldapp_runner.py",
        ("ProbePackageTests.test_the_package_holds_the_code_and_the_32_bit_libraries",),
    ),
    "android17-oldapp-switch-command": ("test_oldapp_switch_command.py", ()),
    "android17-oldapp-switch-runner": (
        "test_oldapp_switch_runner.py",
        (
            "ProbePackages.test_old_and_its_update_share_one_key_and_no_other_fixture_does",
            "ProbePackages.test_signed_packages_hold_the_files_the_manifest_needs",
        ),
    ),
    "android17-orientation-runner": (
        "test_orientation_runner.py",
        ("ProbeApplicationTests.test_the_package_is_signed_with_a_throwaway_key",),
    ),
    "android17-sms-runner": (
        "test_sms_runner.py",
        (
            "ProbeSourceTests.test_the_probe_sources_parse_and_name_what_the_runner_calls",
            "ProbeSourceTests.test_the_shell_probe_uses_only_the_public_surface_and_answers_as_the_runner_reads",
        ),
    ),
    "android17-sms-service": ("test_sms_service.py", ()),
    "android17-speech-engine": ("test_speech_engine.py", ()),
    "lineage24-clipboard-guest": ("test_clipboard_guest.py", ()),
}


def jdk(
    directory: Path, javac: str | None, tools: tuple[str, ...] = ("java", "keytool", "jarsigner")
) -> Path:
    """A fake JDK's bin. javac is what its version probe does; every other call marks `ran` and fails."""
    directory.mkdir(parents=True)
    mark = f': > "{directory}/ran"\nexit 1'
    bodies = dict.fromkeys(tools, mark)
    if javac is not None:
        bodies["javac"] = f'if [ "$1" != "-version" ]; then {mark}; fi\n{javac}'
    for name, body in bodies.items():
        path = directory / name
        path.write_text("#!/bin/sh\n" + body + "\n")
        path.chmod(0o755)
    return directory


def run(command: list[str], path: Path | str, java_home: str | None) -> subprocess.CompletedProcess:
    # PATH holds only fake directories, so the host's own JDK cannot reach the run.
    environment = {
        "PATH": str(path),
        "PYTHONDONTWRITEBYTECODE": "1",
        "TMPDIR": os.environ.get("TMPDIR", tempfile.gettempdir()),
    }
    if java_home is not None:
        environment["JAVA_HOME"] = java_home
    return subprocess.run(
        [sys.executable, "-B", *command],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
        env=environment,
    )


def expect(label: str, result: subprocess.CompletedProcess, status: int, *lines: str) -> None:
    output = result.stdout + result.stderr
    absent = [line for line in lines if line not in output]
    if result.returncode != status or absent:
        raise SystemExit(
            f"{label}: want status {status} and {absent}, got {result.returncode}:\n{output}"
        )


def check_choice(base: Path) -> None:
    """Which JDK the prerequisite takes, and what it says of one it refuses."""
    needs = "need a JDK 17 or newer"
    old = jdk(
        base / "11/bin", 'echo "Picked up JAVA_TOOL_OPTIONS: -Xmx1g" >&2\necho "javac 11.0.32"'
    )
    new = jdk(base / "17/bin", 'echo "javac 17.0.2"')
    refused = {
        "JDK 11 on PATH": (old, None, "found JDK 11.0.32"),
        # JDK 8 prints its version on stderr and numbers it 1.8.
        "JDK 8": (jdk(base / "8/bin", 'echo "javac 1.8.0_292" >&2'), None, "found JDK 1.8.0_292"),
        "JDK 16": (jdk(base / "16/bin", 'echo "javac 16.0.2"'), None, "found JDK 16.0.2"),
        "no javac": (jdk(base / "none/bin", None), None, "there is no javac on PATH"),
        # The stub of a macOS host with no JDK: status 1 and this line, on stderr.
        "macOS stub": (
            jdk(
                base / "stub/bin",
                'echo "The operation couldn\'t be completed. Unable to locate a Java Runtime." >&2\nexit 1',
            ),
            None,
            "finds no installed JDK",
        ),
        "broken javac": (
            jdk(base / "broken/bin", 'echo "javac: internal error" >&2\nexit 1'),
            None,
            "failed (status 1)",
        ),
        "silent javac": (jdk(base / "silent/bin", "exit 0"), None, "gave no version"),
        "a JDK of javac alone": (
            jdk(base / "alone/bin", 'echo "javac 17"', ()),
            None,
            "has no java or keytool or jarsigner",
        ),
        # JAVA_HOME is not replaced by the PATH, whatever it holds.
        "JAVA_HOME at 11": (new, str(old.parent), "found JDK 11.0.32"),
        "JAVA_HOME with no JDK": (new, str(base / "absent"), "has no bin/javac"),
        "JAVA_HOME without the signing tools": (
            new,
            str(jdk(base / "jre/bin", 'echo "javac 17"', ("java",)).parent),
            "has no keytool or jarsigner",
        ),
    }
    for label, (path, java_home, line) in refused.items():
        lines = (needs, line, *((f"JAVA_HOME={java_home}",) if java_home else ()))
        expect(label, run([str(PREREQUISITE)], path, java_home), 1, *lines)

    accepted = {
        "JDK 17 on PATH": (new, None, f"JDK 17.0.2: {new}/javac"),
        "JDK 17 on stderr": (
            jdk(base / "17-stderr/bin", 'echo "javac 17.0.2" >&2'),
            None,
            "JDK 17.0.2",
        ),
        "JDK 21": (jdk(base / "21/bin", 'echo "javac 21"'), None, "JDK 21: "),
        "JAVA_HOME before PATH": (old, str(new.parent), f"JDK 17.0.2: {new}/javac"),
        "an empty JAVA_HOME": (new, "", f"JDK 17.0.2: {new}/javac"),
    }
    for label, (path, java_home, line) in accepted.items():
        expect(label, run([str(PREREQUISITE)], path, java_home), 0, line)


def check_one_jdk(base: Path) -> None:
    """Every tool is the chosen compiler's sibling, both as returned and as a bare name then resolves."""
    chosen = jdk(base / "one/jdk/bin", 'echo "javac 21"')
    other = jdk(base / "one/other/bin", 'echo "javac 11.0.32"')
    # The signing tools of another JDK, earlier on PATH than the compiler's directory.
    signers = jdk(base / "one/signers/bin", None, ("keytool", "jarsigner"))
    # A directory of links that gathers the compiler of one JDK and the other tools of another.
    links = base / "one/links/bin"
    links.mkdir(parents=True)
    for name in ("javac", "java", "keytool", "jarsigner"):
        (links / name).symlink_to((chosen if name == "javac" else other) / name)
    # For each tool: what find_jdk returns, and what code under test runs by its bare name.
    probe = (
        f"import sys; sys.path.insert(0, {str(HERE)!r}); import shutil, jdk_requirement; "
        "tools = jdk_requirement.find_jdk(); "
        "[print(name, tools[name], shutil.which(name)) for name in jdk_requirement.TOOLS]"
    )
    lines = tuple(
        f"{name} {chosen}/{name} {chosen}/{name}\n"
        for name in ("javac", "java", "keytool", "jarsigner")
    )
    cases = {
        "signers earlier on PATH": (f"{signers}{os.pathsep}{chosen}", None),
        "links to two JDKs on PATH": (str(links), None),
        "JAVA_HOME of links to two JDKs": (str(other), str(links.parent)),
        "JAVA_HOME before the PATH's signers": (str(signers), str(chosen.parent)),
    }
    for label, (path, java_home) in cases.items():
        expect(label, run(["-c", probe], path, java_home), 0, *lines)


def shard_runners(commands: dict[str, list[str]]) -> dict[str, tuple[str, tuple]]:
    """The runners of the tests that run as shards: each registered shard, with the arguments CTest passes it."""
    runners: dict[str, tuple[str, tuple]] = {}
    for test, script in mutation_shards.MODULES.items():
        shards = {
            name: command
            for name, command in commands.items()
            if re.fullmatch(re.escape(test) + r"-shard\d+", name)
        }
        if not shards:
            raise SystemExit(f"{test} has no registered shard")
        for name, command in shards.items():
            at = [
                number for number, argument in enumerate(command) if Path(argument).name == script
            ]
            if len(at) != 1:
                raise SystemExit(f"{name} does not run {script}: {command}")
            runners[name] = (script, (tuple(command[at[0] + 1 :]),))
    return runners


def check_runners(base: Path, runners: dict[str, tuple[str, tuple]]) -> None:
    """Every runner and row that needs a JDK fails where there is none it can use: none skips, and none compiles."""
    hosts = {
        "an old JDK": (
            jdk(base / "runners/old/bin", 'echo "javac 11.0.32"'),
            "found JDK 11.0.32",
        ),
        "no compiler": (
            jdk(base / "runners/no-compiler/bin", None),
            "there is no javac on PATH",
        ),
        "a JDK 17 without a signer": (
            jdk(base / "runners/no-signer/bin", 'echo "javac 17"', ("java",)),
            "has no keytool or jarsigner",
        ),
    }
    for test, (script, rows) in runners.items():
        for row in rows or (None,):
            arguments = (row,) if isinstance(row, str) else tuple(row or ())
            for host, (path, line) in hosts.items():
                label = f"{test} {' '.join(arguments)}".rstrip() + f" on {host}"
                result = run([str(HERE / script), *arguments], path, None)
                expect(label, result, 1, "need a JDK 17 or newer", line)
                if (path / "ran").exists():
                    raise SystemExit(f"{label}: went on to run a tool of the refused JDK")


def registrations(ctest: str, build: Path) -> dict[str, dict]:
    """Every registered test, as CTest lists it: its command and its properties."""
    listing = subprocess.run(
        [ctest, "--test-dir", str(build), "-N", "--show-only=json-v1"],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=60,
        check=True,
    )
    return {test["name"]: test for test in json.loads(listing.stdout)["tests"]}


def check_registrations(registered: dict[str, dict], runners: dict[str, tuple[str, tuple]]) -> None:
    properties = {
        name: {entry["name"]: entry["value"] for entry in test.get("properties", [])}
        for name, test in registered.items()
    }
    for name in ("android17-jdk-prerequisite", *runners):
        if name not in properties:
            raise SystemExit(f"{name} is not registered")
        if "SKIP_RETURN_CODE" in properties[name]:
            raise SystemExit(f"{name} declares a skip status, and it needs a JDK")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ctest", required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    registered = registrations(args.ctest, args.build_dir)
    runners = {
        **RUNNERS,
        **shard_runners({name: test.get("command", []) for name, test in registered.items()}),
    }
    with tempfile.TemporaryDirectory(prefix="jdk-requirement-") as directory:
        base = Path(directory).resolve()
        check_choice(base)
        check_one_jdk(base)
        check_runners(base, runners)
    check_registrations(registered, runners)
    print(
        f"PASS the JDK's choice, {len(runners)} tests that fail without one, and their registrations"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
