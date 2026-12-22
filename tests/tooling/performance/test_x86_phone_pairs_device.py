#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The x86-64 phone pair runner's side of a phone: the device route, the device
kit, the payload tool and signing are scripts and stubs. No phone."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import contextlib  # noqa: E402
import io  # noqa: E402
import json  # noqa: E402
import os  # noqa: E402
import plistlib  # noqa: E402
import shlex  # noqa: E402
import signal  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import time  # noqa: E402
import types  # noqa: E402
import unittest  # noqa: E402
from pathlib import Path  # noqa: E402
from unittest import mock  # noqa: E402

REPOSITORY = Path(__file__).resolve().parents[3]
PERF = REPOSITORY / "tests" / "perf"
sys.path[:0] = [str(PERF), str(REPOSITORY / "tests" / "integration" / "support")]
sys.path.append(str(REPOSITORY / "tests" / "tooling" / "kernarium"))
import automation_shards  # noqa: E402
import ios_device  # noqa: E402
import ios_device_reports  # noqa: E402
import x86_phone_carrier as carrier  # noqa: E402
import x86_phone_pairs as pairs  # noqa: E402
import x86_phone_pairs_leg as leg  # noqa: E402
import x86_phone_pairs_phone as phones  # noqa: E402

import kernarium  # noqa: E402

BUNDLE = "com.example.x86pair"
RUNTIME = "KRuntime_X86_64_GADGET"

# Writes a payload as uml-initramfs does: it replaces no file, and no two
# payloads are the same bytes, for the times it records.
INITRAMFS = """\
import os, sys
output = next(word for word in sys.argv[1:] if word.startswith("--output="))
entries = sorted(word.split("=", 2)[1] for word in sys.argv[1:] if word.startswith("--file="))
data = b"070701" + " ".join(entries).encode() + os.urandom(8)
with open(output.removeprefix("--output="), "xb") as stream:
    stream.write(data + bytes(-len(data) % 4))
"""

# The device kit, `<seconds> jit-debug|files-copy|processes|app-terminate`.
# STATE/faults.json says what goes wrong on which boot, STATE/installed which
# application the runner installed last.
KIT = """\
import hashlib, json, pathlib, re, subprocess, sys, time
state = pathlib.Path(sys.argv[1])
seconds, command, *rest = sys.argv[2:]
with (state / "calls").open("a") as calls:
    calls.write(json.dumps([seconds, command, *rest]) + "\\n")
faults = json.loads((state / "faults.json").read_text())
booted = sum('"jit-debug"' in line for line in (state / "calls").read_text().splitlines())
fault = faults.get(str(booted))
if command == "jit-debug":
    settings = dict(word.split("=", 1) for flag, word in zip(rest, rest[1:]) if flag == "--env")
    (state / "settings.json").write_text(json.dumps(settings))
    if fault in ("refuse", "sigill"):
        if fault == "sigill":
            print("stop reason = signal SIGILL")
        sys.exit(64)
    if fault in ("hang", "hang-gone"):
        child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
        (state / "child").write_text(str(child.pid))
        if fault == "hang":
            (state / "running").touch()
        time.sleep(60)
    print("prepared 0x100000000+0x1000: 1 pages in 0.1 s on PHONENAME")
elif command == "files-copy":
    if fault == "copy-fails":
        sys.exit(1)
    settings = json.loads((state / "settings.json").read_text())
    app = pathlib.Path((state / "installed").read_text())
    if fault == "swapped":
        arm = "new" if app.parent.name == "control" else "control"
        app = app.parent.parent / arm / app.name
    runtime = next((app / "Frameworks").glob("KRuntime*"))
    binary = (runtime / runtime.stem).read_bytes()
    ns = int(re.search(rb"ns=([0-9]+)", binary)[1])
    phone = (state / "phone").read_text() + ("+" if fault == "other-phone" else "")
    salt = settings.get("X86PAIR_SALT", "")
    salted = hashlib.sha256((salt + "\\n" + phone).encode()).hexdigest()
    lines = [
        "X86PAIR:run " + settings["X86PAIR_RUN"],
        "X86PAIR:device thermal=nominal charge=80",
        "X86PAIR:phone sha256=" + salted,
        f"X86PAIR:runtime {runtime.stem} sha256={hashlib.sha256(binary).hexdigest()}",
        "X86PAIR:jit ready",
        "X86PAIR:program sample copy 1 status 0",
        *(f"bench kernel a batch={batch} ns_per_call={ns + batch}" for batch in range(5)),
        "UML_SESSION_EXIT:0",
        "X86PAIR:engine jit",
        "X86PAIR:device-end thermal=nominal charge=80",
        "Kernarium: runtime returned 0",
    ]
    if fault == "no-end":
        lines.pop()
    pathlib.Path(rest[2]).write_text("\\n".join(lines) + "\\n")
elif command == "processes":
    print("pid=7 bundle=com.example.other process=Other")
    if (state / "running").exists():
        print("pid=41 bundle=com.example.x86pair process=X86Pair")
    print("installed: com.example.x86pair com.example.other")
elif command == "app-terminate":
    if rest == ["com.example.x86pair"]:
        (state / "running").unlink()
"""


