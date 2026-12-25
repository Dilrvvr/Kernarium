#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The Android CTS campaign without a guest: its tracked lists, the planner and
shards, tradefed's arguments, the resume of a campaign folder, the followup
jobs, the verdict, the device worker against a stand-in device, lease and
thermal command, and the aapt stand-in."""

from __future__ import annotations

import contextlib
import dataclasses
import gc
import io
import itertools
import json
import os
import pathlib
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest
import unittest.mock
import warnings
import zipfile
from xml.sax.saxutils import escape, quoteattr

ROOT = pathlib.Path(__file__).resolve().parents[3]
if "--source-root" in sys.argv:
    index = sys.argv.index("--source-root")
    ROOT = pathlib.Path(sys.argv[index + 1]).resolve()
    del sys.argv[index : index + 2]
# `--part K/N` runs the K-th of N shares of the tests (see load_tests).
PART: tuple[int, int] | None = None
if "--part" in sys.argv:
    index = sys.argv.index("--part")
    _number, _slash, _count = sys.argv[index + 1].partition("/")
    if not (_slash and _number.isdigit() and _count.isdigit() and 1 <= int(_number) <= int(_count)):
        raise SystemExit(f"--part takes K/N with 1 <= K <= N, not {sys.argv[index + 1]!r}")
    PART = (int(_number), int(_count))
    del sys.argv[index : index + 2]
ANDROID = ROOT / "tests/integration/android"
sys.path.insert(0, str(ANDROID / "cts"))
sys.path.insert(0, str(ANDROID))
# The fake automation host's trees, which the stand-in automation command prints.
sys.path.insert(0, str(ROOT / "tests/tooling/andarium"))

import aapt_badging  # noqa: E402
import cts_device  # noqa: E402
import cts_guest  # noqa: E402
import cts_list  # noqa: E402
import cts_plan  # noqa: E402
import cts_results  # noqa: E402
import cts_scene  # noqa: E402
import cts_tradefed  # noqa: E402
import cts_verdict  # noqa: E402
import fake_automation_host as hosts  # noqa: E402
import ios_device  # noqa: E402
import ios_device_reports  # noqa: E402
import run_android_cts_campaign as runner  # noqa: E402

# cts_device puts the device harness on the path.
import andarium  # noqa: E402

ARM64, ARM32 = "arm64-v8a", "armeabi-v7a"


def module(
    name,
    abi=ARM64,
    variant="-",
    group="native",
    minutes=1,
    where="mac",
    flags=(),
    filters=(),
    group_set="core",
    memory="",
    reason="",
):
    return cts_list.Module(
        name,
        abi,
        variant,
        group_set,
        group,
        minutes,
        where,
        tuple(flags),
        tuple(filters),
        memory,
        reason,
    )


def report(name, tests, abi=ARM64, done=True, total=None, messages=None):
    """One module as cts_results.parse_report returns it."""
    return {
        "module": name,
        "abi": abi,
        "done": done,
        "total": len(tests) if total is None else total,
        "runtime_ms": 1,
        "tests": dict(tests),
        "messages": messages
        or {test: "failed" for test, outcome in tests.items() if outcome == "F"},
    }


def ok(*modules, sigill=()):
    return {"status": "ok", "modules": list(modules), "sigill": list(sigill)}


def xml_module(name, tests, done=True, total=None, reason=None, abi=ARM64):
    """One <Module> as tradefed writes it, and whether it says done. A test is
    (class#method, result) with, for a failure, its message and stack trace."""
    cases = {}
    for test, result, *failure in tests:
        case, _, method = test.partition("#")
        inside = ""
        if failure:
            message, trace = (failure * 2)[:2]
            inside = f"<Failure message={quoteattr(message)}><StackTrace>{escape(trace)}</StackTrace></Failure>"
        cases.setdefault(case, []).append(
            f'<Test result="{result}" name="{method}">{inside}</Test>'
        )
    body = "".join(
        f'<TestCase name="{case}">{"".join(found)}</TestCase>' for case, found in cases.items()
    )
    why = "" if reason is None else f"<Reason message={quoteattr(reason)}/>"
    count = len(tests) if total is None else total
    return (
        f'<Module name="{name}" abi="{abi}" runtime="1" done="{str(done).lower()}" '
        f'total_tests="{count}">{why}{body}</Module>',
        done,
    )


def xml_report(*modules, total=None):
    done = sum(finished for _, finished in modules)
    summary = (
        f'<Summary pass="0" failed="0" modules_done="{done}" '
        f'modules_total="{len(modules) if total is None else total}"/>'
    )
    body = "".join(text for text, _ in modules)
    return f'<?xml version="1.0"?><Result>{summary}{body}</Result>'


def parsed(xml):
    with tempfile.TemporaryDirectory() as directory:
        path = pathlib.Path(directory) / "test_result.xml"
        path.write_text(xml)
        return cts_results.parse_report(path)


# What tradefed says of the test that ended the instrumentation's process.
ENDED = (
    "Test failed to run to completion. Reason: 'Instrumentation run failed due to "
    "'Process crashed.''. Check device logcat for details"
)


def verdict(modules, jobs, records, known=None, platform="macos"):
    return cts_verdict.evaluate(modules, [(platform, jobs, records)], known or {})


def settle(modules, outcomes, known=None, aot=True):
    """Runs a campaign to its end: `outcomes` maps a tradefed module name to the
    outcome each job kind (and solo round) sees per test."""
    jobs = cts_plan.plan_main(modules, aot)
    records = {}
    while True:
        waiting = [job for job in jobs if job["id"] not in records and job["where"] == "mac"]
        if not waiting:
            return jobs, records
        for job in waiting:
            stage = job["kind"] if job["kind"] != "solo" else f"solo{job['round']}"
            found = []
            for unit in job["units"]:
                for name, stages in outcomes.items():
                    if cts_plan.base_name(name) != unit["module"]:
                        continue
                    tests = {
                        test: by_stage.get(stage, by_stage.get("main", "P"))
                        for test, by_stage in stages.items()
                        if "tests" not in job or [job["abi"], name, test] in job["tests"]
                    }
                    if tests:
                        found.append(report(name, tests, abi=job["abi"]))
            records[job["id"]] = ok(*found)
        jobs += cts_plan.followups(jobs, records, known or {})


class TrackedLists(unittest.TestCase):
    def test_modules_load_in_run_order_with_their_place(self):
        suite = cts_list.load_modules()
        release = cts_list.select(suite.modules, "release")
        groups = list(dict.fromkeys(m.group for m in release))
        self.assertEqual(groups[:2], ["vulkan", "graphics"])
        self.assertTrue(all(m.where == "mac" for m in release if m.group != "camera"))
        self.assertTrue(all(m.where == "device:camera" for m in release if m.group == "camera"))
        self.assertRegex(suite.tradefed_sha256, r"^[0-9a-f]{64}$")
        keys = {(m.abi, m.name) for m in suite.modules}
        self.assertTrue({(ARM32, "CtsBionicTestCases"), (ARM64, "CtsBionicTestCases")} <= keys)

    def test_a_release_runs_core_then_extended_and_unverified_gates_nothing(self):
        suite = cts_list.load_modules()
        release = cts_list.select(suite.modules, "release")
        order = [m.set for m in release]
        self.assertEqual(order, sorted(order, key=cts_list.RELEASE_SETS.index))
        self.assertEqual(set(order), set(cts_list.RELEASE_SETS))
        unverified = cts_list.select(suite.modules, "unverified")
        self.assertTrue(unverified)
        self.assertCountEqual(
            [m.key for m in cts_list.select(suite.modules, "all")],
            [m.key for m in (*release, *unverified)],
        )
        # A module whose tests restart the guest is never batched with another.
        self.assertTrue(all(m.own_guest for m in suite.modules if "reboot" in m.flags))

    def test_every_known_failure_names_a_listed_module_and_a_reason(self):
        suite = cts_list.load_modules()
        listed = {(m.abi, m.name) for m in suite.modules}
        known = cts_list.load_known()
        self.assertTrue(known)
        for (abi, name, _), reason in known.items():
            self.assertIn((abi, cts_plan.base_name(name)), listed)
            self.assertTrue(reason.strip())

    def test_malformed_rows_are_refused(self):
        header = "# suite: S\n# build: 1\n# tradefed-sha256: " + "0" * 64 + "\n"
        good = ["M", ARM64, "-", "core", "g", "1", "mac", "-", "-"]
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "modules.tsv"
            path.write_text(header + "\t".join(good) + "\n")
            self.assertEqual(len(cts_list.load_modules(path).modules), 1)
            for column, value in (
                (1, "x86"),
                (3, "all"),
                (5, "0"),
                (6, "device:radio"),
                (7, "camera,camera-blocked"),
                (7, "typo"),
                (8, "a;;b"),
            ):
                bad = list(good)
                bad[column] = value
                path.write_text(header + "\t".join(bad) + "\n")
                with self.assertRaises(cts_list.ListError, msg=value):
                    cts_list.load_modules(path)
            path.write_text(header + ("\t".join(good) + "\n") * 2)
            with self.assertRaises(cts_list.ListError):
                cts_list.load_modules(path)
            # A row's own memory is a size and why, on a Mac row only.
            path.write_text(header + "\t".join([*good, "8G it needs it"]) + "\n")
            found = cts_list.load_modules(path).modules[0]
            self.assertEqual((found.memory, found.memory_reason), ("8G", "it needs it"))
            device = [*good[:6], "device:camera", "camera", "-"]
            for row in (
                [*good, "8G"],
                [*good, "8G "],
                [*good, "8192M why"],
                [*good, "why 8G"],
                [*good, "8G why", "-"],
                [*device, "8G why"],
            ):
                path.write_text(header + "\t".join(row) + "\n")
                with self.assertRaises(cts_list.ListError, msg=row[6:]):
                    cts_list.load_modules(path)
            known = pathlib.Path(directory) / "known.tsv"
            for line in (
                "a\tM\tc#t\tr",
                f"{ARM64}\tM\tno-hash\tr",
                f"{ARM64}\tM\tc#t\t",
                f"{ARM64}\tM\tc#t\tr\n{ARM64}\tM\tc#t\tr",
            ):
                known.write_text(line + "\n")
                with self.assertRaises(cts_list.ListError, msg=line):
                    cts_list.load_known(known)


class Planner(unittest.TestCase):
    def setUp(self):
        self.suite = cts_list.load_modules()
        self.release = cts_list.select(self.suite.modules, "release")

    def test_every_row_is_in_exactly_one_job_of_its_own_kind(self):
        jobs = cts_plan.plan_main(self.release, True)
        planned = [unit["key"] for job in jobs for unit in job["units"]]
        self.assertCountEqual(planned, [m.key for m in self.release])
        rows = {m.key: m for m in self.release}
        for job in jobs:
            members = [rows[unit["key"]] for unit in job["units"]]
            self.assertEqual({(m.abi, m.where, m.group) for m in members}.__len__(), 1, job["id"])
            if len(members) > 1:
                self.assertFalse(
                    any(m.filters or m.own_guest or m.camera != "none" for m in members)
                )
        self.assertEqual(jobs[0]["units"][0]["module"], "CtsDeqpTestCases")

    def test_shards_partition_the_set_and_are_balanced(self):
        for count in (2, 3):
            shares = [cts_plan.shard(self.release, n, count) for n in range(1, count + 1)]
            self.assertCountEqual(
                [m.key for share in shares for m in share], [m.key for m in self.release]
            )
            loads = [sum(m.minutes for m in share) for share in shares]
            self.assertLessEqual(max(loads) - min(loads), max(m.minutes for m in self.release))
            for share in shares:
                self.assertEqual(list(share), [m for m in self.release if m in share])
        with self.assertRaises(ValueError):
            cts_plan.shard(self.release, 3, 2)

    def test_a_row_s_own_memory_stays_with_every_job_of_it(self):
        big = module("B", memory="8G", reason="it needs it")
        jobs = cts_plan.plan_main((module("A"), big, module("C")), True)
        # The others share a guest; the row with its own memory does not.
        self.assertEqual(
            [([u["module"] for u in j["units"]], j.get("memory")) for j in jobs],
            [(["A", "C"], None), (["B"], "8G")],
        )
        stopped = xml_module("B", [("c#a", "fail", "wrong"), ("c#b", "SKIPPED")], done=False)
        records = {jobs[0]["id"]: ok(), jobs[1]["id"]: ok(*parsed(xml_report(stopped)))}
        follow = cts_plan.followups(jobs, records, {})
        self.assertEqual({j["kind"] for j in follow}, {"continuation"})
        jobs += follow
        records[follow[0]["id"]] = ok(*parsed(xml_report(xml_module("B", [("c#b", "pass")]))))
        alone = cts_plan.followups(jobs, records, {})
        later = list(alone)
        for _ in range(cts_plan.ROUNDS):
            jobs += alone
            records.update({j["id"]: ok(report("B", {"c#a": "F"})) for j in alone})
            alone = cts_plan.followups(jobs, records, {})
            later += alone
        self.assertEqual([j["kind"] for j in later], ["solo", "solo", "diagnose"])
        self.assertEqual({j["memory"] for j in follow + later}, {"8G"})


class Estimate(unittest.TestCase):
    def test_guests_take_jobs_in_list_order(self):
        jobs = [{"minutes": m, "own_guest": False} for m in (10, 10, 50)]
        boot = runner.BOOT_MINUTES
        self.assertEqual(runner.wall_minutes(jobs, 1), 70 + boot)
        # The long job starts only when a guest is free: 10 + 50.
        self.assertEqual(runner.wall_minutes(jobs, 2), 60 + boot)
        self.assertEqual(runner.wall_minutes(jobs[::-1], 2), 50 + boot)


class Ports(unittest.TestCase):
    def test_a_guest_passes_over_a_pair_another_process_holds(self):
        with unittest.mock.patch.dict(os.environ):
            os.environ.pop("GUEST_SLOT_PORT_BASE", None)
            while True:
                taken = socket.create_server(("127.0.0.1", 0))
                port = taken.getsockname()[1]
                if port < 65000:
                    break
                taken.close()
            with taken:
                adb, vnc = cts_guest.session_ports(0, port, 4)
        self.assertEqual(vnc, adb + 1)
        self.assertGreater(adb, port)
        self.assertEqual((adb - port) % 4, 0)


class Tradefed(unittest.TestCase):
    def job(self, modules, **changes):
        return {**cts_plan.plan_main(modules, True)[0], **changes}

    def test_several_modules_never_use_several_module_options(self):
        options = cts_tradefed.selection(self.job([module("A"), module("B")]))
        self.assertEqual(options, ["--include-filter", "A", "--include-filter", "B"])
        self.assertEqual(cts_tradefed.selection(self.job([module("A")])), ["--module", "A"])

    def test_filters_go_where_the_module_reads_them(self):
        deqp = module("CtsDeqpTestCases", filters=("dEQP-VK.a.*", "dEQP-VK.b.*"))
        self.assertEqual(
            cts_tradefed.selection(self.job([deqp])),
            [
                "--module",
                "CtsDeqpTestCases",
                "--module-arg",
                "CtsDeqpTestCases:include-filter:dEQP-VK.a.*",
                "--module-arg",
                "CtsDeqpTestCases:include-filter:dEQP-VK.b.*",
            ],
        )
        plain = module("CtsNetTestCases", filters=("x.Y",))
        self.assertEqual(
            cts_tradefed.selection(self.job([plain])), ["--include-filter", "CtsNetTestCases x.Y"]
        )

    def test_a_rerun_names_the_tradefed_module_and_the_test(self):
        solo = self.job([module("CtsOsTestCases")], tests=[[ARM64, "CtsOsTestCases[p]", "c.C#t"]])
        self.assertEqual(
            cts_tradefed.selection(solo), ["--include-filter", "CtsOsTestCases[p] c.C#t"]
        )
        deqp = self.job(
            [module("CtsDeqpTestCases", filters=("dEQP-VK.a.*",))],
            tests=[[ARM64, "CtsDeqpTestCases", "dEQP-VK.a.b#c"]],
        )
        self.assertIn("CtsDeqpTestCases:include-filter:dEQP-VK.a.b.c", cts_tradefed.selection(deqp))

    def test_a_leading_exclamation_mark_excludes_an_item(self):
        rest = module("CtsSecurityHostTestCases", filters=("!a.B", "!a.C"))
        self.assertEqual(
            cts_tradefed.selection(self.job([rest])),
            [
                "--module",
                "CtsSecurityHostTestCases",
                "--exclude-filter",
                "CtsSecurityHostTestCases a.B",
                "--exclude-filter",
                "CtsSecurityHostTestCases a.C",
            ],
        )
        # A rerun names its tests, so there is nothing to leave out.
        solo = self.job([rest], tests=[[ARM64, "CtsSecurityHostTestCases", "c.C#t"]])
        self.assertNotIn("--exclude-filter", cts_tradefed.selection(solo))

    def test_only_a_module_that_restarts_the_guest_may_reboot_it(self):
        still = cts_tradefed.arguments(self.job([module("A")]), "127.0.0.1:1", None)
        self.assertIn("--disable-reboot", still)
        restarting = self.job([module("B", flags=("own-guest", "reboot"))])
        self.assertNotIn(
            "--disable-reboot", cts_tradefed.arguments(restarting, "127.0.0.1:1", None)
        )

    def test_media_and_server_configuration(self):
        media = self.job([module("M", flags=("media=Name-1", "no-server-config"))])
        arguments = cts_tradefed.arguments(media, "127.0.0.1:1", pathlib.Path("/media"))
        self.assertIn("M:local-media-path:/media/Name-1", arguments)
        self.assertIn("M:has-server-side-config:false", arguments)
        with self.assertRaises(ValueError):
            cts_tradefed.arguments(media, "127.0.0.1:1", None)

    def test_the_private_adb_refuses_kill_server(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            shim = cts_tradefed.install_tools(root, "/bin/echo")
            refused = subprocess.run(
                [shim / "adb", "kill-server"], capture_output=True, text=True, timeout=30
            )
            self.assertEqual(refused.returncode, 1)
            passed = subprocess.run(
                [shim / "adb", "devices"], capture_output=True, text=True, timeout=30
            )
            self.assertEqual(passed.stdout.strip(), "devices")


# What tools/cts-tradefed runs to put the testcase jars on the class path.
JAR_FIND = "find ${CTS_ROOT}/android-cts/testcases -name '*.jar'"


def jar_find():
    """The expression from the script of the package named by
    UML_ANDROID_CTS_DIRECTORY, else the pinned copy."""
    package = os.environ.get("UML_ANDROID_CTS_DIRECTORY")
    if not package or not (script := pathlib.Path(package, "tools/cts-tradefed")).is_file():
        return JAR_FIND
    (found,) = re.findall(r"^for j in \$\((find .*)\); do$", script.read_text(), re.M)
    return found


class Testcases(unittest.TestCase):
    """The campaign's testcases as the package's script and tradefed read them."""

    JARS = ("A/A.jar", "B/x/y/helper.jar", "B/B.jar", "top.jar")
    OTHERS = (
        "A/A.config",
        "A/arm64/A.apk",
        "B/x/data",
        "C/arm64/C.apk",
        "C/C.config",
        "cts.dynamic",
    )

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name).resolve()
        self.package = self.root / "package"
        for name in (*self.JARS, *self.OTHERS):
            path = self.package / "testcases" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(name)

    def found(self, suite):
        listing = subprocess.run(
            ["/bin/bash", "-c", jar_find()],
            env={"CTS_ROOT": str(suite), "PATH": "/usr/bin:/bin"},
            capture_output=True,
            text=True,
            check=True,
            timeout=30,
        ).stdout.split()
        testcases = suite / "android-cts/testcases"
        return sorted(str(pathlib.Path(path).relative_to(testcases)) for path in listing)

    def linked_suite(self):
        """The suite root of one guest's environment."""
        environment = cts_tradefed.environment(
            self.root / "run", "w1", self.root / "shim", self.package, self.root
        )
        return pathlib.Path(environment["CTS_ROOT"])

    def files(self, directory):
        """Every file below a directory, links followed, as tradefed looks."""
        return {
            str((pathlib.Path(parent) / name).relative_to(directory)): pathlib.Path(parent) / name
            for parent, _, names in os.walk(directory, followlinks=True)
            for name in names
        }

    def test_the_script_finds_every_testcase_jar(self):
        suite = self.linked_suite()
        self.assertEqual(self.found(suite), sorted(self.JARS))
        files = self.files(suite / "android-cts/testcases")
        self.assertEqual(sorted(files), sorted((*self.JARS, *self.OTHERS)))
        for name, path in files.items():
            self.assertEqual(path.resolve(), self.package / "testcases" / name, "not a link")
        # A module without a jar is one link: its directory stays the package's.
        self.assertTrue((suite / "android-cts/testcases/C").is_symlink())
        # A linked testcases directory, which `find` does not enter.
        linked = self.root / "linked"
        (linked / "android-cts").mkdir(parents=True)
        (linked / "android-cts/testcases").symlink_to(self.package / "testcases")
        self.assertEqual(self.found(linked), [])

    def test_a_resumed_folder_is_linked_again_and_the_package_is_kept(self):
        suite = self.root / "run/tradefed/w1/cts-root/android-cts"
        suite.mkdir(parents=True)
        (suite / "testcases").symlink_to(self.package / "testcases")
        for _ in range(2):
            self.assertEqual(self.linked_suite(), suite.parent)
            self.assertEqual(self.found(suite.parent), sorted(self.JARS))
        self.assertEqual(
            sorted(self.files(self.package / "testcases")), sorted((*self.JARS, *self.OTHERS))
        )


class Results(unittest.TestCase):
    def test_a_report_is_read_with_its_outcomes(self):
        xml = (
            '<?xml version="1.0"?><Result><Module name="M" abi="arm64-v8a" done="false" total_tests="4" runtime="7">'
            '<TestCase name="c.C"><Test result="pass" name="a"/><Test result="fail" name="b">'
            '<Failure message="line one&#10;two"/></Test><Test result="SKIPPED" name="d"/>'
            '<Test result="ASSUMPTION_FAILURE" name="e"/></TestCase></Module></Result>'
        )
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "test_result.xml"
            path.write_text(xml)
            found = cts_results.parse_report(path)
        self.assertEqual(
            found[0]["tests"], {"c.C#a": "P", "c.C#b": "F", "c.C#d": "N", "c.C#e": "A"}
        )
        self.assertEqual(found[0]["messages"], {"c.C#b": "line one two"})
        self.assertFalse(found[0]["done"])
        self.assertEqual(cts_results.not_run(found[0]), ["c.C#d"])

    def test_a_test_reported_twice_that_failed_once_has_failed(self):
        xml = xml_report(xml_module("M", [("c#a", "fail", "x", ""), ("c#a", "pass")], total=1))
        self.assertEqual(parsed(xml)[0]["tests"], {"c#a": "F"})

    def test_illegal_instruction_signatures(self):
        for line in (
            "Fatal signal 4 (SIGILL), code 1",
            "traps: undefined instruction",
            "signal 4 (ILL_ILLOPC)",
        ):
            self.assertTrue(cts_results.illegal_instructions(line), line)
        for line in ("adb: error: closed", "signal 41 (x)", "Fatal signal 11 (SIGSEGV)"):
            self.assertFalse(cts_results.illegal_instructions(line), line)
        for line in ("died of sigill", "ILLEGAL INSTRUCTION", "code ill_illopc"):
            self.assertTrue(cts_results.illegal_instructions(line), line)
        # A test's name is no signature.
        for line in ("c.SigIllHandlerTest#testSigIll passed", "testsigillreturns"):
            self.assertFalse(cts_results.illegal_instructions(line), line)

    def test_a_failure_is_searched_past_what_the_report_shows(self):
        filler = "frame " * 200
        for failure in (
            (filler + "Illegal instruction",),
            ("shell command failed", filler + "Illegal instruction"),
        ):
            found = parsed(xml_report(xml_module("M", [("c#a", "fail", *failure)])))[0]
            self.assertTrue(found["sigill"], failure[0][:20])
        crashed = xml_module("M", [], done=False, reason="Fatal signal 4 (SIGILL)")
        self.assertTrue(parsed(xml_report(crashed))[0]["sigill"])

    def test_a_report_is_closed_after_it_is_read(self):
        with warnings.catch_warnings(record=True) as raised:
            warnings.simplefilter("always")
            parsed(xml_report(xml_module("M", [("c#a", "pass")])))
            gc.collect()
        self.assertEqual([str(w.message) for w in raised], [])


class Unfinished(unittest.TestCase):
    modules = (module("M"),)

    def main(self, xml):
        jobs = cts_plan.plan_main(self.modules, True)
        records = {jobs[0]["id"]: ok(*parsed(xml))}
        return jobs, records, cts_plan.followups(jobs, records, {})

    def test_a_module_not_reported_done_does_not_pass_on_its_results_alone(self):
        crashed = "Instrumentation run failed due to 'Process crashed.'"
        tests = [("c#a", "pass"), ("c#b", "pass")]
        xml = xml_report(xml_module("M", tests, done=False, reason=crashed))
        jobs, records, follow = self.main(xml)
        self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "INCOMPLETE")
        # What the job ran runs once more.
        self.assertEqual([j["kind"] for j in follow], ["continuation"])
        jobs += follow
        records[follow[0]["id"]] = ok(*parsed(xml))
        self.assertEqual(cts_plan.followups(jobs, records, {}), [])
        result = verdict(self.modules, jobs, records)
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertIn("Process crashed", cts_verdict.render({**result, "inputs": {}}))
        records[follow[0]["id"]] = ok(*parsed(xml_report(xml_module("M", tests))))
        self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "PASS")

    def test_a_parameter_variant_without_tests_does_not_hold_the_row_open(self):
        for empty, full in (("M", "M[instant]"), ("M[instant]", "M")):
            xml = xml_report(xml_module(empty, []), xml_module(full, [("c#a", "pass")]))
            jobs, records, follow = self.main(xml)
            self.assertEqual(follow, [])
            self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "PASS", empty)

    def test_a_row_that_reports_no_test_does_not_pass(self):
        for done, names in ((True, ("M",)), (True, ("M", "M[instant]")), (False, ("M",))):
            xml = xml_report(*(xml_module(name, [], done=done) for name in names))
            jobs, records, _ = self.main(xml)
            self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "INCOMPLETE", names)

    def test_a_variant_not_reported_done_holds_the_row_open_though_it_has_no_tests(self):
        xml = xml_report(
            xml_module("M", [("c#a", "pass")]), xml_module("M[instant]", [], done=False)
        )
        jobs, records, follow = self.main(xml)
        # The row's own flag: a follow-up due keeps the verdict from passing
        # whatever the row says of itself.
        self.assertFalse(verdict(self.modules, jobs, records)["modules"][0]["complete"])
        # Once more, with the same report: nothing is due, and the row alone
        # holds the verdict.
        jobs += follow
        records[follow[0]["id"]] = ok(*parsed(xml))
        self.assertEqual(cts_plan.followups(jobs, records, {}), [])
        result = verdict(self.modules, jobs, records)
        self.assertFalse(result["modules"][0]["complete"])
        self.assertEqual(
            (result["verdict"], result["reasons"]),
            ("INCOMPLETE", ["1 module row(s) not finished"]),
        )

    def test_a_summary_that_counts_a_module_the_report_lacks_finishes_none(self):
        one = xml_module("M", [("c#a", "pass")])
        self.assertTrue(parsed(xml_report(one))[0]["done"])
        self.assertFalse(parsed(xml_report(one, total=2))[0]["done"])

    def test_the_test_that_ended_the_process_is_not_run_again(self):
        for tests, left in (
            (
                [
                    ("c#t1", "pass"),
                    ("c#t2", "fail", ENDED),
                    ("c#t3", "SKIPPED"),
                    ("c#t4", "SKIPPED"),
                ],
                ["c#t3", "c#t4"],
            ),
            ([("c#t1", "fail", ENDED), ("c#t2", "SKIPPED"), ("c#t3", "SKIPPED")], ["c#t2", "c#t3"]),
        ):
            jobs, records, follow = self.main(xml_report(xml_module("M", tests, done=False)))
            self.assertEqual([j["units"][0]["filters"] for j in follow], [left])
            # With the rest run, only the crasher runs alone.
            jobs += follow
            rest = xml_module("M", [(name, "pass") for name in left])
            records[follow[0]["id"]] = ok(*parsed(xml_report(rest)))
            alone = cts_plan.followups(jobs, records, {})
            crasher = next(name for name, result, *_ in tests if result == "fail")
            self.assertEqual([j["tests"] for j in alone], [[[ARM64, "M", crasher]]])


