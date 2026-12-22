#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Qualify the WebView renderer of an Android guest: it survives the purge of the application's discardable memory.

Chromium hands the images its renderer decodes to the browser process through discardable shared-memory segments.
The first eight bytes of a segment are its lock word: a lock bit and the time of last use. The browser purges a segment
that is unlocked when the system trims its memory; whoever reads the word next takes a zero word for a purged segment.
The browser of a 32-bit application is a 32-bit process. The image keeps the WebView provider's 64-bit ABI primary
(ro.config.ignore_use32bitabi) and starts the renderer of a 32-bit application as a 32-bit process (p0007); a 64-bit
renderer beside a 32-bit browser dies at the purge. This runner shows what the pairing the image starts does:

- the probe application (webview_renderer_apk.py) shows batches of decoded images in a visible WebView, goes quiet so
  that every image is released, and starts again; one `am send-trim-memory ... RUNNING_CRITICAL` from the host, in the
  quiet, makes the browser purge;
- a 32-bit application's renderer must live on: no `onRenderProcessGone`, no tombstone of a `sandboxed_process`, and
  the page reaches its end;
- the same page in a 64-bit build of the application is the control (the pairing of a 64-bit browser with whatever
  renderer the image starts for it) and must live on as well.

The runner boots the release on a fresh data disk with the macOS launcher (tools/boot_android.py), installs both
builds, and for each case streams the application's log (the page reports through requests to a host that does not
exist, which the application logs) until the page ends, the renderer dies, or the limit passes. A death is reported
with its tombstone: the process, the ABI line, the signal, the fault address and the frames' addresses. The report
also names the process chain of a renderer (renderer, WebView zygote, zygote) and what the application saw of the
lock word of the segments it purged. A case fails when no out-of-process renderer shows up, or when the renderer
descends from the zygote of another bitness than its application's (a 32-bit application's from `zygote`, a 64-bit
one's from `zygote64`), as well as when the renderer dies; the rest of the report is notes.

It is registered when UML_ANDROID_WEBVIEW_RENDERER_RELEASE names a release, which no workflow sets; a release that
starts a 32-bit application's renderer as a 64-bit process fails it by design.

Every wait has a deadline. The guest's launcher is stopped through its own process on any exit, and the guest is
reached through the shared adb server, always named with `-s`. The probe's native library needs `--clang` and `--lld`
(default: those on PATH).
usage: run_android_webview_renderer.py --emulator uml-darwin-android17 [--release DIR] [--engine gadgets|jit]
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse  # noqa: E402
import collections  # noqa: E402
import dataclasses  # noqa: E402
import importlib.util  # noqa: E402
import pathlib  # noqa: E402
import re  # noqa: E402
import shutil  # noqa: E402
import subprocess  # noqa: E402
import sys  # noqa: E402
import tempfile  # noqa: E402
import time  # noqa: E402
import urllib.parse  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(HERE))
import slot_ports  # noqa: E402

SPEC = importlib.util.spec_from_file_location(
    "run_android_boot_home", HERE / "run_android_boot_home.py"
)
assert SPEC is not None and SPEC.loader is not None
boot_home = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = boot_home  # dataclasses resolve their annotations through sys.modules
SPEC.loader.exec_module(boot_home)
getdents = boot_home.getdents
boot_android = boot_home.boot_android
import webview_renderer_apk as renderer  # noqa: E402

Failure = boot_home.Failure
Report = boot_home.Report
Guest = boot_home.Guest

DEFAULT_ADB_PORT = 5597
#: The page of the probe (webview_renderer/page.html): eight batches of images, a quiet of eight seconds with no image
#: on it, fifteen batches, twice.
PAGE_URL = "file:///android_asset/page.html"
PAGE_QUERY = "warm=8&idle=8000&resume=15&rounds=2"
#: The host trims memory this long after the page went quiet. The application's level must rise for the system to
#: take the call (`am send-trim-memory` refuses a level it is at), so each case starts the application afresh.
TRIM_DELAY_SECONDS = 1.5
TRIM_LEVEL = "RUNNING_CRITICAL"
#: A case ends within this limit: the page takes about a minute on the engines, a death follows the trim by seconds.
CASE_SECONDS = 360
POLL_SECONDS = 1.0
#: Runs of the 32-bit case: the death is a race between two processes and took every run it was seen in, but one
#: pass proves little.
DEFAULT_REPEATS = 2
#: The renderer's segments are a multiple of 1 MiB and a header page: 4 MiB and 16 KiB (0x404000) is the common size.
SEGMENT_MINIMUM = 0x404000
SEGMENT_REMAINDER = 0x4000
SETTLE_SECONDS = boot_home.SETTLE_SECONDS

