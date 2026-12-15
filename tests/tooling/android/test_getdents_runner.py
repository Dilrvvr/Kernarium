#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The getdents runner without a guest: the probe's package, its code, the verdicts, the steps and the route.

run_android_getdents.py installs the probe application of getdents_probe_apk.py, a 32-bit package, and reads what
it reports about the old getdents system call. Here the manifest and the DEX file of the package are read back
with independent readers, the native source is built for armv7 when the host has the tools, the verdicts that tell
a pass from a kill by the app seccomp policy are checked one deviation at a time, the steps run against a fake
guest that records the commands it is given, and the route that restores the call (p0036) is held to its one line.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import importlib.util
import re
import shutil
import struct
import sys
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path
from subprocess import CompletedProcess

TESTS = Path(__file__).resolve().parents[2]
REPOSITORY = TESTS.parent
SCRIPT = TESTS / "integration/android/run_android_getdents.py"
SPEC = importlib.util.spec_from_file_location("run_android_getdents", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)
probe = runner.probe
binary_xml = probe.binary_xml

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_oldapp_runner import Dex  # noqa: E402  (the independent DEX reader of the old-application runner's test)

ACC_STATIC, ACC_NATIVE, ACC_PUBLIC = 0x8, 0x100, 0x1
OWNER = "Lorg/example/andarium/getdentsprobe/Probe;"
PASSING = {
    "pointer_bytes": "4",
    "control_getdents64": "pass",
    "getdents": "pass",
    "getdents_entries": "3",
    "done": "1",
}
EXPECTED_KEYS = tuple(runner.EXPECTED)
# What the platform logs for a process the policy killed at ARM 141 (the lines of a real run on the accepted release).
KILL_LOG = (
    "11-24 02:49:08.959  2161  2161 F libc    : Fatal signal 31 (SIGSYS), code 1 (SYS_SECCOMP), "
    "syscall 141 in tid 2161 (m.getdentsprobe), pid 2161 (m.getdentsprobe)\n"
    "11-24 02:49:09.542  2175  2175 F DEBUG   : Cause: seccomp prevented call to disallowed arm system call 141\n"
)


