#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run an Android guest with ahead-of-time code off and on and compare the work.

The guest is the release on a fresh data disk, started with the macOS launcher
(tools/boot_android.py) twice: once as the engine runs it
(DARWIN_UML_AOT=0), once with the component (DARWIN_UML_AOT=1;
docs/architecture.md, "Ahead-of-time code"). In each the
runner executes one workload per family of the libraries the framework covers
(zlib, libcrypto, libc, libpcre2 through libselinux, libbinder, and the
boot image's compiled Java through a Java command) and, when
given, the guest probe (aot_guest_probe.cpp), which takes faults inside
rewritten libz code and patches covered text at run time.

Checked:

- every workload ran to its end, in all three repetitions, in both arms: each
  row has a zero exit status and an output that is not empty, and a missing or
  truncated row fails instead of being skipped;
- every workload prints the same digest of its output in both arms and in
  every repetition: a result that depends on the component is a failure;
- the probe ran to its end (exit status, the closing "done" record), took
  every one of its scenarios, took faults, and did not skip the scenarios that
  patch covered text; it prints the same text in both arms. Registers that
  differ between two runs of the same engine (stack addresses under ASLR) are
  masked; the others are compared for each fault, and at least one must be;
- when given, the debug rows (debug_rows.py) and the share rows
  (share_rows.py) print the same records in both arms, and, with
  --diagnostics, the AOT arm reuses verdicts of the read-only file system
  across address spaces and hashes the pages of a copy on a writable one;
  --study-eviction (a guest kernel that pages out every file page, never
  shipped) adds the row that evicts the covered library and requires the
  pages read back to be verified by hash again;
- every adb command and push reports success;
- the AOT arm's launcher log says the emulator entered the component at every
  start of the arm ("Darwin AOT: entered release ...", a whole line of the
  log): an arm asked for it and left without it by the release the blob does
  not fit fails with the reason the line gives, before any workload runs, and
  again once the arm is over (after the residency sampling and the launcher's
  end) if a start it shows did not enter it: each restart the launcher
  announces and each boot of the guest's kernel needs its own complete line,
  and the log is the file the arm held open, so a log that was truncated,
  appended to or replaced under it fails the arm; the lines of each arm are
  printed;
- without --diagnostics (the product emulator, which states nothing itself):
  vmmap must show a gain in resident framework text with AOT on. For a
  wrapped artifact, the blob layout bounds off-arm startup residency.
  Only --diagnostics counts entries into rewritten code;
- with --diagnostics (a framework built with UML_AOT_DIAGNOSTICS, which writes
  the report named by DARWIN_UML_AOT_REPORT): the AOT arm entered rewritten
  code, and the arm with the component off did not. With --manifest the
  report is printed per library, and every library named by --expect-entered
  (a file name, or the tail of a path where one file is carried in several
  places) was entered at all: a library the guest runs but the component
  never enters is a result, not a quiet zero. The instance table's counts
  (instances made, evictions, remakes) are printed with it.

The seconds each workload took in each arm are printed, not judged: speed is
measured by the campaign that owns it, on a quiet host.

Every wait has a deadline; the guest's launcher is stopped through its own
process on any exit, and the guest is reached through the shared adb server,
always named with `-s`.
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from typing import Callable, NamedTuple

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
LAUNCHER = REPOSITORY / "tools" / "boot_android.py"
sys.path.insert(0, str(REPOSITORY / "tests" / "integration" / "support"))
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
sys.path.insert(0, str(REPOSITORY / "tools" / "aot"))
import aot_start  # noqa: E402
import debug_rows  # noqa: E402
import media_rows  # noqa: E402
import release_artifact  # noqa: E402
import share_rows  # noqa: E402
import slot_ports  # noqa: E402

DEFAULT_ADB_PORT = 5585
SETTLE_SECONDS = 20
REPORT_SECONDS = 3
# How long to wait for a report whose counters were read after a given
# instant, and how often to look; the runtime writes one twice a second.
REPORT_WAIT_SECONDS = 30
REPORT_POLL_SECONDS = 0.25
# How long the diagnostics arm waits, after the guest's work is done, for an
# exact count audit that began after it (the runtime audits every two seconds
# and the audit is skipped when an address space is busy).
AUDIT_WAIT_SECONDS = 60
# Minimum gain in resident framework text when there is no artifact to check.
MIN_FRAMEWORK_RESIDENCY_GAIN = 1 << 20
# Half the smallest measured increase after the VP9 and AV1 rows across
# gadget and JIT candidate runs, using exact vmmap page counts.
CANDIDATE_MIN_RESIDENCY_GAIN = 134_725_632
WORKLOAD_SECONDS = 900
MEDIA_SECONDS = 150
GUEST_CRASH = re.compile(
    r"\b(?:SIGILL|illegal instruction|Kernel mode signal|Kernel panic)\b", re.IGNORECASE
)
# The stack the memory layer's calls below a refill and a signal frame need,
# which the sampling points above them cannot see (the differential test
# paints a 64 KiB stack and measures the calls).
MIN_STACK_FREE = 16 * 1024
# The most stack the runtime may add to the engine's own at the points where
# it samples (the differential test's painted-stack row holds the same budget).
STACK_GROWTH_BUDGET = 16 * 1024
UNSAMPLED = (1 << 64) - 1
KIND_TASK = 0
KERNEL_CONFIG = (
    pathlib.Path(__file__).resolve().parents[3]
    / "kernel"
    / "common"
    / "config"
    / "darwin-uml.fragment"
)
PROBE_SECONDS = 120
TERMINATION_SIGNALS = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)

# One line per run: <name> <run> <seconds> <digest> <exit status>. Each
# workload's output is a pure function of the image, so the digest is the same
# in every run.
WORKLOADS = r"""
T=/system/bin/toybox; D=/data/local/tmp; cd $D
F=/system/lib64/libandroid_runtime.so; G=/system/lib64/libhwui.so
$T seq 1 100000 > $D/n.txt
$T gzip -c $F > $D/w.gz
run() {
  n=$1; shift
  for i in 1 2 3; do
    $T rm -f $D/rc
    $T time -p sh -c "$*; echo \$? > $D/rc" > $D/o.out 2> $D/t.err
    r=$( $T grep real $D/t.err | $T cut -d" " -f2 )
    echo "$n $i $r $($T md5sum $D/o.out | $T cut -d" " -f1) $($T cat $D/rc 2>/dev/null || echo missing)"
  done
}
run zlib_deflate "$T gzip -c $F"
run zlib_inflate "$T gzip -cd $D/w.gz"
run crypto_sha256 "$T sha256sum $F $G"
run libc_sort "$T sort -r $D/n.txt"
run libc_grep "$T grep -c 9.*9.*9 $D/n.txt"
run pcre2_restorecon "restorecon -n -R /system/lib64 && echo done"
run binder_cmd "i=0; while [ \$i -lt 5 ]; do cmd package list packages; i=\$((i+1)); done | $T wc -l"
run java_content "content query --uri content://settings/system --projection name --where \"name='screen_off_timeout'\""
rm -f $D/w.gz $D/n.txt $D/o.out $D/t.err $D/rc
echo workloads-done
"""

