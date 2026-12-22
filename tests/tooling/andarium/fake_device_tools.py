#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stand-ins for xcrun devicectl, iproxy, adb and codesign.

The tooling tests put one executable wrapper per tool on PATH; each runs
``fake_device_tools.py TOOL ARGUMENTS...``. All state lives in the directory
named by ``FAKE_STATE``: ``documents/`` is the application's container (the
runner must leave it as it is), ``commands.jsonl`` records every invocation,
and ``poweroff`` is written by the guest's power-off command and ends the fake
console. ``crash-logs.txt`` lists, one relative path per line, the diagnostic reports
the device holds (synthetic names: the tests invent them; a file's content is
its path), ``listing.json`` replaces the listing devicectl prints, and the
fake ``idevicecrashreport -u UDID DIRECTORY`` empties the store into its
directory (``FAKE_REPORT_MOVE`` ``keep``: nothing, ``lose``: empties it and
writes nothing, as a mover that ignores a failed write would). ``FAKE_UDID``
is the hardware UDID ``info details`` reports (``none``: no UDID, ``fail``: an
error) and ``FAKE_TRANSPORT`` its transport (``wired``, the default;
``localNetwork``; ``none``: the answer names none). ``FAKE_TRANSPORT_AFTER_COPY``
is the transport from the first recorded ``device copy from`` on, and
``FAKE_DETAILS_AFTER_COPY=fail`` makes ``info details`` fail from then on
(``answer-then-fail``: it prints its answer and exits 1), and
``FAKE_TRANSPORT_LAYOUT=properties`` reports it as devicectl's
``properties.connection`` only, with no deprecated ``connectionProperties``.
``FAKE_REPORT_LIST`` (``fail``, ``garbage``) and ``FAKE_REPORT_COPY``
(``fail``, ``short``, ``rename``) break the listing and the copy, and a failure
prints an invented report name on stderr. Other ``FAKE_*`` variables choose a
failure: ADB (``never-ready``), CONSOLE (``silent`` after power off), AUTH
(``missing`` line), AOT (``other-release``: the component is not entered;
``silent``: no line about it), FOCUS (``alert`` or ``stuck``), GUEST (``dies``)
and LOCKED. ``FAKE_START_DELAY`` holds the console's start line back that many
seconds (``FAKE_START_LINE`` ``missing``: it never comes), and
``FAKE_CODESIGN_SECONDS`` makes the signature check that slow.
A fake that waits (the console, the tunnel) ends when the process that started
it is gone, so a test killed without cleanup leaves none of them running.
``FAKE_LAUNCH_STATES`` lists the launch state of each ``am start -W``
in order (COLD when the list ends or names none): HOT prints no
``Displayed`` line, as a launch that resumes a running activity does on the
guest, NONE prints no ``LaunchState`` line, and NOMARK reports COLD but logs
no ``Displayed`` line. ``FAKE_START_AFTER=TOOL:OTHER``
holds TOOL (``launch`` or ``iproxy``) back until OTHER has recorded itself,
which fixes the order two concurrently started processes appear in
``commands.jsonl``; without it that order is the scheduler's. Nothing here
touches a device.
"""

from __future__ import annotations

import json
import os
import pathlib
import sys
import time

STATE = pathlib.Path(os.environ["FAKE_STATE"])
PARENT = os.getppid()
START_AFTER_SECONDS = 20
CHILD = "DEVICECTL_CHILD_"
LOGCAT = (
    "100.100 I ActivityTaskManager: START u0 {{cmp={component}}}\n"
    "100.900 I ActivityTaskManager: Displayed {displayed}\n"
    "300.000 I Test: SCENARIO DONE score=42\n"
)


def record(tool: str, arguments: list[str], **extra: object) -> None:
    entry = {"tool": tool, "args": arguments, **extra}
    with (STATE / "commands.jsonl").open("a") as log:
        log.write(json.dumps(entry) + "\n")


def recorded() -> list[str]:
    log = STATE / "commands.jsonl"
    tools = []
    for line in log.read_text().splitlines() if log.exists() else []:
        try:
            tools.append(json.loads(line)["tool"])
        except ValueError:
            pass
    return tools


def recorded_commands(tool: str, prefix: list[str]) -> list[dict]:
    """The recorded commands of ``tool`` whose arguments start with ``prefix``."""
    log = STATE / "commands.jsonl"
    found = []
    for line in log.read_text().splitlines() if log.exists() else []:
        try:
            entry = json.loads(line)
        except ValueError:
            continue
        if entry["tool"] == tool and entry["args"][: len(prefix)] == prefix:
            found.append(entry)
    return found


def orphaned() -> bool:
    """Whether the process that started this fake is gone: a test the system
    ended runs no cleanup, so the console and the tunnel it started would wait
    for ever. A parent that was gone before the fake read its pid left it the
    child of init (pid 1), which no test is."""
    return PARENT == 1 or os.getppid() != PARENT


def start_after(tool: str, arguments: list[str]) -> None:
    """Honor FAKE_START_AFTER; give up after START_AFTER_SECONDS."""
    launching = tool == "xcrun" and arguments[1:4] == ["device", "process", "launch"]
    held, _, other = os.environ.get("FAKE_START_AFTER", "").partition(":")
    if held != ("launch" if launching else tool):
        return
    deadline = time.monotonic() + START_AFTER_SECONDS
    while other not in recorded() and time.monotonic() < deadline:
        time.sleep(0.01)


def devicectl(arguments: list[str]) -> int:
    kind = arguments[:3]
    if kind == ["device", "info", "lockState"]:
        locked = os.environ.get("FAKE_LOCKED") == "1"
        print(f"passcodeRequired: {'true' if locked else 'false'}")
    elif kind == ["device", "install", "app"]:
        pass
    elif kind == ["device", "info", "files"]:
        return info_files(arguments)
    elif kind == ["device", "info", "details"]:
        return info_details(arguments)
    elif kind == ["device", "copy", "from"]:
        return copy_from(arguments)
    elif kind == ["device", "process", "launch"]:
        return launch(arguments)
    else:
        print(f"unexpected devicectl: {arguments}", file=sys.stderr)
        return 99
    return 0


def option(arguments: list[str], name: str) -> str:
    return arguments[arguments.index(name) + 1]


def crash_logs() -> list[str]:
    path = STATE / "crash-logs.txt"
    return path.read_text().split() if path.exists() else []


def leak(message: str) -> None:
    """A tool's stderr that names a report, as a real one might."""
    print(f"ERROR: {message} (Leaky-2026-01-01-000000.ips)", file=sys.stderr)