class ProbePackageTests(unittest.TestCase):
    def test_the_dex_file_is_well_formed(self) -> None:
        data = probe.getdents_probe_dex.build_dex()
        dex = Dex(data)
        self.assertEqual(dex.magic, b"dex\n035\0")
        self.assertEqual(dex.file_size, len(data))
        self.assertEqual(dex.checksum, zlib.adler32(data[12:]) & 0xFFFFFFFF)
        self.assertEqual(dex.signature, hashlib.sha1(data[32:]).digest())
        self.assertEqual(dex.strings, sorted(dex.strings, key=lambda text: text.encode()))
        self.assertEqual(dex.class_count, 1)
        self.assertEqual(dex.types[struct.unpack_from("<I", data, dex.class_off)[0]], OWNER)
        self.assertEqual(dex.interfaces(), [])

    def test_the_class_loads_the_library_and_reports_the_result_of_the_native_method(self) -> None:
        dex = Dex(probe.getdents_probe_dex.build_dex())
        methods = dex.class_methods()
        self.assertEqual(set(methods), {"<init>", "onReceive", "run"})
        self.assertEqual(
            methods["run"], (ACC_PUBLIC | ACC_STATIC | ACC_NATIVE, 0), "a native method has no code"
        )
        self.assertEqual(methods["onReceive"][0], ACC_PUBLIC)
        self.assertNotEqual(methods["onReceive"][1], 0)
        listed = {(klass, name, shorty, ret) for klass, name, shorty, ret in dex.methods}
        self.assertIn((OWNER, "run", "L", "Ljava/lang/String;"), listed)
        self.assertIn(("Ljava/lang/System;", "loadLibrary", "VL", "V"), listed)
        self.assertIn(("Landroid/content/BroadcastReceiver;", "setResultData", "VL", "V"), listed)
        # const-string, loadLibrary, run, move-result-object, setResultData, return-void
        opcodes = [unit & 0xFF for unit in dex.instructions(methods["onReceive"][1])]
        self.assertEqual(
            [opcode for opcode in opcodes if opcode in (0x1A, 0x71, 0x0C, 0x6E, 0x0E)],
            [0x1A, 0x71, 0x71, 0x0C, 0x6E, 0x0E],
        )
        self.assertIn(probe.PROBE_LIBRARY, dex.strings)

    def test_the_dex_class_and_the_library_name_match_the_native_source(self) -> None:
        source = probe.PROBE_SOURCE.read_text()
        symbol = "Java_" + probe.getdents_probe_dex.CLASS_NAME.replace(".", "_") + "_run"
        self.assertIn(symbol, source)
        self.assertEqual(probe.PROBE_LIBRARY, "kgetdentsprobe")

    def test_the_native_source_makes_the_two_calls_by_their_arm_numbers(self) -> None:
        source = probe.PROBE_SOURCE.read_text()
        self.assertRegex(source, r"kGetdents = 141;")
        self.assertRegex(source, r"kGetdents64 = 217;")
        self.assertIn("/proc/self/task", source)
        self.assertNotIn(
            "#include <",
            source.replace("#include <stddef.h>", "").replace("#include <stdint.h>", ""),
            "no Android or bionic header: the library is built freestanding",
        )

    def test_the_manifest_is_a_32_bit_receiver_that_only_an_explicit_component_starts(self) -> None:
        manifest = binary_xml.decode_manifest(binary_xml.encode_manifest(probe.manifest_tree()))
        self.assertEqual(manifest.attributes["package"], probe.PACKAGE)
        sdk = manifest.children[0]
        self.assertEqual(sdk.attributes["targetSdkVersion"], 29)
        self.assertGreaterEqual(sdk.attributes["targetSdkVersion"], 23, "no permission review")
        application = manifest.children[1]
        self.assertNotIn("debuggable", application.attributes)
        receiver = application.children[0]
        self.assertEqual(receiver.attributes["name"], probe.RECEIVER)
        self.assertIs(receiver.attributes["exported"], True)
        self.assertEqual(receiver.children, [], "no intent filter")
        self.assertEqual(probe.component(), f"{probe.PACKAGE}/{probe.RECEIVER}")

    def test_the_package_holds_the_code_and_one_32_bit_library(self) -> None:
        if shutil.which("jarsigner") is None or shutil.which("keytool") is None:
            self.skipTest("no JDK to sign the package")
        with tempfile.TemporaryDirectory(prefix="getdents-test-") as scratch_name:
            scratch = Path(scratch_name)
            library = scratch / "libkgetdentsprobe.so"
            library.write_bytes(b"\x7fELFprobe")
            package = probe.build_apk(scratch / "probe.apk", library)
            with zipfile.ZipFile(package) as archive:
                names = set(archive.namelist())
                self.assertEqual(
                    archive.read("lib/armeabi-v7a/libkgetdentsprobe.so"), b"\x7fELFprobe"
                )
            self.assertIn("classes.dex", names)
            self.assertEqual(
                {name for name in names if name.startswith("lib/")},
                {"lib/armeabi-v7a/libkgetdentsprobe.so"},
                "armeabi-v7a only: the 32-bit zygote starts it",
            )
            self.assertTrue(
                any(name.startswith("META-INF/") and name.endswith(".RSA") for name in names)
            )

    def test_the_native_source_builds_freestanding_for_armv7(self) -> None:
        clang, lld = shutil.which("clang++"), shutil.which("ld.lld")
        if clang is None or lld is None:
            self.skipTest("no clang++ or ld.lld on PATH")
        with tempfile.TemporaryDirectory(prefix="getdents-test-") as scratch_name:
            path = probe.compile_library(
                Path(scratch_name) / "libkgetdentsprobe.so", clang=clang, lld=lld
            )
            data = path.read_bytes()
            self.assertEqual(data[:4], b"\x7fELF")
            self.assertEqual(data[4], 1, "ELF32")
            self.assertEqual(
                struct.unpack_from("<HH", data, 16), (3, 40), "a shared object for ARM"
            )
            symbol = "Java_" + probe.getdents_probe_dex.CLASS_NAME.replace(".", "_") + "_run"
            self.assertIn(symbol.encode(), data)
            # bionic resolves an undefined symbol only in the libraries the object names.
            for name in probe.PROBE_NEEDED:
                self.assertIn(name.encode() + b"\0", data)
            for libc_symbol in (b"open", b"syscall", b"getpid", b"snprintf"):
                self.assertIn(libc_symbol + b"\0", data)


