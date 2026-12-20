#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The WebView renderer runner without a guest: the probe's package, the readings of the log and the judgement of a case.

run_android_webview_renderer.py starts a 32-bit and a 64-bit application with a WebView on a guest, trims the memory
of each, and fails when the renderer dies. Here the manifest and the DEX file of the probe are read back with
independent readers, the native source is built for both ABIs when the host has the tools, the readings run on log
text of the shapes the guest prints (a real tombstone's lines among them), and a case runs against a scripted guest
that differs from the good one a single way at a time.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib  # noqa: E402
import importlib.util  # noqa: E402
import shutil  # noqa: E402
import struct  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import unittest  # noqa: E402
import zipfile  # noqa: E402
import zlib  # noqa: E402
from pathlib import Path  # noqa: E402
from unittest import mock  # noqa: E402

import jdk_requirement  # noqa: E402

TESTS = Path(__file__).resolve().parents[2]
SCRIPT = TESTS / "integration/android/run_android_webview_renderer.py"
SPEC = importlib.util.spec_from_file_location("run_android_webview_renderer", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
runner = importlib.util.module_from_spec(SPEC)
# Dataclasses resolve their annotations through sys.modules.
sys.modules[SPEC.name] = runner
SPEC.loader.exec_module(runner)
renderer = runner.renderer
binary_xml = renderer.binary_xml
dex_module = renderer.webview_renderer_dex

OLDAPP = importlib.util.spec_from_file_location(
    "test_oldapp_runner_dex", TESTS / "tooling/android/test_oldapp_runner.py"
)
assert OLDAPP is not None and OLDAPP.loader is not None
oldapp_tests = importlib.util.module_from_spec(OLDAPP)
sys.modules[OLDAPP.name] = oldapp_tests
OLDAPP.loader.exec_module(oldapp_tests)
Dex = oldapp_tests.Dex
uleb = oldapp_tests.uleb

OP_INVOKE_SUPER, OP_IF_NEZ = 0x6F, 0x39
ACC_PUBLIC, ACC_PROTECTED = 0x1, 0x4

MAIN = "Lorg/example/andarium/webviewrenderer/Main;"
CLIENT = "Lorg/example/andarium/webviewrenderer/Client;"


def classes_of(dex: Dex) -> dict[str, dict[str, tuple[int, int]]]:
    """class descriptor -> {method name: (access flags, code offset)}, over every class definition of the file."""
    found = {}
    for index in range(dex.class_count):
        entry = struct.unpack_from("<IIIIIIII", dex.data, dex.class_off + 32 * index)
        name, class_data = dex.types[entry[0]], entry[6]
        offset = class_data
        counts = []
        for _ in range(4):
            count, offset = uleb(dex.data, offset)
            counts.append(count)
        methods = {}
        for count in counts[2:]:
            number = 0
            for _ in range(count):
                step, offset = uleb(dex.data, offset)
                access, offset = uleb(dex.data, offset)
                code, offset = uleb(dex.data, offset)
                number += step
                methods[dex.methods[number][1]] = (access, code)
        found[name] = methods
    return found


def superclasses_of(dex: Dex) -> dict[str, str]:
    result = {}
    for index in range(dex.class_count):
        entry = struct.unpack_from("<IIIIIIII", dex.data, dex.class_off + 32 * index)
        result[dex.types[entry[0]]] = dex.types[entry[2]]
    return result


class ProbePackageTests(unittest.TestCase):
    def test_the_dex_file_is_well_formed(self) -> None:
        data = dex_module.build_dex()
        dex = Dex(data)
        self.assertEqual(dex.magic, b"dex\n035\0")
        self.assertEqual(dex.file_size, len(data))
        self.assertEqual(dex.checksum, zlib.adler32(data[12:]) & 0xFFFFFFFF)
        self.assertEqual(dex.signature, hashlib.sha1(data[32:]).digest())
        self.assertEqual(dex.strings, sorted(dex.strings, key=lambda text: text.encode()))
        self.assertEqual(dex.class_count, 2)

    def test_the_activity_and_the_client_have_the_methods_the_framework_calls(self) -> None:
        dex = Dex(dex_module.build_dex())
        self.assertEqual(
            superclasses_of(dex),
            {MAIN: "Landroid/app/Activity;", CLIENT: "Landroid/webkit/WebViewClient;"},
        )
        classes = classes_of(dex)
        self.assertEqual(set(classes[MAIN]), {"<init>", "onCreate"})
        self.assertEqual(
            set(classes[CLIENT]), {"<init>", "onRenderProcessGone", "shouldInterceptRequest"}
        )
        self.assertEqual(classes[MAIN]["onCreate"][0], ACC_PROTECTED)
        self.assertEqual(classes[CLIENT]["onRenderProcessGone"][0], ACC_PUBLIC)
        self.assertEqual(classes[CLIENT]["shouldInterceptRequest"][0], ACC_PUBLIC)
        for name, methods in classes.items():
            for method, (_, code) in methods.items():
                self.assertNotEqual(code, 0, f"{name}.{method} has code")
        listed = {(owner, name, shorty, ret) for owner, name, shorty, ret in dex.methods}
        self.assertIn((CLIENT, "onRenderProcessGone", "ZLL", "Z"), listed)
        self.assertIn(
            (CLIENT, "shouldInterceptRequest", "LLL", "Landroid/webkit/WebResourceResponse;"),
            listed,
        )
        self.assertIn((MAIN, "onCreate", "VL", "V"), listed)

    def test_onCreate_calls_super_and_falls_back_to_the_default_page(self) -> None:
        dex = Dex(dex_module.build_dex())
        _, code = classes_of(dex)[MAIN]["onCreate"]
        opcodes = {word & 0xFF for word in dex.instructions(code)}
        self.assertIn(OP_INVOKE_SUPER, opcodes)
        self.assertIn(OP_IF_NEZ, opcodes)
        for text in (dex_module.LIBRARY, dex_module.DEFAULT_URL, dex_module.URL_EXTRA):
            self.assertIn(text, dex.strings)

    def test_the_tags_are_the_ones_the_runner_reads(self) -> None:
        dex = Dex(dex_module.build_dex())
        self.assertIn(dex_module.PAGE_TAG, dex.strings)
        self.assertIn(dex_module.RENDER_GONE_TAG, dex.strings)
        self.assertIn(dex_module.RENDER_GONE_CRASH, dex.strings)
        self.assertIn(dex_module.RENDER_GONE_KILLED, dex.strings)
        line = f"12-19 05:52:25.382  2833  2833 E {dex_module.RENDER_GONE_TAG}: {dex_module.RENDER_GONE_CRASH}"
        self.assertEqual(runner.renderer_deaths(line), ["the renderer crashed"])
        line = f"12-19 05:52:25.382  2833  2833 E {dex_module.RENDER_GONE_TAG}: {dex_module.RENDER_GONE_KILLED}"
        self.assertEqual(runner.renderer_deaths(line), ["the renderer was killed"])
        line = f"12-19 05:52:25.382  2833  2833 I {dex_module.PAGE_TAG}  : https://wr.invalid/idle%20round%3D1"
        self.assertEqual(runner.page_reports(line), ["idle round=1"])

    def test_the_manifests_differ_in_the_package_only_and_ask_for_nothing(self) -> None:
        trees = {
            build: binary_xml.decode_manifest(
                binary_xml.encode_manifest(renderer.manifest_tree(build))
            )
            for build in renderer.BUILDS
        }
        self.assertEqual(trees["arm"].attributes["package"], "org.example.andarium.webviewrenderer")
        self.assertEqual(
            trees["arm64"].attributes["package"], "org.example.andarium.webviewrenderer64"
        )
        for tree in trees.values():
            self.assertEqual([child.tag for child in tree.children], ["uses-sdk", "application"])
            application = tree.children[1]
            self.assertNotIn("debuggable", application.attributes)
            activity = application.children[0]
            self.assertEqual(activity.attributes["name"], renderer.ACTIVITY)
            self.assertIs(activity.attributes["exported"], True)
            self.assertEqual(
                activity.children, [], "no intent filter: only an explicit component starts it"
            )
        debuggable = binary_xml.decode_manifest(
            binary_xml.encode_manifest(renderer.manifest_tree("arm", debuggable=True))
        )
        self.assertIs(debuggable.children[1].attributes["debuggable"], True)

    def test_each_build_carries_the_library_of_its_abi_alone_and_the_page(self) -> None:
        jdk_requirement.find_jdk()
        with tempfile.TemporaryDirectory(prefix="wvrender-test-") as scratch_name:
            scratch = Path(scratch_name)
            library = scratch / "libkwebviewrenderer.so"
            library.write_bytes(b"\x7fELFprobe")
            for build, directory in (("arm", "lib/armeabi-v7a"), ("arm64", "lib/arm64-v8a")):
                apk = renderer.build_apk(scratch / f"{build}.apk", build, library)
                with zipfile.ZipFile(apk) as package:
                    names = set(package.namelist())
                    self.assertIn("classes.dex", names)
                    self.assertEqual(
                        {name for name in names if name.endswith(".so")},
                        {f"{directory}/libkwebviewrenderer.so"},
                    )
                    self.assertEqual(package.read("assets/page.html"), renderer.PAGE.read_bytes())
                self.assertTrue(
                    any(name.startswith("META-INF/") and name.endswith(".RSA") for name in names)
                )

    def test_the_page_makes_the_reports_the_runner_waits_for(self) -> None:
        page = renderer.PAGE.read_text()
        for text in (
            "report('idle round=",
            "report('done batches=",
            "report('batch='",
            "https://wr.invalid/",
        ):
            self.assertIn(text, page)
        for name in ("sizes", "batch", "period", "warm", "idle", "resume", "rounds", "view"):
            self.assertIn(f"'{name}'", page)
        for part in runner.PAGE_QUERY.split("&"):
            self.assertIn(f"'{part.split('=')[0]}'", page)

    def test_the_native_source_builds_freestanding_for_both_abis(self) -> None:
        clang, lld = shutil.which("clang++"), shutil.which("ld.lld")
        if clang is None or lld is None:
            self.skipTest("no clang++ or ld.lld on PATH")
        with tempfile.TemporaryDirectory(prefix="wvrender-test-") as scratch_name:
            scratch = Path(scratch_name)
            for build, (elf_class, machine) in (("arm", (1, 40)), ("arm64", (2, 183))):
                path = renderer.compile_library(
                    build, scratch / f"{build}.so", clang=clang, lld=lld
                )
                data = path.read_bytes()
                self.assertEqual(data[:4], b"\x7fELF")
                self.assertEqual(data[4], elf_class)
                self.assertEqual(struct.unpack_from("<HH", data, 16), (3, machine), build)
                for name in renderer.NEEDED:
                    self.assertIn(name.encode() + b"\0", data)
                self.assertIn(b"WRLockWord", data)
                self.assertIn(b"/proc/self/maps", data)


TOMBSTONE = """\
12-19 05:52:25.263  2861  2906 F DEBUG   : *** *** *** *** *** *** *** *** *** *** *** *** *** *** *** ***
12-19 05:52:25.263  2861  2906 F DEBUG   : Build fingerprint: 'Andarium/lineage_andarium/andarium:17/CP2A.260605.016/72:user/release-keys'
12-19 05:52:25.263  2861  2906 F DEBUG   : ABI: 'arm64'
12-19 05:52:25.263  2861  2906 F DEBUG   : Timestamp: 2026-12-19 05:52:24.988452096+0000
12-19 05:52:25.263  2861  2906 F DEBUG   : Cmdline: com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0
12-19 05:52:25.263  2861  2906 F DEBUG   : pid: 2861, ppid: 895, tid: 2906, name: Compositor  >>> com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0 <<<
12-19 05:52:25.263  2861  2906 F DEBUG   : uid: 99004
12-19 05:52:25.263  2861  2906 F DEBUG   : signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr --------
12-19 05:52:25.263  2861  2906 F DEBUG   : backtrace:
12-19 05:52:25.263  2861  2906 F DEBUG   :       #00 pc 000000000216aa24  /product/app/webview/webview.apk!libwebviewchromium.so (offset 0xd80000) (BuildId: d89c)
12-19 05:52:25.263  2861  2906 F DEBUG   :       #01 pc 000000000218668c  /product/app/webview/webview.apk!libwebviewchromium.so (offset 0xd80000) (BuildId: d89c)
12-19 05:52:25.263  2861  2906 F DEBUG   :       #02 pc 00000000021864f8  /product/app/webview/webview.apk!libwebviewchromium.so (offset 0xd80000) (BuildId: d89c)
12-19 05:52:25.263  2861  2906 F DEBUG   :       #03 pc 00000000021646a8  /product/app/webview/webview.apk!libwebviewchromium.so (offset 0xd80000) (BuildId: d89c)
12-19 05:52:25.263  2861  2906 F DEBUG   :       #04 pc 0000000000092db8  /apex/com.android.runtime/lib64/bionic/libc.so (__pthread_start(void*)+184) (BuildId: e2d9)
"""
GONE = "12-19 05:52:25.382  2833  2833 E WRRenderGone: render process gone: didCrash=true\n"
START = "12-19 05:52:00.100  2833  2870 I WRPage  : https://wr.invalid/start%20sizes%3D512\n"
QUIET = "12-19 05:52:10.100  2833  2870 I WRPage  : https://wr.invalid/idle%20round%3D1\n"
BATCH = "12-19 05:52:{second:02d}.100  2833  2870 I WRPage  : https://wr.invalid/batch%3D{number}\n"
DONE = "12-19 05:52:50.100  2833  2870 I WRPage  : https://wr.invalid/done%20batches%3D38\n"
PS = """\
  PID  PPID NAME
    1     0 init
  415     1 zygote64
  895   415 webview_zygote
 2106     1 zygote
 4980  2106 org.example.andarium.webviewrenderer
 5008   895 com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0
"""
#: The faulty image's process list: the renderer of a 32-bit application (4980) hangs below the 64-bit zygote.
PS_FAULT = PS
#: A fixed image's: the 32-bit application's renderer hangs below the 32-bit zygote, through its own WebView zygote.
PS_32 = """\
  PID  PPID NAME
    1     0 init
  415     1 zygote64
  895   415 webview_zygote
 2106     1 zygote
 2200  2106 webview_zygote
 4980  2106 org.example.andarium.webviewrenderer
 5008  2200 com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0
"""
#: A 64-bit application's renderer: below the 64-bit zygote.
PS_64 = """\
  PID  PPID NAME
    1     0 init
  415     1 zygote64
  895   415 webview_zygote
 4981   415 org.example.andarium.webviewrenderer64
 5008   895 com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0
"""
#: Out-of-process renderer numbers below and above the application's: the lowest new pid is read, as a number.
PS_SORT = """\
  PID  PPID NAME
    1     0 init
  415     1 zygote64
  895   415 webview_zygote
  900   415 com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:0
 5008   895 com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:1
12000   895 com.android.webview:sandboxed_process0:org.chromium.content.app.SandboxedProcessService0:2
"""
NO_RENDERER = """\
  PID  PPID NAME
    1     0 init
  415     1 zygote64
  895   415 webview_zygote
 4980  2106 org.example.andarium.webviewrenderer
"""


def lock_line(kind: str, pointer: int, start: int, size: int, data: str) -> str:
    return (
        f"12-19 05:52:13.373  2962  2983 I WRLockWord: {kind} ptr={pointer} map={start:x}-{start + size:x} "
        f"name=/memfd:shared_memory/59AB25C5_(deleted) bytes={data}\n"
    )


class ReadingTests(unittest.TestCase):
    def test_the_pages_reports_are_read_in_order_and_decoded(self) -> None:
        text = START + BATCH.format(second=1, number=1) + QUIET + "noise\n" + DONE
        self.assertEqual(
            runner.page_reports(text),
            ["start sizes=512", "batch=1", "idle round=1", "done batches=38"],
        )

    def test_a_tombstone_names_its_process_abi_signal_and_frames(self) -> None:
        stones = runner.tombstones(TOMBSTONE)
        self.assertEqual(len(stones), 1)
        stone = stones[0]
        self.assertTrue(stone.is_renderer)
        self.assertEqual(stone.pid, 2861)
        self.assertEqual(stone.abi, "arm64")
        self.assertTrue(stone.signal.startswith("signal 11 (SIGSEGV), code 1 (SEGV_MAPERR)"))
        self.assertEqual(
            [pc for _, pc, _ in stone.frames[:4]],
            ["000000000216aa24", "000000000218668c", "00000000021864f8", "00000000021646a8"],
        )
        description = stone.describe()
        self.assertIn("ABI arm64", description)
        self.assertIn("#0 000000000216aa24 libwebviewchromium.so", description)
        self.assertNotIn("__pthread_start", description, "only the first frames are named")

    def test_two_tombstones_keep_their_own_abi(self) -> None:
        second = (
            TOMBSTONE.replace("arm64", "arm")
            .replace("2861", "2999")
            .replace("sandboxed_process0", "other")
        )
        stones = runner.tombstones(TOMBSTONE + second)
        self.assertEqual(
            [(stone.pid, stone.abi) for stone in stones], [(2861, "arm64"), (2999, "arm")]
        )
        self.assertEqual([stone.is_renderer for stone in stones], [True, False])

    def test_the_renderer_chain_goes_up_to_the_zygote(self) -> None:
        self.assertEqual(
            runner.renderer_chain(PS), "renderer 5008 <- webview_zygote 895 <- zygote64 415"
        )
        self.assertEqual(
            runner.renderer_chain(PS_32), "renderer 5008 <- webview_zygote 2200 <- zygote 2106"
        )
        self.assertEqual(
            runner.renderer_chain("  PID  PPID NAME\n    1     0 init\n"),
            "no WebView renderer in the process list",
        )

    def test_renderers_are_sorted_as_numbers_and_the_ones_of_earlier_cases_are_skipped(
        self,
    ) -> None:
        # 12000 sorts before 5008 as a string, and 900 is a number of its own.
        chain = runner.find_chain(PS_SORT)
        self.assertEqual(chain.renderer, 900)
        chain = runner.find_chain(PS_SORT, known=frozenset({900}))
        self.assertEqual(chain.renderer, 5008)
        chain = runner.find_chain(PS_SORT, known=frozenset({900, 5008, 12000}))
        self.assertIsNone(chain)
        self.assertEqual(runner.renderer_pids(PS_SORT), frozenset({900, 5008, 12000}))

    def test_a_chain_is_judged_by_the_zygote_of_the_applications_bitness(self) -> None:
        self.assertEqual(runner.chain_problem(runner.find_chain(PS_32), "arm"), "")
        self.assertEqual(runner.chain_problem(runner.find_chain(PS_64), "arm64"), "")
        fault = runner.chain_problem(runner.find_chain(PS_FAULT), "arm")
        self.assertIn("32-bit application's renderer descends from zygote64, not zygote", fault)
        wrong = runner.chain_problem(runner.find_chain(PS_32), "arm64")
        self.assertIn("64-bit application's renderer descends from zygote, not zygote64", wrong)
        self.assertIn("no out-of-process WebView renderer", runner.chain_problem(None, "arm"))
        other = runner.find_chain(
            "  PID  PPID NAME\n  1 0 init\n 7 1 app\n 9 7 x:sandboxed_process0:y\n"
        )
        self.assertIn("does not come from the WebView zygote", runner.chain_problem(other, "arm"))

    def test_the_lock_word_after_a_purge_is_read_by_what_the_32_bit_side_left(self) -> None:
        size = 0x404000
        half = lock_line("changed", 4, 0xE4A79000, size, "000000001983" + "5f00" + "00" * 8)
        whole = lock_line("changed", 8, 0x7F37F35F8000, size, "00" * 16)
        locked = lock_line("changed", 4, 0xE4A79000, size, "01000000" + "00" * 12)
        other = lock_line("changed", 4, 0xE5180000, 0x600000, "0000000001000000" + "00" * 8)
        small = lock_line("changed", 4, 0xE547F000, 0x401000, "0000000001000000" + "00" * 8)
        gone = lock_line("gone", 4, 0xE4A79000, size, "?" * 32)
        counts = runner.lock_word_residue(half + locked + other + small + gone + half)
        self.assertEqual(dict(counts), {"half (browser pointers of 4 bytes)": 2})
        counts = runner.lock_word_residue(whole + locked)
        self.assertEqual(dict(counts), {"zero (browser pointers of 8 bytes)": 1})

    def test_a_good_run_a_death_and_an_unfinished_page_are_told_apart(self) -> None:
        good = START + QUIET + DONE
        ok, problems = runner.evaluate(good)
        self.assertTrue(ok, problems)
        ok, problems = runner.evaluate(good + GONE)
        self.assertFalse(ok)
        self.assertIn("onRenderProcessGone called 1 time(s): the renderer crashed", problems)
        ok, problems = runner.evaluate(good + TOMBSTONE)
        self.assertFalse(ok)
        self.assertIn("tombstone: com.android.webview:sandboxed_process0", problems)
        self.assertIn("ABI arm64", problems)
        ok, problems = runner.evaluate(START + QUIET)
        self.assertFalse(ok)
        self.assertIn("the page did not reach its end (last report: idle round=1)", problems)
        ok, problems = runner.evaluate("")
        self.assertIn("last report: none", problems)
        ok, problems = runner.evaluate(
            good + "12-19 05:52:25 1 1 E AndroidRuntime: FATAL EXCEPTION: main\n"
        )
        self.assertFalse(ok)
        self.assertIn("the application died with an exception", problems)

    def test_a_crash_of_another_process_is_not_the_renderers(self) -> None:
        other = TOMBSTONE.replace("sandboxed_process0", "other_process")
        ok, problems = runner.evaluate(START + QUIET + DONE + other)
        self.assertTrue(ok, problems)


class ScriptedGuest:
    """What run_case asks of a guest: adb commands, a shell, the process list and the liveness check."""

    adb = "adb"
    serial = "127.0.0.1:1"

    def __init__(self, log: str, trim_reply: str = "", ps: str = PS_32, before: str = "") -> None:
        self.log = log
        self.trim_reply = trim_reply
        self.ps = ps
        # What `ps` shows before the application starts (the first read of a case): renderers of earlier cases.
        self.before = before
        self.commands: list[str] = []

    def adb_run(self, *arguments: str, timeout: float = 30) -> subprocess.CompletedProcess:
        self.commands.append(" ".join(arguments))
        return subprocess.CompletedProcess(arguments, 0, "Starting: Intent { }\n")

    def shell(self, command: str, timeout: float = 30) -> str:
        self.commands.append(f"shell {command}")
        if command.startswith("ps "):
            if not any("am start" in earlier for earlier in self.commands):
                return self.before
            return self.ps
        if command.startswith("am send-trim-memory"):
            return self.trim_reply
        return ""

    def alive(self) -> None:
        pass


class CaseTests(unittest.TestCase):
    def run_case(self, guest: ScriptedGuest, build: str = "arm") -> str:
        with tempfile.TemporaryDirectory(prefix="wvrender-case-") as scratch:
            private = Path(scratch)

            def logging(guest, destination):
                destination.write_text(guest.log)
                return mock.Mock(), mock.Mock()

            ticks = iter(float(number) for number in range(100000))
            with (
                mock.patch.object(runner, "start_logging", logging),
                mock.patch.object(runner, "stop_logging"),
                mock.patch.object(runner.time, "sleep"),
                mock.patch.object(runner.time, "monotonic", lambda: next(ticks)),
            ):
                return runner.run_case(guest, build, private, "case")

    def trims(self, guest: ScriptedGuest) -> list[str]:
        return [command for command in guest.commands if "send-trim-memory" in command]

    def test_a_renderer_that_lives_on_passes_and_the_trim_is_sent_once_with_the_level(self) -> None:
        guest = ScriptedGuest(START + BATCH.format(second=3, number=3) + QUIET + DONE)
        note = self.run_case(guest)
        self.assertIn("the renderer lived on after the trim", note)
        self.assertIn("renderer 5008 <- webview_zygote 2200 <- zygote 2106", note)
        self.assertEqual(
            self.trims(guest),
            ["shell am send-trim-memory org.example.andarium.webviewrenderer RUNNING_CRITICAL"],
        )
        starts = [command for command in guest.commands if "am start" in command]
        self.assertEqual(len(starts), 1)
        self.assertIn(
            "-n org.example.andarium.webviewrenderer/org.example.andarium.webviewrenderer.Main",
            starts[0],
        )
        self.assertIn("file:///android_asset/page.html?" + runner.PAGE_QUERY, starts[0])
        self.assertIn("shell am force-stop org.example.andarium.webviewrenderer", guest.commands)

    def test_the_64_bit_build_runs_its_own_package(self) -> None:
        guest = ScriptedGuest(START + QUIET + DONE, ps=PS_64)
        note = self.run_case(guest, "arm64")
        self.assertIn("renderer 5008 <- webview_zygote 895 <- zygote64 415", note)
        self.assertEqual(
            self.trims(guest),
            ["shell am send-trim-memory org.example.andarium.webviewrenderer64 RUNNING_CRITICAL"],
        )

    def test_a_32_bit_application_with_a_64_bit_renderer_fails_even_if_the_renderer_lives_on(
        self,
    ) -> None:
        # The fault the fix removes, with the race that kills the renderer missed: the page ends, nobody dies.
        guest = ScriptedGuest(START + BATCH.format(second=3, number=3) + QUIET + DONE, ps=PS_FAULT)
        with self.assertRaises(runner.Failure) as raised:
            self.run_case(guest)
        message = str(raised.exception)
        self.assertIn("32-bit application's renderer descends from zygote64, not zygote", message)
        self.assertIn("renderer 5008 <- webview_zygote 895 <- zygote64 415", message)
        self.assertNotIn("onRenderProcessGone", message)

    def test_a_64_bit_application_whose_renderer_hangs_below_the_32_bit_zygote_fails(self) -> None:
        guest = ScriptedGuest(START + QUIET + DONE, ps=PS_32)
        with self.assertRaisesRegex(
            runner.Failure, "64-bit application's renderer descends from zygote, not"
        ):
            self.run_case(guest, "arm64")

    def test_a_page_with_no_out_of_process_renderer_fails(self) -> None:
        guest = ScriptedGuest(
            START + BATCH.format(second=3, number=3) + QUIET + DONE, ps=NO_RENDERER
        )
        with self.assertRaisesRegex(runner.Failure, "no out-of-process WebView renderer was seen"):
            self.run_case(guest)

    def test_a_renderer_of_an_earlier_case_is_not_this_cases(self) -> None:
        # The renderer 5008 lived before the application started and is the only one afterwards: none is new.
        guest = ScriptedGuest(
            START + BATCH.format(second=3, number=3) + QUIET + DONE, before=PS_FAULT, ps=PS_FAULT
        )
        with self.assertRaisesRegex(runner.Failure, "no out-of-process WebView renderer was seen"):
            self.run_case(guest)

    def test_a_death_after_the_trim_fails_with_the_tombstone(self) -> None:
        guest = ScriptedGuest(START + QUIET + TOMBSTONE + GONE)
        with self.assertRaises(runner.Failure) as raised:
            self.run_case(guest)
        message = str(raised.exception)
        self.assertIn("onRenderProcessGone called 1 time(s)", message)
        self.assertIn("ABI arm64, signal 11 (SIGSEGV)", message)
        self.assertIn("000000000216aa24", message)
        self.assertEqual(len(self.trims(guest)), 1)

    def test_a_page_that_never_goes_quiet_trims_nothing_and_fails(self) -> None:
        guest = ScriptedGuest(START + BATCH.format(second=3, number=3) + DONE)
        with self.assertRaisesRegex(runner.Failure, "never went quiet, so no memory was trimmed"):
            self.run_case(guest)
        self.assertEqual(self.trims(guest), [])

    def test_a_page_that_stops_short_fails_at_the_limit(self) -> None:
        guest = ScriptedGuest(START + QUIET)
        with self.assertRaisesRegex(runner.Failure, "did not reach its end"):
            self.run_case(guest)

    def test_a_trim_the_system_refuses_is_a_failure_of_the_run_not_a_pass(self) -> None:
        guest = ScriptedGuest(
            START + QUIET + DONE,
            trim_reply="Unable to set a higher trim level than current level\n",
        )
        with self.assertRaisesRegex(runner.Failure, "the trim of memory was refused"):
            self.run_case(guest)


class RegistrationTests(unittest.TestCase):
    def test_the_runner_and_its_tooling_test_are_registered(self) -> None:
        integration = (TESTS / "integration/android/CMakeLists.txt").read_text()
        self.assertIn("NAME android-webview-renderer", integration)
        self.assertIn("UML_ANDROID_WEBVIEW_RENDERER_RELEASE", integration)
        self.assertIn("run_android_webview_renderer.py", integration)
        tooling = (TESTS / "tooling/android/ToolingTests.cmake").read_text()
        self.assertIn("NAME android17-webview-renderer-runner", tooling)
        self.assertIn("test_webview_renderer_runner.py", tooling)

    def test_the_test_is_opt_in_like_the_other_guest_runners(self) -> None:
        integration = (TESTS / "integration/android/CMakeLists.txt").read_text()
        block = integration[integration.index("UML_ANDROID_WEBVIEW_RENDERER_RELEASE") :]
        self.assertIn(
            "if(UML_ANDROID_WEBVIEW_RENDERER_RELEASE AND TARGET uml-darwin-android17)", block
        )
        self.assertIn("LABELS guest;boot;android", block)


if __name__ == "__main__":
    unittest.main()