def emit_json(arguments: list[str], text: str) -> None:
    target = option(arguments, "--json-output")
    if target == "-":
        print(text)
    else:
        pathlib.Path(target).write_text(text)


def info_files(arguments: list[str]) -> int:
    """The diagnostic-report listing; any other domain is not modelled."""
    if option(arguments, "--domain-type") != "systemCrashLogs":
        print(f"unexpected devicectl: {arguments}", file=sys.stderr)
        return 99
    mode = os.environ.get("FAKE_REPORT_LIST")
    if mode == "fail":
        leak("the device is not available")
        return 1
    if mode == "garbage":
        emit_json(arguments, "this is not json")
        return 0
    override = STATE / "listing.json"
    if override.exists():
        emit_json(arguments, override.read_text())
        return 0
    files = [
        {
            "relativePath": name,
            "resources": {"isDirectory": False, "isSymbolicLink": False},
            "metadata": {"size": len(name.encode())},
        }
        for name in crash_logs()
    ]
    emit_json(arguments, json.dumps({"result": {"files": files}}))
    return 0


def info_details(arguments: list[str]) -> int:
    udid = os.environ.get("FAKE_UDID", "0000AAAA-0123456789ABCDEF")
    if udid == "fail":
        print("ERROR: no such device", file=sys.stderr)
        return 1
    hardware = {} if udid == "none" else {"udid": udid}
    transport = os.environ.get("FAKE_TRANSPORT", "wired")
    later = os.environ.get("FAKE_TRANSPORT_AFTER_COPY")
    if later and recorded_commands("devicectl", ["device", "copy", "from"]):
        transport = later
    broken = (
        os.environ.get("FAKE_DETAILS_AFTER_COPY")
        if recorded_commands("devicectl", ["device", "copy", "from"])
        else None
    )
    if broken == "fail":
        print("ERROR: the device is not answering", file=sys.stderr)
        return 1
    result = {
        "identifier": "00000000-0000-0000-0000-000000000000",
        "properties": {"hardware": hardware},
        "deviceProperties": {"name": os.environ.get("FAKE_DEVICE_NAME", "Fake iOS device")},
    }
    if transport != "none" and os.environ.get("FAKE_TRANSPORT_LAYOUT") == "properties":
        result["properties"]["connection"] = {"transportType": transport}
    elif transport != "none":
        result["connectionProperties"] = {"transportType": transport}
    emit_json(arguments, json.dumps({"result": result}))
    return 1 if broken == "answer-then-fail" else 0


