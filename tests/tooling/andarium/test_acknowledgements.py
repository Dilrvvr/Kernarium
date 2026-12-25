#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Andarium acknowledges every framework and prefix library it embeds.

The Acknowledgements resource must name a project, its copyright holders and
its license, with the license text, for each framework the Andarium project
embeds and each component of the iOS device prefixes' contracts. The checks run
on the checked-in resource and on copies with one acknowledgement removed, so a
framework or library added without one fails here.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import copy
import hashlib
import importlib.util
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
SCRIPT = REPOSITORY / "Andarium" / "scripts" / "acknowledgements.py"
sys.path.insert(0, str(SCRIPT.parent))
import acknowledgements as ack  # noqa: E402

NOT_ACKNOWLEDGED = ("Andarium", "System", "User-Mode Linux")

# The paragraph the owner approved for the page of Android Open Source Project
# (British spelling as approved), and the title of the row that opens the
# notices. The application's code and catalog carry them word for word.
APPROVED_PARAGRAPH = (
    "Andarium contains machine code translated from the libraries of the Android system it runs, "
    "so that those libraries start and run faster. The translated code is derived from the original "
    "libraries and stays under their licences: Apache License 2.0 for the Android Open Source Project "
    "and LineageOS, and the BSD, MIT, zlib and other licences of the libraries they include. Every "
    "notice that applies to a translated library is listed under Translated system libraries."
)
ROW_TITLE = "Translated system libraries"
SWIFT = REPOSITORY / "Andarium/Andarium/Shared/Acknowledgements.swift"
MAGISK = REPOSITORY / "android/lineage-24/metadata/magisk.env"
CATALOG = REPOSITORY / "Andarium/Localization/Localizable.xcstrings"


def app_languages() -> tuple[str, ...]:
    """The languages Andarium is translated into, as localization.py lists them."""
    spec = importlib.util.spec_from_file_location(
        "localization", REPOSITORY / "Andarium/scripts/localization.py"
    )
    module = importlib.util.module_from_spec(spec)
    sys.modules["localization"] = module
    spec.loader.exec_module(module)
    return module.ANDARIUM_LANGUAGES


class AcknowledgementsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.document = json.loads(ack.RESOURCE.read_text(encoding="utf-8"))
        self.frameworks = ack.embedded_frameworks()
        self.components = ack.device_components()

    def problems(self, document: dict) -> list[str]:
        return ack.check_document(document, self.frameworks, self.components)

    def test_the_resource_covers_what_the_app_embeds(self) -> None:
        self.assertEqual(self.problems(self.document), [])

    def test_rendered_digests_reject_edits_to_the_bundled_resource(self) -> None:
        digests = json.loads(ack.RENDERED_DIGESTS.read_bytes())
        self.assertEqual(ack.check_rendered(self.document, digests), [])
        for name, edit in (
            (
                "libffi",
                lambda texts: texts[0].update(
                    text=texts[0]["text"].replace("granted", "denied", 1)
                ),
            ),
            ("pcre2", lambda texts: texts[0].update(text=texts[0]["text"][:500])),
            ("libslirp", lambda texts: texts.pop(1)),
        ):
            with self.subTest(project=name):
                document = copy.deepcopy(self.document)
                project = next(row for row in document["projects"] if row["id"] == name)
                edit(project["texts"])
                self.assertEqual(self.problems(document), [])
                self.assertEqual(
                    ack.check_rendered(document, digests),
                    [f"project {name}: rendered notice differs from the verified digest"],
                )

    def test_shipped_host_notices_include_verbatim_attributions_and_terms(self) -> None:
        # Digests of the source notice spans and the pinned LLVM archive
        # members, independent of the generated digest file.
        expected = (
            (
                "mesa",
                "KosmicKrisp",
                "b0f7fbe70f6d8e5be4defae0f6bb857ad0d810bd6cfd6e8a90410979d2d4087c",
            ),
            (
                "mesa",
                "KosmicKrisp",
                "8d91c47ba3d45ba9ae72f5b454fd0e53eb586267c96d52545d64fca72e79a3d8",
            ),
            (
                "mesa",
                "KosmicKrisp",
                "705cc62bcb39b4c18da5b04c639b330ee006572c4551899f2cb1fcea915daf2d",
            ),
            ("mesa", None, "5e440b642bce3465837714c8efae0415b9410be043ef47d1c3a7cf4f623cc21c"),
            ("mesa", None, "e3dd8f67eab9869c1fc4937d718a76d7e8954621dbf67909d002eebca3589d91"),
            ("mesa", None, "7686e44bc0755c24cd38c687d024ada13325ecbb4689dad85ab7af30eca8e7d1"),
            ("mesa", None, "34b3730785f1a6d2386ce6a3b88be56978a57fc8531b63bdf3d7006492922fc7"),
            ("mesa", None, "31279e12ebd426fb9c4a8e379e7d5d7a718c95276d1698b0f43f5abaeb1d1cc8"),
            ("mesa", None, "64ff347a61e8f111098afc7d01b15b09ec1029bbe180953e538f9f18854f145c"),
            ("mesa", None, "6a94bedb8b707ed97f6e310d0d015ab14e0683ffa0a612b02958581b9cc9fc0e"),
            (
                "virglrenderer",
                None,
                "8d91c47ba3d45ba9ae72f5b454fd0e53eb586267c96d52545d64fca72e79a3d8",
            ),
            ("libslirp", None, "eacc5db76b5a668e2f6614f3cc7ddfd36e1034165d20cb581ac7a87aba0f0b42"),
            ("libslirp", None, "845e3335aaf4d5c29ee762f3be835208f2c07f1e62605046be1c2038cf729bfa"),
            (
                "llvm",
                "Lavapipe",
                "8d85c1057d742e597985c7d4e6320b015a9139385cff4cbae06ffc0ebe89afee",
            ),
            (
                "llvm",
                "Lavapipe",
                "c66aa20ba642ec682ba33135277d3ec39cd76e02b30d04ba78474694f6ce4ee6",
            ),
            (
                "llvm",
                "Lavapipe",
                "b1cf8c131fde359482a311e7392deb93e5f6c4823af202458848f6acef6c3af5",
            ),
        )
        projects = {project["id"]: project for project in self.document["projects"]}
        for name, framework, digest in expected:
            with self.subTest(project=name, digest=digest):
                project = projects[name]
                self.assertEqual(
                    [
                        text.get("requires_framework", project.get("requires_framework"))
                        for text in project["texts"]
                        if hashlib.sha256(text["text"].encode()).hexdigest() == digest
                    ],
                    [framework],
                )

    def test_the_inputs_are_not_empty(self) -> None:
        # A checker that finds nothing to check proves nothing.
        self.assertGreaterEqual(len(self.frameworks), 5)
        self.assertGreaterEqual(len(self.components), 10)
        self.assertIn("KRuntime_Android_6_18_4K", self.frameworks)
        self.assertIn("mesa", self.components)
        self.assertIn("libslirp", self.components)

    def test_an_unacknowledged_framework_fails(self) -> None:
        for framework in sorted(self.frameworks):
            with self.subTest(framework=framework):
                document = copy.deepcopy(self.document)
                for project in document["projects"]:
                    project["frameworks"] = [
                        name for name in project["frameworks"] if name != framework
                    ]
                # A framework only the Simulator embeds is covered by the generator's table.
                table = {
                    name: covering
                    for name, covering in ack.SIMULATOR_ONLY_FRAMEWORKS.items()
                    if name != framework
                }
                found = ack.check_document(document, self.frameworks, self.components, table)
                self.assertTrue(
                    any(f"framework {framework} has no acknowledgement" in line for line in found),
                    found,
                )

    def test_an_unacknowledged_library_fails(self) -> None:
        for component in sorted(self.components):
            with self.subTest(component=component):
                document = copy.deepcopy(self.document)
                for project in document["projects"]:
                    project["components"] = [
                        name for name in project["components"] if name != component
                    ]
                found = self.problems(document)
                self.assertTrue(
                    any(f"library {component} has no acknowledgement" in line for line in found),
                    found,
                )

    def test_a_new_framework_or_library_fails(self) -> None:
        found = ack.check_document(
            self.document, self.frameworks | {"NewFramework"}, self.components | {"newlib"}
        )
        self.assertTrue(any("NewFramework" in line for line in found), found)
        self.assertTrue(any("newlib" in line for line in found), found)

    def test_a_stale_entry_fails(self) -> None:
        found = ack.check_document(
            self.document, self.frameworks - {"MesaEGL"}, self.components - {"libslirp"}
        )
        self.assertTrue(any("MesaEGL is not embedded" in line for line in found), found)
        self.assertTrue(any("libslirp is in no iOS device prefix" in line for line in found), found)

    def test_a_project_needs_its_fields_and_text(self) -> None:
        for field in ("name", "copyright", "license", "spdx"):
            with self.subTest(field=field):
                document = copy.deepcopy(self.document)
                document["projects"][-1][field] = " "
                self.assertTrue(any(f"no {field}" in line for line in self.problems(document)))
        document = copy.deepcopy(self.document)
        document["projects"][-1]["texts"] = []
        document["projects"][-1]["licenses"] = []
        self.assertTrue(any("no license text" in line for line in self.problems(document)))
        document = copy.deepcopy(self.document)
        document["licenses"]["apache-2.0"]["text"] = ""
        self.assertTrue(any("'apache-2.0' is missing" in line for line in self.problems(document)))

    def test_every_project_names_a_group_and_an_id_once(self) -> None:
        identifiers = [project["id"] for project in self.document["projects"]]
        self.assertEqual(len(identifiers), len(set(identifiers)))
        groups = {group["id"] for group in self.document["groups"]}
        self.assertTrue(all(project["group"] in groups for project in self.document["projects"]))

    def test_the_overlapping_and_unshipped_names_are_gone(self) -> None:
        names = {project["name"] for project in self.document["projects"]}
        self.assertEqual(names & set(NOT_ACKNOWLEDGED), set())
        for expected in (
            "Android Open Source Project",
            "LineageOS",
            "Linux",
            "Mesa",
            "virglrenderer",
        ):
            self.assertIn(expected, names)

    def test_a_simulator_only_framework_gates_its_notices(self) -> None:
        self.assertIn("Lavapipe", self.frameworks)
        self.assertEqual(ack.SIMULATOR_ONLY_FRAMEWORKS, {"Lavapipe": "mesa"})
        mesa = next(project for project in self.document["projects"] if project["id"] == "mesa")
        self.assertEqual(mesa["frameworks"], ["MesaEGL", "MesaGallium", "KosmicKrisp"])
        llvm = next(project for project in self.document["projects"] if project["id"] == "llvm")
        self.assertEqual(llvm["requires_framework"], "Lavapipe")
        self.assertEqual(self.problems(self.document), [])

    def test_a_simulator_only_framework_needs_its_entry_its_project_and_its_embedding(self) -> None:
        def problems(frameworks, table):
            return ack.check_document(self.document, frameworks, self.components, table)

        self.assertIn(
            "embedded framework Lavapipe has no acknowledgement", problems(self.frameworks, {})
        )
        found = problems(self.frameworks, {"Lavapipe": "no-such-project"})
        self.assertIn(
            "Simulator-only framework Lavapipe: 'no-such-project' is not a project", found
        )
        self.assertIn(
            "acknowledged framework Lavapipe is not embedded",
            problems(self.frameworks - {"Lavapipe"}, ack.SIMULATOR_ONLY_FRAMEWORKS),
        )
        self.assertIn(
            "llvm: requires framework Lavapipe that the application does not embed",
            problems(self.frameworks - {"Lavapipe"}, {}),
        )

    def test_the_command_line_check_passes(self) -> None:
        result = subprocess.run(
            [sys.executable, "-B", str(SCRIPT), "--coverage"],
            check=False,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(result.returncode, 0, result.stderr)


class TranslatedLibrariesTests(unittest.TestCase):
    """The notices of the translated libraries are the artifact's, the paragraph is the owner's."""

    def setUp(self) -> None:
        self.document = json.loads(ack.RESOURCE.read_text(encoding="utf-8"))
        self.project = next(p for p in self.document["projects"] if p["id"] == ack.TRANSLATED_ID)

    def test_the_resource_lists_the_notices_under_android(self) -> None:
        self.assertEqual(self.project["parent"], "android")
        self.assertEqual(self.project["requires_framework"], ack.AOT_FRAMEWORK)
        self.assertEqual(self.project["name"], ROW_TITLE)
        self.assertEqual(len(self.project["texts"]), 48)
        titles = [notice["title"] for notice in self.project["texts"]]
        self.assertTrue(all(title.strip() for title in titles))
        self.assertEqual(titles, sorted(titles, key=str.lower))
        android = next(p for p in self.document["projects"] if p["id"] == "android")
        self.assertIn(ack.AOT_FRAMEWORK, android["frameworks"])

    def test_a_parent_or_framework_that_is_not_there_fails(self) -> None:
        frameworks = ack.embedded_frameworks()
        components = ack.device_components()
        document = copy.deepcopy(self.document)
        next(p for p in document["projects"] if p["id"] == ack.TRANSLATED_ID)["parent"] = "nothing"
        self.assertTrue(
            any(
                "parent 'nothing' is not a project" in line
                for line in ack.check_document(document, frameworks, components)
            )
        )
        self.assertTrue(
            any(
                "requires framework UmlArm64Aot that the application does not embed" in line
                for line in ack.check_document(
                    self.document, frameworks - {ack.AOT_FRAMEWORK}, components
                )
            )
        )
        document = copy.deepcopy(self.document)
        for project in document["projects"]:
            project["frameworks"] = [
                name for name in project["frameworks"] if name != ack.AOT_FRAMEWORK
            ]
        self.assertTrue(
            any(
                "requires framework UmlArm64Aot that no project acknowledges" in line
                for line in ack.check_document(document, frameworks, components)
            )
        )

    def artifact(self, libraries: list) -> pathlib.Path:
        directory = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        (directory / "licences.json").write_text(
            json.dumps({"release_id": "x", "libraries": libraries}), encoding="utf-8"
        )
        return directory

    def test_each_distinct_notice_is_listed_once_in_a_fixed_order(self) -> None:
        apache = "\n   Apache License\n   Version 2.0\n\n   The terms of the license apply to every file.\n"
        padded = apache.replace("\n\n", "\n  \n")
        libraries = [
            {
                "path": "/system/lib64/a.so",
                "labels": [],
                "notices": [
                    {"id": "b2", "text": "Permission is hereby granted, free of charge.\n"},
                    {"id": "a1", "text": padded},
                ],
            },
            {
                "path": "/system/lib64/b.so",
                "labels": [],
                "notices": [
                    {"id": "a1", "text": apache},
                    {"id": "c3", "text": "=====\nZ notice\n"},
                ],
            },
        ]
        with mock.patch.object(ack.release_artifact, "verify", return_value={}):
            notices, _ = ack.translated_notices(self.artifact(libraries))
        self.assertEqual(
            [n["title"] for n in notices],
            ["Apache License", "Permission is hereby granted, free of charge.", "Z notice"],
        )
        self.assertEqual(notices[0]["text"], min(apache, padded))
        self.assertEqual(notices[1]["text"], "Permission is hereby granted, free of charge.\n")
        self.assertEqual(notices[2]["text"], "=====\nZ notice\n")
        # The same notice under one identifier with texts that differ in white space: one entry.
        with mock.patch.object(ack.release_artifact, "verify", return_value={}):
            self.assertEqual(
                ack.translated_notices(self.artifact(list(reversed(libraries))))[0], notices
            )

    def test_an_artifact_that_is_not_one_or_has_no_notice_is_refused(self) -> None:
        empty = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        with self.assertRaises(ack.Problem) as raised:
            ack.translated_notices(empty)
        self.assertIn("is not an AOT artifact", str(raised.exception))
        with mock.patch.object(ack.release_artifact, "verify", return_value={}):
            with self.assertRaises(ack.Problem):
                ack.translated_notices(self.artifact([{"path": "/p", "labels": [], "notices": []}]))

    def test_licences_that_do_not_list_notices_are_refused(self) -> None:
        for licences in (
            {},
            {"libraries": None},
            {"libraries": [{"path": "/p"}]},
            {"libraries": [{"notices": [{"id": "a"}]}]},
            {"libraries": []},
        ):
            with self.subTest(licences=licences), self.assertRaises(ack.Problem):
                ack.notices_of(licences)

    def test_the_entry_the_archive_check_derives_is_the_one_the_resource_carries(self) -> None:
        # scripts/check-embedded-artifacts.py renders the entry it expects with
        # this function; the resource is written with it.
        self.assertEqual(self.project, ack.translated_project(self.project["texts"]))

    def test_without_an_accepted_artifact_one_must_be_named(self) -> None:
        root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        with self.assertRaises(ack.Problem) as raised:
            ack.aot_artifact_directory(root, None)
        self.assertIn("--aot-artifact", str(raised.exception))
        named = root / "artifact"
        self.assertEqual(ack.aot_artifact_directory(root, named), named)

    def test_the_applications_text_is_the_approved_paragraph_in_every_language(self) -> None:
        self.assertIn(APPROVED_PARAGRAPH, SWIFT.read_text(encoding="utf-8"))
        self.assertIn(f'"{ROW_TITLE}"', SWIFT.read_text(encoding="utf-8"))
        strings = json.loads(CATALOG.read_text(encoding="utf-8"))["strings"]
        for key in (APPROVED_PARAGRAPH, ROW_TITLE):
            entry = strings[key]
            self.assertEqual(sorted(entry["localizations"]), sorted(app_languages()))
            for language, localization in entry["localizations"].items():
                self.assertEqual(localization["stringUnit"]["state"], "translated", language)
                self.assertTrue(localization["stringUnit"]["value"].strip(), language)
        # The paragraph names the row below it by its title, in each language's own words. The English and the
        # Spanish end with it and a full stop, the Arabic with it in « » and a full stop; the Chinese and Japanese
        # sentences go on after the quoted title.
        self.assertTrue(APPROVED_PARAGRAPH.endswith(f"{ROW_TITLE}."))
        for language, title in strings[ROW_TITLE]["localizations"].items():
            paragraph = strings[APPROVED_PARAGRAPH]["localizations"][language]["stringUnit"][
                "value"
            ]
            self.assertIn(title["stringUnit"]["value"], paragraph, language)
        spanish = strings[ROW_TITLE]["localizations"]["es"]["stringUnit"]["value"]
        self.assertTrue(
            strings[APPROVED_PARAGRAPH]["localizations"]["es"]["stringUnit"]["value"].endswith(
                f"{spanish}."
            )
        )
        arabic = strings[ROW_TITLE]["localizations"]["ar"]["stringUnit"]["value"]
        self.assertTrue(
            strings[APPROVED_PARAGRAPH]["localizations"]["ar"]["stringUnit"]["value"].endswith(
                f"\u00ab{arabic}\u00bb."
            )
        )


class GeneratedFromTests(unittest.TestCase):
    """The resource records the licence list it was generated from, which the
    archive check compares with the accepted AOT artifact's."""

    def setUp(self) -> None:
        self.document = json.loads(ack.RESOURCE.read_text(encoding="utf-8"))

    def test_the_resource_records_the_digest_of_the_notices_it_was_generated_from(self) -> None:
        digest = self.document[ack.GENERATED_FROM][ack.AOT_LICENCES_KEY]
        self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_a_resource_without_a_well_formed_digest_fails(self) -> None:
        frameworks, components = ack.embedded_frameworks(), ack.device_components()
        for label, change in (
            ("absent", lambda d: d.pop(ack.GENERATED_FROM)),
            ("not an object", lambda d: d.__setitem__(ack.GENERATED_FROM, "x")),
            ("no digest", lambda d: d[ack.GENERATED_FROM].clear()),
            ("short", lambda d: d[ack.GENERATED_FROM].update({ack.AOT_LICENCES_KEY: "ab" * 31})),
            (
                "upper case",
                lambda d: d[ack.GENERATED_FROM].update({ack.AOT_LICENCES_KEY: "AB" * 32}),
            ),
            ("not text", lambda d: d[ack.GENERATED_FROM].update({ack.AOT_LICENCES_KEY: 7})),
        ):
            with self.subTest(label):
                document = copy.deepcopy(self.document)
                change(document)
                found = ack.check_document(document, frameworks, components)
                self.assertTrue(any(ack.AOT_LICENCES_KEY in line for line in found), found)

    def test_the_digest_is_that_of_the_licences_the_notices_were_read_from(self) -> None:
        directory = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        libraries = [
            {
                "path": "/system/lib64/a.so",
                "labels": [],
                "notices": [{"id": "a", "text": "Notice A\n"}],
            }
        ]
        (directory / "licences.json").write_text(
            json.dumps({"release_id": "x", "libraries": libraries}), encoding="utf-8"
        )
        with mock.patch.object(ack.release_artifact, "verify", return_value={}):
            _, digest = ack.translated_notices(directory)
        self.assertEqual(
            digest, hashlib.sha256((directory / "licences.json").read_bytes()).hexdigest()
        )

    def test_the_archive_check_reads_the_keys_the_generator_writes(self) -> None:
        spec = importlib.util.spec_from_file_location(
            "check_embedded_artifacts", REPOSITORY / "scripts/check-embedded-artifacts.py"
        )
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        self.assertEqual(module.ACKNOWLEDGEMENTS_FROM, ack.GENERATED_FROM)
        self.assertEqual(module.ACKNOWLEDGEMENTS_LICENCES, ack.AOT_LICENCES_KEY)
        self.assertEqual(REPOSITORY / module.ACKNOWLEDGEMENTS, ack.RESOURCE)
        self.assertEqual(module.BUNDLED_ACKNOWLEDGEMENTS, ack.RESOURCE.name)
        self.assertEqual(REPOSITORY / module.ACKNOWLEDGEMENTS_GENERATOR, SCRIPT)

    def test_the_magisk_version_the_pages_state_is_the_releases(self) -> None:
        # The one thing of the Android release besides the AOT notices that the
        # generator states: the tag that the source of Magisk is named at.
        text = MAGISK.read_text(encoding="utf-8")
        self.assertIn(f"LINEAGE24_MAGISK_VERSION='{ack.MAGISK_VERSION}'", text)


class RootProjectsTests(unittest.TestCase):
    """Magisk and BusyBox: shown only where the release carries root, each with
    the full text of its license and one statement of where the source is."""

    def setUp(self) -> None:
        self.document = json.loads(ack.RESOURCE.read_text(encoding="utf-8"))
        self.projects = {p["id"]: p for p in self.document["projects"]}

    def test_both_are_in_the_resource_for_root_only(self) -> None:
        for identifier, shared in (("magisk", "gpl-3.0"), ("busybox", "gpl-2.0")):
            with self.subTest(project=identifier):
                project = self.projects[identifier]
                self.assertIs(project["requires_root"], True)
                self.assertEqual(project["group"], "system")
                self.assertEqual(project["licenses"], [shared])
                self.assertTrue(self.document["licenses"][shared]["text"].strip())
        self.assertNotIn("requires_root", self.projects["linux"])

    def test_the_notice_lines_name_the_contributors_and_no_person(self) -> None:
        wanted = {
            "magisk": ("The Magisk contributors", "GNU GPL v3 or later", "GPL-3.0-or-later"),
            "busybox": ("The BusyBox contributors", "GNU GPL v2", "GPL-2.0-only"),
        }
        for identifier, (copyright, label, spdx) in wanted.items():
            with self.subTest(project=identifier):
                project = self.projects[identifier]
                self.assertEqual(
                    (project["copyright"], project["license"], project["spdx"]),
                    (copyright, label, spdx),
                )

    def test_each_names_the_magisk_project_and_the_version_as_the_source(self) -> None:
        for identifier in ("magisk", "busybox"):
            with self.subTest(project=identifier):
                notice = next(
                    t for t in self.projects[identifier]["texts"] if t["title"] == "Source code"
                )
                self.assertEqual(notice["text"], ack.MAGISK_SOURCE_NOTICE)
        self.assertIn(ack.MAGISK_SOURCE, ack.MAGISK_SOURCE_NOTICE)
        self.assertEqual(ack.MAGISK_SOURCE, "https://github.com/topjohnwu/Magisk")
        self.assertEqual(ack.MAGISK_SOURCE_NOTICE.count(ack.MAGISK_VERSION), 2)

    def test_requires_root_means_true(self) -> None:
        document = copy.deepcopy(self.document)
        next(p for p in document["projects"] if p["id"] == "magisk")["requires_root"] = False
        found = ack.check_document(document, ack.embedded_frameworks(), ack.device_components())
        self.assertTrue(any("magisk: requires_root is False" in line for line in found), found)

    def test_the_gpl3_text_is_taken_only_from_copies_that_agree(self) -> None:
        root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        original = b"GNU GENERAL PUBLIC LICENSE\r\nVersion 3\r\n"
        pins = {}
        for name, data in (
            ("one", original),
            ("two", original),
            ("three", original.replace(b"\r\n", b"\n")),
        ):
            (root / name).mkdir()
            (root / name / "COPYING").write_bytes(data)
            pins[f"{name}/COPYING"] = hashlib.sha256(data).hexdigest()
        texts = ack.Texts(root, None, pins)
        self.assertEqual(
            texts.agreeing((("one", "COPYING"), ("two", "COPYING"))).encode(), original
        )
        with self.assertRaisesRegex(ack.Problem, "copies of one license text differ"):
            texts.agreeing((("one", "COPYING"), ("three", "COPYING")))


class RecordedProgramsNoticeTests(unittest.TestCase):
    """Skia, whose generated programs Andarium prepares ahead of Android."""

    def test_the_resource_carries_skias_licence_at_the_revision_android_pins(self) -> None:
        document = json.loads(ack.RESOURCE.read_text(encoding="utf-8"))
        project = next(row for row in document["projects"] if row["id"] == "skia")
        self.assertEqual(
            project["texts"],
            [
                {"title": "Revision", "text": ack.SKIA_REVISION},
                {"text": (ack.ROOT / ack.SKIA_LICENSE).read_text(encoding="utf-8")},
            ],
        )
        manifest = ack.ROOT / "android/lineage-24/metadata/base-manifest.xml"
        self.assertRegex(
            manifest.read_text(encoding="utf-8"),
            f'name="platform/external/skia"[^>]* revision="{ack.SKIA_REVISION}"',
        )


class VerbatimNoticesTests(unittest.TestCase):
    # Independent source files, including whitespace, metadata and code that
    # must not be confused with the notice itself.
    MIT_TERMS = "Permission is hereby granted\nwith conditions.\n"
    MESA_NOTICE = "Mesa fixture\n============\n\nCopyright Example Author.\n"
    MESA_HEADER = "/*\n * Notice for Mesa core.\n */"
    VENUS_HEADER = "/*\n * Copyright 2020 Example Author.\n * SPDX-License-Identifier: MIT\n */"
    VENUS_XML = "\n  Copyright protocol authors.\n  SPDX-License-Identifier: MIT\n"
    VIRGL_NOTICE = (
        "Copyright (c) Example Authors.\r\n\r\n"
        "\tPermission is hereby granted, free of charge, to any person obtaining\r\n"
        "\ta copy of this software and its associated documentation files, with\r\n"
        "\tthe conditions given below.  \r\n"
    )
    EPOXY_NOTICE = (
        "/*\n * Example libepoxy notice.\n * Copyright Example Author <author@example.org>.\n */\n"
    )
    PCRE_NOTICE = "PCRE2 fixture\n\n| File | SPDX identifier |\n| pcre2.c | BSD-3-Clause |\n"
    GVDB_NOTICE = "   GVDB's own LGPL copy\n"
    GPL3_NOTICE = "   Independent GPL-3 text\n"
    SOURCES = {
        "mesa/docs/license.rst": MESA_NOTICE,
        "mesa/src/mesa/main/context.c": MESA_HEADER + "\nvoid render(void);\n",
        "mesa/licenses/MIT": "License-Text:\nCopyright (c) <year> <copyright holders>\n\n"
        + MIT_TERMS,
        "venus-protocol/templates/common.h": VENUS_HEADER + "\nint fixture;\n",
        "venus-protocol/xmls/VK_MESA_venus_protocol.xml": f"<registry><comment>{VENUS_XML}</comment></registry>",
        "virglrenderer/COPYING": VIRGL_NOTICE,
        "libepoxy/COPYING": EPOXY_NOTICE,
        "vulkan-headers/LICENSES/MIT.txt": "  Vulkan Headers MIT licence.\n",
        "vulkan-headers/LICENSES/Apache-2.0.txt": "   Shared Apache licence.\n",
        "linux/LICENSES/preferred/GPL-2.0": "Meta: GPL\nLicense-Text:\n\n GPL text\n",
        "linux/LICENSES/exceptions/Linux-syscall-note": "License-Text:\nLinux syscall terms\n",
        "glib-ios/LICENSES/LGPL-2.1-or-later.txt": "   GLib's LGPL text\n",
        "gvdb/COPYING": GVDB_NOTICE,
        "gawk/COPYING": GPL3_NOTICE,
        "libiconv/COPYING": GPL3_NOTICE,
        "libffi/LICENSE": "   libffi terms\n",
        "libslirp/LICENSE": "libslirp conditions\n",
        "libslirp/COPYRIGHT": "libslirp contributors\n",
        "pcre2/LICENCE.md": PCRE_NOTICE,
        "proxy-libintl/COPYING": "\tProxy libintl terms\n",
        f"repository/{ack.SKIA_LICENSE}": "  Skia terms.\n",
    }

    def setUp(self) -> None:
        self.root = pathlib.Path(self.enterContext(tempfile.TemporaryDirectory()))
        pins = {}
        for relative, text in self.SOURCES.items():
            path = self.root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(text.encode())
            pins[relative] = hashlib.sha256(text.encode()).hexdigest()
        self.texts = ack.Texts(
            self.root, self.root / "linux", pins, repository=self.root / "repository"
        )

    def generate(self) -> tuple[dict, dict]:
        llvm = ack.project_entry(id="llvm", texts=[{"text": "Synthetic LLVM permission.\n"}])
        table = ack.build(
            self.texts, [{"title": "Notice", "text": "Notice"}], "cd" * 32, llvm, "BLAKE3 terms"
        )
        document = json.loads(ack.render(table))
        return document, {project["id"]: project for project in document["projects"]}

    def test_hard_wraps_and_whitespace_survive_json(self) -> None:
        document, projects = self.generate()
        self.assertEqual(projects["virglrenderer"]["texts"], [{"text": self.VIRGL_NOTICE}])
        self.assertEqual(projects["libepoxy"]["texts"], [{"text": self.EPOXY_NOTICE}])
        self.assertEqual(projects["pcre2"]["texts"], [{"text": self.PCRE_NOTICE}])
        gvdb_license = projects["gvdb"]["licenses"][0]
        self.assertEqual(document["licenses"][gvdb_license]["text"], self.GVDB_NOTICE)
        self.assertEqual(document["licenses"]["gpl-2.0"]["text"], "\n GPL text\n")
        self.assertEqual(document[ack.GENERATED_FROM], {ack.AOT_LICENCES_KEY: "cd" * 32})

    def test_graphics_use_original_notices_not_a_filled_template(self) -> None:
        document, projects = self.generate()
        self.assertEqual(
            projects["mesa"]["texts"],
            [{"text": self.MESA_NOTICE}, {"text": self.MESA_HEADER}, {"text": "BLAKE3 terms"}],
        )
        venus = projects["venus-protocol"]
        self.assertEqual(venus["texts"], [{"text": self.VENUS_HEADER}, {"text": self.VENUS_XML}])
        self.assertEqual(venus["licenses"], ["mit"])
        self.assertEqual(document["licenses"]["mit"]["text"], self.MIT_TERMS)

    def test_changed_source_bytes_do_not_match_the_reviewed_digest(self) -> None:
        relative = "virglrenderer/COPYING"
        (self.root / relative).write_bytes(self.VIRGL_NOTICE.encode() + b"\n")
        with self.assertRaisesRegex(
            ack.Problem, f"{relative} does not match its pinned notice digest"
        ):
            self.generate()


if __name__ == "__main__":
    unittest.main()