class Alone(unittest.TestCase):
    modules = (module("M"),)

    def test_a_test_skipped_when_run_alone_is_not_cleared(self):
        for result in ("ASSUMPTION_FAILURE", "IGNORED"):
            jobs = cts_plan.plan_main(self.modules, True)
            failed = xml_module("M", [("c#a", "fail", "wrong")])
            records = {jobs[0]["id"]: ok(*parsed(xml_report(failed)))}
            jobs += cts_plan.followups(jobs, records, {})
            skipped = parsed(xml_report(xml_module("M", [("c#a", result)])))
            records[jobs[1]["id"]] = ok(*skipped)
            # The job did run what it was asked for.
            self.assertTrue(cts_plan.covered(jobs[1], skipped))
            self.assertEqual(cts_plan.followups(jobs, records, {}), [])
            found = verdict(self.modules, jobs, records)
            self.assertEqual(found["verdict"], "INCOMPLETE", result)
            self.assertEqual(found["flaky"], [])
            self.assertEqual([i["test"] for i in found["pending"]], ["c#a"])


class Rows(unittest.TestCase):
    """Two rows of one module, each a configuration of its own."""

    two = (
        module("M", variant="wifi", filters=("a",)),
        module("M", variant="whole", filters=("b",)),
    )

    def run_all(self, modules, outcome):
        """Runs every job; `outcome(job)` is the tests it reports."""
        jobs, records = cts_plan.plan_main(modules, True), {}
        while waiting := [j for j in jobs if j["id"] not in records]:
            for job in waiting:
                records[job["id"]] = ok(report("M", outcome(job)))
            jobs += cts_plan.followups(jobs, records, {})
        return jobs, records

    def test_each_row_reruns_and_is_judged_by_itself(self):
        def outcome(job):
            alone = job["kind"] != "main"
            return {"c#t": "P" if alone and job["units"][0]["key"].endswith("wifi") else "F"}

        jobs, records = self.run_all(self.two, outcome)
        result = verdict(self.two, jobs, records)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual(len(result["confirmed"]), 1)
        self.assertEqual(len(result["flaky"]), 1)

    def test_a_known_failure_that_one_row_holds_was_seen(self):
        known = {(ARM64, "M", "c#only"): "why"}

        def outcome(job):
            wifi = job["units"][0]["key"].endswith("wifi")
            return {"c#x": "P"} if wifi else {"c#only": "F"}

        jobs, records = self.run_all(self.two, outcome)
        result = verdict(self.two, jobs, records, known)
        self.assertEqual(result["known_not_seen"], [])
        self.assertEqual([i["test"] for i in result["known_still_failing"]], ["c#only"])
        gone = {(ARM64, "M", "c#gone"): "why"}
        self.assertEqual(
            [i["test"] for i in verdict(self.two, jobs, records, gone)["known_not_seen"]],
            ["c#gone"],
        )

    def test_a_failure_or_an_illegal_instruction_marks_its_own_place(self):
        modules = (
            module("M", variant="whole"),
            module("M", variant="camera", where="device:camera", flags=("camera",)),
        )
        jobs, records = self.run_all(
            modules, lambda job: {"c#t": "F" if job["where"] == "mac" else "P"}
        )
        folders = [("macos", jobs, records), ("ios-device", jobs, records)]
        found = cts_verdict.evaluate(modules, folders, {})
        self.assertEqual(found["by_place"], {"mac": "FAIL", "device:camera": "PASS"})
        jobs, records = self.run_all(modules, lambda job: {"c#t": "P"})
        records[jobs[0]["id"]]["sigill"] = ["signal 4 (SIGILL)"]
        folders = [("macos", jobs, records), ("ios-device", jobs, records)]
        found = cts_verdict.evaluate(modules, folders, {})
        self.assertEqual(found["by_place"], {"mac": "FAIL", "device:camera": "PASS"})

    def test_a_row_with_a_job_that_ended_in_an_error_is_incomplete(self):
        modules = (module("M"),)
        good = settle(modules, {"M": {"c#a": {}}})
        lost = {good[0][0]["id"]: {"status": "guest-lost", "modules": [], "sigill": []}}
        found = cts_verdict.evaluate(modules, [("macos", good[0], lost), ("macos", *good)], {})
        self.assertEqual(found["verdict"], "INCOMPLETE")

    def test_a_row_s_own_memory_is_kept_whichever_share_ran_it(self):
        rows = (module("A", memory="8G", reason="why"), module("B"))
        folders = [("macos", cts_plan.plan_main((row,), True), {}) for row in rows]
        result = cts_verdict.evaluate(rows, folders, {})
        self.assertEqual([row["memory"] for row in result["modules"]], ["8G", ""])

    def test_a_row_two_folders_ran_is_refused(self):
        modules = (module("M"), module("Cam", where="device:camera", flags=("camera",)))
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)

            def folder(name, platform, rows):
                jobs, records = settle(modules, {"M": {"c#a": {}}})
                identity = {key: "x" for key in runner.SAME_VERDICT}
                identity.update(
                    platform=platform,
                    aot=True,
                    modules=rows,
                    suite="S",
                    emulator_sha256="e",
                    cpus=1,
                    memory="1G",
                )
                runner.write_json(
                    root / name / "campaign.json",
                    {"schema": runner.SCHEMA, "identity": identity, "jobs": jobs},
                )
                for job_id, record in records.items():
                    runner.write_json(
                        root / name / "results" / f"{job_id}.json",
                        {"attempts": [record], "final": record},
                    )
                return root / name

            def merge(*folders):
                options = types.SimpleNamespace(
                    merge=list(folders),
                    set="release",
                    module=[],
                    place=None,
                    output=root / "merged",
                )
                with contextlib.redirect_stdout(io.StringIO()):
                    return runner.merge(options, types.SimpleNamespace(modules=modules), {})

            both = [m.key for m in modules]
            first, second = folder("a", "macos", both), folder("b", "macos", both)
            with self.assertRaises(runner.CampaignError):
                merge(first, second)
            # The device rows a Mac's folder names are not ones it ran.
            device = folder("c", "ios-device", [modules[1].key])
            merge(first, device)


class Followups(unittest.TestCase):
    modules = (module("M"),)

    def test_a_campaign_without_the_component_reruns_without_it(self):
        jobs, _ = settle(self.modules, {"M": {"c#a": {"main": "F"}}}, aot=False)
        self.assertEqual([(j["kind"], j["aot"]) for j in jobs[1:]], [("solo", False)] * 2)

    def test_a_failure_runs_alone_twice_and_then_without_the_component(self):
        jobs, records = settle(self.modules, {"M": {"c#a": {"main": "F"}, "c#b": {"main": "P"}}})
        self.assertEqual(
            [(j["kind"], j["round"] if j["kind"] == "solo" else None, j["aot"]) for j in jobs[1:]],
            [("solo", 1, True), ("solo", 2, True), ("diagnose", None, False)],
        )
        self.assertEqual(cts_plan.followups(jobs, records, {}), [])
        result = verdict(self.modules, jobs, records)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual(
            [(i["test"], i["state"], i["without_aot"]) for i in result["confirmed"]],
            [("c#a", "confirmed", "fail")],
        )

    def test_a_test_that_passes_alone_is_not_a_failure(self):
        for stage in ("solo1", "solo2"):
            jobs, records = settle(self.modules, {"M": {"c#a": {"main": "F", stage: "P"}}})
            result = verdict(self.modules, jobs, records)
            self.assertEqual(result["verdict"], "PASS", stage)
            self.assertEqual([i["test"] for i in result["flaky"]], ["c#a"])
            self.assertFalse(any(j["kind"] == "diagnose" for j in jobs))
        self.assertEqual(len([j for j in jobs if j["kind"] == "solo"]), 2)

    def test_a_module_that_did_not_finish_is_continued_before_its_failures_run_alone(self):
        jobs = cts_plan.plan_main(self.modules, True)
        records = {jobs[0]["id"]: ok(report("M", {"c#a": "F", "d#b": "N"}, done=False))}
        follow = cts_plan.followups(jobs, records, {})
        self.assertEqual([j["kind"] for j in follow], ["continuation"])
        self.assertEqual(follow[0]["units"][0]["filters"], ["d"])
        jobs += follow
        self.assertEqual(cts_plan.followups(jobs, records, {}), [])
        self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "INCOMPLETE")
        records[follow[0]["id"]] = ok(report("M", {"d#b": "P"}))
        more = cts_plan.followups(jobs, records, {})
        self.assertEqual([(j["kind"], j["tests"]) for j in more], [("solo", [[ARM64, "M", "c#a"]])])

    def test_a_continuation_keeps_the_exclusions(self):
        modules = (module("M", filters=("!x.Y",)),)
        jobs = cts_plan.plan_main(modules, True)
        partial = report("M", {"c#a": "P", "d#b": "N", "x.Y#c": "N"}, done=False)
        follow = cts_plan.followups(jobs, {jobs[0]["id"]: ok(partial)}, {})
        self.assertEqual(follow[0]["units"][0]["filters"], ["d", "!x.Y"])
        # With only excluded items left there is nothing to continue.
        left = report("M", {"c#a": "P", "x.Y#c": "N"}, done=False)
        self.assertEqual(cts_plan.followups(jobs, {jobs[0]["id"]: ok(left)}, {}), [])

    def test_a_continuation_names_the_tests_left_of_a_class_that_ran_in_part(self):
        jobs = cts_plan.plan_main(self.modules, True)
        first = {"c#a": "P", "c#b": "F", "c#c": "N", "c#d": "N", "e#f": "N"}
        records = {jobs[0]["id"]: ok(report("M", first, done=False))}
        follow = cts_plan.followups(jobs, records, {})
        # The test that ran last is not run again ahead of the others.
        self.assertCountEqual(follow[0]["units"][0]["filters"], ["e", "c#c", "c#d"])
        jobs += follow
        records[follow[0]["id"]] = ok(report("M", {"c#c": "F", "c#d": "N", "e#f": "P"}, done=False))
        again = cts_plan.followups(jobs, records, {})
        self.assertEqual([j["units"][0]["filters"] for j in again], [["c#d"]])

    def test_a_cut_continuation_does_not_widen_to_the_whole_class(self):
        jobs = cts_plan.plan_main(self.modules, True)
        # The main job leaves two tests of class c and all of class d.
        first = {"c#a": "P", "c#b": "P", "c#c": "N", "c#d": "N", "d#e": "N", "d#f": "N"}
        records = {jobs[0]["id"]: ok(report("M", first, done=False))}
        jobs += cts_plan.followups(jobs, records, {})
        self.assertCountEqual(jobs[1]["units"][0]["filters"], ["d", "c#c", "c#d"])
        # Cut short inside class d, its report lists only what it was asked for.
        second = {"c#c": "N", "c#d": "N", "d#e": "P", "d#f": "N"}
        records[jobs[1]["id"]] = ok(report("M", second, done=False))
        again = cts_plan.followups(jobs, records, {})
        self.assertCountEqual(again[0]["units"][0]["filters"], ["c#c", "c#d", "d#f"])

    def test_a_row_of_single_tests_is_not_widened_to_their_class(self):
        modules = (module("M", filters=("c#a", "c#b")),)
        jobs = cts_plan.plan_main(modules, True)
        partial = report("M", {"c#a": "N", "c#b": "N"}, done=False)
        follow = cts_plan.followups(jobs, {jobs[0]["id"]: ok(partial)}, {})
        self.assertCountEqual(follow[0]["units"][0]["filters"], ["c#a", "c#b"])

    def test_a_class_is_named_whole_only_when_it_was_asked_for_whole(self):
        found = report("M", {"x.c#a": "N"}, done=False)
        for asked, named in (
            ((), ["x.c"]),
            (("x.c",), ["x.c"]),
            (("x",), ["x.c"]),
            (("x.c#a",), ["x.c#a"]),
            (("x.cc",), ["x.c#a"]),
        ):
            with self.subTest(asked=asked):
                self.assertEqual(cts_plan.unrun_filters(found, ["x.c#a"], False, asked), named)
        for asked, named in (("x.*", "x.c.*"), ("x.c.*", "x.c.*"), ("x.c.a", "x.c.a")):
            with self.subTest(deqp=asked):
                self.assertEqual(cts_plan.unrun_filters(found, ["x.c#a"], True, (asked,)), [named])

    def test_a_continuation_that_ran_nothing_new_is_the_last(self):
        jobs = cts_plan.plan_main(self.modules, True)
        records = {}
        for _ in range(cts_plan.CONTINUATIONS + 2):
            for job in jobs:
                records.setdefault(job["id"], ok(report("M", {"c#a": "N"}, done=False)))
            jobs += cts_plan.followups(jobs, records, {})
        self.assertEqual(len(jobs), 2)
        self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "INCOMPLETE")

    def test_continuations_that_progress_end_at_the_limit(self):
        jobs = cts_plan.plan_main(self.modules, True)
        records = {}
        count = 2 * cts_plan.CONTINUATIONS
        for _ in range(count):
            for job in jobs:
                ran = len(records)
                records.setdefault(
                    job["id"],
                    ok(report("M", {f"c#{n:02d}": "N" for n in range(ran + 1, count)}, done=False)),
                )
            jobs += cts_plan.followups(jobs, records, {})
        self.assertEqual(len(jobs), 1 + cts_plan.CONTINUATIONS)

    def test_many_tests_left_are_named_by_their_classes(self):
        found = report("M", {"c#a": "P", "c#b": "N", "c#c": "N"}, done=False)
        self.assertEqual(cts_plan.unrun_filters(found, ["c#b", "c#c"], False), ["c#b", "c#c"])
        self.assertEqual(cts_plan.unrun_filters(found, ["c#b", "c#c"], True), ["c.b", "c.c"])
        with unittest.mock.patch.object(cts_plan, "SINGLE_TESTS", 1):
            self.assertEqual(cts_plan.unrun_filters(found, ["c#b", "c#c"], False), ["c"])
            self.assertEqual(cts_plan.unrun_filters(found, ["c#b", "c#c"], True), ["c.*"])

    def test_many_failures_run_alone_in_groups(self):
        outcomes = {
            "M": {
                f"c#t{n:03d}": {"main": "F", "solo1": "P"} for n in range(cts_plan.ALONE_GROUP + 5)
            }
        }
        jobs, _ = settle(self.modules, outcomes)
        sizes = sorted(len(j["tests"]) for j in jobs if j["kind"] == "solo")
        self.assertEqual(sizes, [5, cts_plan.ALONE_GROUP])


class Verdict(unittest.TestCase):
    modules = (module("M"), module("N", group="other"))

    def passing(self, extra=None):
        return {"M": {"c#a": {"main": "P"}, **(extra or {})}, "N": {"d#b": {"main": "P"}}}

    def test_only_the_known_list_excuses_a_failure(self):
        outcomes = self.passing({"c#bad": {"main": "F"}})
        known = {(ARM64, "M", "c#bad"): "why"}
        jobs, records = settle(self.modules, outcomes, known)
        result = verdict(self.modules, jobs, records, known)
        self.assertEqual(result["verdict"], "PASS")
        self.assertEqual([i["test"] for i in result["known_still_failing"]], ["c#bad"])
        for other in ({}, {(ARM32, "M", "c#bad"): "why"}, {(ARM64, "N", "c#bad"): "why"}):
            jobs, records = settle(self.modules, outcomes, other)
            self.assertEqual(verdict(self.modules, jobs, records, other)["verdict"], "FAIL", other)

    def test_a_failure_outside_the_requested_modules_keeps_the_verdict_open(self):
        modules = (module("M"),)
        jobs, records = settle(modules, {"M": {"c#a": {}}})
        self.assertEqual(verdict(modules, jobs, records)["verdict"], "PASS")
        first = records[jobs[0]["id"]]
        first["modules"].append(report("RestoreDefaultNetwork", {"c#x": "F"}))
        result = verdict(modules, jobs, records)
        self.assertEqual((result["verdict"], result["by_place"]["mac"]), ("INCOMPLETE",) * 2)
        self.assertEqual([item["test"] for item in result["outside"]], ["c#x"])
        self.assertIn("## Failures outside the requested modules", cts_verdict.render(result))
        known = {(ARM64, "RestoreDefaultNetwork", "c#x"): "looked at"}
        self.assertEqual(verdict(modules, jobs, records, known)["verdict"], "PASS")

    def test_a_known_failure_that_passes_is_reported_for_removal(self):
        known = {(ARM64, "M", "c#a"): "why", (ARM64, "M", "c#gone"): "why"}
        jobs, records = settle(self.modules, self.passing(), known)
        result = verdict(self.modules, jobs, records, known)
        self.assertEqual(result["verdict"], "PASS")
        self.assertEqual([i["test"] for i in result["known_now_passing"]], ["c#a"])
        self.assertEqual([i["test"] for i in result["known_not_seen"]], ["c#gone"])

    def test_an_illegal_instruction_fails_whatever_passed(self):
        jobs, records = settle(self.modules, self.passing())
        records[jobs[0]["id"]]["sigill"] = ["signal 4 (SIGILL)"]
        self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "FAIL")

    def test_a_row_that_did_not_run_is_incomplete(self):
        jobs, records = settle(self.modules, self.passing())
        self.assertEqual(verdict(self.modules, jobs, records)["verdict"], "PASS")
        for broken in ({}, {jobs[0]["id"]: records[jobs[0]["id"]]}):
            self.assertEqual(verdict(self.modules, jobs, broken)["verdict"], "INCOMPLETE")
        failed = dict(records)
        failed[jobs[1]["id"]] = {"status": "guest-lost", "modules": [], "sigill": []}
        result = verdict(self.modules, jobs, failed)
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertEqual(result["incomplete"], ["N/arm64-v8a"])
        short = dict(records)
        short[jobs[0]["id"]] = ok(report("M", {"c#a": "P"}, total=2))
        self.assertEqual(verdict(self.modules, jobs, short)["verdict"], "INCOMPLETE")

    def test_a_single_test_a_row_asks_for_and_no_report_holds_is_incomplete(self):
        modules = (module("M", filters=("c#a", "c#b")),)
        jobs, records = settle(modules, {"M": {"c#a": {}}})
        result = verdict(modules, jobs, records)
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertIn("asked for, not reported: c#b", result["modules"][0]["unfinished"])
        # A parameterized method is reported under its parameters.
        jobs, records = settle(modules, {"M": {"c#a": {}, "c#b[x]": {}}})
        self.assertEqual(verdict(modules, jobs, records)["verdict"], "PASS")

    def test_a_device_module_is_not_run_and_a_mac_result_does_not_count(self):
        modules = (module("M"), module("Cam", where="device:camera", flags=("camera",)))
        jobs, records = settle(modules, {"M": {"c#a": {}}})
        result = verdict(modules, jobs, records)
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertEqual(result["by_place"], {"mac": "PASS", "device:camera": "NOT RUN"})
        self.assertEqual([i["key"] for i in result["not_run"]], ["Cam/arm64-v8a"])
        camera = next(j for j in jobs if j["where"] == "device:camera")
        records[camera["id"]] = ok(report("Cam", {"c#a": "P"}))
        self.assertEqual(verdict(modules, jobs, records)["verdict"], "INCOMPLETE")
        device = verdict(modules, jobs, records, platform="ios-device")
        self.assertEqual(device["by_place"]["device:camera"], "PASS")

    def test_the_shares_of_several_folders_give_one_verdict(self):
        first = settle([self.modules[0]], {"M": {"c#a": {}}})
        second = settle([self.modules[1]], {"N": {"d#b": {"main": "F", "solo1": "P"}}})
        alone = cts_verdict.evaluate(self.modules, [("macos", *first)], {})
        self.assertEqual(alone["verdict"], "INCOMPLETE")
        both = cts_verdict.evaluate(self.modules, [("macos", *first), ("macos", *second)], {})
        self.assertEqual(both["verdict"], "PASS")
        self.assertIn("M/arm64-v8a", cts_verdict.render({**both, "inputs": {}}))