# One row per workload and repetition, printed by the script above.
WORKLOAD_NAMES = tuple(re.findall(r"^run (\w+) ", WORKLOADS, re.MULTILINE))
REPETITIONS = (1, 2, 3)
WORKLOADS_FINISHED = "workloads-done"
# The MD5 of no output at all: a workload that failed before it printed.
EMPTY_DIGEST = "d41d8cd98f00b204e9800998ecf8427e"

# The scenarios aot_guest_probe.cpp takes, in the order it takes them.
PROBE_CASES = (
    "many-calls",
    "adler32-guard",
    "crc32-guard",
    "crc32_z-wholly-unmapped",
    "adler32-null",
    "crc32-tagged-good",
    "crc32-tagged-guard",
    "compress2",
    "inflate-output-guard",
    "inflate-input-guard",
    "inflate-output-readonly",
    "inflate-whole",
    "adler32-repaired",
    "crc32-repaired",
    "inflate-output-repaired",
    "patch-before",
    "patch-same-bytes",
    "patch-change",
    "patch-restore",
    "patch-after",
)


class Failure(RuntimeError):
    pass


def launcher_tail(capture: "aot_start.Capture") -> str:
    """The end of the launcher's log, for a failure to show."""
    return "\nlauncher log tail:\n" + "\n".join(capture.text().splitlines()[-30:])


def verify_console(text: str) -> None:
    crash = next((line for line in text.splitlines() if GUEST_CRASH.search(line)), None)
    if crash is not None:
        raise Failure(f"guest crash: {crash}")
    boots = len(aot_start.BANNER.findall(text))
    if boots != 1:
        raise Failure(f"expected one kernel boot, saw {boots}")


def ignore_termination() -> None:
    for name in TERMINATION_SIGNALS:
        signal.signal(name, signal.SIG_IGN)


def terminate_on_signal(signum: int, _frame: object) -> None:
    ignore_termination()
    raise SystemExit(128 + signum)


class Device:
    """The guest as the host's adb sees it."""

    def __init__(self, adb: str, serial: str) -> None:
        self.adb = adb
        self.serial = serial

    def run(self, *arguments: str, timeout: int = 30) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.adb, *arguments],
            text=True,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=timeout,
            check=False,
        )

    def connect(self) -> bool:
        try:
            self.run("connect", self.serial, timeout=15)
            state = self.run("-s", self.serial, "get-state", timeout=15)
        except subprocess.TimeoutExpired:
            return False
        return state.returncode == 0 and state.stdout.strip() == "device"

    def shell(self, command: str, timeout: int = 30) -> str:
        result = self.run("-s", self.serial, "shell", command, timeout=timeout)
        return result.stdout

    def getprop(self, name: str) -> str:
        return self.shell(f"getprop {name}").strip()


def wait_for(
    description: str, probe: Callable[[], bool], seconds: int, guest: subprocess.Popen | None
) -> None:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if guest is not None and guest.poll() is not None:
            raise Failure(
                f"the launcher exited ({guest.returncode}) while waiting for {description}"
            )
        try:
            if probe():
                return
        except subprocess.TimeoutExpired:
            pass
        time.sleep(1)
    raise Failure(f"{description}: not within {seconds} s")


def stop_launcher(guest: subprocess.Popen) -> None:
    if guest.poll() is None:
        guest.send_signal(signal.SIGTERM)
        try:
            guest.wait(timeout=120)
        except subprocess.TimeoutExpired:
            guest.kill()
            guest.wait(timeout=30)


class Run(NamedTuple):
    seconds: float
    digest: str
    status: str


def parse_workloads(text: str) -> dict[tuple[str, int], Run]:
    runs: dict[tuple[str, int], Run] = {}
    for line in text.splitlines():
        fields = line.split()
        if len(fields) == 5 and fields[1].isdigit():
            try:
                runs[(fields[0], int(fields[1]))] = Run(float(fields[2]), fields[3], fields[4])
            except ValueError:
                raise Failure(f"unreadable workload line: {line!r}")
    return runs


def verify_workloads(output: str, runs: dict[tuple[str, int], Run]) -> None:
    """Every workload ran to its end, in every repetition, and succeeded."""
    if WORKLOADS_FINISHED not in output.split():
        raise Failure(
            f"the workloads did not run to their end (no {WORKLOADS_FINISHED!r} line):\n{output}"
        )
    expected = {(name, number) for name in WORKLOAD_NAMES for number in REPETITIONS}
    missing = sorted(expected - set(runs))
    if missing:
        raise Failure(
            f"workload rows missing: " + ", ".join(f"{name} #{number}" for name, number in missing)
        )
    unknown = sorted(set(runs) - expected)
    if unknown:
        raise Failure(
            f"unexpected workload rows: "
            + ", ".join(f"{name} #{number}" for name, number in unknown)
        )
    for key in sorted(expected):
        run = runs[key]
        if run.status != "0":
            raise Failure(f"{key[0]} #{key[1]} exited with status {run.status}")
        if run.digest == EMPTY_DIGEST:
            raise Failure(f"{key[0]} #{key[1]} printed nothing")


def verify_probe(text: str) -> int:
    """The probe ran to its end, took every scenario and its faults; returns
    the number of fault records with registers."""
    lines = text.splitlines()
    cases = {line[5:] for line in lines if line.startswith("case ")}
    absent = [case for case in PROBE_CASES if case not in cases]
    if absent:
        raise Failure(f"the probe did not take: " + ", ".join(absent))
    status = [line for line in lines if line.startswith("rc=")]
    if status != ["rc=0"] or lines[-1] != "rc=0":
        raise Failure(f"the probe's last record is not rc=0:\n{text}")
    done = [line for line in lines if line.startswith("done faults=")]
    if (
        len(done) != 1
        or not done[0][len("done faults=") :].isdigit()
        or int(done[0][len("done faults=") :]) == 0
    ):
        raise Failure(f"the probe's closing record is {done!r}")
    for problem in ("  patch cases skipped", "mmap failed"):
        if problem in lines:
            raise Failure(f"the probe reported {problem.strip()!r}")
    if any("output DIFFERS" in line for line in lines):
        raise Failure(f"a probe scenario's output differs from its source")
    records = sum(1 for line in lines if line.startswith("  regs"))
    if records == 0:
        raise Failure(f"the probe recorded no fault registers")
    return records


def emulator_pid(root: int) -> int | None:
    """The emulator process below the launcher `root`, or None."""
    rows = subprocess.run(
        ["ps", "-axo", "pid=,ppid=,command="],
        text=True,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        check=False,
        timeout=30,
    ).stdout
    children: dict[int, list[tuple[int, str]]] = {}
    for line in rows.splitlines():
        fields = line.split(None, 2)
        if len(fields) == 3 and fields[0].isdigit() and fields[1].isdigit():
            children.setdefault(int(fields[1]), []).append((int(fields[0]), fields[2]))
    stack = [root]
    while stack:
        for pid, command in children.get(stack.pop(), []):
            if pathlib.PurePosixPath(command.split(" ")[0]).name == "uml-darwin-android17":
                return pid
            stack.append(pid)
    return None


def size_bytes(text: str) -> int:
    """A vmmap size such as 16K, 19.3M or 1.2G."""
    units = {"B": 1, "K": 1 << 10, "M": 1 << 20, "G": 1 << 30}
    if not text or text[-1] not in units or not text[:-1].replace(".", "", 1).isdigit():
        raise Failure(f"unreadable size {text!r}")
    return int(float(text[:-1]) * units[text[-1]])


