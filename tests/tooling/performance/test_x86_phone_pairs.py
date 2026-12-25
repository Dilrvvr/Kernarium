# SPDX-License-Identifier: GPL-2.0-or-later
"""The x86-64 phone pair runner against a scripted phone, and its guest script
and probes on this host. No phone and no signing;
test_x86_phone_pairs_device.py drives the runner's side of a phone."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib  # noqa: E402
import io  # noqa: E402
import json  # noqa: E402
import os  # noqa: E402
import plistlib  # noqa: E402
import re  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import unittest  # noqa: E402
from pathlib import Path  # noqa: E402
from unittest import mock  # noqa: E402

REPOSITORY = Path(__file__).resolve().parents[3]
PERF = REPOSITORY / "tests" / "perf"
sys.path[:0] = [str(PERF), str(REPOSITORY / "tests" / "integration" / "support")]
import ios_device  # noqa: E402
import qualify_judge as judge  # noqa: E402
import x86_phone_carrier as carrier  # noqa: E402
import x86_phone_pairs as pairs  # noqa: E402
import x86_phone_pairs_leg as leg  # noqa: E402

SAMPLE = leg.Program("sample", b"\x7fELF", ("bench", "A B"))
PREPARED = "prepared 0x100000000+0x1000: 1 pages in 0.1 s\n"
RUNTIME = f"KRuntime_X86_64_A sha256={'a' * 64}"
PHONE = "b" * 64


def rows(kernel, values):
    """One row's lines, its batches numbered from 0 as a probe numbers them."""
    return [
        f"bench {kernel} batch={batch} ns_per_call={value}" for batch, value in enumerate(values)
    ]


def result_text(*, nonce="n", values=(9, 9, 5, 5, 5), control=(3, 3), copies=1, status=0):
    """A result file as the carrier and the guest write it."""
    lines = [
        f"X86PAIR:run {nonce}",
        "X86PAIR:device thermal=fair charge=70",
        f"X86PAIR:phone sha256={PHONE}",
        f"X86PAIR:runtime {RUNTIME}",
        "X86PAIR:jit ready",
    ]
    for copy in range(1, copies + 1):
        lines.append(f"X86PAIR:program sample copy {copy} status {status}")
        lines += rows("kernel a", [value * copy for value in values])
        lines += rows("control scalar", control)
    lines += [
        f"UML_SESSION_EXIT:{status}",
        "X86PAIR:engine jit",
        "X86PAIR:device-end thermal=nominal charge=69",
        "Kernarium: runtime returned 0",
    ]
    return "\n".join(lines) + "\n"


def read(text, launcher=PREPARED, *, copies=1, warm=2, jit=True, nonce="n", phone=None):
    return leg.read_leg(
        text,
        launcher,
        nonce=nonce,
        programs=[SAMPLE],
        copies=copies,
        warm=warm,
        jit=jit,
        runtime=RUNTIME,
        phone=phone,
    )


def gadgets(text):
    return text.replace("X86PAIR:jit ready\n", "").replace("engine jit", "engine gadgets")


