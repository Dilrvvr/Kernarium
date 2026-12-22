# SPDX-License-Identifier: GPL-2.0-or-later
"""One job of the campaign as a tradefed invocation: the private tool
directory it runs from, its arguments, and the watch over it.

tradefed writes its results and logs below the directory that holds the suite,
in folders it names by the second it started, so each guest of a campaign runs it
from a directory of its own whose `android-cts` links to the package's read-only
parts (`testcases` through `link_testcases`), and each launch gets `results` and
`logs` folders of its own below the attempt (`own_folders`). A job's reports are
the ones in its launch's results folder that record its command line
(`collect`). Its `adb` refuses `kill-server`: the run uses the shared adb server.
Its `aapt` and `aapt2` are aapt_badging.py.
"""

from __future__ import annotations

import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time
from collections.abc import Callable, Mapping, Sequence
from pathlib import Path
from typing import Any

import cts_plan
import cts_results

HERE = Path(__file__).resolve().parent
NETWORK_CHECKER = "com.android.compatibility.common.tradefed.targetprep.NetworkConnectivityChecker"
# How long a job may go without a line of output before the runner notes it, how
# far past its invocation timeout it may run before its guest is powered off, and
# how long it may then take to end before the runner kills its process group.
STALL_SECONDS = 40 * 60
OVERRUN_SECONDS = 45 * 60
END_SECONDS = 20 * 60
# How long a killed process may take to be reaped.
REAP_SECONDS = 30
# A tradefed that ended by itself but reported an error: what it wrote stands,
# and none of its modules counts as finished.
UNCLEAN = "unclean"
REPORT = re.compile(r"Viewable report: (.+)/test_result\.html")


def script(path: Path, text: str) -> None:
    path.write_text(text)
    path.chmod(0o755)


def jar_directories(source: Path) -> set[Path]:
    """The directories below `source` with a jar somewhere under them."""
    found: set[Path] = set()
    for directory, _, files in os.walk(source):
        if any(name.endswith(".jar") for name in files):
            path = Path(directory)
            while path != source and path not in found:
                found.add(path)
                path = path.parent
    return found


def link_testcases(source: Path, target: Path) -> None:
    """The package's testcases for tools/cts-tradefed, whose `find` for the
    test jars follows no link: `target` and every directory that leads to a jar
    are the campaign's own, and every other entry is a link into `source`."""
    real = jar_directories(source)
    pending = [source]
    while pending:
        directory = pending.pop()
        own = target / directory.relative_to(source)
        own.mkdir()
        for entry in directory.iterdir():
            if entry in real:
                pending.append(entry)
            else:
                (own / entry.name).symlink_to(entry)


def install_tools(directory: Path, adb: str) -> Path:
    """The campaign's shim directory, the PATH entry of every guest's tradefed."""
    shim = directory / "shim"
    shim.mkdir(parents=True, exist_ok=True)
    script(
        shim / "adb",
        "#!/bin/bash\n"
        "# The shared adb server only: a test or tradefed must not end it.\n"
        'for a in "$@"; do case "$a" in kill-server) echo "kill-server refused" >&2; exit 1;; esac; done\n'
        f'exec {shlex.quote(adb)} "$@"\n',
    )
    stand_in = f'#!/bin/bash\nexec {shlex.quote(sys.executable)} -I -B {shlex.quote(str(HERE / "aapt_badging.py"))} "$@"\n'
    for name in ("aapt", "aapt2"):
        script(shim / name, stand_in)
    return shim


def link_suite(root: Path, cts: Path) -> None:
    """A suite root tradefed can run from: `root`/android-cts links into `cts`."""
    suite = root / "android-cts"
    suite.mkdir(parents=True, exist_ok=True)
    for part in ("tools", "testcases", "jdk"):
        link = suite / part
        if link.is_symlink():
            link.unlink()
        elif part == "testcases" and link.is_dir():
            # An earlier run's: rmtree removes its links and follows none.
            shutil.rmtree(link)
        if not (cts / part).exists():
            continue
        if part == "testcases":
            link_testcases((cts / part).resolve(), link)
        else:
            link.symlink_to((cts / part).resolve())