class VerdictTests(unittest.TestCase):
    def test_the_parsers_read_the_probes_entries_and_the_broadcasts_result_data(self) -> None:
        self.assertEqual(runner.parse_result("a=1;b=two;\nc=3"), {"a": "1", "b": "two", "c": "3"})
        self.assertEqual(
            runner.broadcast_data('Broadcast completed: result=0, data="x=1;done=1"\n'),
            "x=1;done=1",
        )
        self.assertEqual(runner.broadcast_data("Broadcast completed: result=0\n"), "")

    def test_a_probe_that_lists_the_directory_passes(self) -> None:
        note = runner.evaluate(PASSING)
        self.assertIn("getdents=pass", note)
        self.assertIn("getdents_entries=3", note)

    def test_a_kill_by_the_seccomp_policy_fails_and_says_so(self) -> None:
        # The process ended at the call: it reported nothing, and the log has the platform's crash report.
        evidence = runner.evidence_lines(KILL_LOG)
        with self.assertRaises(runner.Failure) as raised:
            runner.evaluate({}, evidence)
        text = str(raised.exception)
        self.assertIn("killed by the seccomp policy", text)
        self.assertIn("SYS_SECCOMP), syscall 141", text)

    def test_a_probe_that_reported_only_a_part_is_a_kill_too(self) -> None:
        part = {"pointer_bytes": "4", "control_getdents64": "pass"}
        with self.assertRaises(runner.Failure) as raised:
            runner.evaluate(part, runner.evidence_lines(KILL_LOG))
        self.assertIn("killed by the seccomp policy", str(raised.exception))
        self.assertIn("('control_getdents64', 'pass')", str(raised.exception))

    def test_a_process_that_ended_for_another_reason_is_not_called_a_kill(self) -> None:
        with self.assertRaises(runner.Failure) as raised:
            runner.evaluate({}, "E AndroidRuntime: java.lang.UnsatisfiedLinkError: dlopen failed")
        text = str(raised.exception)
        self.assertIn("ended before its last line", text)
        self.assertNotIn("seccomp policy", text)
        with self.assertRaises(runner.Failure) as raised:
            runner.evaluate({})
        self.assertIn("ended before its last line", str(raised.exception))

    def test_every_difference_is_named(self) -> None:
        for key, value in (
            ("pointer_bytes", "8"),
            ("control_getdents64", "fail"),
            ("getdents", "fail"),
            ("getdents", "error"),
        ):
            with self.assertRaises(runner.Failure, msg=f"{key}={value}") as raised:
                runner.evaluate({**PASSING, key: value})
            self.assertIn(f"{key}={value} (expected", str(raised.exception))

    def test_a_missing_line_fails_whatever_else_passed(self) -> None:
        for key in EXPECTED_KEYS:
            partial = {name: value for name, value in PASSING.items() if name != key}
            with self.assertRaises(runner.Failure, msg=key) as raised:
                runner.evaluate(partial)
            self.assertTrue(f"{key}=<missing>" in str(raised.exception) or key == "done", key)

    def test_the_log_evidence_is_the_lines_of_the_kill(self) -> None:
        log = (
            KILL_LOG
            + "11-24 02:49:09.624   583  2178 I am_crash: [583,0,org.example.andarium.getdentsprobe,1,Native crash]\n"
            "11-24 10:00:00.2 0 0 W auditd: type=1326 audit(1.1): sig=31 arch=40000028 syscall=141 compat=0\n"
            "11-24 10:00:00.3 200 200 I ActivityManager: Start proc something else\n"
            "11-24 10:00:00.4 300 300 I adbd   : seccomp mentioned by adbd\n"
        )
        evidence = runner.evidence_lines(log)
        self.assertIn("SYS_SECCOMP", evidence)
        self.assertIn("type=1326", evidence)
        self.assertNotIn("Start proc", evidence)
        self.assertNotIn("adbd", evidence)


