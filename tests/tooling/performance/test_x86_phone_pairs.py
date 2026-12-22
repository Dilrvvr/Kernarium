# SPDX-License-Identifier: GPL-2.0-or-later
"""The x86-64 phone pair runner against a scripted phone, a fake device kit
and a host shell. No phone, no build and no signing."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib  # noqa: E402
import io  # noqa: E402
import json  # noqa: E402
import os  # noqa: E402
import plistlib  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import types  # noqa: E402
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
import x86_phone_pairs_phone as phones  # noqa: E402

SAMPLE = leg.Program("sample", b"\x7fELF", ("bench", "A B"))
PREPARED = "prepared 0x100000000+0x1000: 1 pages in 0.1 s\n"


def result_text(*, nonce="n", values=(9, 9, 5, 5, 5), control=(3, 3), copies=1, status=0):
    """A result file as the carrier and the guest write it."""
    lines = [f"X86PAIR:run {nonce}", "X86PAIR:device thermal=fair charge=70", "X86PAIR:jit ready"]
    for copy in range(1, copies + 1):
        lines.append(f"X86PAIR:program sample copy {copy} status {status}")
        lines += [f"bench kernel a batch=1 ns_per_call={value * copy}" for value in values]
        lines += [f"bench control scalar batch=1 ns_per_call={value}" for value in control]
    lines += [f"UML_SESSION_EXIT:{status}", "X86PAIR:device-end thermal=nominal charge=69"]
    lines.append("Kernarium: runtime returned 0")
    return "\n".join(lines) + "\n"


def read(text, launcher=PREPARED, *, copies=1, warm=2, jit=True, nonce="n"):
    return leg.read_leg(
        text, launcher, nonce=nonce, programs=[SAMPLE], copies=copies, warm=warm, jit=jit
    )


class LegTest(unittest.TestCase):
    def test_rows_discard_the_warm_up_and_average_the_copies_geometrically(self):
        found = read(result_text(copies=4), copies=4)
        self.assertEqual(
            (found.status, found.thermal, found.charge), ("ok", ["fair", "nominal"], 69)
        )
        # The medians after two rounds are 5, 10, 15 and 20: not their arithmetic mean 12.5.
        self.assertAlmostEqual(found.rows["sample kernel a"], (5 * 10 * 15 * 20) ** 0.25)
        # The control rows keep every round.
        self.assertAlmostEqual(found.rows["sample control scalar"], 3)

    def test_an_illegal_instruction_is_its_own_status(self):
        for text, launcher in (
            (result_text(status=leg.SIGILL_STATUS), PREPARED),
            (result_text() + "Illegal instruction\n", PREPARED),
            (result_text(), PREPARED + "another stop: signal SIGILL\n"),
        ):
            self.assertEqual(read(text, launcher).status, "sigill")

    def test_what_is_not_evidence_is_refused(self):
        good = result_text()
        cases = {
            "another boot's": (read(good, nonce="m"), "invalid"),
            "no JIT in the launcher": (read(good, ""), "invalid"),
            "no JIT in the guest": (read(good.replace("X86PAIR:jit ready\n", "")), "invalid"),
            "a failed program": (read(result_text(status=1)), "invalid"),
            "a failed runtime": (read(good.replace("returned 0", "returned 1")), "invalid"),
            "only warm-up": (read(good, warm=5), "invalid"),
            "no copy 2": (read(good, copies=2), "invalid"),
            "a refusal": (read("X86PAIR:run n\nX86PAIR:refused jit=2\n"), "refused"),
            "a hot phone": (read(good.replace("thermal=nominal", "thermal=serious")), "hot"),
        }
        for name, (found, status) in cases.items():
            self.assertEqual(found.status, status, f"{name}: {found.reason}")
        spoiled = good.replace("ns_per_call=9\n", f"ns_per_call={leg.LONGEST_CALL_NS}\n", 1)
        self.assertIn("no call can take", read(spoiled).reason)
        self.assertEqual(read(spoiled).status, "invalid")
        uneven = result_text(copies=2).replace("bench control scalar", "bench control other", 1)
        self.assertEqual(read(uneven, copies=2).status, "invalid")
        # Without the JIT no preparation is asked for.
        self.assertEqual(read(good, "", jit=False).status, "ok")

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

    def legs(self, out="run"):
        lines = (self.directory / out / "legs.jsonl").read_text().splitlines()
        return [record for record in map(json.loads, lines) if record["kind"] == "leg"]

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
        self.assertEqual(status, pairs.EXIT_FAILED)
        self.assertIn("illegal instruction", said)

    def test_a_failed_boot_stops_without_a_retry_and_a_new_start_resumes(self):
        for fault in ("no-jit", "failed", "stale", "missing-row"):
            with self.subTest(fault):
                scenario = {"ratio": 0.9, "faults": {"6": fault}}
                status, summary, said = self.dry(scenario, out=fault)
                self.assertEqual(status, pairs.EXIT_FAILED, said)
                self.assertEqual((summary["blocks"], summary["boots"]), (1, 6))
        status, summary, said = self.dry({"ratio": 0.9}, out="failed")
        self.assertEqual(status, 0, said)
        # One block was complete: three more reach the first look, after the six boots.
        self.assertEqual((summary["blocks"], summary["boots"]), (4, 18))
        status, _, said = self.dry({}, "--cpus", "4", out="failed")
        self.assertEqual(status, pairs.EXIT_FAILED)
        self.assertIn("another run", said)
        with (self.directory / "failed" / "legs.jsonl").open("a") as journal:
            journal.write('{"kind": "leg", ')
        status, _, said = self.dry({"ratio": 0.9}, out="failed")
        self.assertEqual(status, pairs.EXIT_FAILED)
        self.assertIn("cut short", said)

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


KIT = """\
import json, os, pathlib, sys
with open(os.environ["FAKE_KIT_CALLS"], "a") as calls:
    calls.write(json.dumps(sys.argv[1:]) + "\\n")