def environment(
    directory: Path, worker: str, shim: Path, cts: Path, java_home: Path
) -> dict[str, str]:
    """The environment of one guest's tradefed: a suite root, a home and a
    temporary directory no other guest of the campaign uses."""
    own = directory / "tradefed" / worker
    home, temporary, suite_root = own / "home", own / "tmp", own / "cts-root"
    home.mkdir(parents=True, exist_ok=True)
    temporary.mkdir(parents=True, exist_ok=True)
    link_suite(suite_root, cts)
    return {
        "PATH": f"{java_home}/bin:{shim}:/usr/bin:/bin:/usr/sbin:/sbin",
        "JAVA_HOME": str(java_home),
        "CTS_ROOT": str(suite_root),
        "HOME": str(home),
        "TMPDIR": str(temporary),
        "USE_ATS": "false",
        "DISABLE_CLEARCUT": "1",
        "LANG": os.environ.get("LANG", "en_US.UTF-8"),
    }


def own_folders(suite_root: Path, attempt: Path) -> None:
    """The results and logs folders of one launch, below its attempt, which the
    suite root of its guest leads to from here on."""
    for name in ("results", "logs"):
        own = attempt / name
        own.mkdir()
        link = suite_root / "android-cts" / name
        if link.is_symlink():
            link.unlink()
        link.symlink_to(own)


def selection(job: cts_plan.Job) -> list[str]:
    """The options that choose what a job runs."""
    plain: list[str] = []
    filtered: list[str] = []
    excluded: list[str] = []
    module_arguments: list[str] = []
    for unit in job["units"]:
        name = unit["module"]
        # An item with a leading ! is left out of the module.
        includes = [item for item in unit["filters"] if not item.startswith("!")]
        if "tests" not in job:
            excluded += [f"{name} {item[1:]}" for item in unit["filters"] if item.startswith("!")]
        own_filters = name in cts_plan.MODULE_FILTERS
        if "tests" in job:
            tests = [
                (module, test)
                for _, module, test in job["tests"]
                if cts_plan.base_name(module) == name
            ]
            if name == "CtsDeqpTestCases":
                plain.append(name)
                for _, test in tests:
                    module_arguments.append(f"{name}:include-filter:{test.replace('#', '.', 1)}")
            else:
                filtered += [f"{module} {test}" for module, test in tests]
        elif "module_name" in unit:
            # A continuation: the classes left of one module tradefed reported.
            if name == "CtsDeqpTestCases":
                plain.append(name)
                module_arguments += [f"{name}:include-filter:{item}" for item in includes]
            else:
                filtered += [f"{unit['module_name']} {item}" for item in includes]
        elif includes and not own_filters:
            filtered += [f"{name} {item}" for item in includes]
        else:
            plain.append(name)
            module_arguments += [f"{name}:include-filter:{item}" for item in includes]
    if len(plain) == 1 and not filtered:
        options = ["--module", plain[0]]
    else:
        # tradefed keeps only the last of repeated --module options.
        options = [word for item in [*plain, *filtered] for word in ("--include-filter", item)]
    for item in excluded:
        options += ["--exclude-filter", item]
    for argument in dict.fromkeys(module_arguments):
        options += ["--module-arg", argument]
    return options


def arguments(job: cts_plan.Job, serial: str, media: Path | None) -> list[str]:
    options = selection(job) + ["--abi", job["abi"]]
    for unit in job["units"]:
        if unit["no_server_config"]:
            options += ["--module-arg", f"{unit['module']}:has-server-side-config:false"]
        if unit["media"]:
            if media is None:
                raise ValueError(f"{unit['module']} needs local media: give --media")
            options += [
                "--module-arg",
                f"{unit['module']}:local-media-path:{media / unit['media']}",
            ]
    # A module whose tests restart the guest keeps tradefed's own reboot.
    reboot = [] if any(unit["reboot"] for unit in job["units"]) else ["--disable-reboot"]
    return options + [
        "-s",
        serial,
        "--skip-preconditions",
        "--skip-device-info",
        *reboot,
        "--exclude-module-parameters",
        "INSTANT_APP",
        "--invocation-timeout",
        f"{cts_plan.invocation_minutes(job)}m",
        "--skip-system-status-check",
        NETWORK_CHECKER,
        "--log-level-display",
        "INFO",
    ]


