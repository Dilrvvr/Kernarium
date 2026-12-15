#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""GuestHost/UI is compiled into every application and Simulator preview target.

`GuestHost/UI/` holds the runtime-free SwiftUI and UIKit sources the applications
share. Andarium, AndariumPreview, Deckarium, DeckariumPreview and Kernarium each
take it as a whole folder (Xcode's synchronized folder, so a file added to it
reaches every target), and a preview target takes nothing from `GuestHost/Sources/`,
which needs the runtime loader: not the folder, and not one file of it. The cases
change one thing in a copy of each manifest and expect the check to refuse it;
the last cases judge the tracked manifests.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import copy
import json
import shutil
import subprocess
import sys
import unittest
from pathlib import Path
from typing import Any

ARGS: argparse.Namespace
BOUND_SECONDS = 30
UI = "../GuestHost/UI"
SOURCES = "../GuestHost/Sources"
# Each project, its manifest, the targets that take the UI folder, and the ones among them that run no runtime.
XCPROJ = {
    "Andarium": (
        "Andarium/Andarium.xcodeproj/project.xcproj",
        ("Andarium", "AndariumPreview"),
        ("AndariumPreview",),
    ),
    "Deckarium": (
        "Deckarium/Deckarium.xcodeproj/project.xcproj",
        ("Deckarium", "DeckariumPreview"),
        ("DeckariumPreview",),
    ),
}
PBXPROJ = ("Kernarium/Kernarium.xcodeproj/project.pbxproj", "Kernarium")


def without_trailing_commas(text: str) -> str:
    """The text of a project.xcproj as JSON: a comma before a closing bracket, outside a string, is dropped."""
    out: list[str] = []
    in_string = escaped = False
    for character in text:
        if in_string:
            out.append(character)
            if escaped:
                escaped = False
            elif character == "\\":
                escaped = True
            elif character == '"':
                in_string = False
            continue
        if character == '"':
            in_string = True
        elif character in "}]":
            while out and out[-1] in " \t\r\n":
                out.pop()
            if out and out[-1] == ",":
                out.pop()
        out.append(character)
    return "".join(out)


def members(entry: dict[str, Any]) -> set[str]:
    """The targets an `files` entry of a project.xcproj names, whichever build phase it names."""
    names: set[str] = set()
    for member in entry.get("target-membership", []):
        name = member.get("build-phase", "") if isinstance(member, dict) else member
        names.add(name.split("/", 1)[0])
    return names


def xcproj_problems(
    project: dict[str, Any], takers: tuple[str, ...], previews: tuple[str, ...]
) -> list[str]:
    problems: list[str] = []
    files = project["files"]
    folders = [
        entry for entry in files if entry.get("kind") == "folder" and entry.get("path") == UI
    ]
    if len(folders) != 1:
        problems.append(f"the project lists {UI} as a folder {len(folders)} times, not once")
    for target in takers:
        if not any(target in members(entry) for entry in folders):
            problems.append(f"{target} does not take the folder {UI}")
    for entry in files:
        path = entry.get("path", "")
        if path == SOURCES or path.startswith(SOURCES + "/"):
            for target in previews:
                if target in members(entry):
                    problems.append(f"{target} takes {path}, which needs the runtime")
    return problems


def pbxproj_problems(objects: dict[str, Any], target: str) -> list[str]:
    native = [
        o for o in objects.values() if o.get("isa") == "PBXNativeTarget" and o.get("name") == target
    ]
    if len(native) != 1:
        return [f"the project has {len(native)} targets named {target}"]
    groups = [
        objects[identifier] for identifier in native[0].get("fileSystemSynchronizedGroups", [])
    ]
    folders = [group for group in groups if group.get("path") == UI]
    if len(folders) != 1:
        return [f"{target} takes the folder {UI} {len(folders)} times, not once"]
    if folders[0].get("exceptions"):
        return [f"{target} leaves files of {UI} out"]
    return []


def read_xcproj(path: Path) -> dict[str, Any]:
    return json.loads(without_trailing_commas(path.read_text(encoding="utf-8")))


def read_pbxproj(path: Path) -> dict[str, Any]:
    result = subprocess.run(
        ["plutil", "-convert", "json", "-o", "-", str(path)],
        check=False,
        capture_output=True,
        text=True,
        timeout=BOUND_SECONDS,
        stdin=subprocess.DEVNULL,
    )
    if result.returncode != 0:
        raise AssertionError(f"{path} does not read:\n{result.stderr}")
    return json.loads(result.stdout)["objects"]