status = int(os.environ.get("FAKE_KIT_STATUS", "0"))
seconds, command, *rest = sys.argv[1:]
if command == "jit-debug" and not status:
    print("prepared 0x1000+0x1000: 1 pages in 0.1 s on PHONENAME")
if command == "files-copy":
    pathlib.Path(rest[2]).write_text("X86PAIR:run abc\\n")
print(f"rc={status}")
sys.exit(status)
"""


class DeviceKitTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="uml-x86-kit-")
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)
        (self.directory / "kit.py").write_text(KIT)
        self.calls = self.directory / "calls"
        options = types.SimpleNamespace(
            device="PHONENAME", leg_timeout=100, leave_device_reports=False
        )
        self.phone = phones.DevicePhone(
            options,
            {},
            [sys.executable, str(self.directory / "kit.py")],
            ios_device.device_pattern("PHONENAME"),
            "com.example.x86pair",
        )

    def boot(self, status=0):
        environment = {"FAKE_KIT_CALLS": str(self.calls), "FAKE_KIT_STATUS": str(status)}
        with mock.patch.dict(os.environ, environment):
            return self.phone.boot("new", {"X86PAIR_RUN": "abc"}, jit=True, log=self.directory)

    def commands(self):
        return [json.loads(line) for line in self.calls.read_text().splitlines()]

    def test_the_jit_boot_goes_through_the_kit_and_fetches_the_result(self):
        result, launcher = self.boot()
        self.assertEqual(result, "X86PAIR:run abc\n")
        self.assertIsNotNone(leg.PREPARED.search(launcher))
        self.assertNotIn("PHONENAME", launcher)
        debug, copy = self.commands()
        self.assertEqual(
            debug[:8],
            [
                "1120",
                "jit-debug",
                "--bundle-id",
                "com.example.x86pair",
                "--process-name",
                "X86Pair",
                "--env",
                "X86PAIR_RUN=abc",
            ],  # fmt: skip
        )
        self.assertEqual(debug[debug.index("--until") + 1], "Kernarium: runtime returned")
        # The device and the log folder are the kit's own.
        self.assertFalse({"--device", "--log"} & set(debug))
        self.assertEqual(
            copy[:4], ["300", "files-copy", "com.example.x86pair", "Documents/x86pair-console.txt"]
        )
        self.assertEqual(Path(copy[4]), self.directory / leg.RESULT_NAME)

    def test_a_kit_refusal_stays_a_refusal(self):
        with self.assertRaisesRegex(ios_device.DeviceError, "status 64"):
            self.boot(status=64)
        self.assertEqual(len(self.commands()), 1)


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