class Candidate(NamedTuple):
    release: str
    page_bytes: int
    off_limit: int
    digest: str


def candidate_off_limit(header: bytes, blob_size: int, blob_offset: int, page_bytes: int) -> int:
    """The pages directory validation reads in the framework, plus slack."""
    layout = release_artifact
    if len(header) < layout.BLOB_HEADER_BYTES:
        raise Failure("the candidate has a short AOT header")
    _, _, _, libraries, records, enter, hash_at, slots, _ = layout.BLOB_HEADER.unpack_from(header)
    directory_end = records + libraries * layout.BLOB_LIBRARY_RECORD
    hash_end = hash_at + slots * layout.BLOB_HASH_SLOT.size
    if not (
        libraries
        and slots
        and not (slots & (slots - 1))
        and layout.BLOB_HEADER_BYTES
        <= records
        <= directory_end
        <= enter
        < hash_at
        < hash_end
        <= blob_size
    ):
        raise Failure("the candidate has invalid startup validation ranges")
    # The mapped __TEXT begins at file offset zero. Count the Mach-O header
    # page and the pages intersecting the directory and hash table once each.
    pages = end_page = 1
    for low, high in ((0, layout.BLOB_HEADER_BYTES), (records, directory_end), (hash_at, hash_end)):
        first = (blob_offset + low) // page_bytes
        last = (blob_offset + high + page_bytes - 1) // page_bytes
        pages += last - max(first, end_page)
        end_page = last
    # vmmap reports the total resident pages of this mapping. It gives no
    # addresses for the resident subset. Allow four pages of startup slack.
    return (pages + 4) * page_bytes


def verify_candidate(artifact: pathlib.Path, framework: pathlib.Path) -> Candidate:
    """Verify the exact embedded bytes before allowing either guest boot."""
    blob = artifact / "blob.bin"
    try:
        release = json.loads((artifact / "artifact.json").read_text())["release"]["release_id"]
        with blob.open("rb") as source, framework.open("rb") as scan, framework.open("rb") as match:
            magic = source.read(8)
            if magic not in (release_artifact.BLOB_MAGIC, release_artifact.LEGACY_BLOB_MAGIC):
                raise Failure("the candidate has no AOT blob header")
            chunk = 1 << 20
            offsets = []
            overlap = b""
            while block := scan.read(chunk):
                window = overlap + block
                base = scan.tell() - len(window)
                for header in re.finditer(magic, window):
                    source.seek(0)
                    match.seek(base + header.start())
                    while expected := source.read(chunk):
                        if expected != match.read(len(expected)):
                            break
                    else:
                        offsets.append(base + header.start())
                        if len(offsets) > 1:
                            raise Failure(
                                "the framework contains multiple copies of the candidate blob"
                            )
                overlap = window[-(len(magic) - 1) :]
            if not offsets:
                raise Failure("the framework contains no copy of the candidate blob")
            source.seek(0)
            header = source.read(release_artifact.BLOB_HEADER_BYTES)
            page_bytes = os.sysconf("SC_PAGE_SIZE")
            off_limit = candidate_off_limit(
                header, os.fstat(source.fileno()).st_size, offsets[0], page_bytes
            )
            source.seek(0)
            digest = hashlib.file_digest(source, "sha256").hexdigest()
        if not isinstance(release, str) or not release:
            raise Failure("the candidate has no release ID")
    except (OSError, ValueError, KeyError, TypeError) as problem:
        raise Failure(f"cannot verify the candidate framework: {problem}") from problem
    print(f"candidate blob {digest} embedded", flush=True)
    return Candidate(release, page_bytes, off_limit, digest)


def framework_resident(
    vmmap: str, pid: int, framework: pathlib.Path | None = None, *, page_bytes: int | None = None
) -> int:
    """The resident bytes of the AOT framework's text in process `pid`."""
    command = [vmmap, "-wide"]
    if page_bytes is not None:
        command.append("-pages")
    result = subprocess.run(
        [*command, str(pid)],
        text=True,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        check=False,
        timeout=120,
    )
    if result.returncode != 0:
        raise Failure(f"vmmap exited {result.returncode}:\n{result.stdout}")
    for line in result.stdout.splitlines():
        match = re.match(r"__TEXT\s+\S+\s+\[\s*(\S+)\s+(\S+)\s", line)
        if match and "UmlArm64Aot" in line:
            if framework is not None:
                path = re.search(r"\s(/.*)$", line[match.end() :])
                if path is None or pathlib.Path(path[1]).resolve() != framework.resolve():
                    raise Failure(f"vmmap does not map the expected framework: {line}")
            if page_bytes is not None:
                if not match[2].isdecimal():
                    raise Failure(f"vmmap did not report an exact resident page count: {line}")
                return int(match[2]) * page_bytes
            return size_bytes(match[2])
    raise Failure("vmmap shows no text of the AOT framework in the emulator")


def register_fields(line: str) -> dict[str, str]:
    return dict(re.findall(r"(x\d\d)=(\S+)", line))


def compare_probe(first: str, second: str, aot: str) -> int:
    """Lines of the engine's two runs and the AOT run; returns the number of
    registers compared. A register that differs between the two engine runs
    is masked."""
    one, two, three = (text.splitlines() for text in (first, second, aot))
    if not (len(one) == len(two) == len(three)):
        raise Failure(f"the probe printed {len(one)}, {len(two)} and {len(three)} lines")
    checked = 0
    for number, (a, b, c) in enumerate(zip(one, two, three), 1):
        if a.startswith("  regs"):
            ra, rb, rc = register_fields(a), register_fields(b), register_fields(c)
            for name, value in ra.items():
                if value != rb.get(name):
                    continue
                checked += 1
                if value != rc.get(name):
                    raise Failure(
                        f"probe line {number}: {name} is {value} "
                        f"without the component, {rc.get(name)} with it"
                    )
        elif a != c:
            raise Failure(f"probe line {number}: {a!r} without the component, {c!r} with it")
    return checked


def read_report(path: pathlib.Path) -> dict[str, int]:
    """The counters of the report, flat: `enters`, `find.hit`,
    `cross_miss.unbound`, `library.3.enters`, ..."""
    values: dict[str, int] = {}
    if not path.is_file():
        return values
    for line in path.read_text(errors="replace").splitlines():
        fields = line.split()
        if not fields:
            continue
        head, rest = fields[0], fields[1:]
        prefix = ""
        if head in ("library", "entry_watch") and rest:
            prefix, rest = f"{head}.{rest[0]}.", rest[1:]
        elif head in (
            "find",
            "cross_miss",
            "refused",
            "count_audit",
            "count_audit_detail",
            "report",
        ):
            prefix = head + "."
        elif head in ("binds", "max_retired", "stack_free", "binders"):
            rest = fields
        else:
            continue
        for key, number in zip(rest[0::2], rest[1::2]):
            if number.isdigit():
                values[prefix + key] = int(number)
    return values


