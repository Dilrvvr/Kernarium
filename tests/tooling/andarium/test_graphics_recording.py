#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""tools/graphics-recording: the recording of a release's graphics pipelines.

The canonical recording and what is refused in one, the descriptor, accepting
and verifying with a scripted replay, the recorder's place in the tooling
build's patch series, and what the walk reads from a screen dump.
"""

from __future__ import annotations

import json
import os
import re
import sys
import tempfile
import unittest
from pathlib import Path

REPOSITORY = Path(__file__).resolve().parents[3]
TOOLS = REPOSITORY / "tools/graphics-recording"
sys.path.insert(0, str(TOOLS))
sys.path.insert(0, str(REPOSITORY / "kernel/common/artifacts"))
import contract_checks  # noqa: E402
import record  # noqa: E402
import recording_contract as contract  # noqa: E402
import walk  # noqa: E402

RELEASE_ID = "20261201-los24-r99"


def line(value: dict) -> bytes:
    return json.dumps(value, separators=(",", ":")).encode("utf-8")


def source(name: str, stage: str) -> bytes:
    return line({"S": name, "stage": stage, "glsl": f"void main() {{}} // {name}\n"})


def pipeline(key: str, vertex: str = "v1", fragment: str = "f1") -> bytes:
    return line({"P": key, "stages": {"v": vertex, "f": fragment}})


def raw(*lines: bytes) -> bytes:
    return b"".join(item + b"\n" for item in lines)


RECORDED = raw(
    source("v1", "v"),
    source("unused", "f"),
    source("f1", "f"),
    pipeline("p1"),
    pipeline("p1"),
    source("f2", "f"),
    pipeline("p2", fragment="f2"),
)


class CanonicalTests(unittest.TestCase):
    def test_each_pipeline_once_after_its_sources_and_no_other_source(self) -> None:
        data = contract.canonical(RECORDED, RELEASE_ID)
        lines = [json.loads(item) for item in data.splitlines()]
        self.assertEqual(lines[0], {"H": 1, "release": RELEASE_ID, "walk": contract.WALK})
        self.assertEqual(
            [item.get("S") or item.get("P") for item in lines[1:]],
            ["v1", "f1", "p1", "f2", "p2"],
        )
        self.assertEqual(contract.read(data), contract.Recording(RELEASE_ID, contract.WALK, 3, 2))
        # The recorder's own bytes stay, so a float is written once.
        self.assertIn(source("v1", "v"), data.splitlines())

    def test_damage_is_refused_and_not_left_out(self) -> None:
        for damaged in (
            RECORDED + b'{"P":"p3","stages":{"v":"v1"',
            RECORDED + line({"other": 1}) + b"\n",
            raw(source("v1", "v"), pipeline("p1")),
            raw(source("v1", "v")),
            b"",
        ):
            with self.subTest(damaged[-40:]), self.assertRaises(contract.RecordingError):
                contract.canonical(damaged, RELEASE_ID)

    def test_reading_refuses_what_the_replay_would_leave_out(self) -> None:
        good = contract.canonical(RECORDED, RELEASE_ID).splitlines()
        for name, lines in {
            "no header": good[1:],
            "another format": [line({"H": 2, "release": RELEASE_ID, "walk": 1}), *good[1:]],
            "no release": [line({"H": 1, "release": "Not one", "walk": 1}), *good[1:]],
            "a repeated source": [*good, good[1]],
            "a repeated pipeline": [*good, good[3]],
            "a source of another stage": [good[0], source("v1", "f"), good[2], good[3]],
            "a source after its use": [good[0], good[3], good[1], good[2]],
        }.items():
            with self.subTest(name), self.assertRaises(contract.RecordingError):
                contract.read(raw(*lines))

    def test_the_limits_and_the_format_are_the_replay_s(self) -> None:
        header = (REPOSITORY / "darwin/device/gpu/pipeline_recording.hpp").read_text()
        for name, value in (
            ("kPipelineRecordingFormat", str(contract.FORMAT)),
            ("kMaximumRecordingBytes", "16U << 20U"),
            ("kMaximumRecordingLineBytes", "1U << 20U"),
            ("kMaximumRecordedSources", str(contract.MAX_SOURCES)),
            ("kMaximumRecordedPipelines", str(contract.MAX_PIPELINES)),
        ):
            with self.subTest(name):
                self.assertRegex(header, rf"\b{name} = {re.escape(value)};")
        self.assertEqual((contract.MAX_BYTES, contract.MAX_LINE_BYTES), (16 << 20, 1 << 20))


class DescriptorTests(unittest.TestCase):
    def test_what_is_written_is_what_is_read(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "accepted-prewarm.env"
            path.write_text(contract.descriptor_text(RELEASE_ID, "ab" * 32))
            values = contract_checks.parse_assignments(path)
            self.assertEqual(
                contract.descriptor_of(values), contract.Descriptor(RELEASE_ID, "ab" * 32)
            )
            for key, value in (
                ("SCHEMA", "2"),
                ("FORMAT", "2"),
                ("WALK", "0"),
                ("RELEASE_ID", "../r"),
                ("SHA256", "ab"),
            ):
                with self.subTest(key), self.assertRaises(contract.RecordingError):
                    contract.descriptor_of({**values, contract.PREFIX + key: value})

    def test_the_tracked_descriptor_reads(self) -> None:
        path = REPOSITORY / contract.DESCRIPTOR
        if not path.exists():
            self.skipTest("no recording is accepted")
        contract.descriptor_of(contract_checks.parse_assignments(path))


class AcceptTests(unittest.TestCase):
    def setUp(self) -> None:
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.recording = self.root / "recording.jsonl"
        self.recording.write_bytes(contract.canonical(RECORDED, RELEASE_ID))
        self.descriptor = self.root / "accepted-prewarm.env"
        self.installed = contract.installed_path(self.root, RELEASE_ID)

    def replay(self, output: str, status: int = 0) -> Path:
        """A replay tool that says `output` and ends with `status`."""
        tool = self.root / "uml-pipeline-replay"
        tool.write_text(f"#!/bin/sh\necho '{output}'\nexit {status}\n")
        os.chmod(tool, 0o755)
        return tool

    def run_command(self, *arguments: str, tool: Path) -> int:
        return record.main(
            [
                *arguments,
                "--replay-tool",
                str(tool),
                "--install-root",
                str(self.root),
                "--descriptor",
                str(self.descriptor),
            ]
        )

    def test_a_recording_that_replays_whole_is_installed_and_described(self) -> None:
        clean = self.replay("pipelines 2 replayed 2 failed 0 unused lines 0")
        self.assertEqual(self.run_command("accept", str(self.recording), tool=clean), 0)
        self.assertEqual(self.installed.read_bytes(), self.recording.read_bytes())
        values = contract_checks.parse_assignments(self.descriptor)
        self.assertEqual(
            contract.descriptor_of(values),
            contract.Descriptor(RELEASE_ID, contract.sha256_of(self.recording.read_bytes())),
        )
        self.assertEqual(self.run_command("verify", tool=clean), 0)
        self.installed.write_bytes(self.installed.read_bytes() + b"\n")
        self.assertEqual(self.run_command("verify", tool=clean), 1)

    def test_a_replay_that_leaves_anything_out_accepts_nothing(self) -> None:
        for output, status in (
            ("pipelines 2 replayed 1 failed 1 unused lines 0", 1),
            ("pipelines 2 replayed 1 failed 0 unused lines 0", 0),
            ("pipelines 2 replayed 2 failed 0 unused lines 0", 1),
            ("", 0),
        ):
            with self.subTest(output=output, status=status):
                tool = self.replay(output, status)
                self.assertEqual(self.run_command("accept", str(self.recording), tool=tool), 1)
                self.assertFalse(self.installed.exists())
                self.assertFalse(self.descriptor.exists())


class ToolingBuildTests(unittest.TestCase):
    def test_the_recorder_ends_the_series_and_names_the_tree_it_makes(self) -> None:
        series = (REPOSITORY / record.SERIES).read_text()
        changed = record.series_with_recorder(series, "c" * 40).splitlines()
        self.assertEqual(changed[-1], f"patch\t{record.PATCH_NAME}")
        self.assertEqual(
            [item for item in changed if item.startswith("tree\t")], [f"tree\t{'c' * 40}"]
        )
        self.assertEqual(len(changed), len(series.splitlines()) + 1)
        with self.assertRaises(record.RecordError):
            record.series_with_recorder("patch\ta.patch\n", "c" * 40)

    def test_the_recorder_reads_the_variable_the_command_sets(self) -> None:
        self.assertIn(f'getenv("{record.RECORD_VARIABLE}")', record.PATCH.read_text())


class WalkTests(unittest.TestCase):
    def test_the_nodes_of_a_screen_dump(self) -> None:
        dump = (
            "<?xml version='1.0' encoding='UTF-8' standalone='yes' ?>"
            '<hierarchy rotation="0"><node index="0" text="" content-desc="" bounds="[0,0][720,1280]">'
            '<node index="1" text="Network &amp; internet" content-desc="" bounds="[10,20][30,60]" />'
            '<node index="2" text="" content-desc="Search" bounds="[0,0][-2,8]" />'
            '<node index="3" text="x" content-desc="" bounds="" />'
            "</node></hierarchy>"
        )
        self.assertEqual(
            walk.parse_nodes(dump),
            [
                ("", "", (360, 640)),
                ("Network & internet", "", (20, 40)),
                ("", "Search", (-1, 4)),
            ],
        )
        self.assertEqual(walk.parse_nodes("ERROR: null root node"), [])
        self.assertEqual(walk.parse_nodes("<hierarchy"), [])


if __name__ == "__main__":
    unittest.main()