def script(path: Path, text: str) -> Path:
    path.write_text(f"#!{sys.executable}\n{text}")
    path.chmod(0o755)
    return path


def frameworks(directory: Path, contents: str) -> Path:
    """An arm's XCFrameworks, its runtime telling how long a call takes."""
    for name in (RUNTIME, "MesaEGL", "MesaGallium", "KosmicKrisp"):
        binary = directory / f"{name}.xcframework" / "ios-arm64" / f"{name}.framework" / name
        binary.parent.mkdir(parents=True, exist_ok=True)
        binary.write_bytes(
            kernarium.AUTOMATION_SYMBOL + contents.encode() if name == RUNTIME else name.encode()
        )
    return directory


class DeviceRunTest(unittest.TestCase):
    """The runner without --dry, against the kit."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="uml-x86-device-")
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name).resolve()
        self.state = self.directory / "state"
        self.state.mkdir()
        (self.state / "calls").touch()
        (self.state / "phone").write_text("first phone")
        self.faults({})
        script(self.directory / "kit.py", KIT)
        script(self.directory / "uml-initramfs", INITRAMFS)
        self.carried = self.directory / "X86Pair.app"
        self.carried.mkdir()
        (self.carried / "X86Pair").write_bytes(b"carrier")
        (self.carried / "Info.plist").write_bytes(
            plistlib.dumps({"CFBundleExecutable": "X86Pair", "CFBundleIdentifier": BUNDLE})
        )
        self.control = frameworks(self.directory / "control", "control ns=1000000")
        self.new = frameworks(self.directory / "new", "new ns=900000")
        (self.directory / "sample").write_bytes(b"\x7fELF")
        (self.directory / "programs.json").write_text(
            json.dumps({"programs": [{"name": "sample", "path": str(self.directory / "sample")}]})
        )
        self.installs: list[str] = []

        def sign(path, identity, *options):
            # As a real signature does, this one differs from every earlier one.
            if path.suffix == ".framework":
                with (path / path.stem).open("ab") as binary:
                    binary.write(b"\nsigned " + os.urandom(8))

        def install(device, app, timeout):
            self.installs.append(app.parent.name)
            (self.state / "installed").write_text(str(app))

        for target, name, made in (
            (carrier, "_sign", sign),
            (ios_device, "install_app", install),
            (ios_device, "copy_to_device", lambda *arguments: None),
            (ios_device, "device_lock_state", lambda device: "unlocked"),
            (ios_device, "device_redactor", ios_device.device_pattern),
            (ios_device_reports, "preflight", lambda *arguments, **options: None),
        ):
            patch = mock.patch.object(target, name, made)
            patch.start()
            self.addCleanup(patch.stop)

    def faults(self, faults):
        """What goes wrong from here on, by the number of the boot."""
        (self.state / "faults.json").write_text(json.dumps(faults))

    def run_pairs(self, *extra):
        kit = shlex.join([sys.executable, str(self.directory / "kit.py"), str(self.state)])
        arguments = [
            "--device", "PHONENAME", "--device-kit", kit, "--carrier", str(self.carried),
            "--control", str(self.control), "--new", str(self.new), "--sign-identity", "Signer",
            "--programs", str(self.directory / "programs.json"),
            "--initramfs-tool", str(self.directory / "uml-initramfs"),
            "--settle", "0", "--max-blocks", "4", "--out", str(self.directory / "out"), *extra,
        ]  # fmt: skip
        said = io.StringIO()
        with contextlib.redirect_stdout(said), contextlib.redirect_stderr(said):
            status = pairs.main(arguments)
        return status, said.getvalue()

    def records(self, kind="leg"):
        lines = (self.directory / "out" / "legs.jsonl").read_text().splitlines()
        return [record for record in map(json.loads, lines) if record.get("kind") == kind]

    def saved(self):
        """What is saved for a resume, by digest."""
        out = self.directory / "out"
        return carrier.digest([("arms", out / "arms"), ("payload", out / "payload.cpio")])

    def calls(self):
        return [json.loads(line) for line in (self.state / "calls").read_text().splitlines()]

    def test_the_kit_is_asked_as_it_is_documented(self):
        self.faults({"2": "refuse"})
        self.run_pairs()
        debug, copy = self.calls()[:2]
        self.assertEqual(
            debug[:8],
            ["2220", "jit-debug", "--bundle-id", BUNDLE, "--process-name", "X86Pair", "--env",
             debug[7]],
        )  # fmt: skip
        self.assertEqual(debug[debug.index("--until") + 1], "Kernarium: runtime returned")
        # The device and the log folder are the kit's own.
        self.assertFalse({"--device", "--log"} & set(debug))
        self.assertEqual(
            copy[:4], ["300", "files-copy", BUNDLE, "Documents/x86pair-console.txt"]
        )
        log = self.directory / "out" / "legs" / "001-control"
        self.assertEqual(Path(copy[4]), log / leg.RESULT_NAME)
        self.assertNotIn("PHONENAME", (log / "kit-jit-debug.log").read_text())

    def test_a_stopped_run_is_gone_on_with(self):
        self.faults({"5": "refuse"})
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("status 64", said)
        saved = self.saved()
        status, said = self.run_pairs()
        self.assertEqual(status, 0, said)
        # One block before the stop and three after it, with the same files.
        self.assertEqual(self.saved(), saved)
        self.assertEqual(len(self.records("block")), 4)
        self.assertIn("BETTER", said)
        self.assertNotIn("PHONENAME", (self.directory / "out" / "legs.jsonl").read_text())

    def test_other_inputs_replace_nothing_saved(self):
        self.faults({"5": "refuse"})
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        saved = self.saved()
        frameworks(self.control, "control ns=900000")
        frameworks(self.new, "new ns=1000000")
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("another run", said)
        self.assertEqual(self.saved(), saved)

    def test_the_loaded_runtime_is_the_installed_arm(self):
        self.faults({"2": "swapped"})
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("another runtime was loaded", said)
        self.assertEqual([record["status"] for record in self.records()], ["ok", "invalid"])

    def test_the_arms_differ_unless_the_run_is_a_calibration(self):
        status, said = self.run_pairs("--calibration")
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("the two runtimes differ", said)
        frameworks(self.new, "control ns=1000000")
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("--calibration", said)
        self.assertEqual(self.calls(), [])
        status, said = self.run_pairs("--calibration")
        self.assertEqual(status, 0, said)
        self.assertIn("calibration: both arms are one runtime", said)

    def test_a_resume_is_on_the_same_phone(self):
        self.faults({"5": "refuse"})
        self.run_pairs()
        (self.state / "phone").write_text("second phone")
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("another phone", said)

    def test_an_illegal_instruction_outlives_the_launcher_that_reports_it(self):
        self.faults({"1": "sigill"})
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_SIGILL, said)
        self.assertEqual([record["status"] for record in self.records()], ["sigill"])
        self.faults({})
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_SIGILL, said)
        self.assertEqual(len(self.calls()), 1)

    def test_a_failed_copy_of_the_result_stops_the_run(self):
        self.faults({"1": "copy-fails"})
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("the kit's files-copy ended with status 1", said)

    def timed_out(self, fault):
        """A run whose launcher outlives every bound, and that launcher's child."""
        self.faults({"1": fault})
        with mock.patch.multiple(
            phones,
            SERVE_SECONDS=0,
            LAUNCHER_MARGIN_SECONDS=0,
            WAIT_MARGIN_SECONDS=4,
            CHECK_SECONDS=30,
            GRACE_SECONDS=(1, 1, 1),
        ):
            status, said = self.run_pairs("--leg-timeout", "1")
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("the kit's jit-debug exceeded", said)
        child = int((self.state / "child").read_text())
        for _ in range(50):
            with contextlib.suppress(ProcessLookupError):
                os.kill(child, 0)
                time.sleep(0.1)
                continue
            break
        else:
            os.kill(child, signal.SIGKILL)
            self.fail("the launcher's child still runs")
        return said, [call[1] for call in self.calls()]

    def test_a_timeout_ends_the_launch_and_our_application(self):
        said, commands = self.timed_out("hang")
        self.assertIn("the application was still running and was ended", said)
        self.assertEqual(commands, ["jit-debug", "processes", "app-terminate", "processes"])

    def test_an_application_that_is_gone_is_not_ended_again(self):
        said, commands = self.timed_out("hang-gone")
        self.assertIn("the application is gone from the phone", said)
        self.assertEqual(commands, ["jit-debug", "processes"])

    def test_a_run_without_its_end_is_checked_for_a_left_application(self):
        self.faults({"1": "no-end"})
        (self.state / "running").touch()
        status, said = self.run_pairs()
        self.assertEqual(status, pairs.EXIT_FAILED, said)
        self.assertIn("the application was still running and was ended", said)