def report_after(path: pathlib.Path, since_ns: int) -> dict[str, int]:
    """The first report of a diagnostics build whose counters were all read
    after `since_ns` on the host's uptime clock (the `report at` stamp the
    runtime takes before it reads the first counter). A report is made twice
    a second, but one that was read before a piece of work may be published
    after it, so a reader that wants what the work left waits for a stamp,
    never for the next file."""
    deadline = time.monotonic() + REPORT_WAIT_SECONDS
    newest = None
    while True:
        seen = read_report(path)
        stamp = seen.get("report.at")
        if seen and stamp is None:
            raise Failure(
                "the report carries no time stamp (`report at`): when its counters "
                "were read cannot be told from when it appeared"
            )
        if stamp is not None:
            newest = stamp
            if stamp > since_ns:
                return seen
        if time.monotonic() > deadline:
            behind = (
                ""
                if newest is None
                else (
                    f"; the newest was read {(since_ns - newest) / 1e6:.0f} ms before the work ended"
                )
            )
            raise Failure(
                f"no report was written after the guest's work was done "
                f"({REPORT_WAIT_SECONDS} s{behind})"
            )
        time.sleep(REPORT_POLL_SECONDS)


def kernel_stack_bytes(config: pathlib.Path = KERNEL_CONFIG) -> int:
    """The size of a Linux task stack the guests run on, from the kernel's own
    configuration (CONFIG_KERNEL_STACK_ORDER at 4 KiB pages)."""
    for line in config.read_text().splitlines():
        found = re.fullmatch(r"CONFIG_KERNEL_STACK_ORDER=(\d+)", line.strip())
        if found:
            return (1 << int(found.group(1))) * 4096
    raise Failure(f"{config} sets no CONFIG_KERNEL_STACK_ORDER")


def judge_stack(report: dict[str, int], expected_task_bytes: int | None = None) -> str:
    """The stack the runtime left. The report must carry a sample (a report
    without one, the sentinel of an unsampled run, a size of zero, or more
    free than the stack holds, is a sampler that did not run, not a stack
    with room); a sample on a Linux task stack must be the size the kernel's
    configuration gives, which is what the sampler assumes; and the runtime
    may add no more than the budget to the depth the engine itself had where
    the run started, on the same thread (stack_growth, the most any sample
    site was deeper than that). Returns the line to print."""
    expected = kernel_stack_bytes() if expected_task_bytes is None else expected_task_bytes
    keys = (
        "stack_free",
        "stack_size",
        "stack_kind",
        "stack_task_bytes",
        "stack_engine_free",
        "stack_growth",
    )
    missing = [key for key in keys if key not in report]
    if missing:
        raise Failure(f"the report has no stack sample ({', '.join(missing)} missing)")
    free, size, kind = report["stack_free"], report["stack_size"], report["stack_kind"]
    task, engine = report["stack_task_bytes"], report["stack_engine_free"]
    if free == UNSAMPLED or engine == UNSAMPLED:
        raise Failure("no thread sampled its stack: the report holds the sentinel")
    if size == 0:
        raise Failure("the stack sample names a stack of zero bytes")
    if free > size:
        raise Failure(f"the stack sample has {free} bytes free of a stack of {size}")
    if task != expected:
        raise Failure(
            f"the runtime assumes a task stack of {task} bytes; the kernel's "
            f"configuration gives {expected}"
        )
    if kind == KIND_TASK and size != task:
        raise Failure(f"a sample on a task stack names a stack of {size} bytes, not {task}")
    if free < MIN_STACK_FREE:
        raise Failure(
            f"a thread had {free} bytes of stack left in the runtime, "
            f"less than the {MIN_STACK_FREE} the memory layer's own calls "
            "and a signal frame need"
        )
    growth = report["stack_growth"]
    if growth > STACK_GROWTH_BUDGET:
        raise Failure(
            f"the runtime went {growth} bytes deeper than the engine's own frame "
            f"at the same points, more than the {STACK_GROWTH_BUDGET} it may"
        )
    return (
        f"stack: the least a thread had left where the runtime is deepest "
        f"(entry, refill, page verification): {free} bytes of {size}; "
        f"{growth} bytes deeper than the engine's own frame at the start of the run"
    )


# What a report's count-audit line carries: the audits that ran and were
# skipped, the records compared, what they found, how long they took, and the
# sequence numbers that tell which audit finished last.
COUNT_AUDIT_FIELDS = (
    "skipped",
    "records",
    "mismatches",
    "last_mismatches",
    "anomalies",
    "nanos_total",
    "nanos_max",
    "started",
    "last_exact",
)


def missing_audit_fields(report: dict[str, int]) -> list[str]:
    return [field for field in COUNT_AUDIT_FIELDS if f"count_audit.{field}" not in report]


def judge_count_audit(report: dict[str, int]) -> str:
    """The audit of the memory layer's executable-mapping counts that a
    diagnostics build runs every two seconds while the guest runs: each
    record counts exactly the executable guest-code words that name it, and no
    departure found nothing to count out. An audit that held every
    address space at once saw a fact, so one mismatch or anomaly fails the run;
    a report with no audit (a build that cannot recount) fails it too, since a
    run that never looked is not a run that found nothing. Returns the line to
    print."""
    runs = report.get("count_audit.runs")
    if runs is None:
        raise Failure(
            "the report has no count audit: the run did not recount the executable-mapping counts"
        )
    # What the audit found is as much a part of it as that it ran: a report that
    # names the runs and records but not the mismatches is not a clean audit.
    absent = missing_audit_fields(report)
    if absent:
        raise Failure(
            "the report's count audit lacks "
            + ", ".join(absent)
            + ": what it found cannot be read as a clean run"
        )
    if runs < 2:
        raise Failure(
            f"the count audit ran {runs} times; it needs at least two "
            "(one while the guest ran, one after its work was done)"
        )
    mismatches = report["count_audit.mismatches"]
    anomalies = report["count_audit.anomalies"]
    if mismatches or anomalies:
        seen = ", ".join(
            f"{key.split('.', 1)[1]} {value}"
            for key, value in sorted(report.items())
            if key.startswith("count_audit_detail.")
        )
        raise Failure(
            f"the count audit found {mismatches} records whose "
            f"executable-mapping count differs from the recount and "
            f"{anomalies} accounting anomalies"
            + (f" (the last mismatching audit: {seen})" if seen else "")
        )
    if report["count_audit.records"] == 0:
        raise Failure("the count audit compared no record")
    # An exact audit holds every address space's mapping changes still while
    # it scans, so what a diagnostics run measured is read with its duration.
    return (
        f"count audit: {runs} audits "
        f"({report['count_audit.skipped']} skipped for a busy address "
        f"space), {report['count_audit.records']} records, "
        "0 mismatches, 0 anomalies; each exact audit holds every address "
        f"space still while it scans: longest {report['count_audit.nanos_max'] / 1e6:.1f} ms, "
        f"total {report['count_audit.nanos_total'] / 1e6:.1f} ms"
    )


def library_names(manifest: pathlib.Path) -> list[str]:
    """The guest path of each library of the framework, by report index."""
    return [library["path"] for library in json.loads(manifest.read_text())["libraries"]]