#: The tags of the log lines the runner follows: the page's reports, the application's report of a renderer's death,
#: the application's own death, the lock-word logger, and the crash dumper's lines.
LOG_FILTER = ("WRPage:I", "WRRenderGone:E", "WRLockWord:I", "AndroidRuntime:E", "DEBUG:F", "libc:F")
PAGE_LINE = re.compile(r"\bWRPage\s*: https://wr\.invalid/(\S+)")
RENDER_GONE = re.compile(r"\bWRRenderGone\s*: render process gone: didCrash=(true|false)")
APP_FATAL = re.compile(r"\bAndroidRuntime\s*: FATAL EXCEPTION")
TOMBSTONE_HEAD = re.compile(
    r"\bDEBUG\s*: pid: (\d+), ppid: (\d+), tid: (\d+), name: (.*?)\s+>>> (\S+) <<<"
)
TOMBSTONE_ABI = re.compile(r"\bDEBUG\s*: ABI: '([^']*)'")
TOMBSTONE_SIGNAL = re.compile(r"\bDEBUG\s*: (signal \d+ \([A-Z]+\), code .*)")
TOMBSTONE_FRAME = re.compile(r"\bDEBUG\s*:\s+#(\d+) pc ([0-9a-f]+)\s+(\S+)")
LOCK_WORD = re.compile(
    r"\bWRLockWord\s*: (new|changed|gone) ptr=(\d) map=([0-9a-f]+)-([0-9a-f]+) name=\S+ bytes=([0-9a-f?]+)"
)
#: How many frames of a tombstone the report names.
FRAMES_REPORTED = 4


@dataclasses.dataclass
class Tombstone:
    """What the crash dumper logged for one process."""

    pid: int
    process: str
    abi: str = ""
    signal: str = ""
    frames: list[tuple[int, str, str]] = dataclasses.field(default_factory=list)

    @property
    def is_renderer(self) -> bool:
        return "sandboxed_process" in self.process

    def describe(self) -> str:
        frames = ", ".join(
            f"#{n} {pc} {where.rsplit('!', 1)[-1]}"
            for n, pc, where in self.frames[:FRAMES_REPORTED]
        )
        return f"{self.process} (pid {self.pid}) ABI {self.abi or '?'}, {self.signal or 'no signal line'}; {frames}"


def page_reports(text: str) -> list[str]:
    """The page's reports in the order the application logged them ('batch=1', 'idle round=1', 'done batches=38')."""
    return [
        urllib.parse.unquote(match.group(1))
        for match in map(PAGE_LINE.search, text.splitlines())
        if match
    ]


def renderer_deaths(text: str) -> list[str]:
    """What the application's `onRenderProcessGone` said, one entry per call."""
    return [
        "the renderer crashed" if match.group(1) == "true" else "the renderer was killed"
        for match in map(RENDER_GONE.search, text.splitlines())
        if match
    ]


def tombstones(text: str) -> list[Tombstone]:
    """The tombstones the crash dumper logged. A tombstone names its ABI first and the process after it; the signal and
    the frames follow, until the next tombstone starts."""
    found: list[Tombstone] = []
    abi = ""
    for line in text.splitlines():
        named = TOMBSTONE_ABI.search(line)
        if named:
            abi = named.group(1)
            continue
        head = TOMBSTONE_HEAD.search(line)
        if head:
            found.append(Tombstone(int(head.group(1)), head.group(5), abi))
            abi = ""
            continue
        if not found:
            continue
        current = found[-1]
        signal = TOMBSTONE_SIGNAL.search(line)
        if signal and not current.signal:
            current.signal = signal.group(1)
        frame = TOMBSTONE_FRAME.search(line)
        if frame:
            current.frames.append((int(frame.group(1)), frame.group(2), frame.group(3)))
    return found


