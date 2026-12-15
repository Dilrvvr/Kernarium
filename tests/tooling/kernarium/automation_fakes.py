# SPDX-License-Identifier: GPL-2.0-or-later
"""A device and an Xcode that exist only as files, for the iPad automation tests.

`FakeDevice` puts two executables first on PATH: an `xcrun` that implements
the `devicectl device copy` calls the script makes against one directory (the
runner's data container), and an `xcodebuild` that plays the host. Every
process the script starts is therefore real, the supervisor included, and no
call reaches a real device or a real Xcode. What the fake `xcodebuild` does
comes from a queue of scenarios the test sets; each start takes the next one
and the last one repeats.

Scenario kinds:

- `serve`: the runner comes up, beats every 0.1 s and answers commands. With
  `hold` it serves only once the test says `go` for it. The test then ends it
  with `FakeDevice.control(nonce, action)`: `die` (xcodebuild exits),
  `lifetime` (a clean end at the host's own deadline), `relaunch` (xcodebuild
  starts the runner again, which never serves and never says anything),
  `relaunch-quiet` (the same, and xcodebuild ends with no word of whether
  the runner initialized, `quiet_exit_after` seconds later, 0 by default),
  `relaunch-initialized` (the runner initialized: xcodebuild's restart
  notice and the totals of a run of no tests, as its log shows them, and
  xcodebuild ends),
  `relaunch-initialized-then-timeout` (and then the runner started again
  fails as `relaunch-timeout` does; `-authentication` likewise),
  `relaunch-restarting` (the restart notice, and then nothing: a log cut
  in the middle of the pattern), `relaunch-timeout`, `relaunch-authentication` and
  `relaunch-authentication-localized` (the same, and the device's approval
  was not given: XCTest's timeout line, or the authentication cancelled with
  an English or a localized description, `relaunch_after` seconds after the
  runner came up, 0.3 by default), `silent` (the runner stops
  beating and xcodebuild stays), `busy` (a command that never ends shows in
  the heartbeat, which keeps beating) or `mute` (the heartbeat keeps beating
  and the serve loop answers nothing: a host whose main thread hangs).
- `serve` also takes the control `forged-diagnostic` (a command's failure text
  that carries the lost-connection lines of another process: a healthy host),
  `launch-failed` (xcodebuild reports a failed launch, CoreDevice error 10002,
  once, and the host serves on) and the control
  `connection-lost`: xcodebuild reports the
  connection to the device lost (CoreDevice error 3, as its log shows it) and,
  `lost_relaunch_after` seconds later (6 by default), starts the runner again by
  itself and ends with status 65, unless the supervisor ended it first.
- `approval`: the runner comes up, and 0.3 s later XCTest gives up on the
  prompt with its own line and xcodebuild exits with status 65 (`after` sets
  the delay, `signal` the kind of line: `timeout`, `authentication` or
  `authentication-localized`).
- `exit`: xcodebuild exits at once with `status`, as with no device. With
  `unreachable` set the device also stops answering (every `xcrun` call fails)
  until the test says `FakeDevice.unreachable(False)`: a tunnel that dropped
  before any runner came up.
- `lost-during-start`: the runner comes up and the connection to the device is
  lost (CoreDevice error 3), as in a start the device's tunnel drops under;
  xcodebuild would start the runner again and end `lost_exit_after` seconds
  later (6 by default), with status 65, unless the supervisor ended it first.
  With `test` set the runner got as far as the test that serves (xcodebuild
  says it started) before the loss; with `unreachable` set the device also
  stops answering, as for `exit`.
- `no-runner`: xcodebuild hangs and the runner never comes up.
- `up-silent`: the runner comes up and neither serves nor says why.
- `early-death`: the runner comes up and xcodebuild is killed (SIGKILL) 0.3 s
  later (`after` sets the delay) before it says anything, as when whatever
  started it is killed first.

A fake `caffeinate` records its arguments in `caffeinate.jsonl` and holds, as the
real one does, until the process named by `-w` has ended (or it is signalled).

Any scenario with `stubborn` set makes xcodebuild ignore SIGTERM, as a hung
one does: only SIGKILL ends it. With `child` set it also starts a helper
process (its pid is in the invocation record) that outlives it unless
something ends its whole process group.

A test that ends without running its cleanup (CTest's timeout and a stopped
gate both kill it) would leave every supervisor and fake host it started
running: they have their own sessions and the supervisor's parent is gone
at once. `FakeDevice` therefore starts a reaper in a session of its own
that is no process's child, and holds a pipe to it. When the pipe closes
without the word that the cleanup finished, the reaper ends the fixture's
processes as the cleanup would have.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import json
import os
from pathlib import Path
import plistlib
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

# `ps` where the system keeps it. The reaper runs after its owner has gone, and
# a PATH that names a directory the owner removed (the tool guard) finds no `ps`.
PS = shutil.which("ps", path=os.confstr("CS_PATH")) or "/bin/ps"

# The block xcodebuild prints when the connection to the device is lost, as its
# log shows it (the launch report ids, the pointers and the device are left
# out); `{stamp}` is the line's time and `{pid}` the pid of the xcodebuild that
# prints it. It appears twice, for the launch and for its group. The block of a failed launch (CoreDevice error 10002) follows.
LOST_BLOCK = [
    "{stamp} xcodebuild[{pid}:2] [MT] IDELaunchReport: 0000000000000000:"
    "0000000000000000:Launching KernariumAutomation Finished with error: An error "
    "occurred while communicating with a remote process.",
    "Domain: com.apple.dt.CoreDeviceError",
    "Code: 3",
    "User Info: {",
    '    DVTErrorCreationDateKey = "2026-11-15 01:34:52 +0000";',
    "    IDERunOperationFailingWorker = IDELaunchCoreDeviceWorker;",
    "}",
    "--",
    "The connection was invalidated.",
    "Domain: com.apple.Mercury.error",
    "Code: 1001",
    "User Info: {",
    '    XPCConnectionDescription = "<RemoteXPCPeerConnection 0x0> { state = canceled }";',
    "}",
    "--",
    "",
    "{stamp} xcodebuild[{pid}:2] [MT] IDELaunchReport: 0000000000000000:"
    "0000000000000000: Finished with error: An error occurred while communicating "
    "with a remote process.",
    "Domain: com.apple.dt.CoreDeviceError",
    "Code: 3",
    "User Info: {",
    "}",
    "--",
    "The connection was invalidated.",
    "Domain: com.apple.Mercury.error",
    "Code: 1001",
    "--",
    "",
]
LAUNCH_FAILED_BLOCK = [
    "{stamp} xcodebuild[{pid}:2]  IDELaunchReport: 0000000000000000:"
    "0000000000000000:Launching KernariumAutomation Finished with error: The "
    "application failed to launch.",
    "Domain: com.apple.dt.CoreDeviceError",
    "Code: 10002",
    "User Info: {",
    '    BundleIdentifier = "example.AutomationRunner.xctrunner";',
    "}",
    "--",
    'The request to open "example.AutomationRunner.xctrunner" failed.',
    "Domain: FBSOpenApplicationServiceErrorDomain",
    "Code: 1",
    "--",
    "",
]

XCRUN = r"""#!@PYTHON@
import os
import shutil
import sys