class SignalTest(unittest.TestCase):
    def test_a_runner_told_to_stop_ends_its_launcher(self):
        with tempfile.TemporaryDirectory(prefix="uml-x86-signal-") as folder:
            directory = Path(folder)
            launcher = script(
                directory / "launcher.py",
                "import os, pathlib, sys, time\n"
                "pathlib.Path(sys.argv[1]).write_text(str(os.getpid()))\n"
                "time.sleep(60)\n",
            )
            runner = (
                f"import sys; sys.path.insert(0, {str(PERF)!r})\n"
                "import pathlib, x86_phone_pairs as pairs, x86_phone_pairs_phone as phones\n"
                "pairs.stop_on_signals()\n"
                "phone = phones.DevicePhone(None, {}, [], __import__('re').compile(b'x^'), 'a.b')\n"
                f"phone._tool([sys.executable, {str(launcher)!r}, {str(directory / 'pid')!r}], 60,"
                f" pathlib.Path({str(directory / 'log')!r}), 'the launcher')\n"
            )
            process = subprocess.Popen(
                [sys.executable, "-B", "-c", runner], stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )  # fmt: skip
            self.addCleanup(process.kill)
            for _ in range(300):
                if (directory / "pid").is_file() and (directory / "pid").read_text():
                    break
                time.sleep(0.1)
            pid = int((directory / "pid").read_text())
            process.send_signal(signal.SIGTERM)
            process.wait(30)
            for _ in range(50):
                with contextlib.suppress(ProcessLookupError):
                    os.kill(pid, 0)
                    time.sleep(0.1)
                    continue
                break
            else:
                os.kill(pid, signal.SIGKILL)
                self.fail("the launcher still runs")