def lock_word_residue(text: str) -> collections.Counter:
    """What the application's own mapping of a discardable segment held right before the segment went away.

    The library logs the first sixteen bytes of every shared-memory mapping it finds, in memory order. A word of a
    purged segment reads zero; the state that counts here is the one a 32-bit purge leaves, the low half zero and the
    time of last use in the high half still there ("half"), against the whole word zero ("zero"). Segments that are
    not discardable memory (other sizes) are left out."""
    counts: collections.Counter = collections.Counter()
    for line in text.splitlines():
        match = LOCK_WORD.search(line)
        if not match:
            continue
        _, pointer, start, end, data = match.groups()
        size = int(end, 16) - int(start, 16)
        if size < SEGMENT_MINIMUM or size % 0x100000 != SEGMENT_REMAINDER or "?" in data:
            continue
        word = bytes.fromhex(data)
        low, high = int.from_bytes(word[0:4], "little"), int.from_bytes(word[4:8], "little")
        if low == 0 and high != 0:
            counts[f"half (browser pointers of {pointer} bytes)"] += 1
        elif low == 0 and high == 0 and match.group(1) == "changed":
            counts[f"zero (browser pointers of {pointer} bytes)"] += 1
    return counts


#: The name `ps` shows for the zygote that forks the WebView zygote of each build: the 32-bit zygote's process is
#: called `zygote`, the 64-bit one's `zygote64`.
ZYGOTE_OF_BUILD = {"arm": "zygote", "arm64": "zygote64"}
BITS_OF_BUILD = {"arm": "32-bit", "arm64": "64-bit"}
WEBVIEW_ZYGOTE = "webview_zygote"


def process_rows(ps_text: str) -> dict[int, tuple[int, str]]:
    """pid -> (ppid, name) of `ps -A -o PID,PPID,NAME` text."""
    rows = {}
    for line in ps_text.splitlines():
        fields = line.split()
        if len(fields) >= 3 and fields[0].isdecimal() and fields[1].isdecimal():
            rows[int(fields[0])] = (int(fields[1]), fields[2])
    return rows


def renderer_pids(ps_text: str) -> frozenset[int]:
    """The pids of the WebView renderers in `ps` text."""
    return frozenset(
        pid for pid, (_, name) in process_rows(ps_text).items() if "sandboxed_process" in name
    )


@dataclasses.dataclass(frozen=True)
class Chain:
    """A renderer and the two processes above it: the WebView zygote and the zygote that forked it."""

    renderer: int
    parent: tuple[str, int] | None = None
    zygote: tuple[str, int] | None = None

    def describe(self) -> str:
        names = [f"renderer {self.renderer}"]
        names += [f"{item[0]} {item[1]}" for item in (self.parent, self.zygote) if item]
        return " <- ".join(names)


def find_chain(ps_text: str, known: frozenset[int] = frozenset()) -> Chain | None:
    """The chain of the WebView renderer in `ps` text that is not in `known` (the renderers that ran before the case
    began), the lowest pid first, or None when there is none."""
    rows = process_rows(ps_text)
    for pid in sorted(renderer_pids(ps_text) - known):
        parent_pid = rows[pid][0]
        if parent_pid not in rows:
            return Chain(pid)
        zygote_pid, parent_name = rows[parent_pid]
        parent = (parent_name, parent_pid)
        if zygote_pid not in rows:
            return Chain(pid, parent)
        return Chain(pid, parent, (rows[zygote_pid][1], zygote_pid))
    return None


def renderer_chain(ps_text: str, known: frozenset[int] = frozenset()) -> str:
    """'renderer 5008 <- webview_zygote 895 <- zygote64 415' for the first new WebView renderer of `ps` text, or why
    there is none."""
    chain = find_chain(ps_text, known)
    return chain.describe() if chain else "no WebView renderer in the process list"


def chain_problem(chain: Chain | None, build: str) -> str:
    """Why the renderer's chain is not the one that the application's bitness needs, or '' when it is."""
    bits = BITS_OF_BUILD[build]
    if chain is None:
        return (
            f"no out-of-process WebView renderer was seen for the {bits} application "
            "(the page ran without one, or the renderer was never in the process list)"
        )
    if chain.parent is None or chain.parent[0] != WEBVIEW_ZYGOTE:
        return f"the {bits} application's renderer does not come from the WebView zygote ({chain.describe()})"
    wanted = ZYGOTE_OF_BUILD[build]
    found = chain.zygote[0] if chain.zygote else "no zygote"
    if found != wanted:
        return (
            f"the {bits} application's renderer descends from {found}, not {wanted}, so it runs as the other "
            f"bitness ({chain.describe()})"
        )
    return ""