class Resume(unittest.TestCase):
    modules = (module("M"), module("N", group="other"))

    def identity(self, **changes):
        base = {key: "x" for key in runner.SAME_RUN}
        base.update(
            platform="macos",
            aot=True,
            set="release",
            restricted=False,
            suite="S",
            modules=[m.key for m in self.modules],
        )
        base.update(changes)
        return base

    def attempt(self, name="M", status="ok", tests=None, sigill=()):
        return {
            "status": status,
            "modules": [report(name, tests or {"c#a": "P"})],
            "sigill": list(sigill),
        }

    def campaign(self, directory, **changes):
        return runner.Campaign(pathlib.Path(directory), self.identity(**changes), self.modules, {})

    def run(self, result=None):
        # The campaign's own log lines are not this suite's output.
        with contextlib.redirect_stdout(io.StringIO()):
            return super().run(result)

    def test_a_campaign_resumes_without_losing_finished_jobs(self):
        with tempfile.TemporaryDirectory() as directory:
            first = self.campaign(directory)
            job = first.claim()
            first.finish(job, self.attempt(tests={"c#a": "F"}))
            added = [j["kind"] for j in first.jobs[2:]]
            self.assertEqual(added, ["solo"])
            again = self.campaign(directory)
            self.assertEqual([j["id"] for j in again.jobs], [j["id"] for j in first.jobs])
            self.assertEqual(again.claim()["id"], first.jobs[1]["id"])
            with self.assertRaises(runner.CampaignError):
                self.campaign(directory, emulator_sha256="another")
            report_text = (pathlib.Path(directory) / "report.md").read_text()
            self.assertIn("INCOMPLETE", report_text)

    def test_a_folder_of_older_evidence_is_neither_resumed_nor_merged(self):
        with tempfile.TemporaryDirectory() as directory:
            self.campaign(directory)
            stored = pathlib.Path(directory) / "campaign.json"
            state = json.loads(stored.read_text())
            state["schema"] = 1
            stored.write_text(json.dumps(state))
            for use in (self.campaign, self.merged):
                with self.assertRaisesRegex(runner.CampaignError, "version 1 .* new --output"):
                    use(directory)

    def test_a_folder_is_not_resumed_or_merged_with_another_choice_of_tests(self):
        with tempfile.TemporaryDirectory() as directory:
            self.campaign(directory)
            plain = self.modules
            self.modules = (plain[0], module("N", group="other", filters=("c#a",)))
            for use in (self.campaign, self.merged):
                with self.assertRaisesRegex(runner.CampaignError, "choice of tests for N"):
                    use(directory)

    def test_one_process_at_a_time_holds_a_campaign_folder(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = pathlib.Path(directory).resolve()
            holder = subprocess.Popen(
                [
                    sys.executable,
                    "-c",
                    "import fcntl, sys, time\n"
                    "lock = open(sys.argv[1], 'a')\n"
                    "fcntl.flock(lock, fcntl.LOCK_EX)\n"
                    "print(flush=True)\n"
                    "time.sleep(30)\n",
                    str(folder / "campaign.lock"),
                ],
                stdout=subprocess.PIPE,
            )
            self.addCleanup(holder.communicate)
            self.addCleanup(holder.kill)
            holder.stdout.readline()
            options = types.SimpleNamespace(release=None, output=folder, report=True)
            with unittest.mock.patch.object(runner.boot_android, "release_path"):
                with unittest.mock.patch.object(
                    runner, "chosen_modules", return_value=self.modules
                ):
                    with unittest.mock.patch.object(
                        runner, "identity_of", return_value=self.identity()
                    ):
                        with self.assertRaisesRegex(runner.CampaignError, "another campaign"):
                            runner.run_campaign(options, None, {})
                        self.assertFalse((folder / "campaign.json").exists())
                        holder.kill()
                        holder.wait(10)
                        self.assertEqual(runner.run_campaign(options, None, {}), 3)
            with runner.held(folder):
                with self.assertRaisesRegex(runner.CampaignError, "another campaign"):
                    self.merged(directory, output=folder)
            self.assertEqual(self.merged(directory, output=folder)[0], 3)

    def test_a_path_tradefed_cannot_run_from_is_refused_before_anything(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = pathlib.Path(directory)
            for name, output, cts in (
                ("--output", folder / "a campaign", folder),
                ("--cts", folder / "campaign", folder / "android cts"),
            ):
                options = types.SimpleNamespace(release=None, output=output, cts=cts, report=False)
                with unittest.mock.patch.object(runner.boot_android, "release_path"):
                    with unittest.mock.patch.object(runner, "chosen_modules", return_value=()):
                        with unittest.mock.patch.object(runner, "identity_of"):
                            with self.assertRaisesRegex(runner.CampaignError, f"{name} holds"):
                                runner.run_campaign(options, None, {})
            self.assertEqual(list(folder.iterdir()), [])

    def test_a_folder_is_not_resumed_with_another_memory_of_a_row(self):
        plain = self.modules
        big = (plain[0], module("N", group="other", memory="8G", reason="why"))
        bigger = (plain[0], module("N", group="other", memory="12G", reason="why"))
        for first, others in ((plain, (big,)), (big, (plain, bigger))):
            with tempfile.TemporaryDirectory() as directory:

                def start(modules):
                    return runner.Campaign(pathlib.Path(directory), self.identity(), modules, {})

                campaign = start(first)
                campaign.finish(campaign.claim(), self.attempt())
                stored = pathlib.Path(directory) / "campaign.json"
                before = stored.read_text()
                for other in others:
                    with self.assertRaisesRegex(
                        runner.CampaignError, f"another memory of N/{ARM64};"
                    ):
                        start(other)
                self.assertEqual(stored.read_text(), before)
                self.assertEqual(start(first).claim()["units"][0]["module"], "N")
                text = (pathlib.Path(directory) / "report.md").read_text()
                self.assertEqual(
                    [line for line in text.splitlines() if "guest memory" in line],
                    [f"- guest memory of `N/{ARM64}`: 8G, its own"] if first == big else [],
                )

    def test_an_interrupted_job_runs_again_and_an_error_twice(self):
        with tempfile.TemporaryDirectory() as directory:
            campaign = self.campaign(directory)
            job = campaign.claim()
            campaign.finish(job, self.attempt(status="interrupted"))
            self.assertEqual(campaign.claim()["id"], job["id"])
            campaign.finish(job, self.attempt(status="guest-lost"))
            self.assertEqual(campaign.claim()["id"], job["id"])
            campaign.finish(job, self.attempt(status="guest-lost"))
            self.assertEqual(campaign.records[job["id"]]["status"], "guest-lost")
            self.assertNotEqual(campaign.claim()["id"], job["id"])
            campaign.retry_errors()
            self.assertNotIn(job["id"], campaign.records)

    def merged(self, directory, **changes):
        folder = pathlib.Path(directory)
        options = types.SimpleNamespace(
            merge=[folder], output=folder / "merged", set="release", module=[], place=None
        )
        vars(options).update(changes)
        status = runner.merge(options, types.SimpleNamespace(modules=self.modules), {})
        return status, json.loads((options.output / "result.json").read_text())

    def test_a_failure_of_a_lost_attempt_is_run_alone_after_a_retry_passed(self):
        with tempfile.TemporaryDirectory() as directory:
            campaign = self.campaign(directory)
            job = campaign.claim()
            campaign.finish(job, self.attempt(status="guest-lost", tests={"c#a": "F"}))
            campaign.finish(campaign.claim(), self.attempt())
            campaign.finish(campaign.claim(), self.attempt(name="N"))
            self.assertEqual([j["kind"] for j in campaign.jobs[2:]], ["solo"])
            self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
            again = self.campaign(directory)
            self.assertEqual(again.evaluate()["verdict"], "INCOMPLETE")
            status, result = self.merged(directory)
            self.assertEqual((status, result["verdict"]), (3, "INCOMPLETE"))
            again.finish(again.claim(), self.attempt())
            result = again.evaluate()
            self.assertEqual(result["verdict"], "PASS")
            self.assertEqual([item["test"] for item in result["flaky"]], ["c#a"])

    def test_a_failure_of_an_interrupted_or_retried_job_is_kept(self):
        with tempfile.TemporaryDirectory() as directory:
            campaign = self.campaign(directory)
            job = campaign.claim()
            campaign.finish(job, self.attempt(status="interrupted", tests={"c#a": "F"}))
            # Still not an attempt.
            self.assertEqual(campaign.attempts(job["id"]), 0)
            campaign.finish(campaign.claim(), self.attempt(status="guest-lost", tests={"c#b": "F"}))
            campaign.finish(campaign.claim(), self.attempt(status="guest-lost"))
            campaign.retry_errors()
            again = self.campaign(directory)
            again.finish(again.claim(), self.attempt())
            seen = again.records[job["id"]]["observed"]
            self.assertEqual(sorted(item["test"] for item in seen), ["c#a", "c#b"])

    def test_a_line_a_guest_showed_is_kept_when_its_job_ends_afterwards(self):
        with tempfile.TemporaryDirectory() as directory:
            campaign = self.campaign(directory)
            job = campaign.claim()
            campaign.add_sigill(job["id"], ["signal 4 (SIGILL)"])
            campaign.finish(job, self.attempt())
            self.assertEqual(campaign.records[job["id"]]["sigill"], ["signal 4 (SIGILL)"])
            self.assertEqual(campaign.evaluate()["verdict"], "FAIL")

    def test_an_illegal_instruction_stops_the_campaign_and_is_kept(self):
        with tempfile.TemporaryDirectory() as directory:
            campaign = self.campaign(directory)
            job = campaign.claim()
            campaign.finish(job, self.attempt(status="guest-lost", sigill=["SIGILL"]))
            self.assertTrue(campaign.stop.is_set())
            self.assertIsNone(campaign.claim())
            self.assertEqual(campaign.evaluate()["verdict"], "FAIL")
            campaign.retry_errors()
            self.assertIn(job["id"], campaign.records)

    def test_a_folder_that_holds_an_illegal_instruction_runs_nothing_more(self):
        with tempfile.TemporaryDirectory() as directory:
            first = self.campaign(directory)
            job = first.claim()
            first.finish(job, self.attempt(sigill=["SIGILL"]))
            again = self.campaign(directory)
            self.assertTrue(again.stop.is_set())
            self.assertIsNone(again.claim())

    def test_device_jobs_are_never_claimed(self):
        with tempfile.TemporaryDirectory() as directory:
            modules = (module("Cam", where="device:camera", flags=("camera",)),)
            campaign = runner.Campaign(
                pathlib.Path(directory), self.identity(modules=["x"]), modules, {}
            )
            self.assertIsNone(campaign.claim())

    def test_guests_default_to_4_gib_and_a_row_states_its_own(self):
        options = runner.parse_arguments(["--dry-run"])
        self.assertEqual(options.memory, "4G")
        rows = (module("A"), module("B", memory="8G", reason="it needs it"))
        text = runner.describe_plan(options, cts_list.Suite("S", "1", "0" * 64, rows), "R")
        self.assertEqual(
            [line for line in text.splitlines() if "8G" in line],
            ["  mac           main-002-B: B/arm64-v8a (1 min, 8G: it needs it)"],
        )

    def test_the_dry_run_and_options(self):
        suite = cts_list.load_modules()
        options = runner.parse_arguments(["--dry-run", "--guests", "4"])
        text = runner.describe_plan(options, suite, "R")
        self.assertIn("main-001-CtsDeqpTestCases", text)
        self.assertIn("reported NOT RUN", text)
        # A share is taken of the modules asked for.
        names = ["CtsJniTestCases", "CtsNdkBinderTestCases"]
        asked = [word for name in names for word in ("--module", name)]
        shares = [
            runner.chosen_modules(
                runner.parse_arguments(["--dry-run", "--shard", f"{n}/2", *asked]), suite
            )
            for n in (1, 2)
        ]
        self.assertCountEqual({m.name for share in shares for m in share}, names)
        self.assertEqual(
            sum(map(len, shares)), len(cts_list.select(suite.modules, "release", names))
        )

        # A host with more guests takes several shares; they partition the set.
        def share(value):
            options = runner.parse_arguments(["--dry-run", "--shard", value])
            return [m.key for m in runner.chosen_modules(options, suite)]

        every = [m.key for m in cts_list.select(suite.modules, "release")]
        self.assertCountEqual(share("1,3/5") + share("2,4,5/5"), every)
        self.assertEqual(
            share("3,1,1/5"), [k for k in every if k in {*share("1/5"), *share("3/5")}]
        )
        mac = runner.parse_arguments(["--dry-run", "--place", "mac"])
        self.assertTrue(all(m.where == "mac" for m in runner.chosen_modules(mac, suite)))
        with contextlib.redirect_stderr(io.StringIO()):
            for bad in (
                ["--shard", "3/2", "--output", "x"],
                ["--shard", "0,1/2", "--output", "x"],
                ["--shard", "1,3/2", "--output", "x"],
                ["--shard", "1,/2", "--output", "x"],
                ["--shard", "1", "--output", "x"],
                [],
            ):
                with self.assertRaises(SystemExit):
                    runner.parse_arguments(bad)


# What the stand-in tradefed runs for a report: a folder named by the second below
# CTS_ROOT and, as tradefed records them, when the run started and its command
# line. Files beside it change one thing each; with `meet` N it holds its line
# back until N runs have written.
REPORT_WRITER = """
import os, pathlib, sys, time
from xml.sax.saxutils import quoteattr

state = pathlib.Path(__file__).resolve().parent


def told(name, otherwise):
    path = state / name
    return path.read_text() if path.is_file() else otherwise


words = sys.argv[3:]  # after `run commandAndExit`
line = told("line", " ".join(f'"{word}"' if " " in word else word for word in words))
start = told("start", str(int(time.time() * 1000)))
asked = [
    value.split()[0]
    for flag, value in zip(words, words[1:])
    if flag in ("--module", "--include-filter")
]
report = told(f"report-{asked[0]}.xml", told("report.xml", ""))
report = report.replace(
    "<Result>", f"<Result start={quoteattr(start)} command_line_args={quoteattr(line)}>"
)
root = pathlib.Path(told("root", os.environ["CTS_ROOT"]))
folder = root / "android-cts/results" / told("stamp", time.strftime("%Y.%m.%d_%H.%M.%S"))
folder.mkdir(parents=True, exist_ok=True)
(folder / "test_result.xml").write_text(report)
meet = int(told("meet", "0"))
if meet:
    (state / f"wrote-{os.getpid()}").write_text("")
    deadline = time.monotonic() + 10
    while len(list(state.glob("wrote-*"))) < meet and time.monotonic() < deadline:
        time.sleep(0.02)
if not (state / "quiet").is_file():
    print(f"Viewable report: {folder}/test_result.html")
"""


def free_port():
    """A free port the harness accepts for a guest (below 65000)."""
    while True:
        with socket.create_server(("127.0.0.1", 0)) as probe:
            port = probe.getsockname()[1]
        if port < 65000:
            return port


class Quick(threading.Event):
    """A stop event whose waits are short, so that no test waits out a poll."""

    def wait(self, timeout=None):
        return super().wait(min(timeout or 0.02, 0.02))


class StandIns(unittest.TestCase):
    """A stand-in guest wrapper, adb and tradefed, whose behaviour files in the
    state directory choose."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.state = pathlib.Path(directory.name).resolve()
        self.addCleanup(self.end_guest)
        state = self.state
        self.script(
            "wrapper",
            f"""echo $$ > {state}/guest.pid
[ -f {state}/ignore-end ] && trap '' TERM
echo "cts-session: adb-port 1 vnc-port 2"
cat {state}/boot.log
exec sleep 60""",
        )
        self.script(
            "adb",
            f"""echo "$*" >> {state}/adb.calls
[ "$1" = -s ] && shift 2
case "$1 $2" in
  "shell reboot") [ -f {state}/ignore-end ] || kill "$(cat {state}/guest.pid)" ;;
  "shell dumpsys dropbox --print") cat {state}/dropbox 2>/dev/null ;;
  "logcat -b") case "$*" in *-d) cat {state}/crash 2>/dev/null ;; *) : > {state}/crash ;; esac ;;
esac
exit 0""",
        )
        self.script(
            "cts/tools/cts-tradefed",
            f"""[ -f {state}/during ] && cat {state}/during >> {state}/dropbox
[ -f {state}/hook ] && . {state}/hook
[ -f {state}/says ] && cat {state}/says
if [ -f {state}/ends-with-guest ] && [ -f {state}/hang ]; then
  # The guest the worker ends is gone, and tradefed ends with it.
  n=0
  while [ ! -f {state}/poweroff ] && [ ! -f {state}/app-gone ] && [ "$n" -lt 200 ]; do
    sleep 0.1; n=$((n+1))
  done
  [ -f {state}/poweroff ] || [ -f {state}/app-gone ] || exit 7
  rm -f {state}/hang
fi
if [ -f {state}/report.xml ]; then
  {shlex.quote(sys.executable)} -I -B {state}/report.py "$@" || exit 9
