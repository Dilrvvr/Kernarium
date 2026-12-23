#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The stand-in debugger that serves the JIT's request for executable memory.

``JitService`` decides each request from the three registers and makes the
pages runnable through a function it is given, so the decisions run here with
a fake memory: a region the process mapped, written one page (or, in the
chunked mode, several) at a time, a refusal for anything else, and a detach on
command. What lldb is asked in each blessing mode and by the round-trip probe
runs against a stand-in lldb module. The host side's parts that need no device
are checked too: which listed process is the launch a debugger attaches to
(never an older instance still listed), the lldb command line, and how the
Android runner records a run's JIT.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import contextlib
import io
import pathlib
import shlex  # noqa: E402
import signal  # noqa: E402
import subprocess  # noqa: E402
import sys
import tempfile
import threading  # noqa: E402
import types
import unittest
from unittest import mock

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(REPOSITORY / "tests" / "perf"))
sys.path.insert(0, str(REPOSITORY / "tools"))
import andarium  # noqa: E402
import ios_jit_debugger as debugger  # noqa: E402
import run_ios_device_android as runner  # noqa: E402

REGION = 0x10_4000_0000
PAGE = debugger.PAGE_BYTES


def service(
    *, fail_at: int | None = None, mode: debugger.BlessMode = debugger.BlessMode()
) -> tuple[debugger.JitService, list[int], list[str]]:
    writes: list[int] = []
    messages: list[str] = []
    sizes: list[int] = []

    def write(address: int, size: int) -> bool:
        if fail_at is not None and len(writes) == fail_at:
            return False
        writes.append(address)
        sizes.append(size)
        return True

    jit = debugger.JitService(write, messages.append, mode)
    jit.sizes = sizes
    return jit, writes, messages


class ServiceTests(unittest.TestCase):
    def test_a_prepare_request_writes_one_byte_in_each_page(self) -> None:
        jit, writes, _ = service()
        reply = jit.handle(debugger.decode(debugger.PREPARE, REGION, 5 * PAGE))
        self.assertEqual(reply, debugger.Reply(x0=REGION))
        self.assertEqual(writes, [REGION + n * PAGE for n in range(5)])
        self.assertEqual(jit.prepared_pages, 5)
        self.assertFalse(jit.detached)

    def test_a_length_that_ends_inside_a_page_covers_that_page(self) -> None:
        jit, writes, _ = service()
        jit.handle(debugger.decode(debugger.PREPARE, REGION, 2 * PAGE + 1))
        self.assertEqual(len(writes), 3)

    def test_a_request_the_debugger_cannot_serve_is_refused_with_no_write(self) -> None:
        for address, length in (
            (0, PAGE),  # the process must map the region
            (REGION + 8, PAGE),  # not page aligned
            (debugger.ADDRESS_LIMIT - PAGE, 2 * PAGE),  # past 40 bits
        ):
            with self.subTest(address=address):
                jit, writes, messages = service()
                reply = jit.handle(debugger.decode(debugger.PREPARE, address, length))
                self.assertEqual(reply, debugger.Reply(x0=0))
                self.assertEqual(writes, [])
                self.assertTrue(messages and "refused" in messages[0])

    def test_a_write_that_fails_refuses_the_whole_request(self) -> None:
        jit, writes, _ = service(fail_at=2)
        reply = jit.handle(debugger.decode(debugger.PREPARE, REGION, 4 * PAGE))
        self.assertEqual(reply, debugger.Reply(x0=0))
        self.assertEqual(len(writes), 2)

    def test_an_empty_region_needs_no_write(self) -> None:
        jit, writes, _ = service()
        self.assertEqual(
            jit.handle(debugger.decode(debugger.PREPARE, REGION, 0)), debugger.Reply(x0=REGION)
        )
        self.assertEqual(writes, [])

    def test_detach_is_asked_for_once_and_remembered(self) -> None:
        jit, writes, _ = service()
        reply = jit.handle(debugger.decode(debugger.DETACH, 0, 0))
        self.assertEqual(reply.detach, True)
        self.assertTrue(jit.detached)
        self.assertEqual(writes, [])

    def test_a_command_it_does_not_know_is_resumed_past(self) -> None:
        jit, writes, messages = service()
        self.assertIsNone(jit.handle(debugger.decode(7, REGION, PAGE)))
        self.assertEqual(writes, [])
        self.assertIn("unknown", messages[0])

    def test_the_command_is_the_low_half_of_the_register(self) -> None:
        # w16 is what the process sets; the upper half is whatever x16 held.
        request = debugger.decode(0xDEAD_BEEF_0000_0001, REGION, PAGE)
        self.assertEqual(request.command, debugger.PREPARE)

    def test_the_request_is_brk_f00d(self) -> None:
        self.assertEqual(debugger.REQUEST_WORD, 0xD4200000 | (0xF00D << 5))