class FakeGuest:
    """The commands the steps send, answered from a table (the first rule whose text the command contains)."""

    def __init__(self, answers: dict[str, str]) -> None:
        self.answers = answers
        self.commands: list[tuple[str, ...]] = []

    def adb_run(self, *arguments: str, timeout: float = 30) -> CompletedProcess:
        self.commands.append(arguments)
        text = " ".join(arguments)
        for key, answer in self.answers.items():
            if key in text:
                return CompletedProcess(arguments, 0, stdout=answer)
        return CompletedProcess(arguments, 0, stdout="")

    def shell(self, command: str, timeout: float = 30) -> str:
        return self.adb_run("shell", command, timeout=timeout).stdout


def broadcast(data: str | None) -> str:
    return (
        "Broadcasting: Intent\nBroadcast completed: result=0"
        + (f', data="{data}"' if data is not None else "")
        + "\n"
    )


class StepTests(unittest.TestCase):
    def test_a_32_bit_abi_list_is_required(self) -> None:
        self.assertIn(
            "armeabi-v7a", runner.thirty_two_bit(FakeGuest({"abilist32": "armeabi-v7a,armeabi\n"}))
        )
        with self.assertRaises(runner.Failure):
            runner.thirty_two_bit(FakeGuest({"abilist32": "\n"}))

    def test_install_replaces_an_earlier_copy_and_needs_success(self) -> None:
        guest = FakeGuest({"install -r": "Performing Streamed Install\nSuccess\n"})
        runner.install(guest, Path("/tmp/probe.apk"))
        self.assertEqual(guest.commands[0], ("uninstall", probe.PACKAGE))
        self.assertEqual(guest.commands[1], ("install", "-r", "/tmp/probe.apk"))
        with self.assertRaises(runner.Failure):
            runner.install(
                FakeGuest({"install -r": "Failure [INSTALL_FAILED_NO_MATCHING_ABIS]\n"}),
                Path("/tmp/probe.apk"),
            )

    def test_a_passing_probe_is_started_by_its_component_after_a_fresh_log(self) -> None:
        guest = FakeGuest(
            {
                "am broadcast": broadcast(
                    "pointer_bytes=4;control_getdents64=pass;getdents=pass;"
                    "getdents_entries=3;done=1"
                )
            }
        )
        self.assertIn("getdents=pass", runner.run_probe(guest))
        shells = [command[1] for command in guest.commands if command[0] == "shell"]
        self.assertEqual(
            shells, [f"am force-stop {probe.PACKAGE}", f"am broadcast -n {probe.component()}"]
        )
        self.assertEqual(guest.commands[0], ("logcat", "-c"), "the log starts empty")
        self.assertFalse(
            [command for command in guest.commands if command[0] == "logcat" and "-d" in command],
            "a pass reads no log",
        )

    def test_a_probe_the_policy_killed_fails_with_the_lines_of_the_log(self) -> None:
        guest = FakeGuest({"am broadcast": broadcast(None), "logcat -d": KILL_LOG})
        with self.assertRaises(runner.Failure) as raised:
            runner.run_probe(guest)
        text = str(raised.exception)
        self.assertIn("killed by the seccomp policy", text)
        self.assertIn("Fatal signal 31 (SIGSYS), code 1 (SYS_SECCOMP), syscall 141", text)

    def test_a_probe_that_never_reported_fails_with_the_log_of_its_process(self) -> None:
        log = (
            f"E AndroidRuntime: FATAL EXCEPTION in {probe.PACKAGE}\n"
            f"E AndroidRuntime: java.lang.UnsatisfiedLinkError: dlopen failed {probe.PACKAGE}\n"
        )
        guest = FakeGuest({"am broadcast": broadcast(None), "logcat -d": log})
        with self.assertRaises(runner.Failure) as raised:
            runner.run_probe(guest)
        text = str(raised.exception)
        self.assertIn("ended before its last line", text)
        self.assertIn("UnsatisfiedLinkError", text)

    def test_a_probe_that_reported_but_did_not_pass_names_the_difference(self) -> None:
        guest = FakeGuest(
            {
                "am broadcast": broadcast(
                    "pointer_bytes=4;control_getdents64=pass;getdents=fail;"
                    "getdents_entries=-1;getdents_reason=entries;done=1"
                )
            }
        )
        with self.assertRaises(runner.Failure) as raised:
            runner.run_probe(guest)
        self.assertIn("getdents=fail (expected pass)", str(raised.exception))

    def test_an_undelivered_broadcast_fails(self) -> None:
        with self.assertRaises(runner.Failure):
            runner.run_probe(FakeGuest({"am broadcast": "Error: Activity class does not exist\n"}))