def evaluate(text: str) -> tuple[bool, str]:
    """Whether a case's log shows a renderer that lived on to the end of the page, and what it shows."""
    reports = page_reports(text)
    deaths = renderer_deaths(text)
    dead = [stone for stone in tombstones(text) if stone.is_renderer]
    problems = []
    if deaths:
        problems.append(f"onRenderProcessGone called {len(deaths)} time(s): {deaths[0]}")
    for stone in dead:
        problems.append(f"tombstone: {stone.describe()}")
    if APP_FATAL.search(text):
        problems.append("the application died with an exception")
    if not any(report.startswith("done") for report in reports):
        problems.append(
            f"the page did not reach its end (last report: {reports[-1] if reports else 'none'})"
        )
    return not problems, "; ".join(problems)


def start_logging(guest: Guest, destination: pathlib.Path) -> tuple[subprocess.Popen, object]:
    """Streams the filtered log of the guest to a file; the caller stops the process."""
    stream = destination.open("wb")
    process = subprocess.Popen(
        [
            guest.adb,
            "-s",
            guest.serial,
            "logcat",
            "-b",
            "all",
            "-v",
            "threadtime",
            "-s",
            *LOG_FILTER,
        ],
        stdin=subprocess.DEVNULL,
        stdout=stream,
        stderr=subprocess.STDOUT,
    )
    return process, stream


def stop_logging(process: subprocess.Popen, stream) -> None:
    process.terminate()
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=10)
    stream.close()


def run_case(guest: Guest, build: str, private: pathlib.Path, label: str) -> str:
    """One run of the page in the build's application, with a trim of memory in the first quiet; the notes of the run.

    Fails when the renderer died or the page did not end."""
    package = renderer.package_of(build)
    guest.adb_run("shell", f"am force-stop {package}", timeout=30)
    guest.adb_run("shell", "am force-stop com.android.webview", timeout=30)
    time.sleep(1)
    guest.adb_run("logcat", "-b", "all", "-c", timeout=30)
    # Renderers that already live (another case's) are not this case's.
    known = renderer_pids(guest.shell("ps -A -o PID,PPID,NAME", timeout=30))
    log = private / f"{label}.log"
    process, stream = start_logging(guest, log)
    start = time.monotonic()
    deadline = start + CASE_SECONDS
    trimmed = False
    chain: Chain | None = None
    try:
        started = guest.adb_run(
            "shell",
            f'am start --activity-clear-task -n {renderer.component_of(build)} --es url "{PAGE_URL}?{PAGE_QUERY}"',
            timeout=60,
        )
        if started.returncode != 0 or "Error" in started.stdout:
            raise Failure(f"starting {package}: {started.stdout.strip()[-300:]}")
        while time.monotonic() < deadline:
            guest.alive()
            time.sleep(POLL_SECONDS)
            text = log.read_text(errors="replace")
            reports = page_reports(text)
            if chain is None and any(report.startswith("batch=3") for report in reports):
                chain = find_chain(guest.shell("ps -A -o PID,PPID,NAME", timeout=30), known)
            if not trimmed and any(report.startswith("idle round=1") for report in reports):
                trimmed = True
                time.sleep(TRIM_DELAY_SECONDS)
                reply = guest.shell(f"am send-trim-memory {package} {TRIM_LEVEL}", timeout=60)
                if "Unable" in reply or "Error" in reply or "Exception" in reply:
                    raise Failure(f"the trim of memory was refused: {reply.strip()[-200:]}")
            if (
                renderer_deaths(text)
                or any(stone.is_renderer for stone in tombstones(text))
                or APP_FATAL.search(text)
                or any(report.startswith("done") for report in reports)
            ):
                time.sleep(2)  # the rest of a tombstone follows its first line
                break
        if chain is None:
            # The renderer may not have been listed yet at the third batch, and a death takes it away: one more look.
            chain = find_chain(guest.shell("ps -A -o PID,PPID,NAME", timeout=30), known)
    finally:
        stop_logging(process, stream)
    text = log.read_text(errors="replace")
    seconds = time.monotonic() - start
    ok, problems = evaluate(text)
    wrong_chain = chain_problem(chain, build)
    if wrong_chain:
        problems = f"{wrong_chain}" + (f"; {problems}" if problems else "")
        ok = False
    if not trimmed:
        problems = "the page never went quiet, so no memory was trimmed" + (
            f"; {problems}" if problems else ""
        )
        ok = False
    residue = lock_word_residue(text)
    notes = (
        f"{chain.describe() if chain else 'no renderer chain read'}; lock word of purged segments: "
        f"{dict(sorted(residue.items())) or 'none seen'}; {seconds:.0f} s"
    )
    if not ok:
        raise Failure(f"{problems} [{notes}]")
    return f"the renderer lived on after the trim ({notes})"