def copy_from(arguments: list[str]) -> int:
    """One report into the destination path, which is a file."""
    source, target = option(arguments, "--source"), option(arguments, "--destination")
    mode = os.environ.get("FAKE_REPORT_COPY")
    if mode == "fail":
        leak("copy refused")
        return 1
    if source not in crash_logs():
        print("ERROR: no such file node", file=sys.stderr)
        return 1
    content = source.encode()
    if mode == "short":
        content = content[:-1]
    if mode == "rename":
        target += ".renamed"
    if mode == "link":
        os.symlink("missing", target)
        return 0
    pathlib.Path(target).write_bytes(content)
    return 0


def idevicecrashreport(arguments: list[str]) -> int:
    """``-u UDID DIRECTORY``: empty the store into DIRECTORY."""
    record("idevicecrashreport", arguments)
    mode = os.environ.get("FAKE_REPORT_MOVE")
    if mode == "keep":
        return 0
    directory = pathlib.Path(arguments[-1])
    directory.mkdir(parents=True, exist_ok=True)
    for name in crash_logs():
        if mode != "lose":
            (directory / pathlib.PurePosixPath(name).name).write_text(name)
    (STATE / "crash-logs.txt").write_text("")
    return 0


def launch(arguments: list[str]) -> int:
    import signal  # only a launch handles signals; every other call is a process of its own

    environment = {
        name[len(CHILD) :]: value for name, value in os.environ.items() if name.startswith(CHILD)
    }
    signal.signal(signal.SIGINT, lambda *_: terminate())
    signal.signal(signal.SIGTERM, lambda *_: terminate())
    if diagnostic := os.environ.get("FAKE_DEVICE_DIAGNOSTIC"):
        print(diagnostic, flush=True)
    record("launch", arguments, environment=environment)
    if refusal := os.environ.get("FAKE_GUEST_REFUSAL"):
        print(refusal, flush=True)
        while not orphaned():
            time.sleep(0.1)
        return 130
    # An application that is slow to start, or that never says it started.
    time.sleep(float(os.environ.get("FAKE_START_DELAY", "0")))
    if os.environ.get("FAKE_START_LINE") != "missing":
        # Recorded before it is printed: whoever has read the line acted after it.
        record("start-line", [])
        print("Andarium thermal state: phase=start state=nominal uptime=2.0", flush=True)
    if os.environ.get("FAKE_AUTH") != "missing":
        print("Kernarium: ADB authorization is off for this launch", flush=True)
    aot = os.environ.get("FAKE_AOT")
    # A device console ends its lines with a carriage return and a line feed.
    ending = "\r\n" if os.environ.get("FAKE_CONSOLE_EOL") == "crlf" else "\n"

    def say(line: str) -> None:
        sys.stdout.write(line + ending)
        sys.stdout.flush()

    if aot != "silent":
        # The emulator's line about the component at its start: a launch that
        # asks for none states no release; FAKE_AOT=other-release is a blob the
        # booted release does not fit; FAKE_AOT=restart-refused enters it at the
        # start and has the guest restarted, with another start's line, once
        # the workload has run.
        if environment.get("ANDARIUM_AOT") == "0":
            say("Darwin AOT: not entered: the launch states no release")
        elif aot == "other-release":
            say(
                "Darwin AOT: not entered: manifest digest differs "
                "(blob 0123456789ab, booted ba9876543210)"
            )
        else:
            say(
                "Darwin AOT: entered release 20261121-los24-r29 "
                "(blob 391176192 bytes, 60 libraries)"
            )
    if os.environ.get("FAKE_GUEST_LINE"):
        # The guest's own console is relayed into the same stream: a line that
        # carries the emulator's words behind the kernel's timestamp is the guest's.
        say(
            "[   12.345678][    T1] init: Darwin AOT: entered release 20261121-los24-r29 "
            "(blob 391176192 bytes, 60 libraries)"
        )
    focus = os.environ.get("FAKE_FOCUS")
    if focus:
        print("Andarium: application inactive", flush=True)
    if focus == "alert":
        time.sleep(1.5)
        print("Andarium: application active", flush=True)
    if os.environ.get("FAKE_GUEST") == "dies":
        print("Andarium: runtime returned 1", flush=True)
        return 0
    restarted = False
    rewrite = None
    while not (STATE / "poweroff").exists():
        if orphaned():
            return 130
        if not restarted and (STATE / "workload-ran").exists():
            restarted = True
            rewrite = after_the_work(aot, say, ending)
        time.sleep(0.02)
    if rewrite is not None:
        # The run is reading the console while it waits for the runtime's end:
        # another process then writes ordinary text, of the same length, over
        # what it has read.
        time.sleep(1.0)
        path, begin, end = rewrite
        with open(path, "r+b") as handle:
            handle.seek(begin)
            handle.write(b"#" * (end - begin - 1) + b"\n")
    if os.environ.get("FAKE_CONSOLE") == "silent":
        while not orphaned():
            time.sleep(0.1)
        return 130
    print("Andarium thermal state: phase=finish state=fair uptime=99.0", flush=True)
    print("Andarium: runtime returned 0", flush=True)
    return 0