class RouteTest(unittest.TestCase):
    """devicectl through the device route, as a gadget boot uses it."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix="uml-x86-route-")
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name)
        options = types.SimpleNamespace(device="PHONENAME", leg_timeout=30)
        self.phone = phones.DevicePhone(
            options, {}, [], ios_device.device_pattern("PHONENAME"), BUNDLE
        )
        patch = mock.patch.object(ios_device_reports, "preflight", lambda *a, **k: None)
        patch.start()
        self.addCleanup(patch.stop)

    @contextlib.contextmanager
    def route(self, text):
        route = script(self.directory / "route.py", text)
        with mock.patch.dict(os.environ, {ios_device.ROUTE_VARIABLE: str(route)}):
            yield

    def launch(self, status, linger=0):
        lines = "Kernarium: runtime returned 0"
        with self.route(
            "import sys, time\n"
            f"print({lines!r}, flush=True)\n"
            f"time.sleep({linger})\n"
            f"sys.exit({status})\n"
        ):
            return self.phone.boot("new", {}, jit=False, log=self.directory)

    def test_a_phone_whose_lock_state_is_not_known_takes_no_launch(self):
        for text, why in (
            ("raise SystemExit(64)\n", "could not be read"),
            ("print('nothing about it')\n", "could not be read"),
            ("print('passcodeRequired: true')\n", "locked"),
        ):
            with self.route(text):
                self.assertIn(why, self.phone.ready())
        with self.route("print('passcodeRequired: false')\n"):
            self.assertIsNone(self.phone.ready())

    def test_a_launch_that_fails_after_its_results_is_a_failure(self):
        result, _ = self.launch(0)
        self.assertIn("runtime returned", result)
        with self.assertRaisesRegex(ios_device.DeviceError, "status 64"):
            self.launch(64)

    def test_a_console_the_runner_ends_itself_is_no_failure(self):
        with mock.patch.object(ios_device, "LAUNCH_END_SECONDS", 1):
            result, _ = self.launch(64, linger=60)
        self.assertIn("runtime returned", result)


if __name__ == "__main__":
    automation_shards.main()