fi
[ -f {state}/hang ] && sleep 30
if [ -f {state}/status ]; then exit "$(cat {state}/status)"; fi
exit 0""",
        )
        self.write("report.py", REPORT_WRITER)
        self.write("boot.log", "Guest provisioned.\n")
        self.write("report.xml", xml_report(xml_module("M", [("c#a", "pass")])))
        self.patch(cts_guest, "memory_pressure", lambda: 1)
        original = cts_guest.Guest.wait_end
        self.waits = []

        def wait_end(guest, seconds):
            self.waits.append(seconds)
            return original(guest, min(seconds, 0.3))

        self.patch(cts_guest.Guest, "wait_end", wait_end)
        self.spec = cts_guest.GuestSpec(
            release=state,
            release_id="r",
            emulator=state / "emulator",
            adb=str(state / "adb"),
            cpus=1,
            memory="1G",
            wrapper=(str(state / "wrapper"),),
            label="t",
            port_offset=0,
            fallback_port=1,
            port_stride=2,
            slot_wait_seconds=20,
        )

    def patch(self, target, name, value):
        patcher = unittest.mock.patch.object(target, name, value)
        patcher.start()
        self.addCleanup(patcher.stop)

    def script(self, name, text):
        path = self.state / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"#!/bin/sh\n{text}\n")
        path.chmod(0o755)

    def write(self, name, text=""):
        (self.state / name).write_text(text)

    def guest_pid(self):
        return int((self.state / "guest.pid").read_text())

    def guest_runs(self):
        try:
            found = os.waitpid(self.guest_pid(), os.WNOHANG)
        except (ChildProcessError, FileNotFoundError, ValueError):
            return False
        return found == (0, 0)

    def end_guest(self):
        with contextlib.suppress(FileNotFoundError, ProcessLookupError, ValueError):
            if self.guest_runs():
                os.kill(self.guest_pid(), 9)

    def run(self, result=None):
        with contextlib.redirect_stdout(io.StringIO()):
            return super().run(result)


class Host(StandIns):
    """The worker and its guest on a Mac."""

    def worker(self, modules=None, folder="campaign"):
        modules = modules or (module("M"),)
        identity = {key: "x" for key in runner.SAME_RUN}
        identity.update(platform="macos", aot=False, modules=[m.key for m in modules])
        identity.update(set="release", restricted=False, suite="S")
        campaign = runner.Campaign(self.state / folder, identity, modules, {})
        stop = Quick()
        if campaign.stop.is_set():
            stop.set()
        campaign.stop = stop
        options = types.SimpleNamespace(
            cts=self.state / "cts", media=None, java_home=self.state, session_minutes=60
        )
        tools = (self.state / "shim", self.state / "cts")
        worker = runner.Worker(campaign, 1, self.spec, options, tools)
        self.addCleanup(worker.stop_guest)
        return worker

    def attempt(self):
        worker = self.worker()
        return worker.attempt(worker.campaign.claim())

    def test_a_row_s_own_memory_gets_a_guest_of_that_size(self):
        worker = self.worker()
        plain = cts_plan.plan_main((module("M"),), False)[0]
        own = cts_plan.plan_main((module("N", memory="8G", reason="why"),), False)[0]
        for job, memory, other in ((plain, "1G", own), (own, "8G", plain)):
            guest = worker.new_guest(self.state / "session", job)
            self.assertEqual(guest.spec.memory, memory)
            arguments = cts_guest.boot_arguments(guest.spec, self.state / "instance")
            self.assertEqual(arguments[arguments.index("--memory") + 1], memory)
            self.assertTrue(worker.fits(guest, job))
            self.assertFalse(worker.fits(guest, other))

    def test_a_running_guest_of_another_size_is_replaced(self):
        worker = self.worker()
        plain, own = (
            cts_plan.plan_main((found,), False)[0]
            for found in (module("M"), module("N", memory="8G", reason="why"))
        )
        first = worker.guest_for(plain)
        self.assertIs(worker.guest_for(plain), first)
        second = worker.guest_for(own)
        self.assertEqual((second.spec.memory, first.alive()), ("8G", False))

    def test_a_clean_job_passes(self):
        self.write("dropbox", "SYSTEM_BOOT (text, 319 bytes)\n")
        found = self.attempt()
        self.assertEqual((found["status"], found["sigill"]), ("ok", []))
        self.assertTrue(found["modules"][0]["done"])
        # The dropbox only grows: it is kept only when it shows something.
        self.assertEqual(list(self.state.rglob("dropbox.txt")), [])

    def test_two_guests_that_start_in_one_second_keep_their_own_reports(self):
        self.write("stamp", "2026.01.02_03.04.05")
        self.write("meet", "2")
        for name in ("M", "N"):
            self.write(f"report-{name}.xml", xml_report(xml_module(name, [("c#a", "pass")])))
        # N's line holds a word with a space, which tradefed quotes.
        modules = (module("M"), module("N", memory="8G", reason="why", filters=("c#a",)))
        first = self.worker(modules)
        second = runner.Worker(
            first.campaign,
            2,
            self.spec,
            first.options,
            (self.state / "shim", self.state / "cts"),
        )
        self.addCleanup(second.stop_guest)
        for worker in (first, second):
            worker.start()
        for worker in (first, second):
            worker.join(60)
            self.assertFalse(worker.is_alive())
        found = {}
        for job in first.campaign.jobs:
            entry = first.campaign.results[job["id"]]
            found[job["units"][0]["module"]] = (
                [attempt["status"] for attempt in entry["attempts"]],
                [each["module"] for each in entry["final"]["modules"]],
            )
        self.assertEqual(found, {"M": (["ok"], ["M"]), "N": (["ok"], ["N"])})
        self.assertNotEqual(first.environment["CTS_ROOT"], second.environment["CTS_ROOT"])

    def test_a_report_that_is_not_the_run_s_own_is_a_tooling_failure(self):
        cases = (
            ("line", "cts --module Other -s 127.0.0.1:1", "another command line"),
            ("root", str(self.state / "shared"), "not in this launch's results folder"),
        )
        for name, value, why in cases:
            with self.subTest(name):
                self.write(name, value)
                worker = self.worker(folder=name + "-campaign")
                found = worker.attempt(worker.campaign.claim())
                (self.state / name).unlink()
                worker.stop_guest()
                self.assertEqual((found["status"], found["modules"]), ("runner-error", []))
                self.assertIn(why, (worker.campaign.directory / "campaign.log").read_text())

    def test_an_illegal_instruction_in_another_run_s_report_is_kept(self):
        self.write("line", "cts --module Other")
        self.write(
            "report.xml",
            xml_report(xml_module("M", [("c#a", "fail", "Fatal signal 4 (SIGILL)", "")])),
        )
        found = self.attempt()
        self.assertEqual(found["status"], "runner-error")
        self.assertTrue(found["sigill"])

    def extra_report(self, name, xml, announce=True):
        """A second report the stand-in tradefed leaves in its results folder."""
        (self.state / f"{name}.xml").write_text(xml)
        folder = f'"$CTS_ROOT/android-cts/results/{name}"'
        lines = [f"mkdir -p {folder}", f"cp {self.state}/{name}.xml {folder}/test_result.xml"]
        if announce:
            lines.append(
                f'echo "Viewable report: $CTS_ROOT/android-cts/results/{name}/test_result.html"'
            )
        self.write("hook", "\n".join(lines) + "\n")

    @staticmethod
    def foreign_xml(xml):
        return xml.replace("<Result>", '<Result command_line_args="cts --module Other">')

    def test_an_attempt_is_on_disk_before_anything_of_it_starts(self):
        self.write("hook", f"cp {self.state}/campaign/results/main-001-M.json {self.state}/seen\n")
        worker = self.worker()
        job = worker.campaign.claim()
        booted = []
        start = cts_guest.Guest.start

        def started(guest, stop):
            stored = json.loads(worker.campaign.result_path(job["id"]).read_text())
            booted.append(stored["running"]["session"])
            return start(guest, stop)

        self.patch(cts_guest.Guest, "start", started)
        found = worker.attempt(job)
        seen = json.loads((self.state / "seen").read_text())["running"]
        self.assertEqual(seen["folder"], "runs/main-001-M/attempt-1")
        self.assertIn("127.0.0.1:1", seen["line"])
        self.assertEqual(booted, [seen["session"]])
        worker.campaign.finish(job, found)
        stored = json.loads(worker.campaign.result_path(job["id"]).read_text())
        self.assertNotIn("running", stored)

    def test_a_cut_off_attempt_s_signal_counts_before_anything_runs(self):
        self.write(
            "report.xml",
            xml_report(xml_module("M", [("c#a", "fail", "Fatal signal 4 (SIGILL)", "")])),
        )
        worker = self.worker()
        worker.attempt(worker.campaign.claim())
        worker.stop_guest()
        # The runner died here: nothing was finished.
        again = self.worker().campaign
        self.assertTrue(again.stop.is_set())
        self.assertIsNone(again.claim())
        result = again.evaluate()
        self.assertEqual((result["verdict"], bool(result["sigill"])), ("FAIL", True))
        # Tradefed had finished its report, so what it says is counted.
        self.assertEqual(
            (result["modules"][0]["fail"], result["modules"][0]["complete"]), (1, True)
        )

    def test_a_cut_off_attempt_s_failure_outlives_a_clean_retry(self):
        self.write("report.xml", xml_report(xml_module("M", [("c#a", "fail", "x", "")])))
        worker = self.worker()
        worker.attempt(worker.campaign.claim())
        worker.stop_guest()
        self.write("report.xml", xml_report(xml_module("M", [("c#a", "pass")])))
        again = self.worker()
        job = again.campaign.claim()
        found = again.attempt(job)
        again.campaign.finish(job, found)
        runs = again.campaign.directory / "runs" / job["id"]
        self.assertEqual(sorted(p.name for p in runs.iterdir()), ["attempt-1", "attempt-2"])
        self.assertEqual(found["modules"][0]["tests"], {"c#a": "P"})
        self.assertEqual([j["kind"] for j in again.campaign.jobs], ["main", "solo"])
        result = again.campaign.evaluate()
        self.assertEqual(len(result["pending"]), 1)
        # The row counts it failed, as one of a campaign that ran through would.
        self.assertEqual((result["modules"][0]["pass"], result["modules"][0]["fail"]), (0, 1))

    def test_a_signal_a_guest_showed_before_the_cut_is_found(self):
        campaign = self.worker().campaign
        job = campaign.claim()
        session = campaign.directory / "sessions/w1-1-0"
        session.mkdir(parents=True)
        (session / "guest.log").write_text("Fatal signal 4 (SIGILL)\n")
        campaign.mark(job["id"], session=session.name)
        again = self.worker().campaign
        self.assertTrue(again.stop.is_set())
        self.assertEqual(again.evaluate()["verdict"], "FAIL")

    def test_a_tradefed_still_running_stops_the_resume(self):
        def stand_in(*words):
            process = subprocess.Popen(
                ["/bin/sh", "-c", "sleep 30; true", *words], start_new_session=True
            )
            self.addCleanup(process.wait, 10)
            self.addCleanup(process.kill)
            return process

        for name, words, known in (
            ("group", ("commandAndExit",), True),
            ("java", (f"-DCTS_ROOT={self.state}/java/tradefed/w1/cts-root",), False),
        ):
            with self.subTest(name):
                campaign = self.worker(folder=name).campaign
                job = campaign.claim()
                process = stand_in(*words)
                campaign.mark(job["id"], session="s", **({"pid": process.pid} if known else {}))
                with self.assertRaisesRegex(runner.CampaignError, f"still runs .*{process.pid}"):
                    self.worker(folder=name)
                os.killpg(process.pid, 9)
                process.wait(10)
                self.assertFalse(self.worker(folder=name).campaign.stop.is_set())

    def test_a_job_whose_worker_failed_stays_recorded(self):
        worker = self.worker()

        def attempt(job):
            worker.campaign.mark(job["id"], session="s")
            raise RuntimeError("a defect")

        self.patch(worker, "attempt", attempt)
        with self.assertRaises(RuntimeError):
            worker.run()
        stored = json.loads((worker.campaign.directory / "results/main-001-M.json").read_text())
        self.assertIn("running", stored)
        # Another attempt would write over the record: the job waits for a resume.
        self.assertIsNone(worker.campaign.claim())

    def test_no_report_takes_a_signal_or_a_failure_with_it(self):
        clean = xml_report(xml_module("M", [("c#a", "pass")]))
        failed = xml_report(xml_module("M", [("c#a", "fail", "Fatal signal 4 (SIGILL)", "")]))
        other = self.foreign_xml(failed)
        cases = (
            # The run's own report, what else it left, why, its failure and signal.
            ("foreign beside own", failed, clean, "another command line", True, True),
            ("foreign beside clean", clean, other, "another command line", False, True),
            ("cut after a failure", clean, failed[:-24], "cannot be read", True, True),
            ("not a report", clean, "Illegal instruction", "cannot be read", False, True),
            ("named and missing", clean, None, "the log names it and it is missing", False, False),
        )
        for name, own, extra, why, failure, signal_seen in cases:
            with self.subTest(name):
                self.write("report.xml", own)
                if extra is None:
                    self.write(
                        "hook",
                        'echo "Viewable report: $CTS_ROOT/android-cts/results/gone/test_result.html"\n',
                    )
                else:
                    self.extra_report("2000", extra)
                worker = self.worker(folder=name)
                found = worker.attempt(worker.campaign.claim())
                worker.stop_guest()
                log = (worker.campaign.directory / "campaign.log").read_text()
                self.assertEqual(found["status"], "runner-error", log)
                self.assertIn(why, log)
                self.assertEqual(bool(cts_results.failures(found["modules"])), failure)
                self.assertEqual(bool(found["sigill"]), signal_seen)

    def test_a_linked_report_is_not_counted(self):
        (self.state / "linked.xml").write_text(xml_report(xml_module("M", [("c#a", "pass")])))
        self.write(
            "hook",
            f'mkdir -p "$CTS_ROOT/android-cts/results/l"\n'
            f'ln -s {self.state}/linked.xml "$CTS_ROOT/android-cts/results/l/test_result.xml"\n',
        )
        found = self.attempt()
        self.assertEqual(found["status"], "runner-error")
        self.assertIn("it is a link", (self.state / "campaign/campaign.log").read_text())

    def test_reports_are_found_where_the_launch_left_them_whatever_the_clock(self):
        # The campaign's path holds a space and the report says it began long
        # ago; tradefed announces it, then does not.
        self.write("start", "1000")
        for folder, quiet in (("a campaign", False), ("another campaign", True)):
            with self.subTest(folder):
                if quiet:
                    self.write("quiet")
                worker = self.worker(folder=folder)
                found = worker.attempt(worker.campaign.claim())
                worker.stop_guest()
                log = (worker.campaign.directory / "campaign.log").read_text()
                self.assertEqual(found["status"], "ok", log)
                self.assertEqual(found["modules"][0]["tests"], {"c#a": "P"})
                self.assertIn("began before", log)

    def test_a_tradefed_that_ends_with_an_error_finishes_nothing(self):
        self.write("status", "1")
        found = self.attempt()
        self.assertEqual(found["status"], "ok")
        self.assertFalse(found["modules"][0]["done"])

    def test_a_crash_is_read_before_the_guest_is_powered_off(self):
        self.write("hang")
        self.write("during", "Fatal signal 4 (SIGILL)\n")
        self.patch(cts_plan, "invocation_minutes", lambda job: 0)
        self.patch(cts_tradefed, "OVERRUN_SECONDS", 1)
        self.patch(cts_tradefed, "END_SECONDS", 0.2)
        worker = self.worker()
        found = worker.attempt(worker.campaign.claim())
        # The line stops the campaign where it is read: the run is cut there.
        self.assertEqual(found["status"], "interrupted")
        self.assertTrue(worker.campaign.stop.is_set())
        self.assertTrue(found["sigill"])

    def test_a_crash_the_log_buffer_lost_is_read_from_the_dropbox(self):
        self.write("during", "signal 4 (SIGILL), code 1 (ILL_ILLOPC)\n")
        self.assertTrue(self.attempt()["sigill"])
        kept = [path.read_text() for path in self.state.rglob("dropbox.txt")]
        self.assertIn("ILL_ILLOPC", "".join(kept))

    def test_a_guest_that_did_not_come_up_is_searched(self):
        self.write("boot.log", "Fatal signal 4 (SIGILL)\nboot_android.py: gave up\n")
        found = self.attempt()
        self.assertEqual(found["status"], "boot-failed")
        self.assertTrue(found["sigill"])

    def test_a_crash_of_the_boot_fails_before_the_job_runs(self):
        self.write("dropbox", "Fatal signal 4 (SIGILL)\n")
        found = self.attempt()
        self.assertEqual((found["status"], found["modules"]), ("sigill", []))
        self.assertTrue(found["sigill"])

    def test_the_tradefed_log_is_searched(self):
        self.write("says", "native test: Illegal instruction\n")
        self.assertTrue(self.attempt()["sigill"])

    def test_a_worker_with_nothing_to_do_gives_its_guest_back(self):
        worker = self.worker((module("M"), module("N", group="other")))
        campaign = worker.campaign
        # Another guest is running the other job.
        campaign.running.add(campaign.jobs[1]["id"])
        worker.start()
        try:
            deadline = time.monotonic() + 10
            first = campaign.result_path(campaign.jobs[0]["id"])
            while time.monotonic() < deadline and not first.is_file():
                time.sleep(0.02)
            self.assertTrue(first.is_file())
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline and worker.guest is not None:
                time.sleep(0.02)
            self.assertIsNone(worker.guest)
            self.assertTrue(worker.is_alive())
        finally:
            campaign.stop.set()
            with campaign.lock:
                campaign.lock.notify_all()
            worker.join(20)

    def test_a_start_that_fails_in_any_way_leaves_no_guest(self):
        def fail(*_args, **_options):
            raise OSError("no adb")

        self.patch(cts_guest.Guest, "shell", fail)
        guest = cts_guest.Guest(self.spec, self.state / "session", False, lambda text: None)
        with self.assertRaises(OSError):
            guest.start(Quick())
        self.assertFalse(self.guest_runs())

    def started(self, stop=None):
        guest = cts_guest.Guest(self.spec, self.state / "session", False, lambda text: None)
        guest.start(stop or Quick())
        self.addCleanup(guest.stop)
        return guest

    def test_a_guest_that_ignores_its_end_is_killed_and_disconnected(self):
        self.write("ignore-end")
        guest = self.started()
        guest.stop()
        self.assertFalse(self.guest_runs())
        self.assertIn("disconnect 127.0.0.1:1", (self.state / "adb.calls").read_text())

    def test_a_campaign_told_to_stop_ends_its_guest_at_once(self):
        self.write("ignore-end")
        stop = Quick()
        guest = self.started(stop)
        stop.set()
        self.waits.clear()
        self.write("adb.calls")
        guest.stop()
        self.assertLessEqual(sum(self.waits), 30)
        self.assertNotIn("logcat -b crash -c", (self.state / "adb.calls").read_text())

    def test_a_process_tree_is_killed_and_waited_for_with_a_bound(self):
        process = subprocess.Popen(["sleep", "60"], start_new_session=True)
        self.addCleanup(process.kill)
        bounds = []
        waited = process.wait

        def wait(timeout=None):
            bounds.append(timeout)
            return waited(timeout or 5)

        process.wait = wait

        def no_listing(pid):
            raise subprocess.TimeoutExpired("ps", 30)

        self.patch(cts_tradefed, "descendants", no_listing)
        cts_tradefed.kill_tree(process)
        self.assertIsNotNone(process.poll())
        self.assertEqual([b for b in bounds if b is None], [])


class StandInConsole:
    """What ios_device.Console is to the worker: the file the application's
    console writes, to which the stand-in device and the stand-in tradefed add
    lines."""

    def __init__(self, device, settings, log):
        self.device, self.settings, self.log = device, settings, log
        self.pinned, self.returned = "", False

    def __enter__(self):
        state = self.device.state
        # A new boot: its crash buffer is empty.
        for name in ("app-gone", "poweroff", "crash"):
            (state / name).unlink(missing_ok=True)
        self.device.launches.append(self.settings)
        self.device.live = {100, 200 + len(self.device.launches)}
        self.log.write_text(self.device.opening(self.settings))
        (state / "console-path").write_text(str(self.log))
        return self

    def __exit__(self, *_exception):
        self.device.live = {100}
        if self.device.flag("late-sigill"):
            with self.log.open("a") as log:
                log.write("Fatal signal 4 (SIGILL)\n")

    def detach(self):
        self.device.detached.append(self.settings)

    def running(self):
        if self.device.flag("poweroff") and not self.returned:
            self.returned = True
            with self.log.open("a") as log:
                log.write("Andarium: runtime returned 0\n")
        return not self.returned and not self.device.flag("app-gone")

    def mark(self):
        self.pinned = self.log.read_text()

    def booted(self):
        return self.pinned


class StandInTunnel:
    def __init__(self, device, port):
        self.device, self.port = device, port

    def __enter__(self):
        if self.device.flag("tunnel-refused"):
            raise cts_guest.GuestError(f"port {self.port} on this Mac is already in use")
        self.device.tunnels.append(self.port)
        return self

    def __exit__(self, *_exception):
        if self.port in self.device.tunnels:
            self.device.tunnels.remove(self.port)

    def running(self):
        return not self.device.flag("tunnel-ends")


class StandInDevice(cts_device.DeviceControl):
    """The test device, as the worker meets it: its lease and thermal command
    are the real classes' against stand-in scripts, and the files in the state
    directory choose how it answers the rest."""

    def __init__(self, spec, note, state):
        super().__init__(spec, note)
        self.state = state
        self.calls, self.launches, self.seeded, self.terminated = [], [], [], []
        self.erase_asked = []
        self.tunnels, self.detached = [], []
        self.guests = {}
        self.live = {100}

    def flag(self, name):
        return (self.state / name).exists()

    def lock_state(self):
        path = self.state / "lock"
        return path.read_text().strip() if path.exists() else "unlocked"

    def report_slots(self):
        self.calls.append("report_slots")
        if self.flag("lost-at-count"):
            (self.state / "renew-fails").touch()
        if self.flag("reports-short"):
            raise cts_device.DeviceUnavailable(
                ios_device_reports.refusal_line("the device's report store is short"),
                fatal=True,
                status=ios_device_reports.EXIT_REPORTS_SHORT,
            )
        # A store that was moved took minutes.
        return self.flag("moved")

    def install(self):
        self.calls.append("install")

    def seed(self, instance, record):
        self.calls.append(f"seed {instance}")
        self.seeded.append(record)
        self.guests[instance] = record

    def instances(self):
        return set(self.guests)

    def opening(self, settings):
        """The console of a launch: the lines the worker waits for."""
        camera = self.guests[settings[andarium.INSTANCE_SETTING]]["camera"]
        mode = "live" if camera and not self.flag("camera-denied") else "blocked"
        lines = [
            "Andarium thermal state: phase=start state=nominal uptime=1.0",
            "Kernarium: ADB authorization is off for this launch",
            "Andarium: application active",
            f"Kernarium: cameras: layout bf, small tier, {mode}, device turned 0 degrees",
        ]
        if settings[andarium.AOT_SETTING] == "1":
            lines.insert(2, "Darwin AOT: entered release r (blob 1 bytes, 1 libraries)")
        if self.flag("alert"):
            lines.append("Andarium: application inactive")
        if self.flag("warms-at-start"):
            lines.append("Andarium thermal state: phase=change state=fair uptime=2.0")
        return "\n".join(lines) + "\n"

    def run_device_console(self, settings, log):
        return StandInConsole(self, settings, log)

    def tunnel(self, port, log):
        return StandInTunnel(self, port)

    def pids(self):
        return set(self.live)

    def terminate(self, pid):
        self.terminated.append(pid)
        self.live.discard(pid)
        (self.state / "app-gone").touch()

    def erase(self, instance, log, ask_seconds=None):
        self.calls.append(f"erase {instance}")
        self.erase_asked.append(ask_seconds)
        if self.flag("erase-fails"):
            return False
        self.guests.pop(instance, None)
        return True


class Timeline:
    """A clock that only the waits moving it advance, so that a test of a wait
    of minutes takes none."""

    def __init__(self, start=1000.0):
        self.now = start

    def __call__(self):
        return self.now


class SteppingStop(threading.Event):
    """A stop event whose waits move a Timeline instead of taking time."""

    def __init__(self, timeline):
        super().__init__()
        self.timeline = timeline

    def wait(self, timeout=None):
        self.timeline.now += timeout or 0.0
        return super().wait(0.005)


class ReadingDevice(StandInDevice):
    """A stand-in device that notes the time of every thermal reading and of
    every launch, and answers the readings from `readings` (an iterator; nominal
    once it is spent) or, with none, from the stand-in thermal command."""

    def __init__(self, spec, note, state, timeline, readings=None):
        super().__init__(spec, note, state)
        self.timeline, self.readings = timeline, readings
        self.reads, self.launched_at = [], []

    def thermal(self):
        state = super().thermal() if self.readings is None else next(self.readings, "nominal")
        self.reads.append((self.timeline(), state))
        return state

    def tunnel(self, port, log):
        self.launched_at.append(self.timeline())
        return super().tunnel(port, log)


# The cameras of a made-up guest, as (id, facing, focal length), and what the
# guest's reduction of a frame says of a lit and of a covered lens.
BACK, FRONT = ("0", "Back", 3.948), ("1", "Front", 1.974)
WIDE, TELE = ("3", "Back", 1.823), ("4", "Back", 9.703)
LIT = "pixels=100 mean=125.00 black=0.0000"
DARK = "pixels=100 mean=1.20 black=0.9900"


def camera_dump(*cameras, count=None):
    """The parts of `dumpsys media.camera` the look at a scene reads."""
    visible = len(cameras) if count is None else count
    lines = [f"Number of public camera devices visible to API1: {visible}", ""]
    for identifier, facing, focal in cameras:
        lines += [
            f"== Camera HAL device device@1.1/internal/{identifier} (v1.4) static information: ==",
            "  Resource cost: 100",
            f"  Facing: {facing}",
            "      android.lens.info.availableFocalLengths (90002): float[1]",
            f"        [{focal:.8f} ]",
        ]
    lines.append("== Service global events: ==")
    return "\n".join(lines) + "\n"


def live_dump(identifier, iso=100, exposure_ns=8333333):
    """What the dump adds while camera `identifier` is open."""
    return (
        f"Device {identifier} is open. Client instance dump:\n"
        "Latest received frame:\n"
        "      android.sensor.exposureTime (e0000): int64[1]\n"
        f"        [{exposure_ns} ]\n"
        "      android.sensor.sensitivity (e0002): int32[1]\n"
        f"        [{iso} ]\n"
    )


def camera_module(name="Cam", *flags):
    return module(name, group=name, where="device:camera", flags=flags or ("camera",))


class Scene(unittest.TestCase):
    """What a look at the scene reads and judges, from made-up dumps and frames."""

    def test_the_cameras_of_a_dump_are_named_by_side_and_focal_length(self):
        dump = camera_dump(BACK, FRONT, WIDE, TELE)
        count, cameras = cts_scene.parse_cameras(dump)
        self.assertEqual((count, sorted(cameras)), (4, ["0", "1", "3", "4"]))
        self.assertEqual(cameras["0"], ("back", 3.948))
        self.assertEqual(
            cts_scene.lens_names(cameras),
            {"0": "back", "1": "front", "3": "back ultra wide", "4": "back tele"},
        )
        # A second camera of about the same focal length is named by its id.
        self.assertEqual(
            cts_scene.lens_names({"0": ("back", 4.0), "5": ("back", 4.2)})["5"], "back camera 5"
        )
        # Camera API 1 may offer fewer cameras than the service lists.
        self.assertEqual(cts_scene.parse_cameras(camera_dump(BACK, FRONT, WIDE, count=2))[0], 2)
        without = "\n".join(dump.splitlines()[2:])
        self.assertEqual(cts_scene.parse_cameras(without)[0], 4)

    def test_the_camera_probe_is_built_in_a_folder_that_is_not_there_yet(self):
        folders = []

        def build(destination):
            folders.append(destination.parent.is_dir())
            return destination

        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch) / "campaign" / "tools"
            with unittest.mock.patch.object(cts_scene.probe, "build_probe_apk", build):
                cts_scene.build_probe(directory, pathlib.Path(scratch) / "jdk")
        self.assertEqual(folders, [True])

    def test_the_open_camera_and_its_exposure_are_read_from_the_latest_frame(self):
        before = "      android.sensor.exposureTime (e0000): int64[1]\n        [99 ]\n"
        after = "Latest request:\n" + before.replace("99", "98")
        dump = before + camera_dump(BACK) + live_dump("3", 640, 16666666) + after
        self.assertEqual(cts_scene.parse_live(dump), ("3", 640, 16666666))
        self.assertEqual(cts_scene.parse_live(camera_dump(BACK)), ("", 0, 0))

    def test_a_lens_is_dark_by_its_mean_or_by_its_share_of_black(self):
        for mean, black, dark in (
            (125.0, 0.0, False),
            (23.9, 0.0, True),
            (24.0, 0.0, False),
            (4.31, 0.0, True),
            (60.0, 0.81, True),
            (60.0, 0.8, False),
        ):
            with self.subTest(mean=mean, black=black):
                self.assertEqual(cts_scene.reading("back", mean, black, 0, 0)["dark"], dark)
        self.assertFalse(cts_scene.reading("back", None, None, 0, 0)["dark"])

    def lenses(self, *names, dark=(), blind=()):
        return [
            cts_scene.reading(name, None, None, 0, 0)
            if name in blind
            else cts_scene.reading(name, 1.0 if name in dark else 125.0, 0.0, 100, 8333333)
            for name in names
        ]

    def test_the_refusal_names_the_dark_lenses_and_what_to_do(self):
        all_four = ("back", "front", "back ultra wide", "back tele")
        self.assertEqual(cts_scene.refusal(self.lenses(*all_four)), "")
        for dark, subject, turn in (
            (("back",), "the back lens sees", "its back sees"),
            (("front",), "the front lens sees", "its front (the screen side) sees"),
            (("back tele",), "the back tele lens sees", "its back sees"),
            (
                ("back", "back tele"),
                "the back and back tele lenses see",
                "its back sees",
            ),
            (
                all_four,
                "the back, front, back ultra wide and back tele lenses see",
                "both its sides see",
            ),
        ):
            with self.subTest(dark=dark):
                self.assertEqual(
                    cts_scene.refusal(self.lenses(*all_four, dark=dark)),
                    f"no camera test ran because {subject} a dark or covered scene: turn the "
                    f"device so that {turn} a lit room, take off what covers it, and run the same "
                    "command again (--allow-dark-scene starts anyway)",
                )

    def test_a_main_lens_without_a_picture_stops_the_tests_and_a_tele_does_not(self):
        names = ("back", "front", "back tele")
        said = cts_scene.refusal(self.lenses(*names, blind=("back",)))
        self.assertIn("because the back lens gave no picture", said)
        said = cts_scene.refusal(self.lenses(*names, blind=("back", "front")))
        self.assertIn("because the back and front lenses gave no picture", said)
        self.assertEqual(cts_scene.refusal(self.lenses(*names, blind=("back tele",))), "")
        self.assertIn("because the guest's camera list gave no picture", cts_scene.refusal([]))
        # A dark lens is what is said, whatever else gave no picture.
        said = cts_scene.refusal(self.lenses(*names, dark=("front",), blind=("back",)))
        self.assertIn("the front lens sees a dark", said)

    def test_the_numbers_of_a_look_are_listed_lens_by_lens(self):
        lenses = [
            cts_scene.reading("back", 125.4, 0.0, 100, 8333333),
            cts_scene.reading("front", 0.0, 1.0, 0, 0),
            cts_scene.reading("back tele", None, None, 0, 0),
        ]
        self.assertEqual(
            cts_scene.describe(lenses),
            "back: mean 125, 0% black, ISO 100, 8.3 ms; "
            "front: mean 0, 100% black, no exposure reported DARK; back tele: no picture",
        )
        self.assertEqual(cts_scene.describe([]), "no camera was looked at")

    def test_the_guest_reduces_the_luma_of_a_frame_to_three_numbers(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / "files").mkdir()
            # 16x16 luma: the measured rows are the first and the ninth.
            luma = bytes([0]) * 16 + bytes([255]) * 112 + bytes([100]) * 16 + bytes([255]) * 112
            (root / "files/frame.nv21").write_bytes(luma + bytes([0]) * 128)
            (root / "bin").mkdir()
            (root / "bin/run-as").write_text('#!/bin/sh\nshift\nexec "$@"\n')
            # The host's od has no width option; the guest's (toybox) has.
            (root / "bin/od").write_text(
                f"#!{sys.executable}\n"
                "import sys\n"
                "width = int(sys.argv[-1].removeprefix('-w'))\n"
                "data = sys.stdin.buffer.read()\n"
                "for at in range(0, len(data), width):\n"
                "    print(' '.join(map(str, data[at : at + width])))\n"
            )
            for name in ("run-as", "od"):
                (root / "bin" / name).chmod(0o755)
            done = subprocess.run(
                ["sh", "-c", cts_scene.measure_command(16, 16)],
                cwd=root,
                env={**os.environ, "PATH": f"{root / 'bin'}{os.pathsep}{os.environ['PATH']}"},
                capture_output=True,
                text=True,
                check=True,
            )
        self.assertEqual(done.stdout, "pixels=32 mean=50.00 black=0.5000\n")
        self.assertEqual(cts_scene.MEASURED.search(done.stdout).groups(), ("32", "50.00", "0.5000"))


class Device(StandIns):
    """The device worker with a stand-in device, lease and thermal command, and
    the stand-in adb and tradefed: what the campaign finds of each job, and
    that the lease is given back and the test guests are erased on every path."""

    allow_dark_scene = False

    def setUp(self):
        super().setUp()
        state = self.state
        self.script(
            "lease",
            f"""echo "$*" >> "{state}/lease.calls"
case "$1" in
  acquire) [ -f "{state}/lease-refused" ] && exit 75 ;;
  renew) [ -f "{state}/renew-fails" ] && exit 1 ;;
esac
exit 0""",
        )
        self.script(
            "thermal",
            f"""[ -f "{state}/thermal-output" ] &&
  {{ cat "{state}/thermal-output"; exit "$(cat "{state}/thermal-status")"; }}
[ -f "{state}/thermal-state" ] && {{ echo "thermal=$(cat "{state}/thermal-state")"; exit 0; }}
n=$(cat "{state}/fair-reads" 2>/dev/null || echo 0)
if [ "$n" -gt 0 ]; then echo $((n-1)) > "{state}/fair-reads"; echo thermal=fair
else echo thermal=nominal; fi""",
        )
        # The automation host the check for a system alert asks: it prints the
        # tree in `tree`, which a test may replace, or ends with `automation-exit`.
        self.script(
            "automation",
            f"""echo "$*" >> "{state}/automation.calls"
[ -f "{state}/automation-hang" ] && exec sleep 30
[ -f "{state}/automation-exit" ] && exit "$(cat "{state}/automation-exit")"
cat "{state}/tree"
exit 0""",
        )
        self.write("tree", hosts.render(""))
        # What devicectl reports of the device's transport: wired unless a test
        # writes another word (an empty one is a transport that is not read).
        self.patch(
            ios_device,
            "device_transport",
            lambda device, timeout=30: (
                ((state / "transport").read_text().strip() or None)
                if (state / "transport").exists()
                else "wired"
            ),
        )
        self.script(
            "adb",
            f"""echo "$*" >> {state}/adb.calls
[ "$1" = -s ] && shift 2
case "$1" in
  connect) echo "connected to $2"; exit 0 ;;
  get-state) [ -f {state}/no-boot ] && {{ echo offline; exit 1; }}; echo device; exit 0 ;;
esac
case "$1 $2" in
  "shell getprop sys.boot_completed") [ -f {state}/no-boot ] && exit 1; echo 1 ;;
  "shell getprop init.svc.kernarium_reclaim_boot_apps") echo stopped ;;
  "shell settings get global device_provisioned") echo 1 ;;
  "shell settings get secure user_setup_complete") echo 1 ;;
  "shell cmd package resolve-activity"*) printf 'priority=0\\ncom.android.launcher3/.Launcher\\n' ;;
  "shell echo alive") [ -f {state}/silent ] || echo alive ;;
  "shell reboot") [ -f {state}/ignore-end ] || touch {state}/poweroff ;;
  "shell dumpsys dropbox --print") [ -f {state}/poweroff ] || cat {state}/dropbox 2>/dev/null ;;
  "logcat -b") case "$*" in *-d) [ -f {state}/poweroff ] || cat {state}/crash 2>/dev/null ;;
    *) : > {state}/crash ;; esac ;;
  "install -g") [ -f {state}/install-fails ] && {{ echo "Failure [x]"; exit 1; }}; echo Success ;;
  "shell am start -n org.example.cameraprobe/.Probe --ei camera "*)
    echo "${{2##* }}" > {state}/probe-camera ;;
  "shell run-as org.example.cameraprobe ls files")
    [ -f {state}/no-frame ] && {{ echo info.txt; exit 0; }}
    echo "frame.nv21 info.txt" ;;
  "shell dumpsys media.camera") cat {state}/camera-dump
    cat "{state}/live-$(cat {state}/probe-camera 2>/dev/null)" 2>/dev/null ;;
  "shell run-as org.example.cameraprobe cat files/info.txt")
    echo "orientation=90 facing=0 preview=640x480 format=17 camera=0" ;;
  "shell run-as org.example.cameraprobe head -c "*)
    cat "{state}/measure-$(cat {state}/probe-camera)" 2>/dev/null || echo "{LIT}" ;;