RESTART_MARKER = "guest restarting (command 'shell', restart 1)"
ENTERED_LINE = "Darwin AOT: entered release 20261121-los24-r29 (blob 391176192 bytes, 60 libraries)"
BANNER_LINE = "[    9.000000][    T0] Linux version 6.18.1 (kernarium@host) #1 SMP"
HELD_LINE = (
    "Kernarium: the restarted guest waits until the application releases its GPU "
    "requests or resumes the guest"
)
RELEASED_LINE = "Kernarium: the restarted guest may boot"
ANSWERED_LINE = "Kernarium: restart 1: the new guest's console answers"


def after_the_work(aot: str | None, say, ending: str):
    """What the console shows once the measured work has run (FAKE_AOT):
    ``restart-refused`` another start's line that refuses the blob;
    ``restart-nothing`` the launcher's restart marker and nothing after it;
    ``restart-half`` the marker and half a line; ``restart-entered`` the marker and
    a line that enters it; ``restart-held`` the marker and the runtime's line that the
    restarted guest waits (a restart the run ended while it was held),
    ``restart-released`` and then that it may boot, ``restart-answered`` the marker and
    that the new guest's console answers, with ``-half`` half a word of the line;
    ``second-boot`` a kernel banner and no line, ``second-boot-entered`` a line and a
    banner. FAKE_CONSOLE_MEDDLE then does what another process
    may to the runner's held console file: ``truncate`` cuts out
    what was written just now, ``replace`` rotates the file away and leaves one
    that holds what it held before, ``append`` writes a refusal to it, and ``rewrite``
    (returned to the caller, which does it once the run has been reading) writes
    ordinary text of the same length over what was written just now."""
    meddle = os.environ.get("FAKE_CONSOLE_MEDDLE")
    if meddle:
        (path,) = pathlib.Path(os.environ["FAKE_ARTIFACT_ROOT"]).glob("*/console.log")
        snapshot = path.read_bytes()
    lines = {
        "restart-refused": ["Darwin AOT: not entered: the launch states no release"],
        "restart-nothing": [RESTART_MARKER],
        "restart-entered": [RESTART_MARKER, ENTERED_LINE],
        "restart-held": [RESTART_MARKER, HELD_LINE],
        "restart-released": [RESTART_MARKER, HELD_LINE, RELEASED_LINE],
        "restart-answered": [RESTART_MARKER, HELD_LINE, RELEASED_LINE, ANSWERED_LINE],
        "restart-answered-half": [RESTART_MARKER, HELD_LINE, RELEASED_LINE, ANSWERED_LINE],
        "second-boot": [BANNER_LINE],
        "second-boot-entered": [ENTERED_LINE, BANNER_LINE],
        "restart-half": [RESTART_MARKER],
    }.get(aot or "", [])
    for line in lines:
        say(line)
    if aot in ("restart-half", "restart-answered-half"):
        sys.stdout.write("Darwin AOT: entered rel" if aot == "restart-half" else "Darwin AO")
        sys.stdout.flush()
    if not meddle:
        return None
    # The runner now filters stdout through a pipe. Wait for the bytes the
    # fake just emitted to reach the held file before changing that file.
    before = len(snapshot)
    end = before + sum(len((line + ending).encode()) for line in lines)
    deadline = time.monotonic() + 5
    while path.stat().st_size < end:
        if time.monotonic() >= deadline:
            raise RuntimeError("the fake console did not reach the held file")
        time.sleep(0.01)
    if meddle == "truncate":
        os.truncate(path, before)
    elif meddle == "replace":
        path.rename(path.with_suffix(".log.rotated"))
        path.write_bytes(snapshot)
    elif meddle == "append":
        # Longer than what this tool writes after it, so that it is not written over.
        with open(path, "ab") as handle:
            handle.write(("Darwin AOT: not entered: " + "x" * 400 + "\n").encode())
    elif meddle == "rewrite" and lines:
        return path, before, end
    return None