class BlessModeTests(unittest.TestCase):
    """The modes of the command line and the arithmetic of the writes."""

    def test_the_modes_are_named_as_given(self) -> None:
        for text, kind, pages in (
            ("packet", "packet", 1),
            ("sbwrite", "sbwrite", 1),
            ("chunk:1", "chunk", 1),
            ("chunk:8", "chunk", 8),
            ("chunk:1024", "chunk", 1024),
        ):
            with self.subTest(text=text):
                mode = debugger.parse_bless_mode(text)
                self.assertEqual((mode.kind, mode.pages), (kind, pages))
                self.assertEqual(str(mode), text)
        self.assertEqual(debugger.BlessMode(), debugger.parse_bless_mode("packet"))

    def test_any_other_mode_is_refused(self) -> None:
        for text in (
            "",
            "Packet",
            "packet:2",
            "sbwrite:1",
            "chunk",
            "chunk:",
            "chunk:0",
            "chunk:-8",
            "chunk:1025",
            "chunk:8x",
            "pages:8",
        ):
            with self.subTest(text=text):
                with self.assertRaises(argparse.ArgumentTypeError):
                    debugger.parse_bless_mode(text)

    def test_a_probe_count_is_a_bounded_number(self) -> None:
        self.assertEqual(debugger.parse_probe_count("0"), 0)
        self.assertEqual(debugger.parse_probe_count("1000"), 1000)
        for text in ("", "-1", "1.5", "10001"):
            with self.subTest(text=text):
                with self.assertRaises(argparse.ArgumentTypeError):
                    debugger.parse_probe_count(text)

    def test_the_writes_cover_the_region_once_in_order(self) -> None:
        for pages in (1, 2, 8, 64):
            for length in (1, PAGE, PAGE + 1, 7 * PAGE, 64 * PAGE, 65 * PAGE - 8, 7584 * PAGE):
                with self.subTest(pages=pages, length=length):
                    spans = list(debugger.write_spans(REGION, length, pages))
                    self.assertEqual(spans[0][0], REGION)
                    for (start, size), (following, _) in zip(spans, spans[1:]):
                        self.assertEqual(start + size, following)
                        self.assertEqual(size, pages * PAGE)
                    self.assertEqual(sum(size for _, size in spans), length)
                    self.assertLessEqual(spans[-1][1], pages * PAGE)
                    self.assertGreater(spans[-1][1], 0)
                    self.assertEqual(len(spans), -(-debugger.page_count(length) // pages))
                    self.assertTrue(all(start % PAGE == 0 for start, _ in spans))

    def test_a_chunked_request_writes_spans_and_counts_every_page(self) -> None:
        jit, writes, messages = service(mode=debugger.BlessMode("chunk", 8))
        reply = jit.handle(debugger.decode(debugger.PREPARE, REGION, 19 * PAGE))
        self.assertEqual(reply, debugger.Reply(x0=REGION))
        self.assertEqual(writes, [REGION, REGION + 8 * PAGE, REGION + 16 * PAGE])
        self.assertEqual(jit.sizes, [8 * PAGE, 8 * PAGE, 3 * PAGE])
        self.assertEqual(jit.prepared_pages, 19)
        self.assertRegex(messages[-1], r"19 pages in [0-9.]+ s \(chunk:8, 3 writes\)$")
        # The runner still reads the region and its time from the line.
        record = runner.jit_record("", messages[-1])
        self.assertEqual((record["region_bytes"], record["region_pages"]), (19 * PAGE, 19))

    def test_a_chunk_that_fails_refuses_the_whole_request(self) -> None:
        jit, writes, messages = service(fail_at=1, mode=debugger.BlessMode("chunk", 8))
        reply = jit.handle(debugger.decode(debugger.PREPARE, REGION, 19 * PAGE))
        self.assertEqual(reply, debugger.Reply(x0=0))
        self.assertEqual(len(writes), 1)
        self.assertEqual(messages[-1], "the write at page 8 of 19 failed")


# Where the fake device keeps the installed application.
APPLICATION = "/var/containers/Bundle/Application/X/Orchid.app/"


class FakeLldb:
    """The parts of lldb's module and of one stopped process that the serving
    loop uses. Each ``Continue`` stops at the next request."""

    eStateInvalid, eStateStopped, eStateRunning = 0, 5, 6
    eStateDetached, eStateExited = 9, 10

    class SBError:
        failed = False

        def Success(self) -> bool:
            return not self.failed

        def Fail(self) -> bool:
            return self.failed

        def GetCString(self) -> str:
            return "failed"

    class SBCommandReturnObject:
        output = ""
        ok = True

        def GetOutput(self) -> str:
            return self.output

        def GetError(self) -> str:
            return ""

        def Succeeded(self) -> bool:
            return self.ok

    def __init__(
        self,
        requests: list[tuple[int, int, int]],
        *,
        write_memory_short: bool = False,
        read_cache: str = "false",
        read_cache_fault: str = "",
    ) -> None:
        # The debugger's disable-memory-cache setting, and how a command on
        # it goes wrong: "show" or "set" fails, or "ignored" succeeds and
        # changes nothing.
        self.read_cache = read_cache
        self.read_cache_fault = read_cache_fault
        self.requests = list(requests)
        self.events: list[tuple] = []
        self.results: list[int] = []
        self.registers: dict[str, int] = {}
        self.pc = 0x1000
        self.write_memory_short = write_memory_short
        self.state = self.eStateStopped
        # The path lldb reports as the process's executable; "" is none.
        self.executable = ""

    # The debugger and its interpreter.
    def GetCommandInterpreter(self):
        return self

    def GetSelectedTarget(self):
        return self

    def GetProcess(self):
        return self

    def GetNumTargets(self) -> int:
        return 1

    def GetTargetAtIndex(self, _index: int):
        return self

    # The target's executable and the process's information: both a file spec
    # of ``executable``, with no module.
    def GetExecutable(self):
        directory, _, name = self.executable.rpartition("/")
        return types.SimpleNamespace(
            IsValid=lambda: bool(name),
            GetFilename=lambda: name,
            GetDirectory=lambda: directory,
        )

    def FindModule(self, _spec):
        return types.SimpleNamespace(IsValid=lambda: False)

    def GetProcessInfo(self):
        return types.SimpleNamespace(IsValid=lambda: False)

    def SetAsync(self, _value: bool) -> None:
        pass

    def HandleCommand(self, command: str, result) -> None:
        self.events.append(("command", command))
        words = command.split()
        if "target.process.disable-memory-cache" in words:
            verb = words[1]
            if self.read_cache_fault == verb:
                result.ok = False
            elif verb == "show":
                result.output = (
                    f"target.process.disable-memory-cache (boolean) = {self.read_cache}\n"
                )
            elif self.read_cache_fault != "ignored":
                self.read_cache = words[-1]
        packet = debugger.re.search(r'packet send "([^"]*)"', command)
        if packet:
            reply = "QCp1.2" if packet[1] == "qC" else "OK"
            result.output = f"  response: {reply}\n"

    # The process, which is also its own only thread and frame.
    def IsValid(self) -> bool:
        return True

    def GetState(self) -> int:
        return self.state

    def SendAsyncInterrupt(self) -> None:
        self.events.append(("interrupt",))

    def GetProcessID(self) -> int:
        return 4242

    def GetSelectedThread(self):
        return self

    def GetFrameAtIndex(self, _index: int):
        return self

    def GetStopDescription(self, _length: int) -> str:
        return "stop"

    def __iter__(self):
        return iter([self])

    def GetPC(self) -> int:
        return self.pc

    def SetPC(self, pc: int) -> None:
        self.pc = pc

    def FindRegister(self, name: str):
        fake = self

        class Register:
            def GetValueAsUnsigned(self) -> int:
                return fake.registers[name]

            def SetValueFromCString(self, text: str) -> None:
                fake.results.append(int(text, 16))

        return Register()

    def Continue(self):
        self.events.append(("continue",))
        command, address, length = self.requests.pop(0)
        self.registers = {"x16": command, "x0": address, "x1": length}
        self.pc = 0x1000
        return self.SBError()

    def ReadUnsignedFromMemory(self, address: int, _size: int, _error) -> int:
        return debugger.REQUEST_WORD if address == 0x1000 else 0

    def ReadMemory(self, address: int, size: int, _error) -> bytes:
        self.events.append(("read", address, size))
        return bytes(size)

    def WriteMemory(self, address: int, data: bytes, error) -> int:
        self.events.append(("write", address, data))
        return len(data) - (1 if self.write_memory_short else 0)

    def Detach(self, keep_stopped: bool = True):
        self.events.append(("detach", keep_stopped))
        self.state = self.eStateDetached
        return self.SBError()

    def module(self) -> types.ModuleType:
        module = types.ModuleType("lldb")
        for name in (
            "SBError",
            "SBCommandReturnObject",
            "eStateInvalid",
            "eStateStopped",
            "eStateExited",
            "eStateDetached",
        ):
            setattr(module, name, getattr(self, name))
        return module

    def serve(self, timeout: float = 60, messages: list[str] | None = None, **options) -> list[str]:
        messages = [] if messages is None else messages
        with mock.patch.dict(sys.modules, {"lldb": self.module()}):
            debugger._serve(self, timeout, messages.append, **options)
        return messages

    def detaches(self) -> list[tuple]:
        return [event for event in self.events if event[0] == "detach"]


class LldbTests(unittest.TestCase):
    """What each mode asks of lldb, and the probe before the first Continue."""

    def requests(self, pages: int) -> list[tuple[int, int, int]]:
        return [(debugger.PREPARE, REGION, pages * PAGE), (debugger.DETACH, 0, 0)]

    def packets(self, fake: FakeLldb) -> list[str]:
        return [
            match[1]
            for event in fake.events
            if event[0] == "command"
            for match in [debugger.re.search(r'send "([^"]*)"', event[1])]
            if match
        ]

    def writes(self, fake: FakeLldb) -> list[tuple[int, bytes]]:
        return [(event[1], event[2]) for event in fake.events if event[0] == "write"]

    def test_the_default_sends_one_packet_for_a_byte_of_each_page(self) -> None:
        fake = FakeLldb(self.requests(3))
        fake.serve()
        self.assertEqual(self.packets(fake), [f"M{REGION + n * PAGE:x},1:69" for n in range(3)])
        self.assertEqual(self.writes(fake), [])
        self.assertEqual(fake.results, [REGION])

    def test_sbwrite_writes_that_byte_through_the_scripting_api(self) -> None:
        fake = FakeLldb(self.requests(3))
        fake.serve(mode=debugger.parse_bless_mode("sbwrite"))
        self.assertEqual(self.writes(fake), [(REGION + n * PAGE, b"\x69") for n in range(3)])
        self.assertEqual(self.packets(fake), [])
        self.assertEqual(fake.results, [REGION])

    def test_chunk_writes_zero_filled_pages(self) -> None:
        fake = FakeLldb(self.requests(5))
        fake.serve(mode=debugger.parse_bless_mode("chunk:2"))
        self.assertEqual(
            self.writes(fake),
            [
                (REGION, bytes(2 * PAGE)),
                (REGION + 2 * PAGE, bytes(2 * PAGE)),
                (REGION + 4 * PAGE, bytes(PAGE)),
            ],
        )
        self.assertEqual(fake.results, [REGION])

    def test_a_write_that_stays_short_refuses_the_request(self) -> None:
        for mode in ("sbwrite", "chunk:2"):
            with self.subTest(mode=mode):
                fake = FakeLldb(self.requests(5), write_memory_short=True)
                messages = fake.serve(mode=debugger.parse_bless_mode(mode))
                self.assertEqual(len(self.writes(fake)), debugger.PACKET_RETRIES)
                self.assertEqual(fake.results, [0])
                self.assertIn("the write at page 0 of 5 failed", messages)

    def test_the_probe_times_reads_and_packets_before_the_process_runs(self) -> None:
        fake = FakeLldb(self.requests(1))
        messages = fake.serve(probes=4)
        first = fake.events.index(("continue",))
        before = fake.events[:first]
        self.assertEqual(
            [event for event in before if event[0] == "read"], [("read", 0x1000, 1)] * 4
        )
        commands = [event[1] for event in before if event[0] == "command"]
        self.assertEqual(sum('packet send "qC"' in command for command in commands), 4)
        # The cache is off while the calls are timed and as before after them.
        off = commands.index("settings set target.process.disable-memory-cache true")
        back = commands.index("settings set target.process.disable-memory-cache false")
        self.assertTrue(
            all(off < n < back for n, command in enumerate(commands) if "qC" in command)
        )
        self.assertEqual(fake.read_cache, "false")
        self.assertEqual(sum(message.startswith("round trip probe: 4 ") for message in messages), 2)

    def test_the_probe_leaves_a_cache_that_was_off_as_it_was(self) -> None:
        fake = FakeLldb(self.requests(1), read_cache="true")
        fake.serve(probes=2)
        self.assertEqual(fake.read_cache, "true")

    def test_the_probe_times_nothing_unless_the_cache_is_off(self) -> None:
        for fault, said in (
            ("show", "could not be read"),
            ("set", "could not be turned off"),
            ("ignored", "could not be turned off"),
        ):
            with self.subTest(fault=fault):
                fake = FakeLldb(self.requests(1), read_cache_fault=fault)
                messages = fake.serve(probes=4)
                self.assertFalse([event for event in fake.events if event[0] == "read"])
                self.assertFalse(
                    any("qC" in event[1] for event in fake.events if event[0] == "command")
                )
                self.assertEqual(fake.read_cache, "false")
                (line,) = [
                    m for m in messages if m.startswith("round trip probe:") and "put back" not in m
                ]
                self.assertIn(said, line)
                # The region is served all the same.
                self.assertEqual(fake.results, [REGION])

    def test_a_process_that_appears_after_the_script_starts_is_served(self) -> None:
        class AttachingLate(FakeLldb):
            looks = 0

            def GetProcess(self):
                self.looks += 1
                # Before the attach is done the target has no process.
                if self.looks < 5:
                    return types.SimpleNamespace(IsValid=lambda: False)
                return self

        fake = AttachingLate(self.requests(1))
        clock = iter(range(1000))
        with (
            mock.patch.object(debugger.time, "sleep"),
            mock.patch.object(debugger.time, "monotonic", side_effect=lambda: next(clock)),
        ):
            messages = fake.serve()
        self.assertIn("attached to pid 4242", messages)
        self.assertEqual(fake.results, [REGION])

    def test_a_process_of_a_target_that_is_not_selected_is_served(self) -> None:
        class Unselected(FakeLldb):
            def GetSelectedTarget(self):
                nothing = types.SimpleNamespace(IsValid=lambda: False)
                return types.SimpleNamespace(GetProcess=lambda: nothing)

        fake = Unselected(self.requests(1))
        self.assertIn("attached to pid 4242", fake.serve(timeout=5))
        self.assertEqual(fake.results, [REGION])

    def test_a_detach_request_detaches_once_and_lets_the_process_run(self) -> None:
        fake = FakeLldb(self.requests(1))
        messages = fake.serve()
        self.assertEqual(fake.detaches(), [("detach", False)])
        self.assertEqual(messages[-1], "detached")

    def test_the_end_of_the_time_interrupts_the_process_and_detaches(self) -> None:
        class Running(FakeLldb):
            interrupted = threading.Event()

            def Continue(self):
                # The process runs and asks for nothing until it is interrupted.
                self.events.append(("continue",))
                if not self.interrupted.wait(10):
                    raise AssertionError("never interrupted")
                self.pc = 0x2000
                return self.SBError()

            def SendAsyncInterrupt(self) -> None:
                self.interrupted.set()

        fake = Running([])
        messages = fake.serve(timeout=0.2)
        self.assertIn("the time is up", messages)
        self.assertEqual(fake.detaches(), [("detach", False)])

    def test_a_continue_that_fails_or_raises_detaches(self) -> None:
        class Failing(FakeLldb):
            def Continue(self):
                error = self.SBError()
                error.failed = True
                return error

        class Raising(FakeLldb):
            def Continue(self):
                raise RuntimeError("lost")

        fake = Failing([])
        self.assertIn("continue failed: failed", fake.serve())
        self.assertEqual(fake.detaches(), [("detach", False)])
        fake = Raising([])
        with self.assertRaises(RuntimeError):
            fake.serve()
        self.assertEqual(fake.detaches(), [("detach", False)])

    def test_a_request_pending_at_the_release_is_refused(self) -> None:
        class Lost(FakeLldb):
            def ReadUnsignedFromMemory(self, address: int, _size: int, _error) -> int:
                return debugger.REQUEST_WORD if address == 0x1000 else 0

            def WriteMemory(self, address, data, error):
                raise RuntimeError("lost in the middle of a request")

        fake = Lost(self.requests(2))
        with self.assertRaises(RuntimeError):
            fake.serve(mode=debugger.parse_bless_mode("sbwrite"))
        self.assertEqual((fake.results, fake.pc), ([0], 0x1004))
        self.assertEqual(fake.detaches(), [("detach", False)])

    def test_the_serving_command_releases_on_any_way_out_and_fails(self) -> None:
        for arguments, fault in (
            ("--timeout -inf", None),
            ("--timeout nan", None),
            ("--no-such-option", None),
            ("--timeout 5", RuntimeError("lost")),
            ("--timeout 5", KeyboardInterrupt()),
        ):
            with self.subTest(arguments=arguments, fault=fault):
                fake = FakeLldb([])
                result = mock.Mock()
                served = mock.patch.object(debugger, "_serve_attached", side_effect=fault)
                with (
                    mock.patch.dict(sys.modules, {"lldb": fake.module()}),
                    contextlib.redirect_stderr(io.StringIO()),
                    served as serving,
                ):
                    debugger.serve(fake, arguments, None, result, None)
                self.assertEqual(serving.called, fault is not None)
                self.assertTrue(fake.detaches())
                result.SetError.assert_called_once()

    def test_the_caller_s_deadline_cuts_the_serving_time(self) -> None:
        with mock.patch.object(debugger.time, "time", return_value=1000.0):
            self.assertEqual(debugger.serving_seconds(900, "1060"), 60)
            self.assertEqual(debugger.serving_seconds(30, "1060"), 30)
            self.assertEqual(debugger.serving_seconds(900, "900"), 0)
            for none in (None, "", "soon", "nan"):
                self.assertEqual(debugger.serving_seconds(900, none), 900)

    def test_a_process_of_another_program_is_not_served(self) -> None:
        program = "/var/containers/Bundle/Application/X/Andarium.app/Andarium"
        other = "/private/var/containers/Bundle/Application/Y/Andarium.app/Andarium"
        for executable in ("/usr/libexec/other", other, ""):
            with self.subTest(executable=executable):
                fake = FakeLldb(self.requests(1))
                fake.executable = executable
                messages = fake.serve(program=program)
                self.assertIn("is not Andarium.app/Andarium", " ".join(messages))
                self.assertNotIn(("continue",), fake.events)
                self.assertEqual(fake.detaches(), [("detach", False)])
        fake = FakeLldb(self.requests(1))
        fake.executable = "/private" + program
        self.assertIn("attached to pid 4242", fake.serve(program=program))
        self.assertEqual(fake.results, [REGION])

    def test_which_reported_paths_are_the_program(self) -> None:
        root = "/var/containers/Bundle/Application/X/"
        program = root + "Andarium.app/Andarium"
        copy = "/build/Debug-iphoneos/Andarium.app/Andarium"
        for reported, wanted, answer in (
            ([program], program, True),
            (["/private" + program], program, True),
            ([copy, program], program, True),
            ([copy], program, True),
            # A path on the device decides, whatever a copy is called.
            ([copy, root + "Kernarium.app/Kernarium"], program, False),
            (["/build/Kernarium.app/Kernarium"], program, False),
            (["/usr/libexec/Andarium"], program, False),
            ([], program, False),
            # The application's directory: an executable directly in it.
            ([program], root + "Andarium.app/", True),
            ([copy], root + "Andarium.app/", True),
            ([root + "Andarium.app/PlugIns/P.appex/P"], root + "Andarium.app/", False),
            (
                ["/var/containers/Bundle/Application/Y/Andarium.app/Andarium"],
                root + "Andarium.app/",
                False,
            ),
            (["/build/Other.app/Andarium"], root + "Andarium.app/", False),
        ):
            with self.subTest(reported=reported, wanted=wanted):
                self.assertIs(debugger.is_program(reported, wanted), answer)

    def test_no_probe_is_made_unless_asked_for(self) -> None:
        fake = FakeLldb(self.requests(1))
        fake.serve()
        self.assertFalse([event for event in fake.events if event[0] == "read"])
        self.assertFalse(
            any(
                "disable-memory-cache" in event[1] for event in fake.events if event[0] == "command"
            )
        )


class Unwritable(io.StringIO):
    """A stream whose reader is gone."""

    def write(self, _text: str) -> int:
        raise BrokenPipeError(32, "the reader is gone")


class ReleaseTests(unittest.TestCase):
    """Whatever goes wrong, what the debugger holds is let go."""

    def test_a_line_that_cannot_be_written_does_not_stop_the_release(self) -> None:
        fake = FakeLldb([])
        result = mock.Mock()
        with (
            mock.patch.dict(sys.modules, {"lldb": fake.module()}),
            contextlib.redirect_stderr(Unwritable()),
            mock.patch.object(debugger, "_serve_attached", side_effect=RuntimeError("lost")),
        ):
            debugger.serve(fake, "--timeout 5", None, result, None)
        self.assertEqual(fake.detaches(), [("detach", False)])
        result.SetError.assert_called_once()

    def test_a_process_that_cannot_be_released_does_not_keep_the_next(self) -> None:
        class Numbered(FakeLldb):
            def __init__(self, number: int, broken: bool = False) -> None:
                super().__init__([])
                self.number, self.broken = number, broken

            def GetProcessID(self) -> int:
                return self.number

            def Detach(self, keep_stopped: bool = True):
                if self.broken:
                    raise RuntimeError("lost")
                return super().Detach(keep_stopped)

        first, second = Numbered(1, broken=True), Numbered(2)

        class Both(FakeLldb):
            def GetSelectedTarget(self):
                return first

            def GetNumTargets(self) -> int:
                return 2

            def GetTargetAtIndex(self, index: int):
                return (first, second)[index]

        messages: list[str] = []
        with mock.patch.dict(sys.modules, {"lldb": first.module()}):
            debugger.release(Both([]), messages.append)
        self.assertEqual(second.detaches(), [("detach", False)])
        outcomes = [line for line in messages if line.startswith("detach")]
        self.assertEqual(outcomes, ["detach failed: RuntimeError", "detached"])

    def test_a_region_is_not_made_runnable_past_the_deadline(self) -> None:
        clock = [1000.0]

        class Slow(FakeLldb):
            def WriteMemory(self, address: int, data: bytes, error) -> int:
                clock[0] += 10.0
                return super().WriteMemory(address, data, error)

        fake = Slow([(debugger.PREPARE, REGION, 50 * PAGE), (debugger.DETACH, 0, 0)])
        with mock.patch.object(debugger.time, "monotonic", side_effect=lambda: clock[0]):
            fake.serve(timeout=60, mode=debugger.parse_bless_mode("sbwrite"))
        written = [event for event in fake.events if event[0] == "write"]
        self.assertEqual(len(written), 6)
        self.assertEqual(fake.results, [0])
        self.assertEqual(fake.detaches(), [("detach", False)])


class LldbChoiceTests(unittest.TestCase):
    """The lldb that attaches is chosen by the version it says it is."""

    XCODE = "/xcode/usr/bin/lldb"

    @property
    def tools(self) -> str:
        return debugger.COMMAND_LINE_TOOLS_LLDB

    def chosen(self, versions: dict, named: str | None = None, variable: str = ""):
        environment = {debugger.LLDB_VARIABLE: variable} if variable else {}
        with (
            mock.patch.dict(debugger.os.environ, environment, clear=True),
            mock.patch.object(debugger, "selected_lldb", return_value=self.XCODE),
            mock.patch.object(debugger, "lldb_version", side_effect=versions.get),
        ):
            return debugger.choose_lldb(named)

    def test_the_selected_one_unless_its_version_is_known_to_fail(self) -> None:
        good = {self.XCODE: "2103.0.34.103", self.tools: "2103.0.34.103"}
        self.assertEqual(self.chosen(good), (self.XCODE, "2103.0.34.103"))
        bad = {**good, self.XCODE: "2103.0.37.1"}
        self.assertEqual(self.chosen(bad), (self.tools, "2103.0.34.103"))
        for versions, words in (
            ({self.XCODE: "2103.0.37.1"}, "lldb-2103.0.37.1 does not attach"),
            ({}, "no lldb runs here"),
        ):
            with self.subTest(versions=versions):
                with self.assertRaisesRegex(debugger.DebuggerError, words):
                    self.chosen(versions)

    def test_a_named_one_is_taken_and_the_option_goes_before_the_variable(self) -> None:
        versions = {"/a/lldb": "2103.0.37.1", "/b/lldb": "1600"}
        self.assertEqual(self.chosen(versions, variable="/a/lldb"), ("/a/lldb", "2103.0.37.1"))
        self.assertEqual(
            self.chosen(versions, "/b/lldb", variable="/a/lldb"), ("/b/lldb", "1600")
        )
        with self.assertRaisesRegex(debugger.DebuggerError, "does not run as an lldb"):
            self.chosen(versions, "/c/lldb")

    def test_the_version_is_the_one_lldb_prints(self) -> None:
        for output, status, version in (
            (b"lldb-2103.0.34.103\nApple Swift version 6.3\n", 0, "2103.0.34.103"),
            (b"lldb-2103.0.34.103\n", 1, None),
            (b"no such thing\n", 0, None),
        ):
            done = subprocess.CompletedProcess([], status, stdout=output)
            with self.subTest(output=output, status=status):
                with mock.patch.object(debugger.subprocess, "run", return_value=done):
                    self.assertEqual(debugger.lldb_version("/x/lldb"), version)
        with mock.patch.object(debugger.subprocess, "run", side_effect=FileNotFoundError()):
            self.assertIsNone(debugger.lldb_version("/x/lldb"))


class AttachWaitTests(unittest.TestCase):
    def test_an_attach_that_shows_no_target_ends_as_nothing_attached(self) -> None:
        with tempfile.TemporaryDirectory() as name:
            log = pathlib.Path(name) / "log"
            log.write_text("12:00:00 waiting\n")
            for status, timeout, words in (
                (None, 0.0, "nothing attached within 0 seconds"),
                (1, 60.0, "nothing attached: lldb ended with status 1"),
            ):
                lldb = mock.Mock(**{"poll.return_value": status})
                with self.subTest(status=status):
                    with self.assertRaisesRegex(debugger.DebuggerError, words):
                        debugger.wait_for_attach(lldb, log, 0, 123, timeout)
            with log.open("a") as file:
                file.write("12:00:01 attached to pid 123\n")
            debugger.wait_for_attach(mock.Mock(), log, 0, 123, 0.0)


class HostSideTests(unittest.TestCase):
    """The debugger attaches to the process of its own launch. The device's
    list of processes can still hold an older instance of the application, and
    attaching to that one leaves the new process stopped for ever; devicectl
    writes no report of the launch while it holds the console."""

    LISTING = {
        "result": {
            "runningProcesses": [
                {"executable": "file:///usr/libexec/other", "processIdentifier": 90},
                {
                    "executable": "file:///private/var/containers/Bundle/Application/X/Andarium.app/Andarium",
                    "processIdentifier": 1234,
                },
                {
                    "executable": "file:///private/var/containers/Bundle/Application/Y/Andarium.app/Andarium",
                    "processIdentifier": 2345,
                },
                {
                    "executable": "file:///private/var/containers/Bundle/Application/Z/AndariumPreview.app/AndariumPreview",
                    "processIdentifier": 3456,
                },
            ]
        }
    }

    def setUp(self) -> None:
        chosen = mock.patch.object(
            debugger, "choose_lldb", return_value=("/toolchain/lldb", "1")
        )
        chosen.start()
        self.addCleanup(chosen.stop)

    def test_every_pid_of_the_application_is_found(self) -> None:
        self.assertEqual(debugger.find_pids(self.LISTING, "Andarium"), {1234, 2345})
        self.assertEqual(debugger.find_pids(self.LISTING, "Absent"), set())
        self.assertEqual(debugger.find_pids({}, "Andarium"), set())

    @staticmethod
    def listings(*pid_sets: set[int]):
        """``application_pids`` answering one set per call, the last one for
        every call after."""
        calls = iter(pid_sets)
        last: list[set[int]] = [set()]

        def answer(_device: str, _name: str) -> set[int]:
            last[0] = next(calls, last[0])
            return last[0]

        return mock.patch.object(debugger, "application_pids", side_effect=answer)

    def test_the_launch_s_process_is_the_one_not_listed_before_it(self) -> None:
        # The older instance (1234) is still listed after the launch, and
        # is the larger of the two pids this time.
        with (
            self.listings({1234, 9000}, {1234, 9000}, {1234, 9000, 8000}),
            mock.patch.object(debugger.time, "sleep"),
        ):
            self.assertEqual(debugger.launched_pid("device", "Andarium", {1234, 9000}, 30), 8000)

    def test_an_older_instance_alone_is_not_the_launch(self) -> None:
        clock = iter(range(0, 1000, 5))
        with (
            self.listings({1234}),
            mock.patch.object(debugger.time, "sleep"),
            mock.patch.object(debugger.time, "monotonic", side_effect=lambda: next(clock)),
        ):
            with self.assertRaises(debugger.DebuggerError):
                debugger.launched_pid("device", "Andarium", {1234}, 20)

    def test_a_failed_listing_is_tried_again_until_the_bound(self) -> None:
        clock = iter(range(0, 1000, 5))
        failing = mock.patch.object(
            debugger, "application_pids", side_effect=[debugger.DebuggerError("no list"), {7}]
        )
        with (
            failing,
            mock.patch.object(debugger.time, "sleep"),
            mock.patch.object(debugger.time, "monotonic", side_effect=lambda: next(clock)),
        ):
            self.assertEqual(debugger.launched_pid("device", "Andarium", set(), 60), 7)

    def test_a_listing_the_device_does_not_give_is_an_error_not_an_empty_baseline(self) -> None:
        with mock.patch.object(debugger.subprocess, "run"):
            with self.assertRaises(debugger.DebuggerError):
                debugger.application_pids("device", "Andarium")

    def test_a_listing_is_the_list_of_a_command_that_succeeded(self) -> None:
        # The boundary is the process the helper starts: a command that failed and printed an
        # empty object is not a device with no process.
        def completed(status: int, output: str):
            return debugger.subprocess.CompletedProcess(["devicectl"], status, output.encode(), b"")

        failures = {
            "failed with an empty object": completed(1, "{}"),
            "failed with a list": completed(1, '{"result": {"runningProcesses": []}}'),
            "an empty object": completed(0, "{}"),
            "no list": completed(0, '{"result": {}}'),
            "a list that is not one": completed(0, '{"result": {"runningProcesses": {}}}'),
            "not json": completed(0, "the device is locked"),
        }
        for name, reply in failures.items():
            with self.subTest(name):
                with mock.patch.object(debugger.subprocess, "run", return_value=reply):
                    with self.assertRaises(debugger.DebuggerError):
                        debugger.application_pids("device", "Andarium")
        for text, pids in (
            ('{"result": {"runningProcesses": []}}', set()),
            (debugger.json.dumps(self.LISTING), {1234, 2345}),
        ):
            with self.subTest(text[:40]):
                with mock.patch.object(
                    debugger.subprocess, "run", return_value=completed(0, text)
                ) as run:
                    self.assertEqual(debugger.application_pids("device", "Andarium"), pids)
                self.assertEqual(
                    run.call_args.args[0][:6],
                    ["xcrun", "devicectl", "device", "info", "processes", "--device"],
                )

    def test_the_launch_is_stopped_and_holds_the_console(self) -> None:
        command = debugger.launch_command("device", "com.example.app")
        self.assertEqual(command[:4], ["xcrun", "devicectl", "device", "process"])
        for flag in ("--start-stopped", "--console", "--terminate-existing"):
            self.assertIn(flag, command)
        self.assertEqual(command[-1], "com.example.app")

    def test_lldb_attaches_to_the_pid_and_serves_with_a_log_and_a_bound(self) -> None:
        command = debugger.attach_command("device", 77, pathlib.Path("/work/serve.log"), 900)
        self.assertEqual(command[:2], ["/toolchain/lldb", "-b"])
        script = " ".join(command)
        self.assertIn("device select device", script)
        self.assertIn("device process attach -p 77", script)
        self.assertIn("ios_jit_debugger.py", script)
        self.assertIn("jit_serve --log /work/serve.log --timeout 900", script)
        # Set before the attach: a debugger that ends lets the application run.
        attach = command.index("device process attach -p 77")
        for setting in debugger.RELEASE_SETTINGS:
            self.assertLess(command.index(f"settings set {setting}"), attach)

    def test_the_program_to_be_served_reaches_the_serving_command(self) -> None:
        program = "/var/containers/Bundle/Application/X/My App.app/"
        command = debugger.attach_command(
            "device", 77, pathlib.Path("/work/serve.log"), 900, program=program
        )
        words = shlex.split(command[-1])
        self.assertEqual(words[words.index("--program") + 1], program)

    def test_the_default_serve_asks_for_nothing_new(self) -> None:
        command = debugger.attach_command("device", 77, pathlib.Path("/work/serve.log"), 900)
        script = " ".join(command)
        for absent in ("--bless-mode", "--rtt-probe", "load-on-demand"):
            self.assertNotIn(absent, script)

    def test_the_options_reach_lldb_and_the_serving_command(self) -> None:
        command = debugger.attach_command(
            "device",
            77,
            pathlib.Path("/work/serve.log"),
            900,
            bless_mode=debugger.parse_bless_mode("chunk:8"),
            rtt_probe_count=100,
            lazy_symbols=True,
        )
        setting = command.index("settings set symbols.load-on-demand true")
        self.assertLess(setting, command.index("device select device"))
        self.assertEqual(command[setting - 1], "-o")
        self.assertIn("--bless-mode chunk:8 --rtt-probe 100", command[-1])

    def test_the_serving_command_reads_its_own_options(self) -> None:
        seen: dict = {}
        command = debugger.attach_command(
            "device",
            77,
            pathlib.Path("/work/serve.log"),
            60,
            bless_mode=debugger.parse_bless_mode("sbwrite"),
            rtt_probe_count=9,
        )
        name, arguments = command[-1].split(" ", 1)
        self.assertEqual(name, "jit_serve")
        arguments = arguments.replace("/work/serve.log", "/dev/null")
        with mock.patch.object(
            debugger, "_serve", side_effect=lambda *_, **options: seen.update(options)
        ):
            debugger.serve(None, arguments, None, None, None)
        self.assertEqual(
            seen, {"mode": debugger.BlessMode("sbwrite"), "probes": 9, "program": None}
        )

    def test_serving_starts_lldb_on_the_given_pid_without_listing_processes(self) -> None:
        capture = mock.Mock(redact=debugger.ios_device.device_pattern("device"))
        with mock.patch.object(debugger.subprocess, "run") as run:
            debugger.start_serving(
                "device", 4242, pathlib.Path("/work/serve.log"), serve_timeout=60, capture=capture
            )
        self.assertIn("device process attach -p 4242", " ".join(capture.start.call_args.args[0]))
        run.assert_not_called()

    def test_the_stand_in_filters_both_debugger_logs(self) -> None:
        selector = "-".join(("ABCD1234", "0011223344556677"))
        display_name = "Fixture [Debug]"
        diagnostics = f"{selector} via {display_name}"
        redact = debugger.ios_device.device_pattern(selector, display_name)

        def popen(command, *, env, **kwargs):
            self.assertEqual(kwargs["stdout"], debugger.subprocess.PIPE)
            stderr = io.StringIO()
            with (
                mock.patch.dict(debugger.os.environ, env, clear=True),
                contextlib.redirect_stderr(stderr),
                mock.patch.object(
                    debugger,
                    "_serve",
                    side_effect=lambda _lldb, _timeout, log, **_: log(diagnostics),
                ),
            ):
                command_name, arguments = command[-1].split(" ", 1)
                self.assertEqual(command_name, "jit_serve")
                debugger.serve(None, arguments, None, None, None)
            return mock.Mock(
                stdout=io.BytesIO(f"(lldb) device select {selector}\n{stderr.getvalue()}".encode())
            )

        with tempfile.TemporaryDirectory() as scratch:
            root = pathlib.Path(scratch)
            lldb_log = root / "lldb.log"
            service_log = root / "jit-debugger.log"
            with (
                lldb_log.open("wb") as output,
                mock.patch.object(debugger.subprocess, "Popen", side_effect=popen),
            ):
                capture = debugger.ios_device.DeviceLog(output, redact)
                debugger.start_serving(selector, 42, service_log, capture=capture)
                capture.finish()
            for log in (lldb_log, service_log):
                with self.subTest(log=log.name):
                    contents = log.read_text()
                    self.assertIn("<device> via <device>", contents)
                    self.assertNotIn(selector, contents)
                    self.assertNotIn(display_name, contents)


# The test guest every Andarium launch of these tests names.
INSTANCE = "ANDARIUM_GUEST_INSTANCE=debugger-test"


def andarium_settings(pairs: list[str], **keywords: bool) -> dict[str, str]:
    return debugger.launch_settings(
        andarium.BUNDLE_ID, [INSTANCE, *pairs], process_name="Andarium", **keywords
    )


def orchid_settings(pairs: list[str], **keywords: bool) -> dict[str, str]:
    """The settings of an application that is not Andarium."""
    return debugger.launch_settings("com.example.Orchid", pairs, process_name="Orchid", **keywords)


# An Andarium signed under another identifier, and where a device keeps an
# installed application.
RESIGNED = "com.example.ABCDE12345.andarium"
INSTALLED_PATH = "/private/var/containers/Bundle/Application/synthetic/Andarium.app"


class LaunchSettingsTests(unittest.TestCase):
    def test_an_andarium_launch_keeps_the_phone_silent_by_default(self) -> None:
        self.assertEqual(
            andarium_settings(["ANDARIUM_JIT=1"]),
            {
                "ANDARIUM_GUEST_INSTANCE": "debugger-test",
                "ANDARIUM_JIT": "1",
                "ANDARIUM_HAPTICS": "0",
                "ANDARIUM_JIT_DEBUGGER": "1",
            },
        )

    def test_an_andarium_launch_without_a_test_guest_is_refused(self) -> None:
        for pairs in (
            [],
            ["ANDARIUM_GUEST_INSTANCE="],
            ["ANDARIUM_GUEST_INSTANCE=not valid!"],
            ["ANDARIUM_GUEST_INSTANCE=" + "n" * 65],
        ):
            with self.subTest(pairs=pairs):
                with self.assertRaisesRegex(andarium.AndariumError, "ANDARIUM_GUEST_INSTANCE=NAME"):
                    debugger.launch_settings(andarium.BUNDLE_ID, pairs, process_name="Andarium")

    def test_andarium_is_known_by_its_identifier_or_by_its_name(self) -> None:
        for bundle_id, process_name in (
            (andarium.BUNDLE_ID, "Orchid"),
            (andarium.BUNDLE_ID.upper(), "Orchid"),
            (RESIGNED, "Andarium"),
            (RESIGNED, "andarium"),
        ):
            with self.subTest(bundle_id=bundle_id, process_name=process_name):
                with self.assertRaisesRegex(andarium.AndariumError, "ANDARIUM_GUEST_INSTANCE=NAME"):
                    debugger.launch_settings(bundle_id, [], process_name=process_name)
        self.assertEqual(
            debugger.launch_settings(RESIGNED, [INSTANCE], process_name="Andarium"),
            andarium_settings([]),
        )

    def test_a_run_that_tests_haptics_states_no_haptics_setting(self) -> None:
        self.assertEqual(
            andarium_settings(["ANDARIUM_JIT=1"], haptics=True),
            {
                "ANDARIUM_GUEST_INSTANCE": "debugger-test",
                "ANDARIUM_JIT": "1",
                "ANDARIUM_JIT_DEBUGGER": "1",
            },
        )

    def test_the_helper_tells_a_debug_build_that_it_serves_unless_told_otherwise(self) -> None:
        self.assertEqual(andarium_settings([])["ANDARIUM_JIT_DEBUGGER"], "1")
        self.assertEqual(
            andarium_settings(["ANDARIUM_JIT_DEBUGGER=0"])["ANDARIUM_JIT_DEBUGGER"], "0"
        )
        # Another application is told nothing about Andarium's setting.
        self.assertNotIn("ANDARIUM_JIT_DEBUGGER", orchid_settings([]))

    def test_an_andarium_launch_states_its_jit_policy_unless_told_otherwise(self) -> None:
        self.assertEqual(andarium_settings([])["ANDARIUM_JIT"], "1")
        # A run that wants the start question, or the gadgets, says so.
        for value in ("auto", "0", "1"):
            with self.subTest(value=value):
                self.assertEqual(
                    andarium_settings([f"ANDARIUM_JIT={value}"])["ANDARIUM_JIT"], value
                )
        self.assertNotIn("ANDARIUM_JIT", orchid_settings([]))

    def test_both_helpers_state_the_jit_policy_by_default(self) -> None:
        # The runner's settings state it for either engine, and this helper
        # does when the caller gives no pair, so no unattended Andarium launch
        # waits at the start question.
        runner = [
            andarium.settings_for(cpus=2, memory_mib=1536, engine=engine, host_port=21100)
            for engine in ("jit", "gadgets")
        ]
        for settings in (*runner, andarium_settings([])):
            with self.subTest(settings=settings):
                self.assertIn(settings[andarium.JIT_SETTING], ("0", "1"))
        self.assertEqual(andarium.JIT_SETTING, "ANDARIUM_JIT")

    def test_another_application_is_launched_as_asked(self) -> None:
        self.assertEqual(orchid_settings(["A=b", "C=d=e"]), {"A": "b", "C": "d=e"})
        self.assertEqual(orchid_settings([], haptics=True), {})

    def test_the_haptics_setting_is_the_option_s_and_not_an_env_pair(self) -> None:
        for haptics in (False, True):
            with self.subTest(haptics=haptics):
                with self.assertRaisesRegex(andarium.AndariumError, "--haptics"):
                    andarium_settings(["ANDARIUM_HAPTICS=1"], haptics=haptics)


class MainOptionTests(unittest.TestCase):
    """The options of the blessing reach the debugger from the command line."""

    def serving(self, *arguments: str) -> dict:
        with tempfile.TemporaryDirectory() as name:
            command = [
                "--device",
                "fake-device",
                "--bundle-id",
                "com.example.Orchid",
                "--process-name",
                "Orchid",
                "--log",
                str(pathlib.Path(name) / "log"),
                "--hold-seconds",
                "0",
                *arguments,
            ]
            with (
                mock.patch.object(debugger.ios_device_reports, "preflight"),
                mock.patch.object(debugger, "installed_application", return_value=APPLICATION),
                mock.patch.object(debugger, "application_pids", return_value=set()),
                mock.patch.object(debugger, "launched_pid", return_value=123),
                mock.patch.object(debugger, "end_unserved"),
                mock.patch.object(debugger, "start_serving") as serving,
                mock.patch.object(debugger, "choose_lldb", return_value=("/toolchain/lldb", "1")),
                mock.patch.object(debugger, "wait_for_attach"),
                mock.patch.object(debugger, "was_served", return_value=True),
                mock.patch.object(debugger.ios_device, "device_redactor"),
                mock.patch.object(debugger.ios_device.DeviceLog, "start") as start,
                contextlib.redirect_stdout(io.StringIO()),
            ):
                start.return_value.poll.return_value = 0
                self.assertEqual(debugger.main(command), 0)
            return serving.call_args.kwargs

    def test_the_default_is_the_packet_of_each_page(self) -> None:
        options = self.serving()
        self.assertEqual(options["bless_mode"], debugger.BlessMode())
        self.assertEqual(options["rtt_probe_count"], 0)
        self.assertFalse(options["lazy_symbols"])

    def test_the_options_are_passed_on(self) -> None:
        options = self.serving("--bless-mode", "chunk:64", "--rtt-probe", "1000", "--lazy-symbols")
        self.assertEqual(options["bless_mode"], debugger.BlessMode("chunk", 64))
        self.assertEqual(options["rtt_probe_count"], 1000)
        self.assertTrue(options["lazy_symbols"])

    def test_a_bad_mode_is_an_argument_error(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            with self.assertRaises(SystemExit) as raised:
                self.serving("--bless-mode", "chunk:0")
        self.assertEqual(raised.exception.code, 2)
        self.assertIn("chunk:N", stderr.getvalue())


class UnservedLaunchTests(unittest.TestCase):
    """A launch is made stopped: one the debugger never served is ended."""

    SERVED = "12:00:00 attached to pid 123\n12:00:09 detached\n"

    def run_main(self, served: str, *, launched=123, failure=None) -> mock.Mock:
        with tempfile.TemporaryDirectory() as name:
            log = pathlib.Path(name) / "log"
            command = [
                "--device",
                "fake-device",
                "--bundle-id",
                "com.example.Orchid",
                "--process-name",
                "Orchid",
                "--log",
                str(log),
                "--hold-seconds",
                "0",
            ]

            def serving(*_arguments, **options):
                log.mkdir(exist_ok=True)
                with (log / "jit-debugger.log").open("a") as file:
                    file.write(served)
                self.assertEqual(options["program"], APPLICATION)
                return mock.Mock(**{"poll.return_value": 1, "wait.side_effect": failure})

            with (
                mock.patch.object(debugger.ios_device_reports, "preflight"),
                mock.patch.object(debugger, "installed_application", return_value=APPLICATION),
                mock.patch.object(debugger, "application_pids", return_value=set()),
                mock.patch.object(
                    debugger,
                    "launched_pid",
                    **(
                        {"side_effect": debugger.DebuggerError("no new process")}
                        if launched is None
                        else {"return_value": launched}
                    ),
                ),
                mock.patch.object(debugger, "end_unserved") as ended,
                mock.patch.object(debugger, "start_serving", side_effect=serving),
                mock.patch.object(debugger, "choose_lldb", return_value=("/toolchain/lldb", "1")),
                mock.patch.object(debugger.ios_device, "stop_console"),
                mock.patch.object(debugger.ios_device, "device_redactor"),
                mock.patch.object(debugger.ios_device.DeviceLog, "start") as start,
                contextlib.redirect_stdout(io.StringIO()),
                contextlib.redirect_stderr(io.StringIO()),
            ):
                start.return_value.poll.return_value = 0
                if failure is not None:
                    with self.assertRaises(type(failure)):
                        debugger.main(command)
                else:
                    wanted = 0 if "detached" in served or "process ended" in served else 1
                    self.assertEqual(debugger.main(command), wanted)
            return ended

    def test_a_served_launch_is_left_alone(self) -> None:
        for served in (
            self.SERVED,
            "12:00:00 attached to pid 123\n12:00:09 the process ended (state 10)\n",
        ):
            with self.subTest(served=served):
                self.run_main(served).assert_not_called()

    def test_a_launch_that_was_not_served_is_ended(self) -> None:
        for served, options in (
            ("", {}),
            ("12:00:00 the process is not stopped; nothing to serve\n", {}),
            ("12:00:00 attached to pid 1234\n", {}),
            ("", {"launched": None}),
            # attached, and the debugger ended without having let the process go
            ("12:00:00 attached to pid 123\n", {}),
            ("12:00:00 attached to pid 123\n12:00:09 detach failed: x\n", {}),
            ("12:00:00 attached to pid 123\n", {"failure": subprocess.TimeoutExpired("lldb", 1)}),
        ):
            with self.subTest(served=served, options=options):
                self.run_main(served, **options).assert_called_once_with(
                    "fake-device", "com.example.Orchid", set()
                )

    def test_only_the_application_s_new_processes_are_ended(self) -> None:
        done = subprocess.CompletedProcess([], 0)
        with (
            mock.patch.object(debugger, "bundle_pids", return_value={5, 7}),
            mock.patch.object(debugger.subprocess, "run", return_value=done) as run,
            contextlib.redirect_stderr(io.StringIO()),
        ):
            debugger.end_unserved("device", "com.example.Orchid", {5})
        (command,), _ = run.call_args
        self.assertEqual(run.call_count, 1)
        self.assertEqual(command[command.index("--pid") + 1], "7")
        self.assertIn("terminate", command)
        self.assertIn("--kill", command)

    def test_a_signal_does_not_interrupt_the_ending_of_a_launch(self) -> None:
        def terminate(command, **_keywords):
            signal.raise_signal(signal.SIGTERM)
            return subprocess.CompletedProcess(command, 0)

        with (
            debugger.interrupted_by_signals(),
            mock.patch.object(debugger, "bundle_pids", return_value={5, 7}),
            mock.patch.object(debugger.subprocess, "run", side_effect=terminate) as run,
            contextlib.redirect_stderr(Unwritable()),
        ):
            debugger.end_unserved("device", "com.example.Orchid", set())
        self.assertEqual(run.call_count, 2)

    def test_a_signal_ends_the_run_through_its_finally_blocks(self) -> None:
        before = signal.getsignal(signal.SIGTERM)
        ran = []
        with self.assertRaises(SystemExit):
            with debugger.interrupted_by_signals():
                try:
                    signal.raise_signal(signal.SIGTERM)
                finally:
                    ran.append("finally")
        self.assertEqual(ran, ["finally"])
        self.assertEqual(signal.getsignal(signal.SIGTERM), before)


class LaunchEnvironmentTests(unittest.TestCase):
    """The environment the launch's process is started with: `main` with the
    device's tools replaced, and what reaches `Popen`."""

    KEY = "DEVICECTL_CHILD_ANDARIUM_HAPTICS"

    def launched_environment(
        self,
        *arguments: str,
        inherited: dict[str, str],
        instance: tuple[str, ...] = ("--env", INSTANCE),
        target: tuple[str, str] = (andarium.BUNDLE_ID, "Andarium"),
    ) -> dict[str, str]:
        with tempfile.TemporaryDirectory() as name:
            bundle_id, process_name = target
            command = [
                "--device",
                "fake-device",
                "--bundle-id",
                bundle_id,
                "--process-name",
                process_name,
                "--log",
                str(pathlib.Path(name) / "log"),
                "--hold-seconds",
                "0",
                *instance,
                *arguments,
            ]
            with (
                mock.patch.dict(debugger.os.environ, inherited, clear=True),
                mock.patch.object(debugger.ios_device_reports, "preflight"),
                mock.patch.object(debugger, "installed_application", return_value=APPLICATION),
                mock.patch.object(debugger, "application_pids", return_value=set()),
                mock.patch.object(debugger, "launched_pid", return_value=123),
                mock.patch.object(debugger, "end_unserved"),
                mock.patch.object(debugger, "start_serving"),
                mock.patch.object(debugger, "choose_lldb", return_value=("/toolchain/lldb", "1")),
                mock.patch.object(debugger, "wait_for_attach"),
                mock.patch.object(debugger, "was_served", return_value=True),
                mock.patch.object(debugger.ios_device, "device_redactor"),
                mock.patch.object(debugger.ios_device.DeviceLog, "start") as start,
                contextlib.redirect_stdout(io.StringIO()),
            ):
                start.return_value.poll.return_value = 0
                self.assertEqual(debugger.main(command), 0)
            return start.call_args.kwargs["env"]

    def test_the_default_launch_is_silent_whatever_the_caller_inherited(self) -> None:
        for inherited in ({}, {self.KEY: "1"}):
            with self.subTest(inherited=inherited):
                environment = self.launched_environment(inherited={"KEPT": "x", **inherited})
                self.assertEqual(environment[self.KEY], "0")
                self.assertEqual(environment["KEPT"], "x")

    def test_the_launch_names_its_test_guest(self) -> None:
        environment = self.launched_environment(inherited={})
        self.assertEqual(environment["DEVICECTL_CHILD_ANDARIUM_GUEST_INSTANCE"], "debugger-test")

    def test_without_a_test_guest_nothing_is_launched(self) -> None:
        # An inherited child setting is not the caller's statement.
        with (
            mock.patch.object(debugger.ios_device.DeviceLog, "start") as start,
            mock.patch.object(debugger.ios_device_reports, "preflight") as count,
            contextlib.redirect_stderr(io.StringIO()) as stderr,
        ):
            with self.assertRaises(SystemExit) as raised:
                debugger.main(
                    [
                        "--device",
                        "fake-device",
                        "--bundle-id",
                        andarium.BUNDLE_ID,
                        "--process-name",
                        "Andarium",
                        "--log",
                        "unused",
                    ]
                )
        self.assertEqual(raised.exception.code, 2)
        self.assertIn("ANDARIUM_GUEST_INSTANCE=NAME", stderr.getvalue())
        start.assert_not_called()
        count.assert_not_called()

    def refused(self, bundle_id: str, process_name: str, *arguments: str) -> str:
        """What `main` says as it refuses a launch, having touched nothing."""
        with (
            mock.patch.object(debugger.ios_device.DeviceLog, "start") as start,
            mock.patch.object(debugger.ios_device_reports, "preflight") as count,
            mock.patch.object(debugger, "application_pids") as listing,
            contextlib.redirect_stderr(io.StringIO()) as stderr,
        ):
            with self.assertRaises(SystemExit) as raised:
                debugger.main(
                    [
                        "--device",
                        "fake-device",
                        "--bundle-id",
                        bundle_id,
                        "--process-name",
                        process_name,
                        "--log",
                        "unused",
                        *arguments,
                    ]
                )
        self.assertEqual(raised.exception.code, 2)
        start.assert_not_called()
        count.assert_not_called()
        listing.assert_not_called()
        return stderr.getvalue()

    def test_a_path_in_the_identifier_s_place_is_refused(self) -> None:
        # With a test guest named too: the identifier is what the rule reads.
        for path in (
            INSTALLED_PATH,
            INSTALLED_PATH + "/",
            "Payload/Andarium.app",
            "file://" + INSTALLED_PATH,
        ):
            for process_name in ("Andarium", "Orchid"):
                with self.subTest(path=path, process_name=process_name):
                    self.assertIn("not a path", self.refused(path, process_name, "--env", INSTANCE))

    def test_an_application_s_name_that_is_no_name_is_refused(self) -> None:
        for process_name in ("Andarium.app", "Payload/Andarium", ""):
            with self.subTest(process_name=process_name):
                self.assertIn("<name> of <name>.app", self.refused(RESIGNED, process_name))

    def test_a_copy_under_another_identifier_needs_a_test_guest(self) -> None:
        self.assertIn("ANDARIUM_GUEST_INSTANCE=NAME", self.refused(RESIGNED, "Andarium"))
        environment = self.launched_environment(inherited={}, target=(RESIGNED, "Andarium"))
        self.assertEqual(environment["DEVICECTL_CHILD_ANDARIUM_GUEST_INSTANCE"], "debugger-test")
        self.assertEqual(environment[self.KEY], "0")

    def test_kernarium_and_deckarium_need_no_test_guest(self) -> None:
        for target in (
            ("com.imxieyi.Kernarium", "Kernarium"),
            ("com.imxieyi.deckarium", "Deckarium"),
        ):
            with self.subTest(target=target):
                self.assertEqual(
                    self.launched_environment(inherited={"KEPT": "x"}, target=target, instance=()),
                    {"KEPT": "x"},
                )

    def test_a_run_that_tests_haptics_does_not_forward_an_inherited_silence(self) -> None:
        environment = self.launched_environment("--haptics", inherited={"KEPT": "x", self.KEY: "0"})
        self.assertNotIn(self.KEY, environment)
        self.assertEqual(environment["KEPT"], "x")


class RunnerTests(unittest.TestCase):
    def test_a_jit_run_asks_for_the_application_s_jit_setting(self) -> None:
        settings = andarium.settings_for(cpus=2, memory_mib=1536, engine="jit", host_port=21100)
        self.assertEqual(settings["ANDARIUM_JIT"], "1")
        # The runtime's own selection stays automatic: the application's
        # setting, and the debugger, decide.
        self.assertEqual(settings["KERNARIUM_EXECUTION_ENGINE"], "auto")
        gadgets = andarium.settings_for(cpus=2, memory_mib=1536, engine="gadgets", host_port=21100)
        # A run on the gadgets keeps them whatever is attached: the
        # application turns the JIT on by itself for an attached debugger.
        self.assertEqual(gadgets["ANDARIUM_JIT"], "0")
        self.assertEqual(gadgets["KERNARIUM_EXECUTION_ENGINE"], "gadgets")

    def test_the_record_says_whether_the_jit_ran_and_what_the_debugger_did(self) -> None:
        debugger_transcript = (
            "10:00:00 request Request(command=1, address=4398046511104, length=100663296)\n"
            "10:00:41 prepared 0x10400000000+0x6000000: 6144 pages in 40.8 s\n"
        )
        ran = runner.jit_record("Andarium: JIT ready\n", debugger_transcript)
        self.assertEqual(
            ran,
            {
                "ran": True,
                "fallback": None,
                "region_bytes": 0x6000000,
                "region_pages": 6144,
                "bless_seconds": 40.8,
            },
        )
        fell = runner.jit_record("Andarium: Started without JIT: StikDebug is not connected.\n", "")
        self.assertEqual(
            fell, {"ran": False, "fallback": "Started without JIT: StikDebug is not connected."}
        )


if __name__ == "__main__":
    unittest.main()