def invocation(job: cts_plan.Job, serial: str, media: Path | None) -> list[str]:
    """What follows `run commandAndExit`; a report records it as its command line."""
    return ["cts", *arguments(job, serial, media)]


def command(cts: Path, job: cts_plan.Job, serial: str, media: Path | None) -> list[str]:
    return [
        str(cts / "tools" / "cts-tradefed"),
        "run",
        "commandAndExit",
        *invocation(job, serial, media),
    ]


def descendants(pid: int) -> list[int]:
    """The processes below `pid`, from one `ps` listing."""
    listing = subprocess.run(
        ["ps", "-axo", "pid=,ppid="], capture_output=True, text=True, timeout=30
    ).stdout
    children: dict[int, list[int]] = {}
    for line in listing.splitlines():
        child, parent = (int(field) for field in line.split())
        children.setdefault(parent, []).append(child)
    found: list[int] = []
    pending = [pid]
    while pending:
        for child in children.get(pending.pop(), []):
            found.append(child)
            pending.append(child)
    return found


def kill_tree(process: subprocess.Popen[bytes]) -> None:
    """SIGKILL a process this runner started in a session of its own, and
    everything it started."""
    try:
        below = descendants(process.pid)
    except (OSError, ValueError, subprocess.SubprocessError):
        below = []
    signals = [(os.kill, pid) for pid in below]
    signals += [(os.killpg, process.pid), (os.kill, process.pid)]
    for send, target in signals:
        try:
            send(target, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
    try:
        process.wait(timeout=REAP_SECONDS)
    except subprocess.TimeoutExpired:
        pass


def living(campaign: Path, groups: Sequence[int]) -> list[int]:
    """The processes of earlier launches in `campaign` that still run: tradefed
    in the process group of one (`groups` holds their first pids), and any whose
    suite root is below the campaign."""
    listing = subprocess.run(
        ["ps", "-axww", "-o", "pid=,pgid=,command="],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=30,
        check=True,
    ).stdout
    root = f"-DCTS_ROOT={campaign}/tradefed/"
    found = []
    for line in listing.splitlines():
        fields = line.split(None, 2)
        if len(fields) < 3:
            continue
        pid, group, command = fields
        if (int(group) in groups and "commandAndExit" in command) or root in command:
            found.append(int(pid))
    return found


def collect(
    attempt: Path, *, suite_root: Path, line: Sequence[str], since: float
) -> tuple[list[dict[str, Any]], list[str], list[str], list[str]]:
    """What the reports of the launch in `attempt` hold: the modules that count,
    every guest illegal instruction any report shows, why the launch is a tooling
    error, and what is only worth saying. The reports are those in the launch's
    own results folder and those its log names; one that lies elsewhere, is a
    link, is missing, cannot be read whole or records another command line than
    `line` is an error. `since`, when the launch began, is only compared with
    what a report says of itself: clocks step."""
    modules: list[dict[str, Any]] = []
    sigill: list[str] = []
    problems: list[str] = []
    remarks: list[str] = []
    own = attempt / "results"
    # folder -> why its report does not count, "" when it may.
    folders: dict[Path, str] = {}
    for folder in sorted(own.iterdir()) if own.is_dir() else ():
        source = folder / "test_result.xml"
        # tradefed's own `latest` is a second name of a folder seen here.
        if (source.exists() or source.is_symlink()) and not (
            folder.is_symlink() and folder.name == "latest"
        ):
            linked = folder.is_symlink() or source.is_symlink()
            folders[folder] = "it is a link" if linked else ""
    log = attempt / "tradefed.log"
    text = log.read_text(errors="replace") if log.is_file() else ""
    for name in dict.fromkeys(REPORT.findall(text)):
        named = Path(name)
        inside = named.parent in (suite_root / "android-cts/results", own)
        folder = own / named.name if inside else named
        if folder in folders:
            continue
        elsewhere = "it is not in this launch's results folder"
        if inside:
            problems.append(f"report {named.name}: the log names it and it is missing")
        elif (folder / "test_result.xml").is_file():
            folders[folder] = elsewhere
        else:
            problems.append(f"report {named.name}: {elsewhere}")
    for number, (folder, why) in enumerate(folders.items(), 1):
        source, copy = folder / "test_result.xml", attempt / f"test_result-{number}.xml"
        try:
            shutil.copyfile(source, copy)
            found = cts_results.parse_report(copy)
            told = cts_results.report_attributes(copy)
        except (OSError, ValueError, SyntaxError) as error:
            problems.append(f"report {folder.name}: it cannot be read")
            # What can still be seen in it: signals, and, unless it is another
            # run's or a link, the failures before the point it breaks off.
            sigill += cts_results.signals_of(source)
            if not why and isinstance(error, cts_results.BrokenReport):
                modules += error.modules
            continue
        sigill += [f"{m['module']} {item}" for m in found for item in m["sigill"]]
        # tradefed quotes a word that holds a space; the words themselves must agree.
        if not why and told.get("command_line_args", "").replace('"', "") != " ".join(line).replace(
            '"', ""
        ):
            why = "it records another command line"
        if why:
            problems.append(f"report {folder.name}: {why}")
            continue
        start = told.get("start", "")
        if not start.isdigit() or int(start) < int(1000 * since):
            remarks.append(f"report {folder.name}: by its own time it began before this launch")
        modules += found
    return modules, sigill, problems, remarks


def run(
    job: cts_plan.Job,
    attempt: Path,
    *,
    cts: Path,
    serial: str,
    media: Path | None,
    env: Mapping[str, str],
    guest_alive: Callable[[], bool],
    power_off: Callable[[], None],
    stop: threading.Event,
    note: Callable[[str], None],
    abort: Callable[[], bool] = lambda: False,
    ready: Callable[[], bool] = lambda: True,
    started: Callable[[int], None] = lambda pid: None,
    poll: float = 5.0,
) -> str:
    """Runs a job's tradefed and returns how it ended: "ok" (it ended by itself),
    UNCLEAN (by itself, with an error), "guest-lost", "timeout" or "interrupted".
    It is interrupted, and tradefed killed, once `stop` is set or `abort` says so.
    When `ready` says no, tradefed is not started and the guest is lost.
    Its log is `attempt`/tradefed.log, its results and logs folders are below
    `attempt` too, and `started` is given its pid, which names its process
    group."""
    log_path = attempt / "tradefed.log"
    deadline = time.monotonic() + 60 * cts_plan.invocation_minutes(job) + OVERRUN_SECONDS
    ending = None
    end_deadline = None
    size, changed, stalled = 0, time.monotonic(), False
    with open(log_path, "wb") as log:
        if not ready():
            return "guest-lost"
        own_folders(Path(env["CTS_ROOT"]), attempt)
        argv = command(cts, job, serial, media)
        note(f"{job['id']}: {shlex.join(argv)}")
        process = subprocess.Popen(
            argv,
            cwd=attempt,
            env=dict(env),
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        try:
            started(process.pid)
            while process.poll() is None:
                if stop.wait(poll) or abort():
                    ending = "interrupted"
                    break
                now = time.monotonic()
                length = log_path.stat().st_size
                if length != size:
                    size, changed, stalled = length, now, False
                elif now - changed > STALL_SECONDS and not stalled:
                    stalled = True
                    note(f"{job['id']}: no tradefed output for {STALL_SECONDS // 60} min")
                if ending is None and not guest_alive():
                    ending, end_deadline = "guest-lost", now + END_SECONDS
                if ending is None and now > deadline:
                    note(f"{job['id']}: past its time bound; powering its guest off")
                    ending, end_deadline = "timeout", now + END_SECONDS
                    power_off()
                if end_deadline is not None and now > end_deadline:
                    break
        finally:
            if process.poll() is None:
                kill_tree(process)
    if ending is None and process.returncode != 0:
        note(f"{job['id']}: tradefed exited {process.returncode}")
        return UNCLEAN
    return ending or "ok"