class Arm:
    """One boot of the guest."""

    def __init__(
        self, label: str, aot: bool, options: argparse.Namespace, scratch: pathlib.Path
    ) -> None:
        self.label = label
        self.aot = aot
        self.options = options
        self.scratch = scratch
        self.workloads: dict[tuple[str, int], Run] = {}
        self.probe: list[str] = []
        self.debug: dict[str, list[list[str]]] = {}
        self.share: dict[str, list[str]] = {}
        self.share_counts: dict[str, dict[str, int]] = {}
        # The counters around each invocation of a mode that has rounds.
        self.share_rounds: dict[str, list[dict[str, int]]] = {}
        self.report: dict[str, int] = {}
        self.resident: int | None = None
        self.media_resident: dict[str, int] = {}
        # What the emulator said about the component at each start (the last
        # one, and all of them in order).
        self.component: str | None = None
        self.component_starts: list[str] = []

    def run(self) -> None:
        options = self.options
        if options.media_program:
            pressure = subprocess.run(
                ["/usr/sbin/sysctl", "-n", "kern.memorystatus_vm_pressure_level"],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=10,
            )
            if pressure.returncode or pressure.stdout.strip() not in ("0", "1"):
                raise Failure(
                    f"{self.label}: guest boot withheld at host memory pressure "
                    f"{pressure.stdout.strip()!r}"
                )
        report = self.scratch / f"report-{self.label}.txt"
        environment = {**os.environ, "PYTHONDONTWRITEBYTECODE": "1"}
        environment.pop("DARWIN_UML_AOT", None)
        environment.pop("DARWIN_UML_AOT_REPORT", None)
        environment.pop("DARWIN_UML_AOT_ENTRY_WATCH", None)
        # Each arm states itself: the component is on unless told otherwise.
        environment["DARWIN_UML_AOT"] = "1" if self.aot else "0"
        if options.diagnostics:
            environment["DARWIN_UML_AOT_REPORT"] = str(report)
        if self.aot and options.watches:
            environment["DARWIN_UML_AOT_ENTRY_WATCH"] = "".join(
                f"{watch.library},{watch.start},{watch.end}," for watch in options.watches
            )
        serial = f"127.0.0.1:{options.adb_port}"
        command = [
            sys.executable,
            str(LAUNCHER),
            "--instance",
            str(self.scratch / f"instance-{self.label}"),
            "--adb",
            options.adb,
            "--adb-port",
            str(options.adb_port),
            "--display",
            "offscreen",
            "--cpus",
            str(options.cpus),
            "--audio-output=null",
            "--boot-timeout",
            str(options.boot_timeout),
        ]
        if options.release:
            command += ["--release", str(options.release)]
        if options.emulator:
            command += ["--emulator", str(options.emulator)]
        if options.engine:
            command += ["--engine", options.engine]
        log_path = self.scratch / f"launcher-{self.label}.log"
        guest: subprocess.Popen | None = None
        device = Device(options.adb, serial)
        # The launcher's log, held open by the arm for its whole length: it is
        # judged by the bytes the arm captured, never through its path.
        capture = aot_start.Capture(log_path)
        try:
            guest = subprocess.Popen(
                command,
                stdin=subprocess.DEVNULL,
                stdout=capture.file,
                stderr=subprocess.STDOUT,
                env=environment,
            )
            wait_for(
                "the guest to be booted",
                lambda: device.connect() and device.getprop("sys.boot_completed") == "1",
                options.boot_timeout,
                guest,
            )
            capture.mark()
            self.judge_component(capture)
            time.sleep(SETTLE_SECONDS)
            result = device.run("-s", serial, "shell", WORKLOADS, timeout=WORKLOAD_SECONDS)
            self.workloads = parse_workloads(result.stdout)
            verify_workloads(result.stdout, self.workloads)
            if result.returncode != 0:
                raise Failure(f"the workload command exited {result.returncode}:\n{result.stdout}")
            if options.media_program:
                self.run_media_rows(device, report, capture, guest.pid)
            if options.probe:
                pushed = device.run(
                    "-s",
                    serial,
                    "push",
                    str(options.probe),
                    "/data/local/tmp/libaotprobe.so",
                    timeout=60,
                )
                if pushed.returncode != 0:
                    raise Failure(f"pushing the probe exited {pushed.returncode}:\n{pushed.stdout}")
                for _ in range(2 if not self.aot else 1):
                    ran = device.run(
                        "-s",
                        serial,
                        "shell",
                        "cd /data/local/tmp && LD_PRELOAD=/data/local/tmp/"
                        "libaotprobe.so /system/bin/toybox true; echo rc=$?",
                        timeout=PROBE_SECONDS,
                    )
                    if ran.returncode != 0:
                        raise Failure(f"the probe command exited {ran.returncode}:\n{ran.stdout}")
                    verify_probe(ran.stdout)
                    self.probe.append(ran.stdout)
            if options.debug_program:
                self.run_debug_rows(device, serial)
            if options.share_program:
                self.run_share_rows(device, serial, report)
            if guest.poll() is not None:
                raise Failure(
                    f"the launcher exited ({guest.returncode}) before the guest's work was done"
                )
            # The work is done: a start that came after the first (a restart)
            # has its own line, and the arm is judged by all of them (finally,
            # below, once the sampling is over and the launcher has ended).
            self.judge_component(capture)
            if not options.diagnostics or options.framework is not None:
                self.resident = self.sample_residency(guest.pid)
            self.report = self.settled_report(report)
        except (Failure, media_rows.MediaError, subprocess.TimeoutExpired, OSError) as problem:
            tail = launcher_tail(capture)
            capture.finish()
            raise Failure(f"{self.label}: {problem}{tail}") from problem
        finally:
            ignore_termination()
            if guest is not None:
                stop_launcher(guest)
                subprocess.run(
                    [options.adb, "disconnect", serial],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    timeout=30,
                    check=False,
                )
            for name in TERMINATION_SIGNALS:
                signal.signal(name, terminate_on_signal)
        # The arm is over: the sampling is done and the launcher has ended, so
        # the log will not grow, and every start it shows is judged, from the
        # bytes the arm captured. The arm that turned the component off is
        # only recorded.
        self.judge_component(capture, final=True)

    def judge_component(self, capture: "aot_start.Capture", final: bool = False) -> None:
        """What the emulator said about the component at each start of the arm.
        An arm that was asked to measure the component and ran without it, at
        any start, measured nothing of it: the arm fails, naming why. At the end
        (`final`, the log closed) every start the log shows needs its own
        complete line, and a log that is no longer what the launcher wrote
        fails the arm."""
        lost = None
        if final:
            text, lost = capture.finish()
        else:
            text = capture.text()
        if self.options.media_program:
            verify_console(text)
        found = aot_start.starts(text)
        self.component_starts = [aot_start.describe(line) for line in found]
        self.component = self.component_starts[-1] if found else None
        if self.options.candidate:
            if lost is not None:
                raise Failure(f"{self.label}: cannot verify the candidate launch log: {lost}")
            entered = [line["release"] for line in found if line["release"] is not None]
            wanted = [self.options.candidate.release] if self.aot else []
            if entered != wanted:
                raise Failure(
                    f"{self.label}: candidate release entry: expected {wanted}, saw {entered}"
                    f"{launcher_tail(capture)}"
                )
        if self.aot:
            if lost is not None:
                raise Failure(
                    f"{self.label}: DARWIN_UML_AOT=1 asked for the translated libraries, and the "
                    f"run cannot show it entered the blob: {lost}{launcher_tail(capture)}"
                )
            problem = aot_start.problem(
                aot_start.record(True, text, final, capture.booted()),
                "DARWIN_UML_AOT=1 (the arm that asks for the component)",
            )
            if problem is not None:
                raise Failure(
                    problem if not final else f"{self.label}: {problem}{launcher_tail(capture)}"
                )

    def settled_report(self, report: pathlib.Path) -> dict[str, int]:
        """The report once the guest's work is done. In the diagnostics arm
        it is the first that shows an exact count audit which began after
        that work. The audits a report counts as begun are those that began
        before its counters were read, so the number to exceed comes from a
        report whose counters were read after the work ended (the stamp it
        carries, report_after), and the audit that must finish is one
        numbered above it; the report that names a later one as the last it
        finished is the evidence. Neither the lifetime count of audits nor
        the order in which reports appear is: a report can be published
        late, and one count cannot tell the audits that saw the state the
        work left from those that saw the state before."""
        work_end = time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)
        if not (self.options.diagnostics and self.aot):
            time.sleep(REPORT_SECONDS)
            return read_report(report)
        seen = report_after(report, work_end)
        if "count_audit.runs" not in seen:
            return seen
        absent = missing_audit_fields(seen)
        if absent:
            raise Failure(
                "the report's count audit lacks "
                + ", ".join(absent)
                + ": what it found cannot be read as a clean run"
            )
        begun = seen["count_audit.started"]
        deadline = time.monotonic() + AUDIT_WAIT_SECONDS
        while seen.get("count_audit.last_exact", 0) <= begun:
            if time.monotonic() > deadline:
                raise Failure(
                    f"no exact count audit finished after the guest's work was done "
                    f"({AUDIT_WAIT_SECONDS} s after audit {begun} had begun, the last "
                    f"exact one was number {seen.get('count_audit.last_exact', 0)}, "
                    f"{seen.get('count_audit.skipped', 0)} skipped)"
                )
            time.sleep(REPORT_POLL_SECONDS)
            seen = report_after(report, seen["report.at"])
        return seen

    def sample_residency(self, launcher_pid: int) -> int:
        options = self.options
        pid = emulator_pid(launcher_pid)
        if pid is None:
            raise Failure("no emulator process below the launcher")
        return framework_resident(
            options.vmmap,
            pid,
            options.framework,
            page_bytes=options.candidate.page_bytes if options.candidate else None,
        )

    def run_media_rows(
        self, device: Device, report: pathlib.Path, capture: "aot_start.Capture", launcher_pid: int
    ) -> None:
        options = self.options
        for source, destination in [(options.media_program, media_rows.PROGRAM)] + [
            (options.media_clips / row.clip, f"/data/local/tmp/{row.clip}")
            for row in media_rows.ROWS
        ]:
            pushed = device.run("-s", device.serial, "push", str(source), destination, timeout=60)
            if pushed.returncode != 0:
                raise Failure(f"pushing {destination} failed:\n{pushed.stdout}")
        for row in media_rows.ROWS:
            for repetition in REPETITIONS:
                watch = self.aot and options.watches
                before = (
                    report_after(report, time.clock_gettime_ns(time.CLOCK_UPTIME_RAW))
                    if watch
                    else {}
                )
                start = time.monotonic()
                result = device.run(
                    "-s", device.serial, "shell", media_rows.command(row), timeout=MEDIA_SECONDS
                )
                seconds = time.monotonic() - start
                verify_console(capture.text())
                if result.returncode != 0:
                    raise Failure(
                        f"{row.name} repetition {repetition} exited "
                        f"{result.returncode}:\n{result.stdout}"
                    )
                digest = media_rows.verify_output(
                    row, options.media_clips / row.clip, result.stdout, options.hwcap
                )
                self.workloads[row.name, repetition] = Run(seconds, digest, "0")
                if watch:
                    after = report_after(report, time.clock_gettime_ns(time.CLOCK_UPTIME_RAW))
                    evidence = media_rows.verify_entry(row, options.watches, before, after)
                    print(f"{row.name} repetition {repetition}: entered {evidence}", flush=True)
                if repetition == 1:
                    print(
                        f"{self.label} {row.name}: {row.component}, "
                        f"hwcap2_i8mm={options.hwcap}, {result.stdout.splitlines()[-1]}",
                        flush=True,
                    )
            if options.candidate:
                self.media_resident[row.name] = self.sample_residency(launcher_pid)

    def run_debug_rows(self, device: "Device", serial: str) -> None:
        """The debugger and crash-report rows (debug_rows.py): every mode
        several times without the component, once with it."""
        pushed = device.run(
            "-s", serial, "push", str(self.options.debug_program), debug_rows.PROGRAM, timeout=60
        )
        if pushed.returncode != 0:
            raise Failure(f"pushing the debug program exited {pushed.returncode}:\n{pushed.stdout}")
        for mode in debug_rows.MODES:
            for _ in range(1 if self.aot else debug_rows.off_runs(mode)):
                try:
                    record = debug_rows.run_mode(
                        lambda text, seconds=60: device.shell(text, timeout=seconds), mode
                    )
                except (debug_rows.DebugFailure, subprocess.TimeoutExpired) as problem:
                    raise Failure(f"{self.label}: debug row {mode}: {problem}")
                self.debug.setdefault(mode, []).append(record)

    def run_share_rows(self, device: "Device", serial: str, report: pathlib.Path) -> None:
        """The shared-verification rows (share_rows.py): every mode once. In
        a diagnostics build of the component the report's counters are read
        around each mode."""
        pushed = device.run(
            "-s", serial, "push", str(self.options.share_program), share_rows.PROGRAM, timeout=60
        )
        if pushed.returncode != 0:
            raise Failure(f"pushing the share program exited {pushed.returncode}:\n{pushed.stdout}")
        counting = self.options.diagnostics and self.aot and self.options.manifest
        libz = None
        if counting:
            names = library_names(self.options.manifest)
            libz = names.index("/system/lib64/libz.so")

        def counters() -> dict[str, int]:
            # What the guest's work so far has left: a report read after now.
            return report_after(report, time.clock_gettime_ns(time.CLOCK_UPTIME_RAW))

        fields = (
            ("shared", "shared"),
            ("verified", "verified"),
            ("mutable", "mutable"),
            ("rehash", "rehash"),
        )
        for mode in share_rows.modes(self.options.study_eviction):
            record: list[str] = []
            around: list[dict[str, int]] = []
            for invocation in share_rows.invocations(mode):
                before = counters() if counting else {}
                try:
                    record += share_rows.run_mode(
                        lambda text, seconds=60: device.shell(text, timeout=seconds),
                        mode,
                        invocation,
                    )
                except (share_rows.ShareFailure, subprocess.TimeoutExpired) as problem:
                    raise Failure(f"{self.label}: share row {mode}: {problem}")
                if counting:
                    after = counters()
                    around.append(
                        {
                            key: after.get(f"library.{libz}.{field}", 0)
                            - before.get(f"library.{libz}.{field}", 0)
                            for key, field in fields
                        }
                    )
            self.share[mode] = record
            if counting:
                self.share_rounds[mode] = around
                self.share_counts[mode] = {
                    key: sum(counted[key] for counted in around) for key, _ in fields
                }