class XcprojCases(unittest.TestCase):
    """Each case changes one thing in the tracked manifest of a project and expects a problem named after the target."""

    def setUp(self) -> None:
        self.projects = {
            name: (read_xcproj(ARGS.repository / manifest), takers, previews)
            for name, (manifest, takers, previews) in XCPROJ.items()
        }

    def problems(self, name: str, mutate) -> list[str]:
        project, takers, previews = self.projects[name]
        project = copy.deepcopy(project)
        mutate(project)
        return xcproj_problems(project, takers, previews)

    def test_each_project_judged_unchanged_has_no_problem(self) -> None:
        for name in XCPROJ:
            with self.subTest(project=name):
                self.assertEqual(self.problems(name, lambda project: None), [])

    def test_a_target_that_leaves_the_folder_is_refused(self) -> None:
        for name, (_, takers, _) in XCPROJ.items():
            for target in takers:

                def leave(project: dict[str, Any], target: str = target) -> None:
                    for entry in project["files"]:
                        if entry.get("path") == UI:
                            entry["target-membership"].remove(target)

                with self.subTest(project=name, target=target):
                    self.assertTrue(any(target in p for p in self.problems(name, leave)))

    def test_a_folder_that_is_gone_is_refused(self) -> None:
        for name in XCPROJ:

            def drop(project: dict[str, Any]) -> None:
                project["files"] = [e for e in project["files"] if e.get("path") != UI]

            with self.subTest(project=name):
                self.assertNotEqual(self.problems(name, drop), [])

    def test_a_folder_taken_as_one_file_is_refused(self) -> None:
        for name in XCPROJ:

            def as_file(project: dict[str, Any]) -> None:
                for entry in project["files"]:
                    if entry.get("path") == UI:
                        entry["kind"] = "file"

            with self.subTest(project=name):
                self.assertNotEqual(self.problems(name, as_file), [])

    def test_a_preview_that_picks_a_file_of_the_runtime_sources_is_refused(self) -> None:
        for name, (_, _, previews) in XCPROJ.items():
            for preview in previews:

                def pick(project: dict[str, Any], preview: str = preview) -> None:
                    project["files"].append(
                        {
                            "path": f"{SOURCES}/Anything.swift",
                            "target-membership": [f"{preview}/compile-sources"],
                        }
                    )

                with self.subTest(project=name, target=preview):
                    self.assertTrue(any("Anything.swift" in p for p in self.problems(name, pick)))

    def test_a_preview_that_takes_the_runtime_sources_folder_is_refused(self) -> None:
        for name, (_, _, previews) in XCPROJ.items():
            for preview in previews:

                def take(project: dict[str, Any], preview: str = preview) -> None:
                    for entry in project["files"]:
                        if entry.get("path") == SOURCES:
                            entry["target-membership"].append(preview)

                with self.subTest(project=name, target=preview):
                    self.assertTrue(any(SOURCES in p for p in self.problems(name, take)))


@unittest.skipUnless(shutil.which("plutil"), "needs plutil")
class PbxprojCases(unittest.TestCase):
    def setUp(self) -> None:
        manifest, self.target = PBXPROJ
        self.objects = read_pbxproj(ARGS.repository / manifest)

    def target_object(self, objects: dict[str, Any]) -> dict[str, Any]:
        return next(
            o
            for o in objects.values()
            if o.get("isa") == "PBXNativeTarget" and o.get("name") == self.target
        )

    def test_the_manifest_judged_unchanged_has_no_problem(self) -> None:
        self.assertEqual(pbxproj_problems(self.objects, self.target), [])

    def test_a_target_that_leaves_the_folder_is_refused(self) -> None:
        objects = copy.deepcopy(self.objects)
        target = self.target_object(objects)
        target["fileSystemSynchronizedGroups"] = [
            identifier
            for identifier in target["fileSystemSynchronizedGroups"]
            if objects[identifier].get("path") != UI
        ]
        self.assertNotEqual(pbxproj_problems(objects, self.target), [])

    def test_a_folder_that_leaves_files_out_is_refused(self) -> None:
        objects = copy.deepcopy(self.objects)
        for identifier in self.target_object(objects)["fileSystemSynchronizedGroups"]:
            if objects[identifier].get("path") == UI:
                objects[identifier]["exceptions"] = ["EXCEPTION"]
        self.assertNotEqual(pbxproj_problems(objects, self.target), [])


class TrackedProjects(unittest.TestCase):
    def test_every_xcproj_target_takes_the_folder_and_no_preview_takes_runtime_sources(
        self,
    ) -> None:
        for name, (manifest, takers, previews) in XCPROJ.items():
            with self.subTest(project=name):
                self.assertEqual(
                    xcproj_problems(read_xcproj(ARGS.repository / manifest), takers, previews), []
                )

    @unittest.skipUnless(shutil.which("plutil"), "needs plutil")
    def test_kernarium_takes_the_folder(self) -> None:
        manifest, target = PBXPROJ
        self.assertEqual(pbxproj_problems(read_pbxproj(ARGS.repository / manifest), target), [])

    def test_the_folder_holds_swift_sources(self) -> None:
        folder = ARGS.repository / "GuestHost" / "UI"
        self.assertTrue(folder.is_dir(), f"{folder} is not a folder")
        self.assertNotEqual(sorted(folder.glob("*.swift")), [], f"{folder} holds no Swift source")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--repository", type=Path, required=True)
    ARGS, remaining = parser.parse_known_args()
    ARGS.repository = ARGS.repository.resolve()
    # Deckarium is its own repository, checked out at Deckarium/ when present.
    for project, (manifest, _, _) in list(XCPROJ.items()):
        if not (ARGS.repository / manifest).exists():
            del XCPROJ[project]
    unittest.main(argv=[sys.argv[0], *remaining])