root = os.environ["FAKE_ROOT"]
args = sys.argv[1:]
if os.path.exists(os.path.join(root, "unreachable")):
    print("ERROR: the device is not connected")
    sys.exit(1)
if args[:3] == ["devicectl", "device", "copy"] and len(args) > 3:
    sources, destination, index = [], None, 4
    while index < len(args):
        if args[index] == "--source":
            sources.append(args[index + 1])
            index += 2
        elif args[index] == "--destination":
            destination = args[index + 1]
            index += 2
        else:
            index += 1
    container = os.path.join(root, "container")
    if args[3] == "from":
        source = os.path.join(container, sources[0])
        if not os.path.isfile(source):
            print("ERROR: no such file")
            sys.exit(1)
        shutil.copyfile(source, destination)
        sys.exit(0)
    target = os.path.join(container, destination)
    os.makedirs(target, exist_ok=True)
    for source in sources:
        shutil.copyfile(source, os.path.join(target, os.path.basename(source)))
    sys.exit(0)
print("ERROR: unsupported call")
sys.exit(1)
"""

XCODEBUILD = r'''#!@PYTHON@
import datetime
import fcntl
import json
import os
import signal
import subprocess
import sys
import time

LOST_BLOCK = @LOST_BLOCK@
LAUNCH_FAILED_BLOCK = @LAUNCH_FAILED_BLOCK@
root = os.environ["FAKE_ROOT"]
channel = os.path.join(root, "container", "Documents", "automation")
nonce = os.environ.get("TEST_RUNNER_KERNARIUM_AUTOMATION_NONCE", "")
seconds = float(os.environ.get("TEST_RUNNER_KERNARIUM_AUTOMATION_HOST_SECONDS", "0"))


def next_scenario():
    with open(os.path.join(root, "scenarios.lock"), "a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        path = os.path.join(root, "scenarios.json")
        with open(path) as handle:
            queue = json.load(handle)
        if len(queue) > 1:
            with open(path, "w") as handle:
                json.dump(queue[1:], handle)
        return queue[0]


def say(text):
    print(text, flush=True)


def runner_up(when=None, stamp=None):
    stamp = stamp or datetime.datetime.fromtimestamp(when or time.time()).astimezone().strftime(
        "%Y-%m-%d %H:%M:%S.%f%z")
    say(f"{stamp} KernariumAutomation-Runner[1:2] [Default] Running tests...")


def block(lines, stamp, pid):
    for line in lines:
        say(line.replace("{stamp}", stamp).replace("{pid}", str(pid)))


def connection_lost():
    """What xcodebuild's log shows when the connection to the device is lost."""
    block(LOST_BLOCK, time.strftime("%Y-%m-%d %H:%M:%S") + ".158", os.getpid())