esac
exit 0""",
        )
        # A lit scene: a back and a front camera, each open as the dump is asked.
        self.write("camera-dump", camera_dump(BACK, FRONT))
        self.write("live-0", live_dump("0"))
        self.write("live-1", live_dump("1"))
        self.patch(cts_scene, "SETTLE_SECONDS", 0)
        self.patch(cts_scene, "POLL_SECONDS", 0.01)
        self.patch(cts_scene, "FRAME_SECONDS", 0.2)
        self.write("report.xml", xml_report(xml_module("Cam", [("c#a", "pass")])))
        self.patch(cts_tradefed, "END_SECONDS", 0.2)
        self.patch(cts_guest, "POWER_OFF_SECONDS", 0.3)
        port = free_port()
        self.spec = cts_device.DeviceSpec(
            device="device",
            app=state / "Andarium.app",
            adb=str(state / "adb"),
            iproxy="iproxy",
            release_id="r",
            label="t",
            cpus=2,
            memory_mib=1024,
            port_base=port,
            lease=(str(state / "lease"),),
            lease_wait_seconds=1,
            thermal=(str(state / "thermal"),),
            automation=(str(state / "automation"),),
            lock_wait_seconds=0.05,
            cooldown_seconds=5,
            boot_gap_seconds=0,
            nominal_hold_seconds=0,
            quiet_seconds=0,
            launch_seconds=2,
            boot_seconds=0.3,
            settle_seconds=0.1,
            active_seconds=0.2,
            heartbeat_seconds=3600,
            poll_seconds=0.02,
            lock_poll_seconds=0.01,
            cool_poll_seconds=0.02,
            hot_off_seconds=0.3,
            erase_retry_seconds=0.01,
        )
        self.device = StandInDevice(self.spec, lambda text: None, state)

    def configure(self, **changes):
        """The device with other waits than these tests' short ones."""
        self.spec = dataclasses.replace(self.spec, **changes)
        self.device = StandInDevice(self.spec, lambda text: None, self.state)

    def worker(self, *modules, stop=None):
        modules = modules or (camera_module(),)
        identity = {key: "x" for key in runner.SAME_RUN}
        identity.update(platform="ios-device", aot=True, modules=[m.key for m in modules])
        identity.update(set="release", restricted=False, suite="S")
        campaign = runner.Campaign(self.state / "campaign", identity, modules, {})
        campaign.stop = stop or Quick()
        options = types.SimpleNamespace(
            cts=self.state / "cts",
            media=None,
            java_home=self.state,
            session_minutes=60,
            allow_dark_scene=self.allow_dark_scene,
        )
        worker = runner.DeviceWorker(
            campaign,
            self.spec,
            options,
            (self.state / "shim", self.state / "cts"),
            self.device,
            self.state / "probe.apk",
        )
        self.addCleanup(worker.stop_guest)
        return worker

    def run_campaign(self, *modules):
        worker = self.worker(*modules)
        worker.run()
        self.workers = [worker]
        return worker.campaign

    @staticmethod
    def final(campaign, index=0):
        return campaign.results[campaign.jobs[index]["id"]]["final"]

    def lease_calls(self):
        calls = (self.state / "lease.calls").read_text().split("\n")
        return [line.split()[0] for line in calls if line and not line.startswith("renew")]

    def assert_given_back(self):
        """The lease is released last, no test guest is left on the device or in
        the campaign's list, and the application is not running."""
        calls = self.lease_calls()
        self.assertEqual((calls[0], calls[-1]), ("acquire", "release"))
        self.assertEqual(self.device.guests, {})
        self.assertEqual(cts_device.recorded(self.state / "campaign/device-guests.json"), [])
        self.assertEqual((self.device.live, self.device.tunnels), ({100}, []))

    def test_a_clean_row_passes_on_a_test_guest_that_is_erased(self):
        campaign = self.run_campaign()
        final = self.final(campaign)
        self.assertEqual((final["status"], final["sigill"]), ("ok", []))
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        self.assertEqual(self.device.calls[:2], ["report_slots", "install"])
        # The launch names a test guest of its own, never the ordinary one, and
        # the guest's camera switch is the row's.
        (launch,) = self.device.launches
        self.assertTrue(launch[andarium.INSTANCE_SETTING].startswith(cts_device.INSTANCE_PREFIX))
        self.assertEqual(
            (launch[andarium.AOT_SETTING], launch[andarium.HAPTICS_SETTING]),
            ("1", andarium.HAPTICS_OFF),
        )
        self.assertEqual([record["camera"] for record in self.device.seeded], [True])
        self.assertEqual(self.device.calls.count(f"erase {launch[andarium.INSTANCE_SETTING]}"), 1)
        self.assert_given_back()

    def test_a_row_without_the_camera_gets_a_guest_with_it_switched_off(self):
        rows = (camera_module("Cam"), camera_module("Off", "camera-blocked"))
        for name in ("Cam", "Off"):
            self.write(f"{name}.xml", xml_report(xml_module(name, [("c#a", "pass")])))
        self.write(
            "hook",
            f'case "$*" in *Cam*) r=Cam;; *) r=Off;; esac; cp {self.state}/$r.xml {self.state}/report.xml\n',
        )
        campaign = self.run_campaign(*rows)
        self.assertEqual([self.final(campaign, n)["status"] for n in (0, 1)], ["ok", "ok"])
        # The second row is another camera mode: another guest, which says
        # "blocked", as the row needs.
        self.assertEqual([record["camera"] for record in self.device.seeded], [True, False])
        self.assertEqual(len(self.device.launches), 2)
        self.assert_given_back()

    def test_a_lease_that_is_refused_leaves_the_row_not_run_and_the_device_alone(self):
        self.write("lease-refused")
        campaign = self.run_campaign()
        final = self.final(campaign)
        self.assertEqual((final["status"], final["modules"]), ("not-run", []))
        self.assertIn("lease was not obtained", final["error"])
        result = campaign.evaluate()
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertEqual(result["by_place"]["device:camera"], "NOT RUN")
        self.assertIn("lease was not obtained", result["not_run"][0]["reason"])
        # Nothing was done to the device, and the lease was never held.
        self.assertEqual((self.device.calls, self.device.launches), ([], []))
        self.assertEqual(self.lease_calls(), ["acquire"])

    def test_a_locked_device_is_waited_for_and_then_not_run(self):
        self.write("lock", "locked")
        campaign = self.run_campaign()
        self.assertIn("locked", self.final(campaign)["error"])
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assertEqual((self.device.calls, self.device.launches), ([], []))
        self.assertEqual(self.lease_calls(), ["acquire", "release"])

    def test_a_short_report_store_stops_the_worker_before_the_install(self):
        self.write("reports-short")
        campaign = self.run_campaign(camera_module(), camera_module("Other"))
        for index in (0, 1):
            self.assertIn("report store is short", self.final(campaign, index)["error"])
        self.assertEqual(self.device.calls, ["report_slots"])
        self.assertEqual(self.lease_calls(), ["acquire", "release"])
        # The run ends with the status the device tools share for it.
        result = campaign.evaluate()
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertEqual(
            runner.end_status(result, self.workers), ios_device_reports.EXIT_REPORTS_SHORT
        )
        self.assertIn(
            f"exit status {ios_device_reports.EXIT_REPORTS_SHORT}", " ".join(result["reasons"])
        )

    def automation_calls(self):
        path = self.state / "automation.calls"
        return path.read_text().splitlines() if path.exists() else []

    def assert_alert_stops_the_worker(self, alert, kind):
        self.write("tree", hosts.render(alert))
        campaign = self.run_campaign(camera_module(), camera_module("Other"))
        for index in (0, 1):
            final = self.final(campaign, index)
            self.assertEqual(final["status"], "not-run")
            self.assertIn(f"a system alert is up: {kind}", final["error"])
            for word in ("nvented", "Secret"):
                self.assertNotIn(word, final["error"])
        # Before the report count and the install; nothing was launched.
        self.assertEqual((self.device.calls, self.device.launches), ([], []))
        self.assertEqual(self.lease_calls(), ["acquire", "release"])
        result = campaign.evaluate()
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertIn("a system alert is up", result["not_run"][0]["reason"])

    def test_a_trust_prompt_stops_the_worker_before_anything_is_done_to_the_device(self):
        self.assert_alert_stops_the_worker(hosts.TRUST, "trust prompt")

    def test_a_local_network_prompt_stops_the_worker_before_the_install(self):
        self.assert_alert_stops_the_worker(hosts.LOCAL_NETWORK, "local network prompt")

    def test_an_unknown_alert_stops_the_worker_before_the_install(self):
        self.assert_alert_stops_the_worker(hosts.UNKNOWN, "unknown system alert")

    def test_the_host_is_asked_for_springboards_tree_before_the_install_and_each_guest(self):
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        asked = self.automation_calls()
        # The worker asks before the report count and its guest before it is
        # seeded: nothing held either of them between that question and its
        # launch, and the count moved nothing. Always a read, never a tap.
        self.assertEqual(len(asked), 2)
        for line in asked:
            self.assertEqual(
                line.split(),
                ["--device", "device", "--bundle", "com.apple.springboard"]
                + ["--timeout", "60", "tree"],
            )
        self.assertEqual(self.device.calls[:2], ["report_slots", "install"])

    def test_an_alert_that_comes_up_between_two_guests_stops_the_second(self):
        self.write("alert.tree", hosts.render(hosts.TRUST))
        self.write("hook", f'cp "{self.state}/alert.tree" "{self.state}/tree"\n')
        for name in ("Cam", "Off"):
            self.write(f"{name}.xml", xml_report(xml_module(name, [("c#a", "pass")])))
        rows = (camera_module("Cam"), camera_module("Off", "camera-blocked"))
        campaign = self.run_campaign(*rows)
        self.assertEqual(self.final(campaign, 0)["status"], "ok")
        second = self.final(campaign, 1)
        self.assertEqual(second["status"], "not-run")
        self.assertIn("a system alert is up: trust prompt", second["error"])
        # The first guest ran and was erased; the second was never seeded.
        self.assertEqual(len(self.device.launches), 1)
        self.assertEqual(self.device.calls.count("install"), 1)
        self.assert_given_back()

    def test_a_host_that_cannot_be_asked_is_noted_and_the_worker_goes_on(self):
        self.write("automation-exit", "3")
        notes = []
        self.device = StandInDevice(self.spec, notes.append, self.state)
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        line = (
            "system alert check: not made (no automation host is serving the device); "
            "the run goes on without it"
        )
        self.assertEqual(notes.count(line), 2)
        self.assertEqual(self.device.calls[:2], ["report_slots", "install"])

    def test_a_system_alert_is_a_reason_only_a_person_can_act_on(self):
        control = cts_device.DeviceControl(self.spec, lambda text: None)
        control.system_alert()  # none is up: nothing is raised
        self.write("tree", hosts.render(hosts.TRUST))
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            control.system_alert()
        self.assertTrue(caught.exception.fatal)
        self.assertTrue(caught.exception.reason.startswith("a system alert is up: trust prompt"))
        asked = self.automation_calls()
        self.assertEqual(len(asked), 2)
        self.assertTrue(all(line.endswith(" tree") for line in asked))

    def test_a_lease_lost_as_the_client_reads_the_host_makes_it_send_nothing(self):
        # The real client, which makes three device commands for one question,
        # against a fake xcrun. The lease is lost during the first (the read of
        # the host's heartbeat); the command that renews it is asked before the
        # next one, which therefore is not made.
        state = self.state
        self.script(
            "bin/xcrun",
            f"""echo "$4" >> "{state}/xcrun.calls"
touch "{state}/renew-fails"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --source) source=$2 ;;
    --destination) destination=$2 ;;
  esac
  shift
done
case "$source" in
  */state.json) echo '{{}}' > "$destination" ;;
  */outbox/*) printf '%s' '{{"ok":true,"tree":"Application, 0x1"}}' > "$destination" ;;
esac""",
        )
        notes = []
        control = cts_device.DeviceControl(
            dataclasses.replace(self.spec, automation=()), notes.append
        )
        environment = {
            "PATH": f"{state / 'bin'}:/usr/bin:/bin",
            "KERNARIUM_AUTOMATION_STATE_DIR": str(state / "client"),
        }
        control.lease.acquire(Quick())
        with unittest.mock.patch.dict(os.environ, environment):
            with self.assertRaises(cts_device.DeviceUnavailable) as caught:
                control.command(control.system_alert)
        self.assertEqual(caught.exception.reason, "the device lease was lost")
        self.assertTrue(caught.exception.fatal)
        self.assertTrue(control.lease.lost.is_set())
        self.assertEqual((state / "xcrun.calls").read_text().split(), ["from"])
        control.lease.release()
        self.assertEqual(self.lease_calls(), ["acquire", "release"])

    def real_erase(self, events):
        """The real erase, whose application is a stand-in that says when it is
        launched and erases the guest it is told to."""
        device = self.device

        class Launched:
            def __init__(inner, settings):
                inner.settings = settings

            def __enter__(inner):
                events.append("launch")
                device.guests.pop(inner.settings[andarium.INSTANCE_SETTING], None)
                return inner

            def running(inner):
                return False

            def detach(inner):
                events.append("detach")

            def __exit__(inner, *_exception):
                events.append("exit")

        launch = device.run_device_console
        device.run_device_console = lambda settings, log: (
            Launched(settings) if andarium.ERASE_SETTING in settings else launch(settings, log)
        )
        device.erase = cts_device.DeviceControl.erase.__get__(device)

    def test_an_erase_is_not_launched_under_a_system_alert(self):
        events = []
        self.real_erase(events)
        self.write("tree", hosts.render(hosts.TRUST))
        self.device.lease.acquire(Quick())
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            self.device.erase("ctscts-a", self.state / "erase.log")
        self.assertIn("a system alert is up: trust prompt", caught.exception.reason)
        self.assertEqual(events, [])
        self.device.lease.release()

    def test_an_alert_that_comes_up_during_the_install_leaves_the_earlier_guests_unerased(self):
        events, notes = [], []
        self.real_erase(events)
        self.during("install", lambda: self.write("tree", hosts.render(hosts.TRUST)))
        guests = self.state / "guests.json"
        cts_device.keep(guests, ["ctscts-a", "ctscts-b"])
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            cts_device.open_device(
                self.device, self.spec, Quick(), guests, self.state, notes.append
            )
        # The reason is the alert's, which stops the worker; the guests stay
        # recorded, and the application was not launched to erase them.
        self.assertTrue(caught.exception.reason.startswith("a system alert is up: trust prompt"))
        self.assertTrue(caught.exception.fatal)
        self.assertEqual(events, [])
        self.assertEqual(cts_device.recorded(guests), ["ctscts-a", "ctscts-b"])
        self.assertTrue(any("was not erased: a system alert is up" in note for note in notes))
        cts_device.close_device(self.device)
        self.assertEqual(self.lease_calls()[-1], "release")

    def test_an_alert_that_comes_up_during_the_install_stops_every_row(self):
        events = []
        self.real_erase(events)
        self.during("install", lambda: self.write("tree", hosts.render(hosts.TRUST)))
        worker = self.worker(camera_module(), camera_module("Other"))
        cts_device.keep(worker.guests_file, ["ctscts-a"])
        worker.run()
        campaign = worker.campaign
        for index in (0, 1):
            final = self.final(campaign, index)
            self.assertEqual(final["status"], "not-run")
            self.assertIn("a system alert is up: trust prompt", final["error"])
        self.assertEqual((self.device.launches, events), ([], []))
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assertEqual(cts_device.recorded(worker.guests_file), ["ctscts-a"])

    def test_an_alert_at_the_end_of_a_guest_leaves_it_recorded_and_launches_nothing(self):
        events = []
        self.real_erase(events)
        self.write("alert.tree", hosts.render(hosts.TRUST))
        self.write("hook", f'cp "{self.state}/alert.tree" "{self.state}/tree"\n')
        worker = self.worker()
        worker.run()
        # The row ran; the application was not launched to erase its guest.
        self.assertEqual(self.final(worker.campaign)["status"], "ok")
        self.assertEqual(events, [])
        (name,) = self.device.guests
        self.assertEqual(cts_device.recorded(worker.guests_file), [name])
        self.assertEqual(worker.campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assertEqual(self.lease_calls()[-1], "release")

    def test_an_alert_that_stops_an_erase_stops_the_next_row_before_it_waits_for_a_hold(self):
        timeline = Timeline()
        self.configure(
            clock=timeline, nominal_hold_seconds=600, cooldown_seconds=900, cool_poll_seconds=30
        )
        self.device = ReadingDevice(self.spec, lambda text: None, self.state, timeline)
        self.real_erase([])
        asked = []
        question = self.device.system_alert
        self.device.system_alert = lambda *args: (asked.append(timeline()), question(*args))[1]
        self.write("alert.tree", hosts.render(hosts.TRUST))
        self.write("hook", f'cp "{self.state}/alert.tree" "{self.state}/tree"\n')
        for name in ("Cam", "Off"):
            self.write(f"{name}.xml", xml_report(xml_module(name, [("c#a", "pass")])))
        worker = self.worker(
            camera_module("Cam"),
            camera_module("Off", "camera-blocked"),
            stop=SteppingStop(timeline),
        )
        worker.run()
        first = self.final(worker.campaign, 0)
        second = self.final(worker.campaign, 1)
        self.assertEqual(first["status"], "ok")
        self.assertEqual(second["status"], "not-run")
        self.assertIn("a system alert is up: trust prompt", second["error"])
        # The second row was not run for the reason the erase met: it did not
        # wait for the hold, which the first guest's end began, to read it again.
        self.assertLess(timeline() - asked[-1], 60)
        # The worker's start, the first guest's start and its erase, no more.
        self.assertEqual(len(asked), 3, asked)
        self.assertEqual(len(self.device.launches), 1)
        self.assertTrue(worker.unavailable.startswith("a system alert is up: trust prompt"))

    def test_the_reason_an_erase_was_refused_is_where_the_result_is_read(self):
        self.real_erase([])
        self.write("alert.tree", hosts.render(hosts.TRUST))
        self.write("hook", f'cp "{self.state}/alert.tree" "{self.state}/tree"\n')
        worker = self.worker()
        worker.run()
        campaign = worker.campaign
        reason = "a system alert is up: trust prompt"
        # The only row ran, so no row carries the reason: the folder does.
        result = campaign.write_report()
        self.assertEqual(result["unerased_why"][0][: len(reason)], reason)
        self.assertIn("not erased (a system alert is up: trust prompt", " ".join(result["reasons"]))
        saved = json.loads((campaign.directory / "result.json").read_text())
        self.assertEqual(saved["unerased_why"], result["unerased_why"])
        report = (campaign.directory / "report.md").read_text()
        self.assertIn("The device would not erase them: " + reason, report)
        self.assertIn(reason, report.split("Why:")[1].splitlines()[0])
        # A merge of the folder says it as well.
        options = types.SimpleNamespace(
            merge=[campaign.directory],
            output=campaign.directory / "merged",
            set="release",
            module=[],
            place=None,
        )
        runner.merge(options, types.SimpleNamespace(modules=(camera_module(),)), {})
        merged = json.loads((options.output / "result.json").read_text())
        self.assertEqual(merged["unerased_why"], result["unerased_why"])
        self.assertIn(reason, (options.output / "report.md").read_text())
        # Once the guest is erased the reason is no more said.
        cts_device.forget(
            worker.guests_file, worker.guests_file and cts_device.recorded(worker.guests_file)[0]
        )
        self.assertEqual(cts_device.unerased_why(worker.guests_file), [])
        # ... and a guest left later, for no reason given, does not get it.
        cts_device.remember(worker.guests_file, "ctscts-later")
        self.assertEqual(cts_device.unerased_why(worker.guests_file), [])

    def test_a_question_that_is_not_answered_in_time_refuses_the_erase_of_a_stopping_worker(self):
        self.patch(cts_device, "HURRY_ASK_SECONDS", 0.5)
        self.real_erase(events := [])
        stop = threading.Event()
        # The campaign is told to stop while the guest is brought up, and the
        # host stops answering as it does.
        self.during("pids", lambda: (self.write("automation-hang"), stop.set()))
        worker = self.worker(stop=stop)
        began = time.monotonic()
        worker.run()
        self.assertLess(time.monotonic() - began, 20)
        # The application was not started for the erase, the guest stays recorded,
        # and the reason is the worker's.
        self.assertEqual(events, [])
        (name,) = cts_device.recorded(worker.guests_file)
        self.assertIn(name, self.device.guests)
        self.assertIn("did not answer in time", worker.unavailable)
        self.assertEqual(cts_device.unerased_why(worker.guests_file), [worker.unavailable])

    def test_the_question_of_a_stopping_worker_is_bounded_by_its_stop_budget(self):
        # A stopping worker gives each step of its end HURRY_SECONDS and the
        # guest's own end twice that: the question gets the longest.
        self.assertEqual(cts_device.HURRY_ASK_SECONDS, 2 * cts_guest.HURRY_SECONDS)
        asked = []

        def question(device, **keywords):
            asked.append(keywords)

        control = cts_device.DeviceControl(self.spec, lambda text: None)
        with unittest.mock.patch.object(
            cts_device.ios_device_alert, "require_no_system_alert", question
        ):
            control.system_alert()
            control.system_alert(7)
        self.assertNotIn("seconds", asked[0])
        self.assertNotIn("refuse_on_timeout", asked[0])
        self.assertEqual((asked[1]["seconds"], asked[1]["refuse_on_timeout"]), (7, True))
        # The erase of a guest passes it on only when the worker is stopping.
        device = self.device
        self.device.lease.acquire(Quick())
        for hurried, wanted in ((False, None), (True, cts_device.HURRY_ASK_SECONDS)):
            cts_device.erase_guest(
                device,
                self.spec,
                "ctscts-a",
                self.state / "e.log",
                lambda text: None,
                1,
                hurried=hurried,
            )
            self.assertEqual(device.erase_asked[-1], wanted)
        self.device.lease.release()

    def test_every_attempt_to_erase_asks_about_an_alert_first(self):
        # An alert that comes up between two attempts stops the second.
        events, notes = [], []
        device = self.device

        class Launched:
            def __init__(inner, settings):
                inner.settings = settings

            def __enter__(inner):
                events.append("launch")
                # The first attempt leaves the guest listed, and an alert up.
                outer.write("tree", hosts.render(hosts.TRUST))
                return inner

            def running(inner):
                return False

            def detach(inner):
                pass

            def __exit__(inner, *_exception):
                pass

        outer = self
        device.run_device_console = lambda settings, log: Launched(settings)
        device.erase = cts_device.DeviceControl.erase.__get__(device)
        device.guests["ctscts-a"] = {}
        device.lease.acquire(Quick())
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            cts_device.erase_guest(
                device, self.spec, "ctscts-a", self.state / "e.log", notes.append, 3
            )
        self.assertIn("a system alert is up: trust prompt", caught.exception.reason)
        self.assertEqual(events, ["launch"])
        self.assertTrue(any("(try 1)" in note for note in notes))
        device.lease.release()

    def test_an_alert_that_comes_up_while_the_reports_are_moved_installs_nothing(self):
        # A move of the store takes minutes: the question is asked again.
        self.write("moved")
        self.during("report_slots", lambda: self.write("tree", hosts.render(hosts.TRUST)))
        campaign = self.run_campaign(camera_module(), camera_module("Other"))
        for index in (0, 1):
            final = self.final(campaign, index)
            self.assertEqual(final["status"], "not-run")
            self.assertIn("a system alert is up: trust prompt", final["error"])
        self.assertEqual((self.device.calls, self.device.launches), (["report_slots"], []))

    def test_a_guest_that_nothing_held_between_its_question_and_its_launch_asks_once(self):
        # The count moved nothing and the thermal reading did not wait: the
        # question of the start stands, and the launch is not asked for again.
        self.during("pids", lambda: self.write("tree", hosts.render(hosts.TRUST)))
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        self.assertEqual(len(self.device.launches), 1)
        self.assertEqual(len(self.automation_calls()), 2)

    def test_an_alert_that_comes_up_during_the_last_thermal_hold_gets_no_launch(self):
        # The hold made as the launch is prepared may take minutes: the device
        # is asked for an alert after it, not before.
        armed = []
        thermal = self.device.thermal

        def reading():
            if armed:
                armed.clear()
                self.write("tree", hosts.render(hosts.TRUST))
                return "fair"
            return thermal()

        self.device.thermal = reading
        self.during("pids", lambda: armed.append(True))
        campaign = self.run_campaign()
        final = self.final(campaign)
        self.assertEqual(final["status"], "not-run")
        self.assertIn("a system alert is up: trust prompt", final["error"])
        self.assertEqual(self.device.launches, [])
        self.assertEqual(len(self.automation_calls()), 3)
        self.assert_given_back()

    def test_a_guest_whose_count_moved_the_store_asks_again_before_its_launch(self):
        counts = []
        count = self.device.report_slots

        def moving():
            counts.append(True)
            moved = count()
            if len(counts) == 2:  # the guest's own count, after the worker's
                self.write("tree", hosts.render(hosts.TRUST))
                return True
            return moved

        self.device.report_slots = moving
        campaign = self.run_campaign()
        final = self.final(campaign)
        self.assertEqual(final["status"], "not-run")
        self.assertIn("a system alert is up: trust prompt", final["error"])
        self.assertEqual(self.device.launches, [])
        self.assertEqual(len(self.automation_calls()), 3)
        self.assert_given_back()

    def test_a_count_that_moved_nothing_is_not_followed_by_a_second_question(self):
        self.during("report_slots", lambda: self.write("tree", hosts.render(hosts.TRUST)))
        campaign = self.run_campaign()
        # The worker went on to the install: its next question is its guest's.
        self.assertEqual(self.device.calls[:2], ["report_slots", "install"])
        self.assertIn("a system alert is up", self.final(campaign)["error"])
        self.assertEqual(len(self.automation_calls()), 2)

    def test_a_worker_start_a_first_guest_and_its_erase_ask_three_times(self):
        self.real_erase([])
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        # Before the count, before the guest is seeded, before the erase: each
        # follows a wait or a device action the question before it did not see.
        self.assertEqual(len(self.automation_calls()), 3)
        self.assert_given_back()

    def test_a_refusal_of_the_mover_is_the_reason_and_not_a_count_that_failed(self):
        message = (
            "idevicecrashreport reaches a device only over this Mac's USB cable, and this "
            "device is reached over the network; idevicecrashreport was not started"
        )

        def refused(*_arguments, **_keywords):
            raise ios_device.NotOnCable(message)

        self.patch(ios_device_reports, "preflight", refused)
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            cts_device.DeviceControl(self.spec, lambda text: None).report_slots()
        self.assertEqual(caught.exception.reason, message)
        self.assertTrue(caught.exception.fatal)

    def test_a_device_that_is_not_on_this_macs_cable_is_not_run_before_the_install(self):
        self.write("transport", "localNetwork")
        campaign = self.run_campaign(camera_module(), camera_module("Other"))
        for index in (0, 1):
            final = self.final(campaign, index)
            self.assertEqual(final["status"], "not-run")
            self.assertIn(
                "iproxy reaches a device only over this Mac's USB cable, and this device is "
                "reached over the network; iproxy was not started",
                final["error"],
            )
        self.assertEqual((self.device.calls, self.device.launches), ([], []))
        self.assertEqual(self.lease_calls(), ["acquire", "release"])
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")

    def test_a_device_whose_transport_is_not_read_is_not_run_before_the_install(self):
        self.write("transport", "")
        campaign = self.run_campaign()
        final = self.final(campaign)
        self.assertEqual(final["status"], "not-run")
        self.assertIn("the device's transport could not be read", final["error"])
        self.assertEqual((self.device.calls, self.device.launches), ([], []))

    def test_the_tunnel_is_not_made_for_a_device_that_is_not_on_this_macs_cable(self):
        made = []
        self.patch(cts_device, "Tunnel", lambda *arguments: made.append(arguments) or "tunnel")
        control = cts_device.DeviceControl(self.spec, lambda text: None)
        control._redact = ios_device.device_pattern("device")
        self.assertEqual(control.tunnel(1234, self.state / "iproxy.log"), "tunnel")
        self.write("transport", "localNetwork")
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            control.tunnel(1234, self.state / "iproxy.log")
        self.assertTrue(caught.exception.fatal)
        self.assertIn("iproxy was not started", caught.exception.reason)
        self.assertEqual(len(made), 1)

    def test_a_device_reached_through_a_network_relay_is_not_refused_for_its_transport(self):
        # The refusal is iproxy's: a relay reaches the device by its own route, so
        # the transport is not even asked, and the rows run as on a cable.
        self.write("transport", "localNetwork")
        self.configure(relay="/bin/relay", iproxy="")
        asked = []
        self.patch(
            ios_device,
            "device_transport",
            lambda device, timeout=30: asked.append(device) or "localNetwork",
        )
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        self.assertEqual(asked, [])
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        self.assertEqual(self.device.calls[:2], ["report_slots", "install"])
        self.assert_given_back()

    def test_the_tunnel_of_a_relay_is_made_for_a_device_that_is_not_on_this_macs_cable(self):
        made = []
        self.patch(
            cts_device,
            "Tunnel",
            lambda *arguments, **keywords: made.append((arguments, keywords)) or "tunnel",
        )
        self.write("transport", "localNetwork")
        control = cts_device.DeviceControl(
            dataclasses.replace(self.spec, relay="/bin/relay", iproxy=""), lambda text: None
        )
        control._redact = ios_device.device_pattern("device")
        control.require_cable()  # the relay's own route: nothing is refused
        self.assertEqual(control.tunnel(1234, self.state / "relay.log"), "tunnel")
        ((arguments, keywords),) = made
        self.assertEqual(arguments[:3], ("/bin/relay", "device", 1234))
        self.assertEqual(keywords, {"network": True})
        # The same device on iproxy is refused, and iproxy is not made.
        usb = cts_device.DeviceControl(self.spec, lambda text: None)
        usb._redact = control._redact
        with self.assertRaises(cts_device.DeviceUnavailable) as caught:
            usb.tunnel(1234, self.state / "iproxy.log")
        self.assertTrue(caught.exception.fatal)
        self.assertEqual(len(made), 1)

    def test_the_test_guest_is_launched_in_the_language_the_spec_names(self):
        launched = []
        self.patch(
            cts_device.ios_device,
            "Console",
            lambda *arguments, **keywords: launched.append(keywords) or "console",
        )
        for spec, expected in (
            (self.spec, "(en)"),
            (dataclasses.replace(self.spec, language="zh-Hans"), "(zh-Hans)"),
        ):
            control = cts_device.DeviceControl(spec, lambda text: None)
            control._redact = ios_device.device_pattern("device")
            self.assertEqual(control.run_device_console({}, self.state / "guest.log"), "console")
            self.assertEqual(launched[-1]["arguments"], ("-AppleLanguages", expected))
        for bad in ("", "en US", "en)", "(en", "e", "-AppleLanguages"):
            with self.assertRaises(ValueError):
                cts_device.language_arguments(bad)

    def test_the_automation_command_is_an_option_of_the_device_run(self):
        stub = unittest.mock.patch.object(
            cts_scene, "build_probe", lambda directory, java: directory
        )
        stub.start()
        self.addCleanup(stub.stop)
        full = ["--place", "device:camera", "--output", "x", "--device", "d"]
        full += ["--device-lease", "lease", "--device-thermal", "thermal"]
        full += ["--device-app", "A.app", "--device-iproxy", "sh"]
        with tempfile.TemporaryDirectory() as directory:
            campaign = types.SimpleNamespace(
                directory=pathlib.Path(directory), note=lambda text: None
            )
            tools = (pathlib.Path(directory), pathlib.Path(directory))
            built = {}
            for name, arguments in (("default", []), ("named", ["--device-automation", "a 'b c'"])):
                options = runner.parse_arguments([*full, *arguments])
                worker = runner.device_worker(options, campaign, {"release_id": "r"}, "adb", tools)
                built[name] = worker.spec.automation
        self.assertEqual(built, {"default": (), "named": ("a", "b c")})

    def test_the_report_slots_are_counted_with_the_options_of_the_run(self):
        """The real count (not the stand-in's) is given the run's report
        options; without any, it moves no report."""
        calls = []

        def count(options, applications, **_):
            calls.append(options)
            return ios_device_reports.ReportSlots({}, {})

        def refuse(options, applications, **_):
            raise ios_device_reports.ReportsShort(
                "the device's report store is short of 5 free slots",
                ios_device_reports.ReportSlots({}, {}),
            )

        for chosen, expected in (
            (None, (None, False, False)),
            (
                types.SimpleNamespace(
                    device_reports_dir=pathlib.Path("d"),
                    leave_device_reports=False,
                    move_device_reports=True,
                ),
                (pathlib.Path("d"), False, True),
            ),
        ):
            self.configure(reports=chosen)
            control = cts_device.DeviceControl(self.spec, lambda text: None)
            with unittest.mock.patch.object(cts_device.ios_device_reports, "preflight", count):
                control.report_slots()
            options = calls[-1]
            self.assertEqual(
                (
                    options.device_reports_dir,
                    options.leave_device_reports,
                    options.move_device_reports,
                ),
                expected,
            )
        self.assertEqual(calls[-1].device, "device")
        control = cts_device.DeviceControl(self.spec, lambda text: None)
        with unittest.mock.patch.object(cts_device.ios_device_reports, "preflight", refuse):
            with self.assertRaises(cts_device.DeviceUnavailable) as raised:
                control.report_slots()
        self.assertEqual(
            (raised.exception.fatal, raised.exception.status),
            (True, ios_device_reports.EXIT_REPORTS_SHORT),
        )

    def test_a_guest_that_does_not_boot_is_a_failed_start_and_is_erased(self):
        self.write("no-boot")
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "boot-failed")
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        # Each attempt had a guest of its own and erased it.
        self.assertEqual(len(self.device.seeded), runner.ATTEMPTS)
        self.assert_given_back()

    def test_a_device_above_nominal_is_waited_for_and_then_no_guest_starts(self):
        self.configure(cooldown_seconds=0.2)
        self.write("thermal-state", "fair")
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "not-run")
        self.assertIn("thermal state fair", self.final(campaign)["error"])
        self.assertIn("no guest was started", self.final(campaign)["error"])
        self.assertEqual((self.device.launches, self.device.seeded), ([], []))
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assert_given_back()

    def test_a_thermal_state_that_cannot_be_read_is_not_nominal(self):
        self.write("thermal-state", "warm")
        self.assertEqual(self.device.thermal(), "unknown")
        self.write("thermal-state", "serious")
        self.assertEqual(self.device.thermal(), "serious")
        without = dataclasses.replace(self.spec, thermal=())
        self.assertEqual(StandInDevice(without, lambda text: None, self.state).thermal(), "unknown")

    def test_a_device_that_cools_before_the_bound_runs_the_row(self):
        self.write("fair-reads", "3")
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        self.assert_given_back()

    def thermal_stop(self, reads, also=":"):
        """A row whose guest the device's heat ends: the console says the
        device went to fair, and tradefed ends with the guest."""
        self.write("ends-with-guest")
        self.patch(cts_tradefed, "END_SECONDS", 10)
        self.write(
            "report.xml", xml_report(xml_module("Cam", [("c#a", "pass")], done=False, total=2))
        )
        self.write("second.xml", xml_report(xml_module("Cam", [("c#a", "pass"), ("c#b", "pass")])))
        self.write(
            "hook",
            f"""if [ -f {self.state}/tripped ]; then
  rm -f {self.state}/hang; cp {self.state}/second.xml {self.state}/report.xml
else
  touch {self.state}/tripped {self.state}/hang
  echo "Andarium thermal state: phase=change state=fair uptime=100.0" >> "$(cat {self.state}/console-path)"
  echo {reads} > {self.state}/fair-reads
  {also}
fi""",
        )

    # -- the hold of nominal after a guest ended ----------------------------

    def hold_device(self, readings=None):
        """The device with the hold's real lengths on a Timeline: 10 min of
        nominal, 15 min above it, a reading every 30 s."""
        timeline = Timeline()
        self.configure(
            clock=timeline, nominal_hold_seconds=600, cooldown_seconds=900, cool_poll_seconds=30
        )
        self.device = ReadingDevice(self.spec, lambda text: None, self.state, timeline, readings)
        return timeline

    def guest_after_a_guest(self, timeline):
        """A guest about to boot on a device whose last guest just ended, and
        the stop event whose waits move the timeline."""
        self.device.cooling = True
        self.device.lease.acquire(Quick())
        self.addCleanup(self.device.lease.release)
        guest = cts_device.DeviceGuest(
            self.spec,
            self.device,
            self.state / "guest",
            False,
            "on",
            lambda text: None,
            "n",
            self.state / "guests.json",
        )
        return guest, SteppingStop(timeline)

    def test_a_boot_after_a_guest_waits_until_the_device_held_nominal(self):
        timeline = self.hold_device(iter(()))
        guest, stop = self.guest_after_a_guest(timeline)
        start = timeline()
        guest.wait_cool(stop)
        # The first reading begins the hold and the one that completes it
        # lets the boot go on: a reading every 30 s for 10 min.
        self.assertEqual(timeline() - start, 600)
        self.assertEqual(len(self.device.reads), 21)
        self.assertEqual(self.device.reads[0], (start, "nominal"))
        self.assertFalse(self.device.cooling)

    def test_a_reading_above_nominal_starts_the_hold_again(self):
        for broken in ("fair", "unknown"):
            with self.subTest(broken):
                timeline = self.hold_device(iter(["nominal"] * 10 + [broken]))
                guest, stop = self.guest_after_a_guest(timeline)
                start = timeline()
                guest.wait_cool(stop)
                # Nominal 0..270 s, broken at 300 s, nominal again from 330 s.
                self.assertEqual(timeline() - start, 330 + 600)
                self.assertEqual(self.device.reads[10], (start + 300, broken))

    def test_a_device_that_does_not_hold_nominal_in_time_is_refused(self):
        for name, readings in (
            ("flaps", itertools.cycle(["nominal"] * 5 + ["fair"])),
            ("hot", itertools.repeat("serious")),
        ):
            with self.subTest(name):
                timeline = self.hold_device(readings)
                guest, stop = self.guest_after_a_guest(timeline)
                start = timeline()
                with self.assertRaises(cts_device.DeviceUnavailable) as raised:
                    guest.wait_cool(stop)
                reason = raised.exception.reason
                self.assertRegex(
                    reason,
                    r"^the device did not hold thermal state nominal for 10 min after the last "
                    r"guest ended within 25 min \(last reading \w+\); no guest was started$",
                )
                self.assertFalse(raised.exception.fatal)
                # The bound is the wait for nominal plus the hold: no more, and
                # no boot on the way.
                self.assertEqual(timeline() - start, 1500)
                self.assertTrue(self.device.cooling)
                self.assertFalse(self.device.hold_completed)

    def prepared(self, timeline, seconds=300):
        """The preparation of a launch between the first check and the last one: it takes time and
        reads nothing, and the device may warm while it runs."""
        timeline.now += seconds

    def test_the_hold_stays_valid_through_the_preparation_while_the_device_reads_nominal(self):
        timeline = self.hold_device(iter(()))
        guest, stop = self.guest_after_a_guest(timeline)
        guest.wait_cool(stop)
        self.prepared(timeline)
        before = timeline()
        guest.wait_cool(stop, final=True)
        # One more reading, nominal, and no new hold.
        self.assertEqual(timeline(), before)
        self.assertEqual(len(self.device.reads), 22)
        self.assertEqual(self.device.reads[-1], (before, "nominal"))
        self.assertEqual((self.device.cooling, self.device.hold_completed), (False, False))

    def test_a_device_that_warmed_during_the_preparation_holds_nominal_again_before_the_boot(self):
        # Nominal for the hold, then, as the launch is prepared, fair (or unknown): the next reading
        # is nominal again 30 s later and used to let the guest boot with no hold at all.
        for broken in ("fair", "unknown", "serious"):
            with self.subTest(broken):
                timeline = self.hold_device(iter(["nominal"] * 21 + [broken]))
                guest, stop = self.guest_after_a_guest(timeline)
                guest.wait_cool(stop)
                self.prepared(timeline)
                start = timeline()
                guest.wait_cool(stop, final=True)
                self.assertEqual(self.device.reads[21], (start, broken))
                self.assertEqual(timeline() - start, 30 + 600)
                self.assertEqual((self.device.cooling, self.device.hold_completed), (False, False))
                # And the hold it made is its own: a later guest of the run does not inherit it.
                self.device.cooling = True
                again = timeline()
                guest.wait_cool(stop)
                self.assertEqual(timeline() - again, 600)

    def test_a_reading_above_nominal_during_the_final_hold_starts_it_again(self):
        readings = iter(["nominal"] * 21 + ["fair"] + ["nominal"] * 10 + ["unknown"])
        timeline = self.hold_device(readings)
        guest, stop = self.guest_after_a_guest(timeline)
        guest.wait_cool(stop)
        self.prepared(timeline)
        start = timeline()
        guest.wait_cool(stop, final=True)
        # fair at 0 s, nominal 30..300 s, unknown at 330 s, nominal from 360 s for ten minutes.
        self.assertEqual(timeline() - start, 360 + 600)

    def test_a_device_that_does_not_hold_nominal_after_the_preparation_is_refused(self):
        for name, readings in (
            ("flaps", itertools.cycle(["nominal"] * 5 + ["fair"])),
            ("hot", itertools.repeat("serious")),
        ):
            with self.subTest(name):
                timeline = self.hold_device(itertools.chain(["nominal"] * 21, ["fair"], readings))
                guest, stop = self.guest_after_a_guest(timeline)
                guest.wait_cool(stop)
                self.prepared(timeline)
                start = timeline()
                limit, wait = start + 3600, stop.wait

                def bounded(timeout=None, wait=wait, limit=limit, timeline=timeline):
                    self.assertLess(timeline(), limit, "the final check has no bound")
                    return wait(timeout)

                stop.wait = bounded
                with self.assertRaises(cts_device.DeviceUnavailable) as raised:
                    guest.wait_cool(stop, final=True)
                self.assertRegex(
                    raised.exception.reason,
                    r"^the device did not hold thermal state nominal for 10 min after the last "
                    r"guest ended within 25 min \(last reading \w+\); no guest was started$",
                )
                # The final check has the bound of any wait for the hold, from its own start.
                self.assertEqual(timeline() - start, 1500)
                self.assertTrue(self.device.cooling)
                self.assertFalse(self.device.hold_completed)

    def test_a_guest_that_ended_after_the_first_check_is_waited_for_in_the_final_one(self):
        # No hold was made for this boot, and the device's last guest has ended since: the final
        # check holds as any check after a guest does.
        timeline = self.hold_device(iter(()))
        guest, stop = self.guest_after_a_guest(timeline)
        start = timeline()
        guest.wait_cool(stop, final=True)
        self.assertEqual(timeline() - start, 600)
        self.assertEqual(len(self.device.reads), 21)
        self.assertFalse(self.device.cooling)

    def test_the_final_check_of_a_guest_with_no_hold_needs_one_nominal_reading(self):
        # The first guest of a run, which no guest preceded: no hold, warm or not.
        timeline = self.hold_device(iter(["nominal", "fair"]))
        guest, stop = self.guest_after_a_guest(timeline)
        self.device.cooling = False
        guest.wait_cool(stop)
        self.prepared(timeline)
        start = timeline()
        guest.wait_cool(stop, final=True)
        self.assertEqual(timeline() - start, 30)

    def test_the_hold_is_ten_minutes_unless_a_run_raises_it(self):
        # The numbers are written out here, not read back from the code under test.
        self.assertEqual(cts_device.NOMINAL_HOLD_SECONDS, 600)
        field = cts_device.DeviceSpec.__dataclass_fields__["nominal_hold_seconds"]
        self.assertEqual(field.default, 600)
        full = ["--place", "device:camera", "--output", "x", "--device", "d"]
        full += ["--device-lease", "lease", "--device-thermal", "thermal"]
        full += ["--device-app", "A.app", "--device-iproxy", "sh"]
        self.assertEqual(runner.parse_arguments(full).device_nominal_hold_minutes, 10)
        with contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):
                runner.parse_arguments([*full, "--device-nominal-hold-minutes", "9"])
        for minutes in (10, 11):
            options = runner.parse_arguments([*full, "--device-nominal-hold-minutes", str(minutes)])
            self.assertEqual(options.device_nominal_hold_minutes, minutes)

    def test_a_spec_with_no_hold_of_its_own_makes_the_boot_wait_ten_minutes(self):
        timeline = Timeline()
        self.configure(clock=timeline, cooldown_seconds=900, cool_poll_seconds=30)
        # The fixture's spec turns the hold off: take the one a spec has when nothing sets it.
        kept = {
            field.name: getattr(self.spec, field.name)
            for field in dataclasses.fields(self.spec)
            if field.name != "nominal_hold_seconds"
        }
        self.spec = cts_device.DeviceSpec(**kept)
        self.device = ReadingDevice(self.spec, lambda text: None, self.state, timeline)
        guest, stop = self.guest_after_a_guest(timeline)
        start = timeline()
        guest.wait_cool(stop)
        self.assertEqual(timeline() - start, 600)
        self.assertEqual(len(self.device.reads), 21)

    def test_the_first_guest_of_a_run_needs_one_nominal_reading(self):
        timeline = self.hold_device(iter(()))
        guest, stop = self.guest_after_a_guest(timeline)
        self.device.cooling = False
        start = timeline()
        guest.wait_cool(stop)
        self.assertEqual((timeline() - start, len(self.device.reads)), (0, 1))

    def test_the_next_guest_of_a_row_boots_after_the_hold_and_the_first_at_once(self):
        """The wiring: a guest that ended sets the hold of the next one, which
        is read once more, with no new hold, as the launch is prepared."""
        timeline = Timeline()
        self.thermal_stop(2)
        self.configure(
            clock=timeline, nominal_hold_seconds=600, cooldown_seconds=900, cool_poll_seconds=30
        )
        self.device = ReadingDevice(self.spec, lambda text: None, self.state, timeline)
        worker = self.worker(stop=SteppingStop(timeline))
        worker.run()
        campaign = worker.campaign
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        first, second = self.device.launched_at
        reads = self.device.reads
        # The first guest had its two readings (asked again as its launch was
        # prepared) and no wait between them.
        before = [at for at, _ in reads if at <= first]
        self.assertEqual(len(before), 2)
        self.assertLess(before[1] - before[0], 30)
        # The hold began at the first nominal reading after the last one above
        # it (the console's fair put two there) and ended 10 min later.
        above = max(i for i, (_, state) in enumerate(reads) if state != "nominal")
        began = reads[above + 1][0]
        self.assertEqual(
            [state for _, state in reads[above - 1 : above + 2]], ["fair", "fair", "nominal"]
        )
        self.assertGreaterEqual(second - began, 600)
        self.assertLess(second - began, 600 + 30)
        self.assert_given_back()

    def test_a_device_that_warms_while_the_next_guest_is_prepared_holds_nominal_again(self):
        """The wiring: the check right before the second guest's launch reads fair, so the guest
        boots only after the device held nominal for ten minutes from the reading that followed."""
        timeline = Timeline()
        self.thermal_stop(0)
        self.configure(
            clock=timeline, nominal_hold_seconds=600, cooldown_seconds=900, cool_poll_seconds=30
        )
        # Two readings for the first guest (as it starts and as its launch is prepared), 21 for the
        # hold of the second, then fair as its launch is prepared.
        readings = iter(["nominal"] * 2 + ["nominal"] * 21 + ["fair"])
        self.device = ReadingDevice(self.spec, lambda text: None, self.state, timeline, readings)
        worker = self.worker(stop=SteppingStop(timeline))
        worker.run()
        self.assertEqual(worker.campaign.evaluate()["verdict"], "PASS")
        first, second = self.device.launched_at
        (fair_at,) = [at for at, state in self.device.reads if state == "fair"]
        # Nominal again from 30 s after the fair reading; the hold completes ten minutes later.
        self.assertGreaterEqual(second - (fair_at + 30), 600)
        self.assertLess(second - (fair_at + 30), 600 + 30)
        self.assert_given_back()

    def test_a_guest_the_heat_ended_continues_after_the_device_cooled(self):
        self.thermal_stop(2)
        campaign = self.run_campaign()
        first, second = (self.final(campaign, n) for n in (0, 1))
        # The first job ended unfinished, not lost; the continuation had a
        # guest of its own once the device was nominal again.
        self.assertEqual((first["status"], first["modules"][0]["done"]), ("ok", False))
        self.assertEqual(second["status"], "ok")
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        self.assertEqual(len(self.device.launches), 2)
        self.assert_given_back()

    def test_a_guest_past_its_time_continues_the_row_in_a_new_guest(self):
        """The guest serves its time and no longer: it is powered off, tradefed
        ends with it, and the rest of the row has a guest of its own."""
        self.write("ends-with-guest")
        self.patch(cts_tradefed, "END_SECONDS", 10)
        # The guest's time is read from a stand-in clock that the first job's
        # start moves past the limit and nothing moves after: the first guest
        # is past its time from then on and the new guest has all of its own,
        # whatever the host's load.
        started = self.state / "tripped"
        self.configure(guest_seconds=60, clock=lambda: 1000.0 + (3600 if started.exists() else 0))
        self.thermal_stop(0)
        self.write(
            "hook",
            f"""if [ -f {self.state}/tripped ]; then
  rm -f {self.state}/hang; cp {self.state}/second.xml {self.state}/report.xml
else
  touch {self.state}/tripped {self.state}/hang
fi""",
        )
        campaign = self.run_campaign()
        first, second = (self.final(campaign, n) for n in (0, 1))
        self.assertEqual((first["status"], first["modules"][0]["done"]), ("ok", False))
        self.assertEqual(second["status"], "ok")
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        self.assertEqual(len(self.device.launches), 2)
        self.assert_given_back()

    def test_a_device_that_stays_warm_leaves_the_rest_of_the_row_not_run(self):
        self.configure(cooldown_seconds=0.3)
        self.thermal_stop(10**6)
        campaign = self.run_campaign()
        first, second = (self.final(campaign, n) for n in (0, 1))
        self.assertEqual((first["status"], first["modules"][0]["done"]), ("ok", False))
        self.assertEqual(second["status"], "not-run")
        self.assertIn("thermal state fair", second["error"])
        result = campaign.evaluate()
        self.assertEqual(result["verdict"], "INCOMPLETE")
        # The row ran in part: it is not finished, and says why.
        self.assertEqual(result["incomplete"], ["Cam/arm64-v8a"])
        (error,) = result["modules"][0]["errors"]
        self.assertRegex(error, "^NOT RUN: .*thermal state fair")
        self.assertIn("NOT RUN: ", cts_verdict.render({**result, "inputs": {}}))
        # Only the first guest was started, and it was ended and erased.
        self.assertEqual(len(self.device.launches), 1)
        self.assert_given_back()

    def test_a_guest_the_device_lost_mid_row_fails_the_row_and_is_erased(self):
        self.write("hook", f"touch {self.state}/hang {self.state}/app-gone\n")
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "guest-lost")
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assertEqual(len(self.device.launches), runner.ATTEMPTS)
        self.assert_given_back()

    def test_a_guest_whose_adb_stopped_answering_is_lost(self):
        self.configure(heartbeat_seconds=0, heartbeats=2)
        # The guest answers while it boots, and is silent when the job starts.
        self.write("hook", f"touch {self.state}/hang {self.state}/silent\n")
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "guest-lost")
        self.assert_given_back()

    def test_an_illegal_instruction_stops_the_campaign_and_the_guest_is_still_erased(self):
        self.write("during", "Fatal signal 4 (SIGILL), code 1 (ILL_ILLOPC)\n")
        campaign = self.run_campaign(camera_module(), camera_module("Other"))
        self.assertTrue(self.final(campaign)["sigill"])
        self.assertEqual(campaign.evaluate()["verdict"], "FAIL")
        self.assertTrue(campaign.stop.is_set())
        self.assertTrue(list(self.state.rglob("dropbox.txt")))
        # The second row never started.
        self.assertEqual(len(self.device.launches), 1)
        self.assert_given_back()

    def test_a_system_alert_is_not_answered_and_the_row_is_not_run(self):
        self.write("alert")
        campaign = self.run_campaign(camera_module(), camera_module("Other"))
        for index in (0, 1):
            self.assertIn("system alert", self.final(campaign, index)["error"])
        # The worker went no further than the first guest.
        self.assertEqual(len(self.device.launches), 1)
        self.assert_given_back()

    def test_a_camera_that_is_not_shared_is_not_run_and_never_run_blocked(self):
        self.write("camera-denied")
        campaign = self.run_campaign()
        self.assertIn("cameras are blocked, not live", self.final(campaign)["error"])
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assert_given_back()

    def test_an_application_that_ignores_its_power_off_is_ended_by_its_process(self):
        self.write("ignore-end")
        worker = self.worker()
        self.device.lease.acquire(Quick())
        guest = worker.new_guest(self.state / "session", worker.campaign.jobs[0])
        guest.start(Quick())
        launched = guest.pid
        guest.stop()
        self.assertEqual(self.device.terminated, [launched])
        self.assertEqual(self.device.guests, {})
        self.assertEqual(self.device.live, {100})

    def test_an_erase_that_failed_is_tried_again_by_the_next_worker(self):
        self.write("erase-fails")
        worker = self.worker()
        worker.run()
        (name,) = self.device.guests
        self.assertEqual(cts_device.recorded(worker.guests_file), [name])
        self.assertEqual(self.lease_calls()[-1], "release")
        # The same folder's next worker finds the name and erases the guest
        # before it does anything else.
        (self.state / "erase-fails").unlink()
        self.device.calls.clear()
        cts_device.open_device(
            self.device,
            self.spec,
            Quick(),
            worker.guests_file,
            worker.campaign.directory,
            lambda text: None,
        )
        self.assertEqual(self.device.calls, ["report_slots", "install", f"erase {name}"])
        self.assertEqual(self.device.guests, {})
        self.assertEqual(cts_device.recorded(worker.guests_file), [])
        cts_device.close_device(self.device)

    def test_a_lost_lease_means_nothing_more_is_done_to_the_device(self):
        worker = self.worker()
        self.device.lease.acquire(Quick())
        guest = worker.new_guest(self.state / "session", worker.campaign.jobs[0])
        guest.start(Quick())
        self.device.calls.clear()
        self.device.lease.lost.set()
        guest.stop()
        # The guest's end touched no device: it left the test guest (named in
        # the folder's list) and the application for the lease's owner.
        self.assertEqual(self.device.calls, [])
        self.assertEqual(self.device.terminated, [])
        self.assertEqual(len(cts_device.recorded(worker.guests_file)), 1)
        with self.assertRaises(cts_device.DeviceUnavailable):
            worker.new_guest(self.state / "again", worker.campaign.jobs[0]).start(Quick())
        self.device.lease.lost.clear()
        self.device.live = {100}
        self.device.guests.clear()

    def adb_calls(self):
        path = self.state / "adb.calls"
        return path.read_text() if path.exists() else ""

    def test_a_line_the_console_gives_as_the_guest_ends_fails_the_campaign(self):
        self.write("late-sigill")
        campaign = self.run_campaign()
        result = campaign.evaluate()
        self.assertEqual(result["verdict"], "FAIL")
        self.assertTrue(result["sigill"])
        self.assert_given_back()

    def test_a_crash_record_is_read_before_the_heat_powers_the_guest_off(self):
        self.thermal_stop(2, also=f'echo "Fatal signal 4 (SIGILL)" > {self.state}/crash')
        campaign = self.run_campaign()
        self.assertEqual(campaign.evaluate()["verdict"], "FAIL")
        self.assert_given_back()

    def test_a_start_the_device_refused_keeps_the_crash_it_showed(self):
        self.write("alert")
        self.write("dropbox", "Fatal signal 4 (SIGILL)\n")
        campaign = self.run_campaign()
        self.assertTrue(self.final(campaign)["sigill"])
        self.assertEqual(campaign.evaluate()["verdict"], "FAIL")
        self.assert_given_back()

    def test_without_a_thermal_command_no_guest_starts(self):
        self.configure(thermal=(), cooldown_seconds=0.1)
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "not-run")
        self.assertEqual((self.device.launches, self.device.seeded), ([], []))
        self.assert_given_back()

    def test_a_thermal_command_that_fails_or_disagrees_gives_no_state(self):
        for output, status in (
            ("thermal=nominal", 1),
            ("thermal=nominal\nthermal=fair", 0),
            ("thermal=nominal\nthermal=", 0),
        ):
            self.write("thermal-output", output + "\n")
            self.write("thermal-status", str(status))
            self.assertEqual(self.device.thermal(), "unknown", (output, status))

    def test_heat_during_a_start_ends_it_before_the_guest_is_used(self):
        self.write("warms-at-start")
        campaign = self.run_campaign()
        self.assertIn("thermal state fair during the start", self.final(campaign)["error"])
        self.assertNotIn("device_provisioned", self.adb_calls())
        self.assert_given_back()

    def test_a_warm_guest_that_ignores_its_power_off_is_ended_while_tradefed_waits(self):
        self.write("ignore-end")
        self.thermal_stop(2)
        campaign = self.run_campaign()
        # Tradefed outlived the application, and so wrote what had run.
        attempts = campaign.results[campaign.jobs[0]["id"]]["attempts"]
        self.assertTrue(attempts[0]["modules"])
        self.assertTrue(self.device.terminated)
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        self.assert_given_back()

    def test_a_lease_lost_while_tradefed_runs_cuts_it_and_leaves_the_row_incomplete(self):
        self.write("hook", f"touch {self.state}/renew-fails {self.state}/hang")
        self.device.lease.renew_seconds = 0.05
        campaign = self.run_campaign()
        final = self.final(campaign)
        self.assertEqual(
            (final["status"], final["error"]), ("not-run", "the device lease was lost")
        )
        result = campaign.evaluate()
        self.assertEqual(result["verdict"], "INCOMPLETE")
        # Nothing more was done to the device: the guest is the next holder's.
        self.assertEqual(self.device.terminated, [])
        self.assertEqual([c for c in self.device.calls if c.startswith("erase")], [])
        self.assertEqual(result["unerased"], list(self.device.guests))
        self.assertEqual(self.device.tunnels, [])
        self.assertEqual(self.lease_calls()[-1], "release")

    def test_a_lease_lost_while_the_reports_are_counted_installs_nothing(self):
        self.write("lost-at-count")
        campaign = self.run_campaign()
        self.assertEqual(self.device.calls, ["report_slots"])
        self.assertEqual(self.final(campaign)["status"], "not-run")

    def test_a_lease_granted_as_the_run_is_told_to_stop_is_given_back(self):
        state = self.state

        class Told(threading.Event):
            """Set once the lease command has run as far as `asked`."""

            def wait(self, timeout=None):
                deadline = time.monotonic() + 10
                while not (state / "asked").exists() and time.monotonic() < deadline:
                    time.sleep(0.01)
                time.sleep(0.2)
                return True

        # One that was granted, and one still waiting, which may be granted as
        # it is ended.
        for after in ("exit 0", "exec sleep 30"):
            for name in ("lease.calls", "asked"):
                (state / name).unlink(missing_ok=True)
            self.script(
                "granting",
                f"""echo "$*" >> {state}/lease.calls
[ "$1" = acquire ] || exit 0
touch {state}/asked
{after}""",
            )
            lease = cts_device.Lease([str(state / "granting")], "t", 1, lambda text: None)
            with self.assertRaises(cts_device.DeviceUnavailable):
                lease.acquire(Told())
            lease.release()
            self.assertEqual(self.lease_calls(), ["acquire", "release"], after)

    def test_a_tunnel_that_did_not_come_up_gets_the_guest_no_adb_command(self):
        self.write("tunnel-refused")
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "boot-failed")
        self.assertNotIn("reboot", self.adb_calls())
        self.assertNotIn("disconnect", self.adb_calls())
        self.assert_given_back()

    def tunnel(self, program, port):
        redact = ios_device.device_pattern("d")
        return cts_device.Tunnel(str(program), "d", port, self.state / "tunnel.log", redact)

    def test_a_port_another_process_listens_on_is_not_the_tunnels(self):
        self.script("iproxy", "exec sleep 30")
        real, asked = cts_device.Tunnel.open, []

        def open_port(number):
            asked.append(number)
            # Free when it was looked at, taken by another process since.
            return len(asked) > 1 and real(number)

        self.patch(cts_device.Tunnel, "open", staticmethod(open_port))
        patcher = unittest.mock.patch.object(cts_device.Tunnel, "LISTEN_SECONDS", 0.5, create=True)
        patcher.start()
        self.addCleanup(patcher.stop)
        with socket.create_server(("127.0.0.1", 0)) as taken:
            with self.assertRaises(cts_guest.GuestError):
                with self.tunnel(self.state / "iproxy", taken.getsockname()[1]):
                    pass

    def test_a_tunnel_whose_own_process_listens_is_taken(self):
        listen = (
            "import socket, sys, time; "
            's = socket.create_server(("127.0.0.1", int(sys.argv[1].split(":")[0]))); '
            "time.sleep(30)"
        )
        self.script("iproxy", f'exec {shlex.quote(sys.executable)} -c {shlex.quote(listen)} "$3"')
        with self.tunnel(self.state / "iproxy", free_port()) as tunnel:
            process = tunnel.process
        self.assertIsNotNone(process.poll())

    def test_the_usb_tunnel_is_iproxys_own_command(self):
        tunnel = self.tunnel("iproxy", 1234)
        self.assertEqual(tunnel.command, ["iproxy", "-u", "d", "1234:1234"])
        self.assertEqual(tunnel.kind, "iproxy")

    def reserved_listener(self) -> socket.socket:
        """A listening socket on a loopback port that leaves room above it."""
        while True:
            candidate = socket.create_server(("127.0.0.1", 0))
            if candidate.getsockname()[1] < 65000:
                return candidate
            candidate.close()

    def relay_tunnel(self, program, port):
        redact = ios_device.device_pattern("d")
        log = self.state / "tunnel.log"
        return cts_device.Tunnel(str(program), "d", port, log, redact, network=True)

    def test_a_network_relay_is_run_as_program_device_port(self):
        tunnel = self.relay_tunnel("relay", 1234)
        self.assertEqual(tunnel.command, ["relay", "d", "1234"])
        self.assertEqual(tunnel.kind, "network relay")
        # The relay listens on the port itself, and the tunnel is the relay's own
        # process once it does.
        listen = (
            "import socket, sys, time; "
            's = socket.create_server(("127.0.0.1", int(sys.argv[2]))); '
            "time.sleep(30)"
        )
        self.script(
            "relay",
            f'echo "$1 $2" > {self.state}/relay.argv\n'
            f'exec {shlex.quote(sys.executable)} -c {shlex.quote(listen)} "$1" "$2"',
        )
        port = free_port()
        with self.relay_tunnel(self.state / "relay", port) as tunnel:
            self.assertTrue(tunnel.owns())
            process = tunnel.process
        self.assertEqual((self.state / "relay.argv").read_text(), f"d {port}\n")
        self.assertIsNotNone(process.poll())

    def test_a_network_relay_whose_child_listens_is_not_the_tunnels(self):
        # Keep the listening socket reserved from allocation until the child
        # inherits it, control the initial preflight so the reserved socket is
        # not rejected as already in use, and control the tunnel's clock so
        # main's Tunnel raises "did not listen" deterministically after an
        # observed ownership rejection. The child holds the socket from its
        # spawn, so nothing waits for its interpreter.
        self.script("relay", "exec sleep 300")
        sock: socket.socket | None = self.reserved_listener()
        port = sock.getsockname()[1]
        spawned: dict[str, subprocess.Popen[bytes]] = {}
        observed: list[tuple[bool, bool, int | None]] = []
        now = [0.0]
        fake_time = types.SimpleNamespace(
            monotonic=lambda: now[0],
            sleep=lambda seconds: now.__setitem__(0, now[0] + seconds),
        )
        real_start = ios_device.DeviceLog.start
        real_open = cts_device.Tunnel.open
        real_owns = cts_device.Tunnel.owns
        preflight_done = [False]

        def controlled_open(check_port):
            if not preflight_done[0]:
                preflight_done[0] = True
                return False
            return real_open(check_port)

        def close_reserved_socket() -> None:
            nonlocal sock
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass
                sock = None

        def start_with_listener(log_self, command, *, env=None):
            relay_proc = real_start(log_self, command, env=env)
            spawned["relay"] = relay_proc
            assert sock is not None
            child_fd = sock.fileno()
            spawned["child"] = subprocess.Popen(
                [sys.executable, "-c", "import time; time.sleep(300)"],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                pass_fds=(child_fd,),
            )
            close_reserved_socket()
            return relay_proc

        def spy_owns(tunnel_self):
            owned = real_owns(tunnel_self)
            child = spawned.get("child")
            relay_pid = tunnel_self.process.pid if tunnel_self.process is not None else None
            child_alive = child is not None and child.poll() is None
            observed.append((owned, child_alive, relay_pid))
            if owned is False and child_alive:
                # Advance past LISTEN_SECONDS so main's Tunnel refuses
                # deterministically on the next deadline check.
                now[0] = float(cts_device.Tunnel.LISTEN_SECONDS)
            return owned

        try:
            with (
                unittest.mock.patch.object(ios_device.DeviceLog, "start", start_with_listener),
                unittest.mock.patch.object(
                    cts_device.Tunnel, "open", staticmethod(controlled_open)
                ),
                unittest.mock.patch.object(cts_device.Tunnel, "owns", spy_owns),
                unittest.mock.patch.object(cts_device, "time", fake_time),
            ):
                with self.assertRaises(cts_guest.GuestError) as raised:
                    with self.relay_tunnel(self.state / "relay", port):
                        pass
            self.assertIn("network relay did not listen", str(raised.exception))
            self.assertTrue(
                any(owned is False and child_alive for owned, child_alive, _ in observed),
                f"expected an observed ownership rejection while child listened, got {observed}",
            )
            child = spawned["child"]
            self.assertIsNone(child.poll(), "listener child ended before test cleanup")
            self.assertNotEqual(child.pid, spawned["relay"].pid)
        finally:
            close_reserved_socket()
            for key in ("child", "relay"):
                proc = spawned.get(key)
                if proc is None:
                    continue
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=5)
                elif proc.returncode is None:
                    proc.wait(timeout=5)

    def test_a_network_relay_whose_own_child_listens_is_not_the_tunnels(self):
        # The relay is handed the listening socket, starts a child that holds
        # it and closes its own copy. Only the relay's own pid is the tunnel's.
        sock = self.reserved_listener()
        self.addCleanup(sock.close)
        port, fd = sock.getsockname()[1], sock.fileno()
        ready = self.state / "relay-listener.pid"
        relay = (
            "import os, subprocess, sys, time; "
            "fd = int(sys.argv[1]); "
            "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(300)'], "
            "pass_fds=(fd,)); "
            "os.close(fd); "
            "open(sys.argv[2] + '.new', 'w').write(str(child.pid)); "
            "os.replace(sys.argv[2] + '.new', sys.argv[2]); "
            "time.sleep(300)"
        )
        self.script(
            "relay",
            f"exec {shlex.quote(sys.executable)} -c {shlex.quote(relay)} "
            f"{fd} {shlex.quote(str(ready))}",
        )
        now = [0.0]
        fake_time = types.SimpleNamespace(
            monotonic=lambda: now[0],
            sleep=lambda seconds: now.__setitem__(0, now[0] + seconds),
        )
        real_monotonic, real_sleep = time.monotonic, time.sleep
        real_popen = subprocess.Popen
        real_open = cts_device.Tunnel.open
        real_owns = cts_device.Tunnel.owns
        relays: list[subprocess.Popen[bytes]] = []
        owned: list[bool] = []

        def hand_over_the_socket(command, *args, **kwargs):
            if command[0] != str(self.state / "relay"):
                return real_popen(command, *args, **kwargs)
            relays.append(real_popen(command, *args, pass_fds=(fd,), **kwargs))
            sock.close()
            return relays[-1]

        def open_once_the_child_holds_it(check_port):
            if not relays:
                return False
            hang = real_monotonic() + 120
            while not ready.exists():
                self.assertIsNone(relays[0].poll(), "the relay ended early")
                self.assertLess(real_monotonic(), hang, "the relay started no child")
                real_sleep(0.01)
            return real_open(check_port)

        def spy_owns(tunnel_self):
            owned.append(real_owns(tunnel_self))
            if not owned[-1]:
                now[0] = float(cts_device.Tunnel.LISTEN_SECONDS)
            return owned[-1]

        try:
            with (
                unittest.mock.patch.object(subprocess, "Popen", hand_over_the_socket),
                unittest.mock.patch.object(
                    cts_device.Tunnel, "open", staticmethod(open_once_the_child_holds_it)
                ),
                unittest.mock.patch.object(cts_device.Tunnel, "owns", spy_owns),
                unittest.mock.patch.object(cts_device, "time", fake_time),
            ):
                with self.assertRaises(cts_guest.GuestError) as raised:
                    with self.relay_tunnel(self.state / "relay", port):
                        pass
            self.assertIn("network relay did not listen", str(raised.exception))
            self.assertEqual(owned, [False])
            child = ready.read_text()
            listening = subprocess.run(
                [cts_device.LSOF, "-nP", "-a", "-p", child, f"-iTCP:{port}", "-sTCP:LISTEN", "-t"],
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(listening.stdout.split(), [child])
        finally:
            if ready.exists():
                with contextlib.suppress(ProcessLookupError):
                    os.kill(int(ready.read_text()), signal.SIGKILL)

    def test_device_log_start_failure_terminates_and_reaps_the_process(self):
        spawned: list[subprocess.Popen[bytes]] = []
        real_popen = subprocess.Popen

        def capture_popen(*args, **kwargs):
            proc = real_popen(*args, **kwargs)
            spawned.append(proc)
            return proc

        output = io.BytesIO()
        capture = ios_device.DeviceLog(output, re.compile(r"never"))
        try:
            with (
                unittest.mock.patch.object(subprocess, "Popen", capture_popen),
                unittest.mock.patch.object(
                    threading.Thread,
                    "start",
                    side_effect=RuntimeError("can't start new thread"),
                ),
            ):
                with self.assertRaisesRegex(RuntimeError, "can't start new thread"):
                    capture.start([sys.executable, "-c", "import time; time.sleep(300)"])
            self.assertEqual(len(spawned), 1)
            proc = spawned[0]
            self.assertIsNone(capture.reader)
            self.assertIsNotNone(proc.poll(), "process stayed alive after reader start failure")
            assert proc.stdout is not None
            self.assertTrue(proc.stdout.closed, "stdout pipe stayed open after setup failure")
            capture.finish()
        finally:
            for proc in spawned:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=5)
                if proc.stdout is not None and not proc.stdout.closed:
                    proc.stdout.close()

    def test_device_log_start_interrupted_with_its_reader_waiting_ends_the_tool_first(self):
        # The interrupt lands while the reader waits for the tool's next line.
        # Closing the pipe would wait for that read, so the tool is ended
        # first; a child of the tool that keeps the pipe open is not waited for.
        line = "print(holder, flush=True); time.sleep(60)"
        for name, holds in (("the tool alone", False), ("a child keeps the pipe", True)):
            with self.subTest(name):
                script = (
                    "import subprocess, sys, time; holder = 0; "
                    + (
                        "holder = subprocess.Popen([sys.executable, '-c', "
                        "'import time; time.sleep(60)']).pid; "
                        if holds
                        else ""
                    )
                    + line
                )
                self.interrupt_a_started_device_log(script, holds)

    def interrupt_a_started_device_log(self, script: str, holds: bool) -> None:
        output = io.BytesIO()
        capture = ios_device.DeviceLog(output, re.compile(rb"never"))
        spawned: list[subprocess.Popen[bytes]] = []
        readers: list[threading.Thread] = []
        real_popen = subprocess.Popen
        real_start = threading.Thread.start

        def capture_popen(*args, **kwargs):
            spawned.append(real_popen(*args, **kwargs))
            return spawned[-1]

        def start_then_interrupt(thread):
            real_start(thread)
            readers.append(thread)
            deadline = time.monotonic() + 30
            while b"\n" not in output.getvalue() and time.monotonic() < deadline:
                time.sleep(0.01)
            raise KeyboardInterrupt

        try:
            with (
                unittest.mock.patch.object(subprocess, "Popen", capture_popen),
                unittest.mock.patch.object(threading.Thread, "start", start_then_interrupt),
            ):
                with self.assertRaises(KeyboardInterrupt):
                    capture.start([sys.executable, "-c", script])
            self.assertIsNone(capture.reader)
            self.assertEqual(spawned[0].poll(), -signal.SIGTERM)
            self.assertEqual(readers[0].is_alive(), holds)
        finally:
            holder = output.getvalue().split()
            if holds and holder:
                with contextlib.suppress(ProcessLookupError):
                    os.kill(int(holder[0]), signal.SIGKILL)
            for proc in spawned:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5)
            for reader in readers:
                reader.join(timeout=30)

    def test_a_network_relay_that_ended_is_named_as_one(self):
        self.script("relay", "exit 3")
        with self.assertRaises(cts_guest.GuestError) as raised:
            with self.relay_tunnel(self.state / "relay", free_port()):
                pass
        self.assertEqual(str(raised.exception), "network relay ended with status 3")

    def test_the_device_has_the_relay_as_its_tunnel_when_it_names_one(self):
        def tunnel(spec):
            control = cts_device.DeviceControl(spec, lambda text: None)
            control._redact = ios_device.device_pattern("device")
            return control.tunnel(1234, self.state / "t")

        usb = tunnel(self.spec)
        self.assertEqual(
            (usb.kind, usb.command), ("iproxy", ["iproxy", "-u", "device", "1234:1234"])
        )
        net = tunnel(dataclasses.replace(self.spec, relay="/bin/relay"))
        self.assertEqual(
            (net.kind, net.command), ("network relay", ["/bin/relay", "device", "1234"])
        )

    def test_a_guest_left_on_the_device_keeps_the_verdict_from_passing(self):
        self.write("erase-fails")
        campaign = self.run_campaign()
        (name,) = self.device.guests
        result = campaign.evaluate()
        self.assertEqual((result["verdict"], result["unerased"]), ("INCOMPLETE", [name]))
        self.assertEqual(result["by_place"]["device:camera"], "INCOMPLETE")
        self.assertEqual(self.device.calls.count(f"erase {name}"), cts_device.ERASE_ATTEMPTS)
        campaign.write_report()
        self.assertIn(name, (campaign.directory / "report.md").read_text())
        # A list that cannot be read is not a list of none.
        (campaign.directory / "device-guests.json").write_text("{")
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")

    def test_a_listing_that_failed_does_not_say_the_guest_is_gone(self):
        answer = subprocess.CompletedProcess([], 1, '{"result":{"files":[]}}', "failed")
        self.patch(cts_device, "run", lambda *_: answer)
        with self.assertRaises(cts_guest.GuestError):
            cts_device.DeviceControl.instances(self.device)

    def test_a_failed_tool_puts_no_device_selector_in_a_reason(self):
        self.spec = dataclasses.replace(self.spec, device="SELECTOR-1")

        def fail(*_args):
            raise subprocess.CalledProcessError(7, ["devicectl", "--device", "SELECTOR-1"])

        self.patch(andarium, "require_automation_app", lambda app: None)
        self.patch(andarium, "require_launched_identifier", lambda app: None)
        self.patch(ios_device, "install_app", fail)
        with self.assertRaises(cts_device.DeviceUnavailable) as raised:
            cts_device.DeviceControl(self.spec, lambda text: None).install()
        self.assertEqual(raised.exception.reason, "the application was not installed (exit 7)")
        self.script("refusing", "echo SELECTOR-1; echo SELECTOR-1 >&2; exit 75")
        lease = cts_device.Lease([str(self.state / "refusing")], "t", 60, lambda text: None)
        with self.assertRaises(cts_device.DeviceUnavailable) as raised:
            lease.acquire(Quick())
        self.assertNotIn("SELECTOR", raised.exception.reason)
        failed = subprocess.CalledProcessError(7, ["devicectl", "SELECTOR-1"])
        self.assertEqual(self.worker().describe(failed), "exit 7")

    def test_rows_in_which_no_test_ran_are_listed_with_why(self):
        self.write("no-boot")
        rows = (camera_module(), camera_module("Other"), camera_module("Third"))
        campaign = self.run_campaign(*rows)
        reasons = {item["key"]: item.get("reason") for item in campaign.evaluate()["not_run"]}
        self.assertEqual(sorted(reasons), sorted(row.key for row in rows))
        self.assertEqual(reasons[rows[0].key], "every attempt at it failed (boot-failed)")
        self.assertTrue(all(reasons.values()), reasons)

    def after(self, command, act):
        """Runs `act` once the guest has answered `command`: the device does
        what it does while the worker waits for an answer."""
        shell = cts_device.DeviceGuest.shell

        def answered(guest, words, **kwargs):
            result = shell(guest, words, **kwargs)
            if words == command:
                act(guest)
            return result

        self.patch(cts_device.DeviceGuest, "shell", answered)

    @staticmethod
    def warm(guest):
        with guest.log_path.open("a") as log:
            log.write("Andarium thermal state: phase=change state=fair uptime=3.0\n")

    def lose_lease(self, *_):
        """The lease is gone from here on, which only asking its owner shows:
        its renewal thread is a minute away."""
        self.write("renew-fails")

    def during(self, name, act):
        """Runs `act` while the stand-in device answers the query `name`."""
        query = getattr(self.device, name)

        def answered(*args):
            act()
            return query(*args)

        setattr(self.device, name, answered)

    def test_a_lease_lost_while_the_processes_are_listed_launches_nothing(self):
        self.during("pids", self.lose_lease)
        campaign = self.run_campaign()
        self.assertEqual(self.device.launches, [])
        self.assertEqual(self.final(campaign)["status"], "not-run")
        self.assertEqual(self.lease_calls()[-1], "release")

    def erasing(self, events, listed, *, process):
        """The real erase, whose application shows a `process` or none, and
        whose listing answers `listed` as the lease goes."""
        device = self.device
        launch = device.run_device_console

        class Erasing:
            def __enter__(inner):
                device.live = {100, 999} if process else {100}
                return inner

            def running(inner):
                return process

            def detach(inner):
                events.append("detach")

            def __exit__(inner, *_exception):
                events.append("exit")

        device.run_device_console = lambda settings, log: (
            Erasing() if andarium.ERASE_SETTING in settings else launch(settings, log)
        )
        device.erase = cts_device.DeviceControl.erase.__get__(device)

        def listing():
            events.append("list")
            self.lose_lease()
            return listed(device)

        device.instances = listing
        device.terminate = lambda _pid: events.append("terminate")

    def assert_left_recorded(self, campaign):
        (name,) = self.device.guests
        self.assertEqual(cts_device.recorded(self.state / "campaign/device-guests.json"), [name])
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")

    def test_a_lease_lost_while_an_erase_lists_the_guests_stops_the_erase(self):
        events = []
        self.erasing(events, lambda device: set(device.guests), process=True)
        campaign = self.run_campaign()
        # No second listing and no termination: the console is only let go.
        self.assertEqual(events, ["list", "detach", "exit"])
        self.assert_left_recorded(campaign)

    def test_an_erase_listed_as_the_lease_went_is_not_accepted(self):
        events = []
        self.erasing(events, lambda device: set(), process=False)
        campaign = self.run_campaign()
        self.assertEqual(events, ["list", "detach", "exit"])
        self.assert_left_recorded(campaign)

    def test_a_lease_lost_while_the_application_is_looked_up_ends_nothing(self):
        self.write("ignore-end")
        self.patch(cts_guest, "HURRY_SECONDS", 0.2)
        worker = self.worker()
        self.device.lease.acquire(Quick())
        guest = worker.new_guest(self.state / "session", worker.campaign.jobs[0])
        guest.start(Quick())
        self.during("pids", self.lose_lease)
        guest.pid = None
        guest.stop()
        self.assertEqual(self.device.terminated, [])
        self.assertEqual(len(self.device.detached), 1)
        self.assertEqual(len(cts_device.recorded(worker.guests_file)), 1)
        self.device.lease.release()

    def test_a_lease_lost_while_the_guest_is_read_starts_no_tradefed(self):
        self.write("hook", f"touch {self.state}/tradefed-ran")
        self.after("logcat -b all -c", self.lose_lease)
        campaign = self.run_campaign()
        self.assertFalse((self.state / "tradefed-ran").exists())
        self.assertEqual(self.final(campaign)["status"], "not-run")

    def test_a_lease_lost_while_the_application_is_verified_installs_nothing(self):
        ran = []

        def tool(command, **_):
            ran.append("codesign" if command[0] == "codesign" else "devicectl")
            self.lose_lease()
            return subprocess.CompletedProcess(command, 0)

        self.patch(andarium, "require_automation_app", lambda app: None)
        self.patch(andarium, "require_launched_identifier", lambda app: None)
        self.patch(
            ios_device,
            "subprocess",
            types.SimpleNamespace(run=tool, DEVNULL=subprocess.DEVNULL),
        )
        self.device.lease.acquire(Quick())
        with self.assertRaises(cts_device.DeviceUnavailable):
            cts_device.DeviceControl.install(self.device)
        self.assertEqual(ran, ["codesign"])
        self.device.lease.release()

    def test_a_lost_lease_gives_the_report_store_no_command(self):
        ran = []

        def tool(command, timeout, what):
            ran.append(what)
            raise ios_device.DeviceError("there is no device")

        self.patch(ios_device_reports, "run_tool", tool)
        self.device.lease.acquire(Quick())
        self.lose_lease()
        with self.assertRaises(cts_device.DeviceUnavailable):
            cts_device.DeviceControl.report_slots(self.device)
        self.assertEqual(ran, [])
        self.device.lease.release()

    def test_heat_during_the_last_boot_query_provisions_nothing(self):
        self.after("getprop sys.boot_completed", self.warm)
        campaign = self.run_campaign()
        self.assertNotIn("device_provisioned", self.adb_calls())
        self.assertNotIn("stayon", self.adb_calls())
        self.assertIn("thermal state fair during the start", self.final(campaign)["error"])
        self.assert_given_back()

    def test_heat_between_the_provisioning_commands_ends_them(self):
        self.after("settings get global device_provisioned", self.warm)
        campaign = self.run_campaign()
        self.assertNotIn("user_setup_complete", self.adb_calls())
        self.assertNotIn("stayon", self.adb_calls())
        self.assertIn("thermal state fair during the start", self.final(campaign)["error"])
        self.assert_given_back()

    def test_heat_while_the_boot_records_are_read_applies_no_settings(self):
        self.after("dumpsys dropbox --print", self.warm)
        campaign = self.run_campaign()
        self.assertNotIn("stayon", self.adb_calls())
        self.assertIn("thermal state fair during the start", self.final(campaign)["error"])
        self.assert_given_back()

    def test_a_device_that_warmed_as_the_launch_was_prepared_gets_no_launch(self):
        self.configure(cooldown_seconds=0.1)
        self.during("pids", lambda: self.write("thermal-state", "fair"))
        campaign = self.run_campaign()
        self.assertEqual(self.device.launches, [])
        self.assertEqual(self.final(campaign)["status"], "not-run")
        self.assert_given_back()

    def test_heat_while_the_guest_is_read_before_a_job_starts_no_tradefed(self):
        self.write("hook", f"touch {self.state}/tradefed-ran")
        self.after("logcat -b all -c", self.warm)
        campaign = self.run_campaign()
        self.assertFalse((self.state / "tradefed-ran").exists())
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assert_given_back()

    def test_a_lease_that_cannot_be_renewed_is_lost(self):
        self.write("renew-fails")
        lease = cts_device.Lease(
            [str(self.state / "lease")], "t", 1, lambda text: None, renew_seconds=0.05
        )
        lease.acquire(Quick())
        self.assertTrue(lease.lost.wait(5))
        lease.release()
        self.assertEqual(self.lease_calls(), ["acquire", "release"])

    # -- the scene in front of the lenses ----------------------------------

    def adb_words(self):
        return (self.state / "adb.calls").read_text()

    def report(self, campaign):
        campaign.write_report()
        return (campaign.directory / "report.md").read_text()

    def test_a_lit_scene_is_measured_on_every_lens_and_listed_in_the_report(self):
        self.write("hook", f"touch {self.state}/tradefed-ran")
        campaign = self.run_campaign()
        self.assertTrue((self.state / "tradefed-ran").exists())
        self.assertEqual(campaign.evaluate()["verdict"], "PASS")
        report = self.report(campaign)
        self.assertIn("- camera scene: looked at 1 time(s) before camera tests\n", report)
        self.assertIn(
            f"- {campaign.jobs[0]['id']}: back: mean 125, 0% black, ISO 100, 8.3 ms; "
            "front: mean 125, 0% black, ISO 100, 8.3 ms",
            report,
        )
        words = self.adb_words()
        for index in (0, 1):
            self.assertIn(f"--ei camera {index}", words)
        # The probe leaves nothing behind, and no picture ever leaves the guest.
        self.assertIn("uninstall org.example.cameraprobe", words)
        lines = words.splitlines()
        measured = max(at for at, line in enumerate(lines) if "head -c" in line)
        self.assertIn(
            "rm -f files/frame.nv21 files/frame.tmp files/info.txt", "\n".join(lines[measured:])
        )
        self.assertNotRegex(words, r"(?m)^-s \S+ (pull|exec-out)\b")
        self.assert_given_back()

    def test_a_dark_lens_ends_the_run_before_any_camera_test(self):
        self.write("measure-0", DARK)
        self.write("hook", f"touch {self.state}/tradefed-ran")
        worker = self.worker()
        worker.run()
        campaign = worker.campaign
        self.assertFalse((self.state / "tradefed-ran").exists())
        self.assertTrue(campaign.stop.is_set())
        self.assertEqual(
            worker.refused_scene,
            "no camera test ran because the back lens sees a dark or covered scene: turn the "
            "device so that its back sees a lit room, take off what covers it, and run the same "
            "command again (--allow-dark-scene starts anyway)",
        )
        # Nothing counts as an attempt: the next run starts the row afresh.
        self.assertEqual(campaign.results.get(campaign.jobs[0]["id"], {}).get("final"), None)
        self.assertEqual(campaign.results.get(campaign.jobs[0]["id"], {}).get("attempts", []), [])
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assertIn(worker.refused_scene, (campaign.directory / "campaign.log").read_text())
        self.assert_given_back()

    def test_the_switch_runs_on_a_dark_scene_and_marks_every_camera_result(self):
        self.write("measure-1", DARK)
        self.allow_dark_scene = True
        for name in ("Cam", "Api"):
            self.write(f"{name}.xml", xml_report(xml_module(name, [("c#a", "pass")])))
        self.write(
            "hook",
            f'case "$*" in *Api*) r=Api;; *) r=Cam;; esac; cp {self.state}/$r.xml {self.state}/report.xml\n',
        )
        campaign = self.run_campaign(camera_module("Cam"), camera_module("Api"))
        self.assertEqual([self.final(campaign, n)["status"] for n in (0, 1)], ["ok", "ok"])
        report = self.report(campaign)
        self.assertIn("DARK at 2: front; run with --allow-dark-scene", report)
        for job in campaign.jobs:
            self.assertIn(f"| | DARK SCENE before {job['id']}: front |", report)
        self.assertEqual(report.count("| | run with --allow-dark-scene |"), 2)

    def test_a_scene_that_turns_dark_later_is_named_and_the_run_goes_on(self):
        for name in ("Cam", "Api"):
            self.write(f"{name}.xml", xml_report(xml_module(name, [("c#a", "pass")])))
        # The scene goes dark while the first row's tests run.
        self.write(
            "hook",
            f'case "$*" in *Api*) r=Api;; *) r=Cam; echo "{DARK}" > {self.state}/measure-0;; esac\n'
            f"cp {self.state}/$r.xml {self.state}/report.xml\n",
        )
        campaign = self.run_campaign(camera_module("Cam"), camera_module("Api"))
        self.assertEqual([self.final(campaign, n)["status"] for n in (0, 1)], ["ok", "ok"])
        result = campaign.evaluate()
        # A dark scene is no failure of its own.
        self.assertEqual(result["verdict"], "PASS")
        report = self.report(campaign)
        later = next(j["id"] for j in campaign.jobs if "Api" in j["units"][0]["key"])
        self.assertIn("looked at 2 time(s) before camera tests; DARK at 1: back\n", report)
        self.assertIn(f"| | DARK SCENE before {later}: back |", report)
        self.assertNotIn("--allow-dark-scene", report)
        self.assertEqual(report.count("DARK SCENE before"), 1)

    def test_a_row_with_the_camera_switched_off_is_not_looked_at(self):
        self.write("measure-0", DARK)
        campaign = self.run_campaign(camera_module("Cam", "camera-blocked"))
        self.assertEqual(self.final(campaign)["status"], "ok")
        self.assertNotIn("cameraprobe", self.adb_words())
        self.assertNotIn("camera scene", self.report(campaign).lower())

    def test_a_scene_that_cannot_be_looked_at_runs_no_camera_test(self):
        self.write("install-fails")
        self.write("hook", f"touch {self.state}/tradefed-ran")
        campaign = self.run_campaign()
        self.assertFalse((self.state / "tradefed-ran").exists())
        final = self.final(campaign)
        self.assertEqual(final["status"], "runner-error")
        self.assertIn(
            "the scene was not looked at: cannot install the camera probe", final["error"]
        )
        self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")
        self.assert_given_back()

    def test_the_switch_runs_although_the_scene_cannot_be_looked_at(self):
        self.write("install-fails")
        self.allow_dark_scene = True
        campaign = self.run_campaign()
        self.assertEqual(self.final(campaign)["status"], "ok")
        report = self.report(campaign)
        self.assertIn("not every look was possible; run with --allow-dark-scene", report)
        self.assertIn(": no camera was looked at", report)

    def test_a_lease_lost_during_the_look_leaves_the_row_not_run(self):
        self.write("hook", f"touch {self.state}/tradefed-ran")
        self.after("input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard", self.lose_lease)
        campaign = self.run_campaign()
        self.assertFalse((self.state / "tradefed-ran").exists())
        # One attempt, not run for the lease: not a tooling error first.
        attempts = campaign.results[campaign.jobs[0]["id"]]["attempts"]
        self.assertEqual([attempt["status"] for attempt in attempts], ["not-run"])
        self.assertIn("lease was lost", self.final(campaign)["error"])

    def test_the_run_ends_with_the_refusal_after_its_report(self):
        self.write("measure-0", DARK)
        jdk = self.state / "jdk"
        self.script("jdk/bin/java", "exit 0")
        self.patch(runner, "check_suite", lambda cts, suite: None)
        self.patch(runner.boot_android, "resolve_executable", lambda *a, **k: "adb")
        self.patch(cts_tradefed, "install_tools", lambda directory, adb: self.state / "shim")
        self.patch(runner.signal, "signal", lambda *a: None)
        made = []

        def device_worker(options, campaign, identity, adb, tools):
            made.append(
                runner.DeviceWorker(
                    campaign, self.spec, options, tools, self.device, self.state / "probe.apk"
                )
            )
            return made[0]

        self.patch(runner, "device_worker", device_worker)
        identity = {key: "x" for key in runner.SAME_RUN}
        identity.update(platform="ios-device", aot=True, modules=["Cam"])
        identity.update(set="release", restricted=False, suite="S")
        options = types.SimpleNamespace(
            report=False,
            retry_errors=False,
            cts=self.state / "cts",
            java_home=jdk,
            media=None,
            adb="adb",
            guest_wrapper="",
            guests=1,
            session_minutes=60,
            allow_dark_scene=False,
        )
        output = self.state / "run"
        with self.assertRaises(runner.CampaignError) as raised:
            runner.run_folder(options, None, {}, self.state, (camera_module(),), identity, output)
        self.assertEqual(str(raised.exception), made[0].refused_scene)
        self.assertIn("the back lens sees", str(raised.exception))
        self.assertIn("INCOMPLETE", (output / "report.md").read_text())

    def test_a_merged_verdict_says_what_each_folder_saw(self):
        self.write("measure-0", DARK)
        self.allow_dark_scene = True
        campaign = self.run_campaign()
        options = types.SimpleNamespace(
            merge=[campaign.directory],
            output=campaign.directory / "merged",
            set="release",
            module=[],
            place=None,
        )
        runner.merge(options, types.SimpleNamespace(modules=(camera_module(),)), {})
        merged = json.loads((options.output / "result.json").read_text())
        self.assertEqual(
            [(scene["dark"], scene["allowed"]) for scene in merged["scenes"]], [(["back"], True)]
        )
        self.assertIn("DARK at 1: back", (options.output / "report.md").read_text())

    def test_the_look_of_a_job_that_never_finished_is_still_reported(self):
        self.allow_dark_scene = True
        self.write("measure-0", DARK)
        # The run is told to stop as the job's tradefed starts.
        worker = self.worker()
        self.write("hook", f"touch {self.state}/tradefed-ran; sleep 30")
        threading.Thread(
            target=lambda: (
                self.wait_for(lambda: (self.state / "tradefed-ran").exists()),
                worker.campaign.stop.set(),
            ),
            daemon=True,
        ).start()
        worker.run()
        campaign = worker.campaign
        self.assertEqual(campaign.results[campaign.jobs[0]["id"]].get("final"), None)
        self.assertIn("DARK at 1: back", self.report(campaign))

    def wait_for(self, done):
        deadline = time.monotonic() + 20
        while not done() and time.monotonic() < deadline:
            time.sleep(0.05)