def terminate() -> None:
    (STATE / "terminated").write_text("")
    raise SystemExit(130)


def iproxy(arguments: list[str]) -> int:
    import socket  # only the tunnel listens; every other call is a process of its own

    record("iproxy", arguments)
    if os.environ.get("FAKE_IPROXY") == "fail":
        print(os.environ.get("FAKE_DEVICE_DIAGNOSTIC", "no device found"), file=sys.stderr)
        return 1
    port = int(arguments[-1].split(":")[0])
    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", port))
        listener.listen(4)
        while not orphaned():
            time.sleep(0.1)
    return 130


def adb(arguments: list[str]) -> int:
    record("adb", arguments, server=os.environ.get("ANDROID_ADB_SERVER_PORT"))
    if arguments[:1] == ["-s"]:
        arguments = arguments[2:]
    never = os.environ.get("FAKE_ADB") == "never-ready"
    command = arguments[0]
    diagnostic = os.environ.get("FAKE_DEVICE_DIAGNOSTIC")
    if diagnostic and command == "logcat" and ("-d" in arguments or "-g" in arguments):
        print(diagnostic)
    if command == "connect":
        print(f"{'failed to connect' if never else 'connected'} to {arguments[1]}")
    elif command == "get-state":
        if never:
            print("error: device offline", file=sys.stderr)
            return 1
        print("device")
    elif command == "push":
        source = pathlib.Path(arguments[1])
        if os.environ.get("FAKE_ADB_PUSH") == "fail":
            print("adb: error: failed to copy " + source.name, file=sys.stderr)
            return 1
        (STATE / "pushed").mkdir(exist_ok=True)
        (STATE / "pushed" / pathlib.PurePosixPath(arguments[2]).name).write_bytes(
            source.read_bytes()
        )
    elif command == "logcat":
        launched = STATE / "launched"
        launches = launched.read_text().splitlines() if launched.exists() else []
        cleared = STATE / "logcat-cleared"
        if "-c" in arguments:
            # The log starts again after the launches so far.
            cleared.write_text(str(len(launches)))
        elif "-d" in arguments:
            skip = int(cleared.read_text()) if cleared.exists() else 0
            for launch in launches[skip:]:
                component, state = launch.split()
                package = component.split("/", 1)[0]
                text = LOGCAT.format(component=component, displayed=f"{package}/.Main")
                if state in ("HOT", "NOMARK"):
                    # A resumed activity is started but never "displayed".
                    text = "".join(
                        line for line in text.splitlines(True) if "Displayed" not in line
                    )
                sys.stdout.write(text)
        elif "-g" in arguments:
            for buffer in ("main", "system", "crash"):
                print(
                    f"{buffer}: ring buffer is 256 KiB (254 KiB consumed), "
                    "max entry 5120 B, max payload 4068 B"
                )
    elif command == "shell":
        return shell(arguments[1])
    return 0


def fresh_guest() -> bool:
    """FAKE_FRESH_GUEST: an erased guest, in Setup Wizard until provisioned."""
    return os.environ.get("FAKE_FRESH_GUEST") == "1"


def wizard_disabled() -> bool:
    # FAKE_PROVISION=ignored: a guest that takes no change from the helper.
    return (STATE / "wizard-disabled").exists() and os.environ.get("FAKE_PROVISION") != "ignored"


def wizard_running() -> bool:
    """The wizard's process lives on a fresh guest until something force-stops it."""
    return fresh_guest() and not (STATE / "wizard-stopped").exists()


