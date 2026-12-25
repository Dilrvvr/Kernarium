#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Checks that target-files shard deduplication is stable across 2 s ZIP time boundaries."""

from __future__ import annotations

import runpy
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
BUILDER_LANE = runpy.run_path(str(HERE / "test_builder_lane.py"))
VERIFIER = HERE.parents[2] / "android/lineage-24/tools/verify-target-files.py"


class BuilderLaneShardTests(unittest.TestCase):
    def test_canonical_rejection_key_ignores_zip_entry_timestamps(self) -> None:
        key_fn = BUILDER_LANE["canonical_rejection_key"]
        synthetic_apk = BUILDER_LANE["synthetic_apk"]
        synthetic_apex = BUILDER_LANE["synthetic_apex"]

        with mock.patch("zipfile.time.localtime", return_value=(2026, 12, 22, 5, 0, 0, 1, 356, 0)):
            apk_t0 = synthetic_apk(debuggable=False)
            apex_t0 = synthetic_apex(filesystem="erofs")
        with mock.patch("zipfile.time.localtime", return_value=(2026, 12, 22, 5, 0, 2, 1, 356, 0)):
            apk_t2 = synthetic_apk(debuggable=False)
            apex_t2 = synthetic_apex(filesystem="erofs")

        self.assertNotEqual(apk_t0, apk_t2, "sanity: ZIP bytes differ across 2 s boundary")
        self.assertNotEqual(apex_t0, apex_t2, "sanity: APEX bytes differ across 2 s boundary")
        self.assertEqual(key_fn({"apk": apk_t0}), key_fn({"apk": apk_t2}))
        self.assertEqual(key_fn({"apex": apex_t0}), key_fn({"apex": apex_t2}))
        self.assertEqual(
            key_fn({"nested": [apk_t0, apex_t0]}), key_fn({"nested": [apk_t2, apex_t2]})
        )

        # Distinct archive contents still produce distinct keys.
        other_apk = synthetic_apk(debuggable=True)
        self.assertNotEqual(key_fn({"apk": apk_t0}), key_fn({"apk": other_apk}))

        # Malformed ZIP bytes starting with the local header signature fall back safely.
        self.assertNotEqual(key_fn(b"PK\x03\x04broken-a"), key_fn(b"PK\x03\x04broken-b"))

    def test_target_files_rejections_union_matches_across_clock_boundary(self) -> None:
        # Reproduce the review's exact failure: shard 0 crosses a 2 s boundary
        # between synthetic_apk call 38 and 39, while shards 1..4 stay on a
        # fixed timestamp.
        import ast
        import collections
        import copy

        source = (HERE / "test_builder_lane.py").read_text(encoding="utf-8")
        tree = ast.parse(source)
        fn = next(
            node
            for node in tree.body
            if getattr(node, "name", "") == "verify_target_files_fixtures"
        )
        body = fn.body[-1].body
        start = next(
            i for i, node in enumerate(body) if ast.unparse(node).startswith("rejections:")
        )
        stmts = copy.deepcopy(body[start : start + 4])
        for stmt in stmts[2:]:
            assert isinstance(stmt, ast.For)
            for elt in stmt.iter.elts:
                if isinstance(elt, ast.Starred):
                    row = elt.value.elt
                    key = ast.unparse(row.elts[1])
                    row.elts[1] = ast.parse(f"({key!r},{ast.unparse(row.elts[0])})").body[0].value
                else:
                    row = elt
                    if any(
                        isinstance(x, ast.Call)
                        and ast.unparse(x.func) in ("synthetic_apk", "synthetic_apex")
                        for x in ast.walk(row.elts[1])
                    ):
                        continue
                    try:
                        ast.literal_eval(row.elts[1])
                    except (ValueError, TypeError):
                        row.elts[1] = ast.Constant(ast.unparse(row.elts[1]))
                if len(row.elts) > 2:
                    row.elts[2] = ast.Constant(ast.unparse(row.elts[2]))

        def run_shard(step: bool) -> list[tuple[str, ...]]:
            env = {"good_camera_markers": [0, 1, 2]}
            env.update(BUILDER_LANE)
            calls = [0]
            orig_apk = BUILDER_LANE["synthetic_apk"]

            def stepped_apk(*args, **kwargs):
                calls[0] += 1
                stamp = (
                    (2026, 12, 22, 5, 0, 2, 1, 356, 0)
                    if (step and calls[0] > 38)
                    else (2026, 12, 22, 5, 0, 0, 1, 356, 0)
                )
                with mock.patch("zipfile.time.localtime", return_value=stamp):
                    return orig_apk(*args, **kwargs)

            env["synthetic_apk"] = stepped_apk
            exec("\n".join(ast.unparse(s) for s in stmts), env)
            return [tuple(case["labels"]) for case in env["rejections"].values()]

        baseline = run_shard(step=False)
        shards = []
        for shard_index in range(5):
            cases = run_shard(step=(shard_index == 0))
            shards.append([labels for idx, labels in enumerate(cases) if idx % 5 == shard_index])

        base_counts = collections.Counter(label for labels in baseline for label in labels)
        union_counts = collections.Counter(
            label for shard in shards for labels in shard for label in labels
        )
        self.assertEqual(base_counts - union_counts, collections.Counter(), "lost rejection labels")
        self.assertEqual(
            union_counts - base_counts, collections.Counter(), "duplicated rejection labels"
        )

    def test_the_first_shards_checks_are_chosen_and_listed_together(self) -> None:
        import ast
        import contextlib
        import io
        import sys

        source = (HERE / "test_builder_lane.py").read_text(encoding="utf-8")
        tree = ast.parse(source)
        fn = next(
            node
            for node in tree.body
            if getattr(node, "name", "") == "verify_target_files_fixtures"
        )
        guards = [
            node.test.args[0].value
            for node in ast.walk(fn)
            if isinstance(node, ast.If)
            and isinstance(node.test, ast.Call)
            and ast.unparse(node.test.func) == "first_only"
        ]
        self.assertEqual(
            sorted(guards),
            ["accepted-archives", "accepted-variants", "init-tokens", "resource-tables"],
        )
        guarded_text = "\n".join(
            ast.unparse(stmt)
            for node in fn.body
            if isinstance(node, ast.If) and ast.unparse(node.test).startswith("first_only(")
            for stmt in node.body
        )
        for token in ("init_commands", "manifest_component_class"):
            self.assertIn(token, guarded_text)
        self.assertNotIn("pinner_overlay_entry = tool.PINNER_OVERLAY", guarded_text)

        def listed(shard: tuple[int, int]) -> list[str]:
            path_before = list(sys.path)
            output = io.StringIO()
            try:
                with contextlib.redirect_stdout(output):
                    BUILDER_LANE["verify_target_files_fixtures"](VERIFIER, shard, list_only=True)
            finally:
                sys.path[:] = path_before
            return [
                line.partition(":")[2]
                for line in output.getvalue().splitlines()
                if line.startswith("first-shard:")
            ]

        self.assertEqual(listed((0, 1)), guards)
        self.assertEqual(listed((0, 5)), guards)
        for index in range(1, 5):
            self.assertEqual(listed((index, 5)), [], index)


if __name__ == "__main__":
    unittest.main()