class DeviceRun(unittest.TestCase):
    """What a device campaign is, apart from its worker: its options, the
    application it installs, its folder and its place in the release verdict."""

    modules = (module("M"), camera_module())

    def run(self, result=None):
        with contextlib.redirect_stdout(io.StringIO()):
            return super().run(result)

    def test_the_options_of_a_device_run_name_its_device_and_application(self):
        base = ["--place", "device:camera", "--output", "x"]
        base += ["--device-lease", "lease", "--device-thermal", "thermal"]
        full = [*base, "--device", "d", "--device-app", "A.app"]
        options = runner.parse_arguments(full)
        self.assertEqual(runner.place_of(options), "device:camera")
        self.assertEqual((options.device, options.device_cpus), ("d", 6))
        self.assertEqual(options.device_guest_minutes, 120)
        with self.assertRaises(SystemExit):
            runner.parse_arguments([*full, "--device-guest-minutes", "0"])
        with unittest.mock.patch.dict(os.environ, {"UML_ANDROID_CTS_DEVICE": "from-env"}):
            from_env = runner.parse_arguments([*base, "--device-app", "A.app"])
            self.assertEqual(from_env.device, "from-env")
        with contextlib.redirect_stderr(io.StringIO()):
            for bad in (base, [*full, "--guests", "2"], [*full, "--device-memory-mib", "512"]):
                with self.assertRaises(SystemExit):
                    runner.parse_arguments(bad)
        # A plan and a merge need neither; a report needs the application (the
        # folder's identity holds its digest) and no device.
        runner.parse_arguments(["--place", "device:camera", "--dry-run"])
        runner.parse_arguments([*base, "--merge", "a", "b"])
        runner.parse_arguments([*base, "--report", "--device-app", "A.app"])

    def test_the_nominal_hold_option_only_raises_the_hold_of_a_run(self):
        stub = unittest.mock.patch.object(
            cts_scene, "build_probe", lambda directory, java: directory
        )
        stub.start()
        self.addCleanup(stub.stop)
        full = ["--place", "device:camera", "--output", "x", "--device", "d"]
        full += ["--device-lease", "lease", "--device-thermal", "thermal"]
        full += ["--device-app", "A.app", "--device-iproxy", "sh"]
        floor = cts_device.NOMINAL_HOLD_SECONDS // 60
        self.assertEqual(runner.parse_arguments(full).device_nominal_hold_minutes, floor)
        with contextlib.redirect_stderr(io.StringIO()) as complaint:
            for less in (floor - 1, 0, -5):
                with self.assertRaises(SystemExit):
                    runner.parse_arguments([*full, "--device-nominal-hold-minutes", str(less)])
        self.assertIn(f"--device-nominal-hold-minutes is at least {floor}", complaint.getvalue())
        options = runner.parse_arguments([*full, "--device-nominal-hold-minutes", str(floor + 5)])
        with tempfile.TemporaryDirectory() as directory:
            campaign = types.SimpleNamespace(
                directory=pathlib.Path(directory), note=lambda text: None
            )
            tools = (pathlib.Path(directory), pathlib.Path(directory))
            worker = runner.device_worker(options, campaign, {"release_id": "r"}, "adb", tools)
        self.assertEqual(worker.spec.nominal_hold_seconds, 60 * (floor + 5))
        # A spec made with no hold of its own has the floor (the tests say less).
        field = cts_device.DeviceSpec.__dataclass_fields__["nominal_hold_seconds"]
        self.assertEqual(field.default, 60 * floor)

    def test_the_relay_option_replaces_the_usb_tunnel_program(self):
        stub = unittest.mock.patch.object(
            cts_scene, "build_probe", lambda directory, java: directory
        )
        stub.start()
        self.addCleanup(stub.stop)
        full = ["--place", "device:camera", "--output", "x", "--device", "d"]
        full += ["--device-lease", "lease", "--device-thermal", "thermal", "--device-app", "A.app"]
        self.assertEqual(runner.parse_arguments(full).device_relay, "")
        with tempfile.TemporaryDirectory() as directory:
            campaign = types.SimpleNamespace(
                directory=pathlib.Path(directory), note=lambda text: None
            )
            tools = (pathlib.Path(directory), pathlib.Path(directory))

            def made(*given):
                options = runner.parse_arguments([*full, *given])
                return runner.device_worker(options, campaign, {"release_id": "r"}, "adb", tools)

            usb = made("--device-iproxy", "sh").spec
            self.assertEqual((usb.iproxy, usb.relay), (shutil.which("sh"), ""))
            net = made("--device-relay", "sh", "--device-iproxy", "no-such-iproxy").spec
            self.assertEqual((net.iproxy, net.relay), ("", shutil.which("sh")))
            with self.assertRaises(runner.CampaignError) as raised:
                made("--device-relay", "no-such-relay")
            self.assertIn("no no-such-relay program", str(raised.exception))

    def test_a_run_on_the_device_needs_a_lease_and_a_thermal_command(self):
        asked = ["--place", "device:camera", "--output", "x", "--device", "d"]
        asked += ["--device-app", "A.app"]
        with unittest.mock.patch.dict(os.environ):
            for name in ("UML_ANDROID_CTS_DEVICE_LEASE", "UML_ANDROID_CTS_DEVICE_THERMAL"):
                os.environ.pop(name, None)
            with contextlib.redirect_stderr(io.StringIO()):
                for given in ([], ["--device-lease", "l"], ["--device-thermal", "t"]):
                    with self.assertRaises(SystemExit):
                        runner.parse_arguments([*asked, *given])
        with self.assertRaises(cts_device.DeviceUnavailable):
            cts_device.Lease([], "t", 1, lambda text: None).acquire(threading.Event())

    def test_a_selection_of_no_row_is_refused(self):
        suite = cts_list.load_modules()
        asked = ["--place", "mac", "--module", "CtsCameraTestCases"]
        with self.assertRaises(runner.CampaignError):
            runner.chosen_modules(runner.parse_arguments(["--dry-run", *asked]), suite)
        with tempfile.TemporaryDirectory() as directory:
            folder = pathlib.Path(directory)
            runner.Campaign(folder, self.identity("macos"), self.modules, {})
            options = types.SimpleNamespace(
                merge=[folder], output=folder / "merged", set="release", module=["Cam"], place="mac"
            )
            with self.assertRaises(runner.CampaignError):
                runner.merge(options, types.SimpleNamespace(modules=self.modules), {})

    def test_the_plan_of_a_device_run_is_the_devices_jobs(self):
        suite = cts_list.load_modules()
        options = runner.parse_arguments(["--dry-run", "--place", "device:camera"])
        text = runner.describe_plan(options, suite, "R")
        self.assertIn("on 1 guest(s)", text)
        chosen = runner.chosen_modules(options, suite)
        self.assertTrue(chosen)
        self.assertEqual({m.where for m in chosen}, {"device:camera"})

    def application(self, directory, manifest="m", release="m"):
        app = pathlib.Path(directory) / "Andarium.app"
        (app / "andarium-system").mkdir(parents=True)
        (app / "Andarium").write_text("binary")
        (app / "andarium-system/release-manifest.json").write_text(manifest)
        (pathlib.Path(directory) / "release-manifest.json").write_text(release)
        return app

    def test_the_application_must_embed_the_release_of_the_campaign(self):
        with tempfile.TemporaryDirectory() as directory:
            digest = runner.digest_file
            app = self.application(directory)
            manifest = digest(pathlib.Path(directory) / "release-manifest.json")
            self.assertEqual(runner.check_device_app(app, manifest), app / "Andarium")
            for bad in (digest(app / "Andarium"), "0" * 64):
                with self.assertRaises(runner.CampaignError):
                    runner.check_device_app(app, bad)
            with self.assertRaises(runner.CampaignError):
                runner.check_device_app(pathlib.Path(directory) / "none.app", manifest)

    def test_a_device_folder_has_the_devices_platform_and_application(self):
        suite = cts_list.load_modules()
        with tempfile.TemporaryDirectory() as directory:
            app = self.application(directory)
            release = pathlib.Path(directory)
            options = runner.parse_arguments(
                [
                    "--place",
                    "device:camera",
                    "--output",
                    "x",
                    "--device",
                    "d",
                    "--device-app",
                    str(app),
                    "--device-lease",
                    "lease",
                    "--device-thermal",
                    "thermal",
                ]
            )
            options.emulator = None
            with unittest.mock.patch.object(
                runner.android_instance,
                "read_release",
                return_value=types.SimpleNamespace(release_id="R"),
            ):
                found = runner.identity_of(options, suite, self.modules, release)
            self.assertEqual(found["platform"], "ios-device")
            self.assertNotIn("language", found)
            options.device_language = "zh-Hans"
            with unittest.mock.patch.object(
                runner.android_instance,
                "read_release",
                return_value=types.SimpleNamespace(release_id="R"),
            ):
                self.assertEqual(
                    runner.identity_of(options, suite, self.modules, release)["language"], "zh-Hans"
                )
            self.assertEqual(found["emulator_sha256"], runner.digest_file(app / "Andarium"))
            self.assertEqual((found["cpus"], found["memory"]), (6, "1536M"))
            self.assertEqual(
                found["release_manifest_sha256"],
                runner.digest_file(release / "release-manifest.json"),
            )

    def test_the_language_of_the_test_guests_is_english_unless_another_is_named(self):
        base = ["--place", "device:camera", "--output", "x", "--device", "d"]
        base += ["--device-lease", "lease", "--device-thermal", "thermal", "--device-app", "A.app"]
        self.assertEqual(runner.parse_arguments(base).device_language, "en")
        named = runner.parse_arguments([*base, "--device-language", "zh-Hans"])
        self.assertEqual(named.device_language, "zh-Hans")
        with contextlib.redirect_stderr(io.StringIO()):
            for bad in ("", "en US", "e", "en;x"):
                with self.assertRaises(SystemExit):
                    runner.parse_arguments([*base, "--device-language", bad])

    def test_a_folder_started_in_another_language_is_not_resumed_in_english(self):
        english = self.identity("ios-device")
        english.pop("language")
        chinese = {**english, "language": "zh-Hans"}
        with tempfile.TemporaryDirectory() as directory:
            folder = pathlib.Path(directory)
            runner.Campaign(folder, chinese, self.modules, {})
            runner.Campaign(folder, chinese, self.modules, {})
            with self.assertRaises(runner.CampaignError) as caught:
                runner.Campaign(folder, english, self.modules, {})
            self.assertIn("language", str(caught.exception))
        # A folder that names none is an English one: it resumes as it is, and
        # the identity of a default run carries no language.
        with tempfile.TemporaryDirectory() as directory:
            folder = pathlib.Path(directory)
            runner.Campaign(folder, english, self.modules, {})
            runner.Campaign(folder, english, self.modules, {})
            with self.assertRaises(runner.CampaignError):
                runner.Campaign(folder, chinese, self.modules, {})

    def identity(self, platform):
        base = {key: "x" for key in runner.SAME_RUN}
        base.update(platform=platform, aot=True, set="release", restricted=False, suite="S")
        return {**base, "modules": [m.key for m in self.modules]}

    def test_a_device_campaign_claims_the_devices_jobs_and_a_refusal_is_final(self):
        with tempfile.TemporaryDirectory() as directory:
            campaign = runner.Campaign(
                pathlib.Path(directory), self.identity("ios-device"), self.modules, {}
            )
            self.assertEqual(campaign.place, "device:camera")
            job = campaign.claim()
            self.assertEqual(job["where"], "device:camera")
            campaign.finish(
                job, {"status": "not-run", "modules": [], "sigill": [], "error": "device locked"}
            )
            # One refusal ends the job: it is not tried again.
            self.assertEqual(campaign.results[job["id"]]["final"]["error"], "device locked")
            self.assertIsNone(campaign.claim())
            self.assertEqual(campaign.evaluate()["verdict"], "INCOMPLETE")

    def test_the_two_places_folders_give_the_release_verdict_together(self):
        mac, device = self.modules
        jobs, records = settle(self.modules, {"M": {"c#a": {}}})
        camera = next(j for j in jobs if j["where"] == "device:camera")
        refused = {
            camera["id"]: {
                "status": "not-run",
                "modules": [],
                "sigill": [],
                "error": "device locked",
            }
        }
        done = {camera["id"]: ok(report("Cam", {"c#a": "P"}))}
        merged = lambda folder: cts_verdict.evaluate(  # noqa: E731
            self.modules, [("macos", jobs, records), ("ios-device", jobs, folder)], {}
        )
        result = merged(refused)
        self.assertEqual(result["verdict"], "INCOMPLETE")
        self.assertEqual(result["by_place"], {"mac": "PASS", "device:camera": "NOT RUN"})
        self.assertEqual(
            result["not_run"],
            [{"key": "Cam/arm64-v8a", "where": "device:camera", "reason": "device locked"}],
        )
        self.assertIn("NOT RUN: device locked", " ".join(result["reasons"]))
        text = cts_verdict.render({**result, "inputs": {}})
        self.assertIn("`Cam/arm64-v8a` belongs on device:camera: device locked", text)
        self.assertEqual(merged(done)["verdict"], "PASS")