class RouteTests(unittest.TestCase):
    """The route that restores the call (p0036 of android/lineage-24/patches) holds that one line and nothing else."""

    ROOT = REPOSITORY / "android/lineage-24/patches"
    LINE = "getdents(unsigned int fd, struct linux_dirent *dirp, unsigned int count) lp32,x86_64"

    def test_the_route_table_names_bionic(self) -> None:
        rows = [
            line.split("\t")
            for line in (self.ROOT / "projects.tsv").read_text().splitlines()
            if line and not line.startswith(("#", "order"))
        ]
        bionic = [row for row in rows if row[1] == "p0036"]
        self.assertEqual(len(bionic), 1)
        row = bionic[0]
        self.assertEqual((row[2], row[3], row[4]), ("github", "LineageOS/android_bionic", "bionic"))
        self.assertEqual(row[6], "ff3bb041547924ac1a7504e4b3bd3ea18169ca2f")
        self.assertEqual(row[9], "patches/projects/p0036/series")

    def test_the_series_adds_the_one_line_of_the_allowlist_beside_open(self) -> None:
        series = self.ROOT / "projects/p0036/series"
        patches = sorted(path for path in series.iterdir() if path.suffix == ".patch")
        self.assertEqual(len(patches), 1)
        text = patches[0].read_text()
        diff = text[text.index("\ndiff --git ") :]
        self.assertEqual(
            re.findall(r"^diff --git a/(\S+) b/\S+$", diff, re.MULTILINE),
            ["libc/SECCOMP_ALLOWLIST_APP.TXT"],
        )
        added = [
            line
            for line in diff.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        ]
        removed = [
            line
            for line in diff.splitlines()
            if line.startswith("-") and not line.startswith("---")
        ]
        self.assertEqual(added, ["+" + self.LINE])
        self.assertEqual(removed, [])
        context = diff.splitlines()
        position = context.index("+" + self.LINE)
        self.assertTrue(
            context[position - 1].startswith(" open(const char *path, int oflag, ... ) lp32,x86_64")
        )


class RegistrationTests(unittest.TestCase):
    def test_the_runner_and_its_tooling_test_are_registered(self) -> None:
        integration = (TESTS / "integration/android/CMakeLists.txt").read_text()
        self.assertIn("NAME android-getdents", integration)
        self.assertIn("UML_ANDROID_GETDENTS_RELEASE", integration)
        self.assertIn("run_android_getdents.py", integration)
        tooling = (TESTS / "tooling/android/ToolingTests.cmake").read_text()
        self.assertIn("NAME android17-getdents-runner", tooling)
        self.assertIn("test_getdents_runner.py", tooling)


if __name__ == "__main__":
    unittest.main()