def no_illegal_instruction(guest: Guest) -> str:
    text = guest.log_text()
    lines = [line.strip() for line in text.splitlines() if boot_home.ILLEGAL.search(line)]
    if lines:
        raise Failure(f"illegal-instruction lines in the log: {lines[:3]}")
    return "no illegal instruction in the log"


def run(options: argparse.Namespace, adb: str, private: pathlib.Path, report: Report) -> None:
    clang = options.clang or shutil.which("clang++")
    lld = options.lld or shutil.which("ld.lld")
    if not clang or not lld:
        raise Failure("clang++ and ld.lld are needed to build the probe's library (--clang, --lld)")
    apks = {}
    for build in renderer.BUILDS:
        library = renderer.compile_library(build, private / f"lib-{build}.so", clang=clang, lld=lld)
        apks[build] = renderer.build_apk(private / f"webview-renderer-{build}.apk", build, library)
    guest = boot_home.start_guest(options, adb, private / "guest")
    try:
        time.sleep(SETTLE_SECONDS)
        report.run("the image runs 32-bit applications", lambda: getdents.thirty_two_bit(guest))
        for build, apk in apks.items():
            report.run(
                f"the {build} probe installs",
                lambda build=build, apk=apk: (
                    boot_home.install_package(guest, renderer.package_of(build), apk),
                    f"{renderer.package_of(build)} installed",
                )[1],
            )
        for number in range(1, options.repeats + 1):
            report.run(
                f"a 32-bit application's renderer survives the purge of its memory (run {number} of {options.repeats})",
                lambda number=number: run_case(guest, "arm", private, f"arm-{number}"),
            )
        report.run(
            "a 64-bit application's renderer survives it too",
            lambda: run_case(guest, "arm64", private, "arm64-1"),
        )
        report.run("the log has no illegal instruction", lambda: no_illegal_instruction(guest))
        guest.alive()
    finally:
        boot_home.stop(guest)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--emulator",
        type=pathlib.Path,
        help="the macos-android17 uml-darwin-android17 (the launcher's default)",
    )
    parser.add_argument(
        "--release", type=pathlib.Path, help="installed Android release (default: accepted)"
    )
    parser.add_argument("--engine", choices=("gadgets", "jit"), default="gadgets")
    parser.add_argument(
        "--clang", help="clang++ that builds the probe's library (default: on PATH)"
    )
    parser.add_argument("--lld", help="ld.lld (default: on PATH)")
    parser.add_argument("--adb", default="adb", help="adb client to use")
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
        help="loopback port the launcher forwards adbd to (default: the guest slot's first port "
        f"when GUEST_SLOT_PORT_BASE is set, else {DEFAULT_ADB_PORT})",
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--memory", default="4G")
    parser.add_argument(
        "--repeats",
        type=int,
        default=DEFAULT_REPEATS,
        help="runs of the 32-bit case, each with a fresh application process",
    )
    parser.add_argument(
        "--boot-timeout", type=int, default=900, help="seconds to wait for adbd and boot_completed"
    )
    return parser


def main() -> int:
    options = build_parser().parse_args()
    if options.cpus <= 0 or options.boot_timeout <= 0 or options.repeats <= 0:
        print("counts and timeouts must be positive", file=sys.stderr)
        return 2
    adb = boot_android.resolve_executable(options.adb, sdk_fallback=True)
    # Short, so every socket path below it stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-wvrender-"))
    report = Report()
    try:
        run(options, str(adb), private, report)
        print("\n".join(f"{status:4} {name}: {detail}" for name, status, detail in report.rows))
        print("FAIL" if report.failed else "PASS")
        return 1 if report.failed else 0
    except (Failure, boot_android.LauncherError, subprocess.TimeoutExpired, OSError) as problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        for log in sorted(private.glob("*/emulator.log")):
            print(
                f"{log.parent.name} launcher log tail:\n"
                + "\n".join(log.read_text(errors="replace").splitlines()[-30:]),
                file=sys.stderr,
            )
        return 1
    finally:
        shutil.rmtree(private, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