def binary_manifest():
    """A binary AndroidManifest.xml with a UTF-16 string pool."""
    strings = [
        "manifest",
        "package",
        "org.example.test",
        "application",
        "debuggable",
        "requestLegacyExternalStorage",
        "uses-permission",
        "name",
        "a.permission",
        "label",
    ]
    pool, offsets = b"", []
    for text in strings:
        offsets.append(len(pool))
        pool += struct.pack("<H", len(text)) + text.encode("utf-16-le") + b"\0\0"
    pool += b"\0" * (-len(pool) % 4)
    start = 28 + 4 * len(strings)
    header = struct.pack("<HHIIIIII", 1, 28, start + len(pool), len(strings), 0, 0, start, 0)
    chunks = header + struct.pack(f"<{len(offsets)}I", *offsets) + pool
    none = 0xFFFFFFFF

    def element(name, attributes):
        body = struct.pack(
            "<IIIIHHHHHH", 1, none, none, strings.index(name), 20, 20, len(attributes), 0, 0, 0
        )
        for key, value_type, value in attributes:
            raw = strings.index(value) if value_type == 3 else none
            data = strings.index(value) if value_type == 3 else value
            body += struct.pack("<IIIHBBI", none, strings.index(key), raw, 8, 0, value_type, data)
        return struct.pack("<HHI", 0x0102, 16, 8 + len(body)) + body

    chunks += element("manifest", [("package", 3, "org.example.test")])
    chunks += element("uses-permission", [("name", 3, "a.permission")])
    chunks += element(
        "application",
        [
            ("debuggable", 0x12, 0xFFFFFFFF),
            ("requestLegacyExternalStorage", 0x12, 0),
            ("label", 0x01, 0x7F010000),
        ],
    )
    return struct.pack("<HHI", 3, 8, 8 + len(chunks)) + chunks