def check_candidate_residency(off: int, on: int, off_limit: int, minimum_gain: int) -> None:
    if off > off_limit:
        raise Failure(
            f"the framework has {off} off-arm bytes resident, "
            f"above the {off_limit}-byte startup allowance"
        )
    gain = on - off
    if gain < minimum_gain:
        raise Failure(
            f"the framework gained {gain} resident bytes with AOT on, "
            f"below the {minimum_gain}-byte minimum"
        )


def check(off: Arm, on: Arm, options: argparse.Namespace) -> None:
    names = sorted({name for name, _ in off.workloads})
    for arm in (off, on):
        for name in names:
            digests = {run.digest for (n, _), run in arm.workloads.items() if n == name}
            if len(digests) != 1:
                raise Failure(f"{arm.label}: {name} printed {len(digests)} different outputs")
    for name in names:
        before = {run.digest for (n, _), run in off.workloads.items() if n == name}
        after = {run.digest for (n, _), run in on.workloads.items() if n == name}
        if before != after:
            raise Failure(f"{name}: the output differs with the component on")
        seconds = [
            statistics.median(run.seconds for (n, _), run in arm.workloads.items() if n == name)
            for arm in (off, on)
        ]
        print(
            f"workload {name}: off {seconds[0]:.3f} s, on {seconds[1]:.3f} s, "
            f"output {next(iter(before))}"
        )
    if options.probe:
        if len(off.probe) != 2 or len(on.probe) != 1:
            raise Failure(
                f"the probe ran {len(off.probe)} times without the "
                f"component and {len(on.probe)} with it, not 2 and 1"
            )
        checked = compare_probe(off.probe[0], off.probe[1], on.probe[0])
        if checked == 0:
            raise Failure("the probe compared no registers")
        print(f"probe: {checked} registers compared, identical")
    if options.debug_program:
        for mode in debug_rows.MODES:
            if (
                len(off.debug.get(mode, [])) != debug_rows.off_runs(mode)
                or len(on.debug.get(mode, [])) != 1
            ):
                raise Failure(
                    f"debug row {mode} ran {len(off.debug.get(mode, []))} times "
                    f"without the component and {len(on.debug.get(mode, []))} with it, "
                    f"not {debug_rows.off_runs(mode)} and 1"
                )
            try:
                result = debug_rows.compare_fields(mode, off.debug[mode], on.debug[mode][0])
            except debug_rows.DebugFailure as problem:
                raise Failure(f"debug row {problem}")
            mask = ", ".join(f"{kind}.{name}" for kind, name in sorted(result.mask)) or "none"
            unread = getattr(on.debug[mode][0], "unread", None)
            print(
                f"debug row {mode}: {len(on.debug[mode][0])} records, "
                f"{result.compared} fields compared, {result.masked} masked ({mask}), identical"
                + (
                    f"; tombstone fields not read: {debug_rows.protowire.describe(unread)}"
                    if unread is not None
                    else ""
                )
            )
    if options.share_program:
        fork_shared = None
        for mode in share_rows.modes(options.study_eviction):
            if mode not in off.share or mode not in on.share:
                raise Failure(f"share row {mode} did not run in both arms")
            try:
                lines = share_rows.compare(mode, off.share[mode], on.share[mode])
                print(f"share row {mode}: {lines} lines, identical")
                if mode == "reclaim":
                    # What the records say, whether or not anything was
                    # counted: a guest that did not evict is not the study's.
                    for arm in (off, on):
                        try:
                            share_rows.reclaim_evicted(arm.share[mode])
                        except share_rows.ShareFailure as problem:
                            raise share_rows.ShareFailure(f"{mode} ({arm.label} arm): {problem}")
                for note in share_rows.informational(on.share[mode]):
                    print("  " + note)
                if on.share_counts:
                    print(
                        share_rows.check_counts(
                            mode,
                            on.share_counts[mode],
                            fork_shared,
                            on.share[mode],
                            on.share_rounds.get(mode),
                        )
                    )
            except share_rows.ShareFailure as problem:
                raise Failure(f"share row {problem}")
            if mode == "fork" and on.share_counts:
                fork_shared = on.share_counts[mode].get("shared", 0)
        if all(mode in on.share for mode in ("pressure", "evict")):
            try:
                print(share_rows.check_readbacks(on.share))
            except share_rows.ShareFailure as problem:
                raise Failure(f"share rows pressure and evict: {problem}")
    if not options.diagnostics:
        assert off.resident is not None and on.resident is not None
        if options.candidate:
            samples = [
                (row.name, off.media_resident[row.name], on.media_resident[row.name])
                for row in media_rows.ROWS
            ]
            samples.append(("final", off.resident, on.resident))
            for name, off_bytes, on_bytes in samples:
                print(
                    f"candidate {name} residency: off {off_bytes} bytes "
                    f"(startup allowance {options.candidate.off_limit}), "
                    f"on {on_bytes} bytes, difference {on_bytes - off_bytes} "
                    f"bytes (minimum {CANDIDATE_MIN_RESIDENCY_GAIN})"
                )
                check_candidate_residency(
                    off_bytes, on_bytes, options.candidate.off_limit, CANDIDATE_MIN_RESIDENCY_GAIN
                )
        elif on.resident - off.resident < MIN_FRAMEWORK_RESIDENCY_GAIN:
            raise Failure(
                "no residency evidence that the AOT arm used the "
                f"framework (its text gained {on.resident - off.resident} bytes)"
            )
        print(
            f"framework text resident (residency evidence): off "
            f"{off.resident >> 10} KiB, on {on.resident >> 10} KiB"
        )
    if options.diagnostics:
        if on.report.get("enters", 0) == 0:
            raise Failure("the AOT arm never entered rewritten code")
        if off.report.get("enters", 0) != 0:
            raise Failure("rewritten code ran with the component off")
        print(
            "report: enters {enters}, steps {steps}, poisoned {poisoned}, refills {refills}".format(
                **{k: on.report.get(k, 0) for k in ("enters", "steps", "poisoned", "refills")}
            )
        )
        print(
            "instances: made {instances_created}, took a live one's place "
            "{instance_evictions}, made again {instance_rebinds}".format(
                **{
                    k: on.report.get(k, 0)
                    for k in ("instances_created", "instance_evictions", "instance_rebinds")
                }
            )
        )
        print(judge_count_audit(on.report))
        print(judge_stack(on.report))
        report_libraries(on.report, options)