def launch_failed():
    """What xcodebuild's log shows when it could not launch a runner."""
    block(LAUNCH_FAILED_BLOCK, time.strftime("%Y-%m-%d %H:%M:%S") + ".544", os.getpid())


def forged_diagnostic():
    """A command's failure text with the lost-connection block in it, as the
    host printed it when a sender's words carried a line break: the first line
    prefixed, the rest not, and the header naming another process."""
    say("AutomationHost: key synthetic failed: unknown modifier ")
    block(LOST_BLOCK[:3], "2000-01-01 00:00:00.000", 1)


def relaunch_initialized(finish=True):
    """What xcodebuild's log shows when the runner it started again came up
    and initialized for UI testing: its restart notice, then the totals of the
    run, which ran no test."""
    runner_up()
    say("    t =      nans Interface orientation changed to Landscape Right")
    say("")
    say("Restarting after unexpected exit, crash, or test timeout; summary will "
        "include totals from previous launches.")
    say("")
    if not finish:
        return
    say("Test Suite 'Selected tests' started at 2026-11-13 23:38:23.798.")
    say("Test Suite 'KernariumAutomation.xctest' started at 2026-11-13 23:38:23.800.")
    say("Test Suite 'KernariumAutomation.xctest' passed at 2026-11-13 23:38:23.801.")
    say("\t Executed 0 tests, with 0 failures (0 unexpected) in 0.000 (0.000) seconds")
    say("Test Suite 'Selected tests' passed at 2026-11-13 23:38:23.801.")
    say("\t Executed 0 tests, with 0 failures (0 unexpected) in 0.000 (0.003) seconds")


def approval_failure(signal_kind):
    """The line XCTest prints when the device's approval was not given: its
    own 60 s timeout, or the owner's authentication cancelled (the description
    is localized on a device; the domain and the code are not)."""
    stamp = time.strftime("%Y-%m-%d %H:%M:%S") + ".654321+0900"
    if signal_kind == "authentication":
        reason = ('Error Domain=com.apple.LocalAuthentication Code=-4 "UI canceled by '
                  'system." UserInfo={NSDebugDescription=UI canceled by system., '
                  "NSLocalizedDescription=UI canceled by system.}")
    elif signal_kind == "authentication-localized":
        reason = ('Error Domain=com.apple.LocalAuthentication Code=-4 "Authentication '
                  'was cancelled." UserInfo={BiometryType=1, '
                  "NSLocalizedDescription=Authentication was cancelled.}")
    else:
        reason = ('Error Domain=com.apple.dt.XCTest.XCTFuture Code=1000 "Timed out '
                  'while enabling automation mode." UserInfo={NSLocalizedDescription='
                  "Timed out while enabling automation mode.}")
    say(f"{stamp} KernariumAutomation-Runner[1:2] [Default] Failed to initialize for UI "
        f"testing: {reason}")
    say("** TEST EXECUTE FAILED **")