class LegTest(unittest.TestCase):
    def test_rows_discard_the_warm_up_and_average_the_copies_geometrically(self):
        found = read(result_text(copies=4), copies=4)
        self.assertEqual(
            (found.status, found.thermal, found.charge), ("ok", ["fair", "nominal"], 69)
        )
        self.assertEqual((found.runtime, found.phone), (RUNTIME, PHONE))
        # The medians after two rounds are 5, 10, 15 and 20: not their arithmetic mean 12.5.
        self.assertAlmostEqual(found.rows["sample kernel a"], (5 * 10 * 15 * 20) ** 0.25)
        # The control rows keep every round.
        self.assertAlmostEqual(found.rows["sample control scalar"], 3)
        # Other batches are another shape.
        self.assertNotEqual(found.shape, read(result_text(control=(3, 3, 3))).shape)

    def test_an_illegal_instruction_is_its_own_status(self):
        for text, launcher in (
            (result_text(status=leg.SIGILL_STATUS), PREPARED),
            (result_text() + "Illegal instruction\n", PREPARED),
            (result_text(), PREPARED + "another stop: signal SIGILL\n"),
            (result_text().replace("UML_SESSION_EXIT:0", "UML_SESSION_EXIT:132"), PREPARED),
        ):
            self.assertEqual(read(text, launcher).status, "sigill")

    def test_what_is_not_evidence_is_refused(self):
        good = result_text(values=(9, 9, 900, 900, 900))
        self.assertEqual(read(good).status, "ok")
        cases = {
            "another boot's": read(good, nonce="m"),
            "two boots": read(good + good),
            "no JIT in the launcher": read(good, ""),
            "no JIT in the guest": read(good.replace("X86PAIR:jit ready\n", "")),
            "a failed program": read(result_text(status=1)),
            "a program that failed in a session that did not": read(
                good.replace("copy 1 status 0", "copy 1 status 1")
            ),
            "a failed session": read(good.replace("UML_SESSION_EXIT:0", "UML_SESSION_EXIT:1")),
            "a failed runtime": read(good.replace("returned 0", "returned 1")),
            "only warm-up": read(good, warm=5),
            "no copy 2": read(good, copies=2),
            "a copy twice": read(
                good.replace(
                    "UML_SESSION_EXIT",
                    "\n".join(
                        ["X86PAIR:program sample copy 1 status 0", *rows("kernel a", [1] * 5)]
                    )
                    + "\nUML_SESSION_EXIT",
                )
            ),
            "another unit": read(good.replace("ns_per_call=900", "us_per_call=2", 1)),
            "another number": read(good.replace("ns_per_call=900", "ns_per_call=1.5e3", 1)),
            "a row cut short": read(
                good.replace("bench kernel a batch=3 ns_per_call=900", "bench k")
            ),
            "a row outside a program": read(good + "bench kernel a batch=9 ns_per_call=1\n"),
            "a last batch again": read(
                good.replace(
                    "bench control", "bench kernel a batch=4 ns_per_call=1\nbench control", 1
                )
            ),
            "a further row of another unit": read(
                good.replace(
                    "bench control", "bench kernel a batch=5 us_per_call=1\nbench control", 1
                )
            ),
            "a record twice": read(
                good.replace("X86PAIR:engine jit\n", "X86PAIR:engine jit\n" * 2)
            ),
            "a batch twice": read(
                good.replace("batch=3 ns_per_call=900", "batch=2 ns_per_call=900")
            ),
            "a batch missing": read(
                good.replace("bench kernel a batch=3 ns_per_call=900\n", "")
                .replace("bench control scalar batch=3 ns_per_call=3\n", "")
                .replace("batch=4", "batch=5")
            ),
            "no end of the run": read(good.replace("Kernarium: runtime returned 0\n", "")),
            "no end of the phone": read(good.replace("X86PAIR:device-end", "dropped")),
            "an unknown record": read(good + "X86PAIR:error the guest did not power off\n"),
        }
        for name, found in cases.items():
            self.assertEqual(found.status, "invalid", f"{name}: {found.reason}")
        self.assertEqual(read("X86PAIR:run n\nX86PAIR:refused jit=2\n").status, "refused")
        self.assertEqual(read(good.replace("thermal=nominal", "thermal=serious")).status, "hot")
        spoiled = good.replace("ns_per_call=9\n", f"ns_per_call={leg.LONGEST_CALL_NS}\n", 1)
        self.assertIn("no call can take", read(spoiled).reason)
        uneven = result_text(copies=2).replace("bench control scalar", "bench control other", 1)
        self.assertEqual(read(uneven, copies=2).status, "invalid")

    def test_the_engine_that_ran_is_the_one_asked_for(self):
        good = result_text()
        fell_back = good.replace(
            "X86PAIR:jit ready\n",
            f"X86PAIR:jit ready\nKernarium: {leg.FELL_BACK}: no debugger is attached\n",
        )
        for name, found in {
            "fell back": read(fell_back),
            "gadgets for the JIT": read(good.replace("engine jit", "engine gadgets")),
            "unknown": read(good.replace("engine jit", "engine unknown")),
            "none": read(good.replace("X86PAIR:engine jit\n", "")),
            "the JIT for gadgets": read(good.replace("X86PAIR:jit ready\n", ""), "", jit=False),
            "a JIT prepared for gadgets": read(
                good.replace("engine jit", "engine gadgets"), jit=False
            ),
        }.items():
            self.assertEqual(found.status, "invalid", f"{name}: {found.reason}")
        # Without the JIT no preparation is asked for.
        self.assertEqual(read(gadgets(good), "", jit=False).status, "ok")

    def test_the_runtime_and_the_phone_are_the_runs(self):
        good = result_text()
        self.assertEqual(read(good, phone=PHONE).status, "ok")
        self.assertIn("another phone", read(good, phone="c" * 64).reason)
        for text in (
            good.replace("a" * 64, "d" * 64),
            good.replace(f"X86PAIR:runtime {RUNTIME}\n", ""),
            good.replace("KRuntime_X86_64_A", "KRuntime_X86_64_B"),
            good.replace(f"X86PAIR:phone sha256={PHONE}", "X86PAIR:phone unknown"),
        ):
            self.assertEqual(read(text).status, "invalid")

    def test_the_payload_replaces_init_and_carries_the_programs(self):
        built = leg.payload([SAMPLE], 3)
        files = built.files
        self.assertEqual(files["/init"].contents, leg.INIT.read_bytes())
        self.assertEqual(files["/init"].mode, 0o755)
        self.assertEqual(files["/payload/x86pair/sample"].mode, 0o755)
        self.assertEqual(
            files["/payload/x86pair/plan"].contents,
            b"program sample 3 /payload/x86pair/sample bench 'A B'\n",
        )

    def test_a_program_list_is_checked(self):
        with tempfile.TemporaryDirectory() as folder:
            listed = Path(folder) / "programs.json"
            here = str(Path(__file__))
            for entries in (
                [],
                [{"name": "a b", "source": here}],
                [{"name": "a", "source": here}, {"name": "a", "source": here}],
                [{"name": "a", "source": here, "path": here}],
                [{"name": "a"}],
                [{"name": "a", "source": here, "pad": 8}],
                [{"name": "a", "source": "no/such/file"}],
                [{"name": "a", "source": here, "args": "bench"}],
                [{"name": "a", "source": here, "extra": 1}],
            ):
                listed.write_text(json.dumps({"programs": entries}))
                with self.assertRaises(leg.PairError, msg=entries):
                    leg.load_programs(listed, "cc", build=False)
        # The maintained list names tracked probes.
        self.assertEqual(len(leg.load_programs(leg.PROGRAMS, "cc", build=False)), 6)


class RunTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="uml-x86-pairs-")
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)

    def dry(self, scenario=None, *arguments, out="run"):
        path = self.directory / "scenario.json"
        path.write_text(json.dumps(scenario or {}))
        said = io.StringIO()
        with contextlib.redirect_stdout(said), contextlib.redirect_stderr(said):
            status = pairs.main(
                ["--dry", str(path), "--out", str(self.directory / out), *arguments]
            )
        record = self.directory / out / "summary.json"
        summary = json.loads(record.read_text()) if record.exists() else {}
        return status, summary, said.getvalue()

    def records(self, out="run"):
        lines = (self.directory / out / "legs.jsonl").read_text().splitlines()
        return [json.loads(line) for line in lines]

    def legs(self, out="run"):
        return [record for record in self.records(out) if record["kind"] == "leg"]

    def verdicts(self, summary):
        return {name: row["verdict"] for name, row in summary["rows"].items() if not row["control"]}

    def test_an_improvement_stops_at_the_first_look_and_is_abba(self):
        status, summary, said = self.dry({"ratio": 0.9})
        self.assertEqual(status, 0, said)
        self.assertEqual(set(self.verdicts(summary).values()), {"BETTER"})
        self.assertEqual((summary["blocks"], summary["boots"]), (4, 16))
        self.assertEqual(
            [record["arm"] for record in self.legs()][:4], ["control", "new", "new", "control"]
        )
        row = summary["rows"]["vaes sample native"]
        self.assertAlmostEqual(row["median"], 0.9, delta=0.01)
        self.assertIn("vaes control scalar", summary["rows"])

    def test_a_regression_is_worse(self):
        status, summary, said = self.dry({"ratio": 1.1})
        self.assertEqual(status, 0, said)
        self.assertEqual(set(self.verdicts(summary).values()), {"WORSE"})
        self.assertEqual(summary["blocks"], 4)

    def test_one_undecided_row_runs_to_the_last_block(self):
        scenario = {"ratio": 0.9, "ratios": {"vaes sample native": 1.0}, "noise": 0.05}
        status, summary, said = self.dry(scenario, "--max-blocks", "8")
        self.assertEqual(status, 0, said)
        self.assertEqual(summary["blocks"], 8)
        self.assertEqual(summary["rows"]["vaes sample native"]["verdict"], "UNDECIDED")

    def test_an_illegal_instruction_stops_and_is_not_resumed(self):
        status, summary, said = self.dry({"faults": {"2": "sigill"}})
        self.assertEqual(status, pairs.EXIT_SIGILL, said)
        self.assertEqual((summary["complete"], summary["boots"]), (False, 2))
        status, _, said = self.dry({})
        self.assertEqual(status, pairs.EXIT_SIGILL)
        self.assertIn("illegal instruction", said)
        # The record bars the run by itself, without the boot's log.
        shutil.rmtree(self.directory / "run" / "legs")
        status, _, said = self.dry({})
        self.assertEqual(status, pairs.EXIT_SIGILL, said)

    def test_a_failed_boot_stops_without_a_retry_and_a_new_start_resumes(self):
        for fault in ("no-jit", "failed", "stale", "missing-row", "swapped-runtime", "fallback"):
            with self.subTest(fault):
                scenario = {"ratio": 0.9, "faults": {"6": fault}}
                status, summary, said = self.dry(scenario, out=fault)
                self.assertEqual(status, pairs.EXIT_FAILED, said)
                self.assertEqual((summary["blocks"], summary["boots"]), (1, 6))
        status, summary, said = self.dry({"ratio": 0.9}, out="failed")
        self.assertEqual(status, 0, said)
        # One block was complete: three more reach the first look, after the six boots.
        self.assertEqual((summary["blocks"], summary["boots"]), (4, 18))
        for scenario, words in (({}, ["--cpus", "4"]), ({"ratio": 0.9, "seed": 2}, [])):
            status, _, said = self.dry(scenario, *words, out="failed")
            self.assertEqual(status, pairs.EXIT_FAILED)
            self.assertIn("another run", said)
        with (self.directory / "failed" / "legs.jsonl").open("a") as journal:
            journal.write('{"kind": "leg", ')
        status, _, said = self.dry({"ratio": 0.9}, out="failed")
        self.assertEqual(status, pairs.EXIT_FAILED)
        self.assertIn("cut short", said)

    def test_a_log_that_tells_of_an_illegal_instruction_bars_the_run(self):
        # A run that was ended before it could write its record.
        log = self.directory / "run" / "legs" / "001-control"
        log.mkdir(parents=True)
        (log / "debugger.log").write_text("stop reason = signal SIGILL\n")
        status, _, said = self.dry({})
        self.assertEqual(status, pairs.EXIT_SIGILL, said)

    def test_a_run_gone_on_with_takes_new_boots(self):
        # The same scripted boots again would repeat one block until it decided.
        scenario = {"ratio": 1.0, "faults": {"5": "failed"}}
        status, _, said = self.dry(scenario, "--max-blocks", "4")
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        status, summary, said = self.dry(scenario, "--max-blocks", "4")
        self.assertEqual(status, 0, said)
        self.assertEqual([record["boot"] for record in self.legs()][4:6], [5, 6])
        blocks = [record["rows"] for record in self.records() if record["kind"] == "block"]
        self.assertEqual(len({json.dumps(block) for block in blocks}), 4)

    def test_the_run_is_of_one_phone(self):
        status, _, said = self.dry({"ratio": 0.9, "faults": {"6": "other-phone"}})
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("another phone", said)
        status, _, said = self.dry({"ratio": 0.9, "phone": "another"})
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("another phone", said)

    def test_a_calibration_says_so_and_is_another_run(self):
        status, summary, said = self.dry({}, "--calibration", "--max-blocks", "4")
        self.assertEqual(status, 0, said)
        self.assertTrue(summary["config"]["calibration"])
        self.assertIn("calibration", said)
        status, _, said = self.dry({}, "--max-blocks", "4")
        self.assertEqual(status, pairs.EXIT_FAILED)
        self.assertIn("another run", said)

    def test_only_blocks_of_their_own_four_boots_count(self):
        status, _, said = self.dry({"ratio": 0.9, "faults": {"5": "failed"}}, out="base")
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        saved = (self.directory / "base" / "legs.jsonl").read_text().splitlines()

        def rows_of(record, value):
            for by_arm in record["rows"].values():
                by_arm["new"] = [value, value]

        def edits(records):
            block = records[5]
            self.assertEqual(block["kind"], "block")
            yield "a block again", [*records[:6], block, block, block, *records[6:]]
            yield "a boot gone", records[:2] + records[3:]
            # The same boots once more, as a second block.
            again = [dict(record, block=2) for record in records[1:6]]
            yield "boots again", [*records[:6], *again, *records[6:]]
            made = json.loads(json.dumps(records))
            for boot in made[1:5]:
                boot["runtime"] = made[1]["runtime"]
            yield "one runtime for both arms", made
            made = json.loads(json.dumps(records))
            made[2]["rows"]["sample other"] = 1.0
            yield "a row of its own", made
            for name, key, value in (
                ("a failed boot", "status", "invalid"),
                ("a swapped arm", "arm", "control"),
                ("another attempt", "attempt", 2),
                ("another runtime", "runtime", "x"),
                ("another phone", "phone", "c" * 64),
            ):
                made = json.loads(json.dumps(records))
                made[2][key] = value
                yield name, made
            made = json.loads(json.dumps(records))
            rows_of(made[5], 1.0)
            yield "another time", made
            # The boots and their block agree on a time no call can take.
            for name, value in (("a huge time", 10**15), ("no time", 0)):
                made = json.loads(json.dumps(records))
                for boot in made[1:5]:
                    boot["rows"] = {key: value for key in boot["rows"]}
                for by_arm in made[5]["rows"].values():
                    by_arm.update(control=[value, value], new=[value, value])
                yield name, made

        for name, made in edits([json.loads(line) for line in saved]):
            with self.subTest(name):
                out = self.directory / name
                shutil.copytree(self.directory / "base", out)
                (out / "legs.jsonl").write_text("".join(json.dumps(r) + "\n" for r in made))
                status, _, said = self.dry({"ratio": 0.9}, out=name)
                self.assertEqual(status, pairs.EXIT_FAILED, said)
                self.assertIn("damaged or was edited", said)

    def test_a_hot_block_is_discarded_and_run_again(self):
        status, summary, said = self.dry({"ratio": 0.9, "faults": {"2": "hot"}})
        self.assertEqual(status, 0, said)
        self.assertEqual((summary["blocks"], summary["boots"]), (4, 18))
        self.assertEqual([record["attempt"] for record in self.legs()][:4], [1, 1, 2, 2])
        status, summary, said = self.dry(
            {"faults": {"1": "hot", "2": "hot", "3": "hot"}}, out="hot"
        )
        self.assertEqual((status, summary["boots"]), (pairs.EXIT_NOT_READY, 3), said)

    def test_a_refusal_to_boot_waits_and_the_wait_is_bounded(self):
        scenario = {"ratio": 0.9, "faults": {"1": "refused-thermal", "2": "refused-charge"}}
        status, summary, said = self.dry(scenario)
        self.assertEqual(status, 0, said)
        self.assertEqual((summary["blocks"], summary["boots"]), (4, 18))
        status, summary, said = self.dry(scenario, "--cool-limit", "60", out="short")
        self.assertEqual((status, summary["boots"]), (pairs.EXIT_NOT_READY, 2), said)
        status, summary, said = self.dry({"faults": {"5": "locked"}}, out="locked")
        self.assertEqual((status, summary["blocks"]), (pairs.EXIT_NOT_READY, 1), said)

    def test_the_device_route_needs_the_kit_for_the_jit(self):
        words = ["--device", "p", "--carrier", "c", "--control", "a", "--new", "b"]
        words += ["--sign-identity", "i"]
        with mock.patch.dict(os.environ, {ios_device.ROUTE_VARIABLE: "route"}):
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                pairs.parse_arguments(words)
            pairs.parse_arguments([*words, "--device-kit", "kit phone"])
            pairs.parse_arguments([*words, "--engine", "gadgets"])
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            pairs.parse_arguments(words[:-2])

    def test_a_worse_look_holds_over_an_earlier_better_one(self):
        better = judge.look_at([0.9, 0.9, 0.9, 0.9], 4.857, 0.0, None)
        worse = judge.look_at([1.1, 1.1, 1.1, 1.1], 4.857, 0.0, None)
        self.assertEqual(judge.decided_look([better, worse]).verdict, "WORSE")
        self.assertEqual(judge.decided_look([better]).verdict, "BETTER")


class CarrierTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="uml-x86-carrier-")
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)

    def frameworks(self, directory, *names, runtime_bytes=b"KERNARIUM_BOOT_PAYLOAD"):
        for name in names:
            binary = directory / f"{name}.xcframework" / "ios-arm64" / f"{name}.framework" / name
            binary.parent.mkdir(parents=True)
            binary.write_bytes(runtime_bytes if name.startswith("KRuntime") else b"gpu")
        return directory

    def test_an_arm_takes_one_automation_x86_runtime_and_its_graphics(self):
        graphics = ("MesaEGL", "MesaGallium", "KosmicKrisp")
        good = self.frameworks(
            self.directory / "good", "KRuntime_X86_64_6_18_4K", "KRuntime_6_18_4K", *graphics
        )
        self.assertEqual(
            [name for name, _ in carrier.frameworks_of(good)],
            ["KRuntime_X86_64_6_18_4K", *graphics],
        )
        for folder, names, contents in (
            ("none", graphics, b""),
            ("two", ("KRuntime_X86_64_A", "KRuntime_X86_64_B", *graphics), b""),
            ("bare", ("KRuntime_X86_64_6_18_4K", "MesaEGL", "MesaGallium"), b""),
            ("release", ("KRuntime_X86_64_6_18_4K", *graphics), b"ordinary runtime"),
        ):
            made = self.frameworks(
                self.directory / folder, *names, runtime_bytes=contents or b"KERNARIUM_BOOT_PAYLOAD"
            )
            with self.assertRaises(carrier.CarrierError, msg=folder):
                carrier.frameworks_of(made)
        first = carrier.digest(carrier.frameworks_of(good))
        (good / "MesaEGL.xcframework/ios-arm64/MesaEGL.framework/MesaEGL").write_bytes(b"other")
        self.assertNotEqual(carrier.digest(carrier.frameworks_of(good)), first)

    def test_an_arm_replaces_the_frameworks_and_signs_inside_out(self):
        app = self.directory / "X86Pair.app"
        (app / "Frameworks" / "Old.framework").mkdir(parents=True)
        (app / "X86Pair").write_bytes(b"carrier")
        made = self.frameworks(
            self.directory / "xc", "KRuntime_X86_64_A", "MesaEGL", "MesaGallium", "KosmicKrisp"
        )
        signed = []
        with mock.patch.object(carrier, "_sign", lambda path, *_: signed.append(path.name)):
            arm = carrier.make_arm(app, carrier.frameworks_of(made), self.directory / "arm", "i")
            carrier.make_arm(app, carrier.frameworks_of(made), self.directory / "arm", "i")
        held = sorted(path.name for path in (arm / "Frameworks").iterdir())
        self.assertEqual(len(held), 4)
        self.assertNotIn("Old.framework", held)
        self.assertEqual((signed[4], len(signed)), ("X86Pair.app", 10))
        self.assertTrue((app / "Frameworks" / "Old.framework").is_dir())

    def test_the_identifier_of_a_run_is_the_built_carriers(self):
        app = self.directory / "X86Pair.app"
        app.mkdir()
        info = {"CFBundleExecutable": "X86Pair", "CFBundleIdentifier": "com.example.mine"}
        (app / "Info.plist").write_bytes(plistlib.dumps(info))
        self.assertEqual(carrier.identifier_of(app), "com.example.mine")
        (app / "Info.plist").write_bytes(plistlib.dumps(info | {"CFBundleExecutable": "Other"}))
        with self.assertRaisesRegex(carrier.CarrierError, "not the carrier"):
            carrier.identifier_of(app)
        (app / "Info.plist").write_bytes(b"not a property list")
        with self.assertRaisesRegex(carrier.CarrierError, "cannot read"):
            carrier.identifier_of(app)

    def test_the_entitlements_come_from_a_development_profile_that_covers_it(self):
        def profile(identifier="TEAM.*", debug=True, extra=()):
            granted = {"application-identifier": identifier, "get-task-allow": debug}
            granted.update({name: True for name in extra})
            return {"Entitlements": granted}

        bundle = "com.example.x86pair"
        signed = carrier.entitlements(profile(), bundle)
        self.assertEqual(signed["application-identifier"], f"TEAM.{bundle}")
        self.assertNotIn(carrier.MEMORY_ENTITLEMENTS[1], signed)
        granted = carrier.entitlements(
            profile(f"TEAM.{bundle}", extra=carrier.MEMORY_ENTITLEMENTS), bundle
        )
        self.assertTrue(all(granted[name] for name in carrier.MEMORY_ENTITLEMENTS))
        for refused in (profile("TEAM.org.example.*"), profile("TEAM.other"), profile(debug=False)):
            with self.assertRaises(carrier.CarrierError):
                carrier.entitlements(refused, bundle)