def report_libraries(report: dict[str, int], options: argparse.Namespace) -> None:
    """Print what happened to each library and require the expected ones to
    have been entered."""
    if options.manifest is None:
        return
    names = library_names(options.manifest)
    print(
        "find: "
        + ", ".join(
            f"{key[5:]} {value}" for key, value in sorted(report.items()) if key.startswith("find.")
        )
    )
    print(
        "cross-library misses: "
        + ", ".join(
            f"{key[11:]} {value}"
            for key, value in sorted(report.items())
            if key.startswith("cross_miss.")
        )
    )
    for index, name in enumerate(names):
        row = {
            key.split(".", 2)[2]: value
            for key, value in report.items()
            if key.startswith(f"library.{index}.")
        }
        if row:
            print(
                f"library {index} {name}: "
                + ", ".join(f"{key} {value}" for key, value in row.items() if value)
            )
    for wanted in options.expect_entered:
        units = units_named(names, wanted)
        if not units:
            raise Failure(f"--expect-entered names {wanted}, which the framework does not cover")
        if len(units) > 1:
            raise Failure(
                f"--expect-entered names {wanted}, which "
                f"{len(units)} libraries of the framework carry "
                f"({', '.join(names[unit] for unit in units)}): "
                "name the tail of a path that tells them apart"
            )
        if report.get(f"library.{units[0]}.enters", 0) == 0:
            raise Failure(f"the AOT arm never entered {names[units[0]]}")