class AaptStandIn(unittest.TestCase):
    def test_badging_and_application_tree(self):
        with tempfile.TemporaryDirectory() as directory:
            apk = pathlib.Path(directory) / "t.apk"
            with zipfile.ZipFile(apk, "w") as archive:
                archive.writestr("AndroidManifest.xml", binary_manifest())
                archive.writestr("lib/arm64-v8a/x.so", b"")
            badging = aapt_badging.badging(str(apk))
            tree = aapt_badging.application_tree(str(apk))
        self.assertIn("package: name='org.example.test'", badging)
        self.assertIn("uses-permission: name='a.permission'", badging)
        self.assertIn("application-debuggable", badging)
        self.assertIn("application-label:'org.example.test'", badging)
        self.assertIn("native-code: 'arm64-v8a'", badging)
        self.assertIn("android:debuggable=(type 0x12)0xffffffff", tree)
        self.assertIn("android:requestLegacyExternalStorage=(type 0x12)0x0", tree)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(aapt_badging.main(["dump", "permissions", "x"]), 0)
            self.assertEqual(aapt_badging.main(["link"]), 1)


def load_tests(loader, tests, pattern):
    """The tests, or with `--part K/N` the K-th of N shares of them. The tests are dealt in turn in the
    order of their names, so that the shares are about as slow as each other and every test, a new one
    too, is in exactly one share."""
    if PART is None:
        return tests

    def flat(suite):
        for item in suite:
            if isinstance(item, unittest.TestSuite):
                yield from flat(item)
            else:
                yield item

    number, count = PART
    ordered = sorted(flat(tests), key=lambda test: test.id())
    return unittest.TestSuite(test for at, test in enumerate(ordered) if at % count == number - 1)


if __name__ == "__main__":
    unittest.main()