def write_state(started, served, finished=False, command=None, deadline=None):
    state = {"nonce": nonce, "pid": os.getpid(), "started": started,
             "time": time.time(), "deadline": deadline or started + seconds,
             "served": served, "finished": finished}
    if command is not None:
        state["command"] = "stuck"
        state["commandStarted"] = command
    path = os.path.join(channel, "state.json")
    with open(path + ".new", "w") as handle:
        json.dump(state, handle)
    os.replace(path + ".new", path)


def action():
    try:
        with open(os.path.join(root, "control", nonce)) as handle:
            return handle.read().strip()
    except OSError:
        return ""


def answer(served):
    """Answers the commands in the inbox; True after a stop."""
    inbox = os.path.join(channel, "inbox")
    outbox = os.path.join(channel, "outbox")
    stopping = False
    for name in sorted(os.listdir(inbox)):
        if not name.endswith(".ready"):
            continue
        ident = name[:-len(".ready")]
        try:
            with open(os.path.join(inbox, ident + ".json")) as handle:
                command = json.load(handle)
        except (OSError, ValueError):
            continue
        os.remove(os.path.join(inbox, ident + ".json"))
        os.remove(os.path.join(inbox, name))
        with open(os.path.join(outbox, ident + ".json"), "w") as handle:
            json.dump({"ok": True, "op": command.get("op"), "nonce": nonce}, handle)
        served[0] += 1
        stopping = stopping or command.get("op") == "stop"
    return stopping


scenario = next_scenario()
if scenario.get("stubborn"):
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
child = None
if scenario.get("child"):
    # What xcodebuild leaves behind when it dies: a helper in its group.
    child = subprocess.Popen([os.path.join(root, "bin", "host-helper")]).pid
parent = subprocess.run(["ps", "-o", "command=", "-p", str(os.getppid())],
                        stdout=subprocess.PIPE, text=True).stdout.strip()
with open(os.path.join(root, "invocations.jsonl"), "a") as handle:
    handle.write(json.dumps({
        "pid": os.getpid(), "ppid": os.getppid(), "argv": sys.argv[1:],
        "nonce": nonce, "seconds": seconds, "supervisor": parent,
        "scenario": scenario, "child": child, "time": time.time()}) + "\n")
kind = scenario["kind"]
if kind == "exit":
    if scenario.get("unreachable"):
        open(os.path.join(root, "unreachable"), "w").close()
    say("xcodebuild: error: Unable to find a destination matching the provided destination specifier")
    sys.exit(scenario.get("status", 70))
if kind == "no-runner":
    time.sleep(3600)
enable_started = time.time()
runner_up(enable_started, scenario.get("enable_banner"))
if kind == "up-silent":
    time.sleep(3600)
if kind == "lost-during-start":
    if scenario.get("test"):
        say("Test Case '-[KernariumAutomation.AutomationHost testServe]' started.")
    if scenario.get("unreachable"):
        open(os.path.join(root, "unreachable"), "w").close()
    connection_lost()
    time.sleep(scenario.get("lost_exit_after", 6))
    sys.exit(65)
if kind == "early-death":
    time.sleep(scenario.get("after", 0.3))
    os.kill(os.getpid(), signal.SIGKILL)
if kind == "approval":
    time.sleep(scenario.get("after", 0.3))
    approval_failure(scenario.get("signal", "timeout"))
    sys.exit(65)
for sub in ("inbox", "outbox"):
    os.makedirs(os.path.join(channel, sub), exist_ok=True)
for name in os.listdir(os.path.join(channel, "inbox")):
    os.remove(os.path.join(channel, "inbox", name))