ASSEMBLY = re.compile(
    r"asm (?:sideeffect )?(?:alignstack )?(?:inteldialect )?"
    r'"((?:[^"\\]|\\.)*)", "((?:[^"\\]|\\.)*)"'
)
VECTOR = re.compile(r"%[xyz]mm([0-9]+)(?:\{.*\})?")


def written_and_unnamed(ir):
    """(how many vector registers the inline assembly writes, how many of them
    its clobbers and outputs do not name as xmm)."""
    written_total = unnamed = 0
    for template, constraints in ASSEMBLY.findall(ir):
        template = re.sub(r"\\([0-9A-F]{2})", lambda code: chr(int(code[1], 16)), template)
        written = set()
        for instruction in re.split(r"[\n;]", template):
            mnemonic, _, operands = instruction.strip().partition(" ")
            if (
                not operands
                or mnemonic.startswith(".")
                or re.match(r"v?p?test|v?u?comis", mnemonic)
            ):
                continue
            # The destination is the last operand.
            found = VECTOR.fullmatch(operands.split(",")[-1].strip())
            if found:
                written.add(found[1])
        written_total += len(written)
        unnamed += len(written - set(re.findall(r"[~=]\{xmm([0-9]+)\}", constraints)))
    return written_total, unnamed


class ProbeTest(unittest.TestCase):
    """Without AVX in the build clang drops a clobbered ymm name, and a value it
    keeps in the register, a clock reading for one, is lost."""

    def test_the_bench_kernels_name_every_vector_register_they_write(self):
        compiler = os.environ.get("UML_CXX") or shutil.which("c++")
        self.assertIsNotNone(compiler, "no C++ compiler (Apple Command Line Tools)")
        programs = json.loads(leg.PROGRAMS.read_text())["programs"]
        total = 0
        for source in sorted({program["source"] for program in programs}):
            built = subprocess.run(
                [
                    compiler,
                    "--target=x86_64-unknown-linux-gnu",
                    "-mno-red-zone",
                    "-std=c++20",
                    "-O2",
                    "-ffreestanding",
                    "-fno-exceptions",
                    "-fno-rtti",
                    "-fno-pic",
                    "-fno-stack-protector",
                    "-S",
                    "-emit-llvm",
                    "-o",
                    "-",
                    REPOSITORY / source,
                ],
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            written, unnamed = written_and_unnamed(built.stdout)
            self.assertEqual(unnamed, 0, source)
            total += written
        self.assertGreater(total, 0)


class GuestScriptTest(unittest.TestCase):
    """The program runner of the guest's /init, in the host's dash."""

    def test_copies_run_and_report_their_output_and_status(self):
        script = leg.INIT.read_text()
        body = script[script.index("replay()") : script.index("echo o >")]
        with tempfile.TemporaryDirectory() as folder:
            tool = Path(folder) / "tool"
            tool.write_text('#!/bin/sh\necho "row $1"\nprintf unterminated\nexit "$2"\n')
            tool.chmod(0o755)
            Path(folder, "plan").write_text(
                f"program good 2 {tool} one 0\nprogram bad 1 {tool} two 7\n"
            )
            run = "worst=0\n" + body.replace("/tmp/", f"{folder}/").replace(
                "/payload/x86pair/plan", f"{folder}/plan"
            )
            done = subprocess.run(
                ["/bin/dash", "-c", run], capture_output=True, text=True, timeout=30
            )
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(
            done.stdout.splitlines(),
            [
                "X86PAIR:program good copy 1 status 0",
                "row one",
                "unterminated",
                "X86PAIR:program good copy 2 status 0",
                "row one",
                "unterminated",
                "X86PAIR:program bad copy 1 status 7",
                "row two",
                "unterminated",
                "UML_SESSION_EXIT:7",
            ],
        )


if __name__ == "__main__":
    unittest.main()