STATUS_BAR = """\
    mDisabled1={disabled}
  mDisableRecords.size=2
{wizard}    [0] userId=0 what1=0x00000000 what2=0x00000000 pkg=com.android.systemui token=android.os.BinderProxy@d59b6af
"""
WIZARD_BAR_RECORD = (
    "    [1] userId=0 what1=0x03A50000 what2=0x00000000 "
    "pkg=org.lineageos.setupwizard token=android.os.BinderProxy@2065e8e\n"
)


def settings(words: list[str]) -> None:
    """`settings get|put <namespace> <name> [value]`, 0 until put on a fresh guest."""
    key = STATE / ("setting-" + "-".join(words[2:4]))
    if words[1] == "put":
        if os.environ.get("FAKE_PROVISION") != "ignored":
            key.write_text(words[4])
    elif key.exists():
        print(key.read_text())
    else:
        print("0" if fresh_guest() else "1")


def shell(text: str) -> int:
    diagnostic = os.environ.get("FAKE_DEVICE_DIAGNOSTIC")
    if text == "getprop sys.boot_completed":
        polls = STATE / "boot-polls"
        count = int(polls.read_text()) + 1 if polls.exists() else 1
        polls.write_text(str(count))
        print("1" if count > 2 else "0")
    elif text == "echo ready":
        print("ready")
    elif text == "pidof adbd":
        print("500")
    elif text.startswith("settings "):
        settings(text.split())
    elif text.startswith("pm disable-user --user 0 "):
        (STATE / "wizard-disabled").write_text(text)
    elif text == "am force-stop org.lineageos.setupwizard":
        # The wizard's process holds a status bar disable record until it dies.
        (STATE / "wizard-stopped").write_text(text)
    elif text == "am get-started-user-state 0":
        # Provisioning starts on a guest whose user 0 is unlocked; the wizard
        # of a fresh one is HOME and holds its status bar record until stopped.
        print("RUNNING_UNLOCKED")
    elif text == "pidof org.lineageos.setupwizard":
        if wizard_running():
            print("1445")
    elif text == "dumpsys statusbar":
        print(
            STATUS_BAR.format(
                disabled="0x3a50000" if wizard_running() else "0x0",
                wizard=WIZARD_BAR_RECORD if wizard_running() else "",
            )
        )
    elif text.startswith("cmd package resolve-activity --brief"):
        print("priority=0 preferredOrder=0 match=0x108000 specificIndex=-1")
        print(
            "org.lineageos.setupwizard/.SetupWizardActivity"
            if fresh_guest() and not wizard_disabled()
            else "com.android.launcher3/.uioverrides.QuickstepLauncher"
        )
    elif text in ("reboot -p", "svc power shutdown"):
        (STATE / "poweroff").write_text(text)
    elif text.startswith("sh /data/local/tmp/"):
        (STATE / "workload-ran").write_text(text)
        time.sleep(0.5)
        print("workload ran")
        if diagnostic:
            print(diagnostic, file=sys.stderr)
        print(f"ANDARIUM_SCRIPT_EXIT:{os.environ.get('FAKE_SCRIPT_EXIT', 0)}")
    elif text.startswith(("am start -W -n ", "am start -S -W -n ")):
        component = text.split()[-1]
        launched = STATE / "launched"
        index = len(launched.read_text().splitlines()) if launched.exists() else 0
        states = os.environ.get("FAKE_LAUNCH_STATES", "").split(",")
        state = states[index] if index < len(states) and states[index] else "COLD"
        with launched.open("a") as record_file:
            record_file.write(f"{component} {state}\n")
        if " -S " in text:
            print(f"Stopping: {component.split('/', 1)[0]}")
        print("Status: ok")
        if diagnostic:
            print(diagnostic)
        if state != "NONE":
            print(f"LaunchState: {'COLD' if state == 'NOMARK' else state}")
        print("TotalTime: 321")
    elif text == "date +%s.%N":
        print("200.000")
    return 0


def main() -> int:
    tool, arguments = sys.argv[1], sys.argv[2:]
    start_after(tool, arguments)
    if tool == "xcrun":
        assert arguments[0] == "devicectl", arguments
        record("devicectl", arguments[1:])
        return devicectl(arguments[1:])
    if tool == "codesign":
        record("codesign", arguments)
        time.sleep(float(os.environ.get("FAKE_CODESIGN_SECONDS", "0")))
        return 0
    return {"iproxy": iproxy, "adb": adb, "idevicecrashreport": idevicecrashreport}[tool](arguments)


if __name__ == "__main__":
    sys.exit(main())