while scenario.get("hold") and action() != "go":
    time.sleep(0.05)
say("Test Case '-[KernariumAutomation.AutomationHost testServe]' started.")
if "enable_duration" in scenario:
    enabled = datetime.datetime.fromtimestamp(enable_started + scenario["enable_duration"])
    say(f"    t = 0.00s Start Test at {enabled.isoformat(sep=' ', timespec='milliseconds')}")
started = time.time()
served = [0]
busy = None
reported = False
while True:
    now = action()
    if now == "launch-failed" and not reported:
        reported = True
        launch_failed()
    if now == "forged-diagnostic" and not reported:
        reported = True
        forged_diagnostic()
    if now == "die":
        sys.exit(1)
    if now == "lifetime":
        write_state(started, served[0], finished=True, deadline=time.time())
        sys.exit(0)
    if now == "relaunch":
        runner_up()
        time.sleep(3600)
    if now == "connection-lost":
        # xcodebuild starts the runner again by itself some time later, which
        # never initializes; only an end of xcodebuild before it prevents that.
        connection_lost()
        time.sleep(scenario.get("lost_relaunch_after", 6))
        runner_up()
        time.sleep(0.3)
        say("** TEST EXECUTE FAILED **")
        sys.exit(65)
    if now == "relaunch-initialized":
        relaunch_initialized()
        say("** TEST EXECUTE FAILED **")
        sys.exit(65)
    if now == "relaunch-restarting":
        relaunch_initialized(finish=False)
        time.sleep(3600)
    if now.startswith("relaunch-initialized-then-"):
        # One runner initialized; the next one, started again, asks the device.
        relaunch_initialized()
        time.sleep(scenario.get("relaunch_after", 0.3))
        runner_up()
        time.sleep(scenario.get("relaunch_after", 0.3))
        approval_failure(now[len("relaunch-initialized-then-"):])
        sys.exit(65)
    if now.startswith("relaunch-"):
        # The runner started again asks the device for its approval, or not.
        runner_up()
        if now == "relaunch-quiet":
            say("Test Suite 'Selected tests' passed at 2026-11-13 23:59:35.792.")
            time.sleep(scenario.get("quiet_exit_after", 0))
            sys.exit(65)
        time.sleep(scenario.get("relaunch_after", 0.3))
        approval_failure(now[len("relaunch-"):])
        sys.exit(65)
    if now == "silent":
        time.sleep(3600)
    if now == "busy" and busy is None:
        busy = time.time()
    if now == "mute":
        write_state(started, served[0], command=busy)
        time.sleep(0.1)
        continue
    if answer(served):
        write_state(started, served[0], finished=True)
        sys.exit(0)
    write_state(started, served[0], command=busy)
    time.sleep(0.1)