def units_named(names: list[str], wanted: str) -> list[int]:
    """The report indices of the libraries `wanted` names: a file name, or the
    tail of a path (`com.android.conscrypt/lib64/libcrypto.so`), compared by
    whole components from the right. Copies of one file in several places
    (libcrypto.so of the system and of conscrypt) are different libraries."""
    tail = wanted.strip("/").split("/")
    return [
        index
        for index, name in enumerate(names)
        if name.strip("/").split("/")[-len(tail) :] == tail
    ]


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--release", type=pathlib.Path, help="release directory (default: the accepted release)"
    )
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--emulator", type=pathlib.Path, help="the Android macOS executable")
    parser.add_argument(
        "--adb-port",
        type=int,
        default=slot_ports.slot_port(slot_ports.ADB_OFFSET, DEFAULT_ADB_PORT),
    )
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument(
        "--engine",
        choices=("gadgets", "jit"),
        help="the execution engine every arm runs on (the launcher's default when unset)",
    )
    parser.add_argument("--boot-timeout", type=int, default=900)
    parser.add_argument("--probe", type=pathlib.Path, help="the built guest probe (libaotprobe.so)")
    parser.add_argument(
        "--debug-program",
        type=pathlib.Path,
        help="the built guest debug program "
        "(libaotdebug.so): breakpoints, single steps, a "
        "thread nobody stops, and crash reports",
    )
    parser.add_argument(
        "--share-program",
        type=pathlib.Path,
        help="the built guest share program "
        "(libaotshare.so): the rewritten libz.so run in many "
        "processes, a copy of it, a copied page, and a "
        "library whose page cache was dropped",
    )
    parser.add_argument("--media-program", type=pathlib.Path, help="the built guest NDK decoder")
    parser.add_argument(
        "--media-clips", type=pathlib.Path, help="directory containing the VP9 and AV1 IVF clips"
    )
    parser.add_argument(
        "--media-counterparts",
        type=pathlib.Path,
        help="codec symbol ranges to prove the clips exercise, with diagnostics",
    )
    parser.add_argument(
        "--study-eviction",
        action="store_true",
        help="the guest's kernel is the study's, which pages out "
        "file pages whoever maps them (never shipped): add the "
        "share program's reclaim row, which evicts libz.so's "
        "pages and asserts the framework verifies them afresh "
        "(needs --share-program, --diagnostics and --manifest)",
    )
    parser.add_argument(
        "--vmmap",
        default="vmmap",
        help="the tool that lists the emulator's regions "
        "(the product mode reads the framework's residency)",
    )
    parser.add_argument(
        "--framework", type=pathlib.Path, help="the staged UmlArm64Aot framework binary"
    )
    parser.add_argument(
        "--candidate-artifact",
        type=pathlib.Path,
        help="verify that the staged framework embeds this artifact",
    )
    parser.add_argument(
        "--qualify",
        action="store_true",
        help="qualify an explicit artifact and release on a host without FEAT_I8MM",
    )
    parser.add_argument(
        "--diagnostics", action="store_true", help="the framework is a diagnostics build"
    )
    parser.add_argument(
        "--manifest",
        type=pathlib.Path,
        help="the framework's manifest.json, to name the libraries of the report",
    )
    parser.add_argument(
        "--expect-entered",
        default="",
        type=lambda text: [n for n in text.split(",") if n],
        help="comma-separated library file names the AOT arm "
        "must have entered (with --diagnostics --manifest)",
    )
    return parser


def check_options(parser: argparse.ArgumentParser, options: argparse.Namespace) -> None:
    """Refuses, before any guest starts, an option whose row cannot run or
    cannot be judged in this invocation."""
    if options.qualify and not (options.candidate_artifact and options.release):
        parser.error("--qualify requires --candidate-artifact and --release")
    if options.candidate_artifact and options.framework is None:
        parser.error("--candidate-artifact requires --framework")
    if options.candidate_artifact and options.media_program is None:
        parser.error("--candidate-artifact requires the media rows")
    if bool(options.media_program) != bool(options.media_clips):
        parser.error("--media-program and --media-clips are required together")
    if options.media_counterparts and not (
        options.media_program and options.diagnostics and options.manifest
    ):
        parser.error("--media-counterparts requires the media program and a diagnostics manifest")
    if options.study_eviction:
        if not options.share_program:
            parser.error(
                "--study-eviction adds a row of the share program: it needs --share-program"
            )
        if not (options.diagnostics and options.manifest):
            parser.error(
                "--study-eviction needs --diagnostics and --manifest: its row requires "
                "the framework's counts around each round"
            )


def main() -> int:
    parser = build_parser()
    options = parser.parse_args()
    check_options(parser, options)
    options.adb = shutil.which(options.adb) or options.adb
    for name in TERMINATION_SIGNALS:
        signal.signal(name, terminate_on_signal)
    with tempfile.TemporaryDirectory(prefix="aot-guest-") as scratch_name:
        scratch = pathlib.Path(scratch_name)
        try:
            if options.media_program:
                result = subprocess.run(
                    ["/usr/sbin/sysctl", "-n", "hw.optional.arm.FEAT_I8MM"],
                    stdin=subprocess.DEVNULL,
                    capture_output=True,
                    text=True,
                    timeout=10,
                )
                value = result.stdout.strip()
                if result.returncode or value not in ("0", "1"):
                    raise Failure(f"cannot determine host FEAT_I8MM: {value!r}")
                options.hwcap = int(value)
                print(f"host FEAT_I8MM={options.hwcap}", flush=True)
                if options.qualify and options.hwcap:
                    raise Failure("candidate qualification requires host FEAT_I8MM=0")
                if options.hwcap:
                    print("DotProd counterpart proof skipped on host FEAT_I8MM=1", flush=True)
            options.candidate = (
                verify_candidate(options.candidate_artifact, options.framework)
                if options.candidate_artifact
                else None
            )
            # The DotProd proof applies when the I8MM counterparts are disabled.
            options.watches = (
                media_rows.load_watches(options.manifest, options.media_counterparts)
                if options.media_counterparts and options.hwcap == 0
                else []
            )
            off = Arm("off", False, options, scratch)
            on = Arm("on", True, options, scratch)
            off.run()
            on.run()
            print(
                f"component: the arm that asked for it: {'; '.join(on.component_starts) or 'no line'}; "
                f"the arm that turned it off: {'; '.join(off.component_starts) or 'no line'}"
            )
            check(off, on, options)
            print("PASS")
            if options.qualify:
                print(
                    f"qualified candidate {options.candidate.digest} for "
                    f"{options.candidate.release} on host FEAT_I8MM={options.hwcap}"
                )
            return 0
        except (
            Failure,
            media_rows.MediaError,
            ValueError,
            OSError,
            subprocess.TimeoutExpired,
        ) as problem:
            print(f"FAIL: {problem}", file=sys.stderr)
            return 1


if __name__ == "__main__":
    raise SystemExit(main())