'''

HOST_HELPER = """#!@PYTHON@
import time

time.sleep(3600)
"""

# Runs with only the standard library until its pipe closes, so that a
# fixture costs a test one small interpreter. Argument 1 is this file's
# directory and argument 2 the fixture's root.
REAPER = r"""
import os
import sys

# The first process is the owner's child for as long as it takes to leave it:
# the owner waits for its exit, and the reaper is no process's child after it.
if os.fork():
    os._exit(0)
finished = False
while True:
    word = os.read(0, 1)
    if not word:
        break
    finished = finished or word == b"d"
if not finished:
    sys.path.insert(0, sys.argv[1])
    import automation_fakes
    automation_fakes.FakeDevice.of(sys.argv[2]).reap()
os._exit(0)
"""


CAFFEINATE = r"""#!@PYTHON@
import json
import os
import subprocess
import sys
import time

with open(os.path.join(os.environ["FAKE_ROOT"], "caffeinate.jsonl"), "a") as handle:
    handle.write(json.dumps({"pid": os.getpid(), "argv": sys.argv[1:],
                             "time": time.time()}) + "\n")
arguments = sys.argv[1:]
watched = int(arguments[arguments.index("-w") + 1]) if "-w" in arguments else None


def alive(pid):
    shown = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)],
                           stdout=subprocess.PIPE, text=True).stdout.strip()
    return bool(shown) and not shown.startswith("Z")


# The real tool holds until the process named by -w ends, however it ends.
while watched is not None and alive(watched):
    time.sleep(0.05)
"""

GOOD_SETTINGS = {
    "PreferredScreenCaptureFormat": "screenshots",
    "SystemAttachmentLifetime": "keepNever",
    "UserAttachmentLifetime": "keepNever",
}

GUARDED_TOOLS = ("xcrun", "devicectl", "xcodebuild", "caffeinate", "idevicecrashreport")


def populate_tool_guard(directory, original):
    violations = directory / "violations"
    for name in GUARDED_TOOLS:
        tool = directory / name
        tool.write_text(
            f"#!{sys.executable}\n"
            f"with open({str(violations)!r}, 'a') as log:\n"
            f"    print({name!r}, file=log)\n"
            "raise SystemExit(125)\n"
        )
        tool.chmod(0o755)
    for name in ("ps", "plutil"):
        system_tool = shutil.which(name, path=original)
        if system_tool is not None:
            (directory / name).symlink_to(system_tool)
    return violations


@contextmanager
def guard_device_tools():
    """Give fixture processes a PATH with no system device-tool fallback."""
    original = os.environ["PATH"]
    with tempfile.TemporaryDirectory(prefix="automation-tool-guard-") as scratch:
        guard = Path(scratch)
        violations = populate_tool_guard(guard, original)
        os.environ["PATH"] = str(guard)
        try:
            yield
        finally:
            os.environ["PATH"] = original
            if violations.exists():
                raise AssertionError("unmocked device tools: " + violations.read_text())


class FakeDevice:
    """The files, scripts and environment of one fake device."""

    def __init__(self, udid: str = "00000000-0000000000000000") -> None:
        self.udid = udid
        # Removal is explicit so a failed process check keeps the directory
        # intact even after the fixture itself is collected.
        self.root = Path(tempfile.mkdtemp(prefix="automation-fake-")).resolve()
        self._reaper: subprocess.Popen | None = None
        try:
            self._populate()
            self._start_reaper()
        except BaseException:
            self._finish_reaper()
            shutil.rmtree(self.root)
            raise

    @classmethod
    def of(cls, root: str | Path) -> FakeDevice:
        """The fixture at `root`, to end its processes; nothing is created."""
        device = object.__new__(cls)
        device.root = Path(root)
        device.bin = device.root / "bin"
        return device

    def _start_reaper(self) -> None:
        self._reaper = subprocess.Popen(
            [
                sys.executable,
                "-S",
                "-E",
                "-B",
                "-c",
                REAPER,
                str(Path(__file__).resolve().parent),
                str(self.root),
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )

    def _finish_reaper(self) -> None:
        """Tells the reaper that the fixture has nothing left to end, and waits
        for it to go."""
        reaper, self._reaper = self._reaper, None
        if reaper is None:
            return
        try:
            reaper.communicate(b"d", timeout=10)
        except subprocess.TimeoutExpired:
            pass

    def reap(self) -> None:
        """What the cleanup does about processes, for a fixture whose owner
        ended without it."""
        try:
            self.census_cleanup()
        except (OSError, subprocess.SubprocessError, AssertionError):
            self.end_known_processes()

    def _populate(self) -> None:
        self.bin = self.root / "bin"
        self.state_dir = self.root / "state"
        self.derived = self.root / "derived"
        self.reports = self.root / "reports"
        self.channel = self.root / "container/Documents/automation"
        self.bin.mkdir()
        self.violations = populate_tool_guard(self.bin, os.environ["PATH"])
        registry = self.root / "processes"
        registry.mkdir()
        for name, template in (
            ("xcrun", XCRUN),
            ("xcodebuild", XCODEBUILD),
            ("caffeinate", CAFFEINATE),
            ("host-helper", HOST_HELPER),
        ):
            path = self.bin / name
            if name != "xcrun":
                # The census can time out before the fake emits its usual log.
                header, _, body = template.partition("\n")
                template = (
                    header + "\nimport os\n"
                    f"with open(os.path.join({str(registry)!r}, str(os.getpid())), 'w') as pidfile:\n"
                    "    print(os.getpgrp(), file=pidfile)\n" + body
                )
            path.write_text(
                template.replace("@PYTHON@", sys.executable)
                .replace("@LOST_BLOCK@", repr(LOST_BLOCK))
                .replace("@LAUNCH_FAILED_BLOCK@", repr(LAUNCH_FAILED_BLOCK))
            )
            path.chmod(0o755)
        self.environment = dict(os.environ, FAKE_ROOT=str(self.root), PATH=str(self.bin))
        products = self.derived / "Build/Products"
        products.mkdir(parents=True)
        target = {"TestBundlePath": "__TESTHOST__/PlugIns/Host.xctest", **GOOD_SETTINGS}
        with open(products / "KernariumAutomation_fake.xctestrun", "wb") as handle:
            plistlib.dump(
                {
                    "__xctestrun_metadata__": {"FormatVersion": 2},
                    "TestConfigurations": [{"Name": "Test", "TestTargets": [target]}],
                },
                handle,
            )
        self.scenarios([{"kind": "serve"}])

    def scenarios(self, queue: list[dict]) -> None:
        (self.root / "scenarios.json").write_text(json.dumps(queue))

    def unreachable(self, flag: bool) -> None:
        path = self.root / "unreachable"
        if flag:
            path.write_text("")
        elif path.exists():
            path.unlink()

    def control(self, nonce: str, action: str) -> None:
        """Tells the fake host that has `nonce` to `go` (leave its hold) or to
        `die`, `lifetime`, `relaunch`, `silent`, `busy` or `mute`."""
        directory = self.root / "control"
        directory.mkdir(exist_ok=True)
        (directory / nonce).write_text(action)

    def silent_for(self) -> float:
        """How long ago the host last beat; infinite before its first beat."""
        state = self.heartbeat()
        return time.time() - state["time"] if state else float("inf")

    def invocations(self) -> list[dict]:
        path = self.root / "invocations.jsonl"
        if not path.exists():
            return []
        return [json.loads(line) for line in path.read_text().splitlines() if line]

    def caffeinated(self) -> list[dict]:
        """The `caffeinate` processes the script started, in order."""
        path = self.root / "caffeinate.jsonl"
        if not path.exists():
            return []
        return [json.loads(line) for line in path.read_text().splitlines() if line]

    def heartbeat(self) -> dict | None:
        try:
            return json.loads((self.channel / "state.json").read_text())
        except (OSError, ValueError):
            return None

    def serving(self, nonce: str | None = None) -> bool:
        """Whether the host the heartbeat names runs and has not finished:
        its process is alive, which no wall-clock threshold says."""
        state = self.heartbeat()
        return bool(
            state
            and not state.get("finished")
            and self.alive(state["pid"])
            and (nonce is None or state["nonce"] == nonce)
        )

    def wait(self, condition, seconds: float, what: str):
        """The condition's value once it holds; fails after `seconds`."""
        deadline = time.monotonic() + seconds
        while True:
            value = condition()
            if value:
                return value
            if time.monotonic() > deadline:
                raise AssertionError(f"not within {seconds} s: {what}")
            time.sleep(0.05)

    def alive(self, pid: int) -> bool:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            return True
        shown = subprocess.run(
            [PS, "-o", "stat=", "-p", str(pid)], stdout=subprocess.PIPE, text=True
        ).stdout.strip()
        return bool(shown) and not shown.startswith("Z")

    def owns(self, command: str) -> bool:
        """Whether a command line is one of this fixture's own: a fake tool, or
        the script working in the fixture's state directory. The root is made
        for this fixture alone, so no other process carries it."""
        return command.startswith(f"{sys.executable} {self.bin}/") or (
            "ipad-automation.py " in command and f" --state-dir {self.root}/" in command
        )

    def is_a_live_process_of_the_fixture(self, pid: int) -> bool:
        """Whether `pid` now is a process the fixture started. A pid in a record
        outlives its process, and the system gives it to another one (a gate
        runs many tests): the live process must carry the fixture's root and
        have started after the root was made. What cannot be shown is no."""
        try:
            shown = subprocess.run(
                [PS, "-ww", "-o", "lstart=", "-o", "command=", "-p", str(pid)],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                errors="replace",
                env=dict(os.environ, LC_ALL="C"),
                check=True,
                timeout=10,
            ).stdout.rstrip("\n")
            started = time.mktime(time.strptime(shown[:24], "%a %b %d %H:%M:%S %Y"))
            made = self.root.stat().st_birthtime
        except (AttributeError, OSError, ValueError, subprocess.SubprocessError):
            return False
        return self.owns(shown[25:].strip()) and started >= made - 2

    def live_processes(self, groups: set[int], known: dict[int, str]) -> dict[int, str]:
        # Look at argv as well as the groups it identifies. A host can be
        # starting up (before it records an invocation), or already orphaned.
        rows = subprocess.run(
            [PS, "-axww", "-o", "pid=,ppid=,pgid=,stat=,command="],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            errors="replace",
            check=True,
            timeout=5,
        ).stdout.splitlines()
        processes = {}
        owned = set()
        for row in rows:
            fields = row.split(None, 4)
            if len(fields) != 5 or not all(value.isdecimal() for value in fields[:3]):
                continue
            pid, parent, group, state, command = fields
            if state.startswith("Z"):
                continue
            pid, parent, group = int(pid), int(parent), int(group)
            processes[pid] = (parent, group, command)
            if self.owns(command):
                owned.add(pid)
                if pid == group:
                    # The group can outlive its identified leader.
                    groups.add(group)
        # Keep waiting for signalled children even if they were reparented.
        return {
            pid: command
            for pid, (parent, group, command) in processes.items()
            if (pid in owned or group in groups or parent in owned or known.get(pid) == command)
        }

    def end_known_processes(self):
        """End registered fixture processes even if the full census failed."""
        known = {}
        for path in (self.root / "processes").glob("*"):
            try:
                known[int(path.name)] = int(path.read_text())
            except (OSError, ValueError):
                continue
        try:
            invocations = self.invocations()
        except (OSError, ValueError):
            invocations = []
        for invocation in invocations:
            group = invocation.get("ppid")
            for pid in (group, invocation.get("pid"), invocation.get("child")):
                if isinstance(pid, int):
                    known[pid] = group
        for path in self.root.rglob("supervisor-*.json"):
            try:
                record = json.loads(path.read_text())
                pid = record.get("pid")
                nonce = record.get("nonce")
            except (OSError, ValueError, AttributeError):
                continue
            if isinstance(pid, int) and path.name == f"supervisor-{nonce}.json":
                known[pid] = pid
        # A watch the script detached leads a session of its own, and its lock
        # file names it.
        for path in self.root.rglob("watch.lock"):
            try:
                pid = json.loads(path.read_text().splitlines()[0]).get("pid")
            except (OSError, ValueError, IndexError, AttributeError):
                continue
            if isinstance(pid, int):
                known[pid] = pid
        for pid, group in known.items():
            if pid <= 1 or pid == os.getpid():
                continue
            try:
                if os.getpgid(pid) == group and self.is_a_live_process_of_the_fixture(pid):
                    os.kill(pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass

    def cleanup(self) -> None:
        try:
            self.census_cleanup()
        except (OSError, subprocess.SubprocessError, AssertionError):
            self.end_known_processes()
            raise
        self._finish_reaper()
        if self.root.exists():
            violations = self.violations.read_text() if self.violations.exists() else ""
            shutil.rmtree(self.root)
            if violations:
                raise AssertionError("unmocked device tools: " + violations)

    def census_cleanup(self):
        groups: set[int] = set()
        signalled: dict[int, str] = {}
        deadline = time.monotonic() + 5
        running = self.live_processes(groups, signalled)
        while running and time.monotonic() < deadline:
            for pid in running.keys() - signalled.keys():
                try:
                    os.kill(pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    # On macOS a process that just exited can refuse a signal
                    # until it is reaped. The next listing decides if it ended.
                    pass
                signalled[pid] = running[pid]
            time.sleep(0.05)
            running = self.live_processes(groups, signalled)
        if running:
            remaining = ", ".join(f"{pid} ({command})" for pid, command in running.items())
            raise AssertionError(f"fake device cleanup found live processes: {remaining}")
