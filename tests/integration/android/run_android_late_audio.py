#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A sound device that answers late costs Android none of its sound.

The runner boots the release on a fresh data disk with the macOS launcher (tools/boot_android.py), the null
audio output and the audio hold library (audio_hold.cpp), which stops the thread that serves the Virtio sound
device. With every output of AudioFlinger in standby it stops that thread for HOLD_MILLISECONDS and has the
image's music player open a silent track (media_bridge_tones.py), so that the guest asks the device to set a
stream up while nothing answers: the answer comes later than the driver's own second, as from a host that is
slow to make its first output. It expects

- the guest's command line to state virtio_snd.msg_timeout_ms once;
- AudioFlinger to say that a write waited for the device, so that the hold covered the set-up;
- no control message timeout of the driver, which after such a wait shows that it took the value, and no
  audio HAL stream in ERROR;
- the output to play at the rate of audio. A stream left in ERROR takes each write at once, several times as
  fast.

usage: run_android_late_audio.py --emulator uml-darwin-android17 --release DIR
    --audio-hold-library uml_audio_hold.dylib
"""

from __future__ import annotations

# Standalone runners must not leave source-adjacent bytecode caches.
__import__("sys").dont_write_bytecode = True

import argparse
import contextlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[0] / "support"))

import media_bridge_tones as tones  # noqa: E402
import run_android_boot_home as boot_home  # noqa: E402
import slot_ports  # noqa: E402

boot_android = boot_home.boot_android
Failure = boot_home.Failure
Report = boot_home.Report

DEFAULT_ADB_PORT = 5593
SETTLE_SECONDS = 30
#: The launcher's value (darwin/device/audio/message_timeout.hpp).
TIMEOUT_MILLISECONDS = 10000
#: Long enough for the player to start and open its stream while the device's thread is stopped, and shorter
#: than the launcher's value.
HOLD_MILLISECONDS = 8000
#: A stream left in ERROR reads the track several times as fast, and it must still be playing when the rate is read.
TRACK_SECONDS = 300
#: The least the set-up must have waited for the run to show anything: the driver's own limit.
COVERED_MILLISECONDS = 1000
STANDBY_SECONDS = 60
RATE_SECONDS = 8
#: The fastest output must be in this range. An output that starts or stops inside the window reads low.
RATE_RANGE = (0.8, 1.2)
PLAYER = "org.lineageos.twelve"
MUSIC_DIRECTORY = "/sdcard/Music"
SAMPLE_RATE = 48000

DRIVER_TIMEOUT = re.compile(r"virtio_snd .*control message .*timeout")
BLOCKED_WRITE = re.compile(r"write blocked for (\d+) msecs")
OUTPUT_THREAD = re.compile(
    r"^Output thread \S+ name ([^\s,]+),.*?(?=^\S*Output thread|^\S*Input thread|\Z)", re.M | re.S
)


def outputs(dump: str) -> dict[str, dict[str, str]]:
    """Each output thread of `dumpsys media.audio_flinger`: its standby state, write count and HAL period."""
    found = {}
    for thread in OUTPUT_THREAD.finditer(dump):

        def field(name: str, block: str = thread.group(0)) -> str:
            match = re.search(rf"^\s*{name}: (\S+)", block, re.M)
            return match[1] if match else ""

        found[thread[1]] = {
            "standby": field("Standby"),
            "writes": field("Total writes"),
            "period": field("HAL frame count"),
        }
    return found


def rates(
    before: dict[str, dict[str, str]], after: dict[str, dict[str, str]], seconds: float
) -> dict[str, float]:
    """The speed of each output that wrote between two looks, as a multiple of real time."""
    found = {}
    for name, now in after.items():
        then = before.get(name)
        if then is None or not all((then["writes"], now["writes"], now["period"])):
            continue
        written = int(now["writes"]) - int(then["writes"])
        if written > 0:
            found[name] = written * int(now["period"]) / SAMPLE_RATE / seconds
    return found


def look(guest) -> tuple[float, dict[str, dict[str, str]]]:
    text = guest.shell("cat /proc/uptime; dumpsys media.audio_flinger", timeout=60)
    return float(text.split()[0]), outputs(text)


def wait_for(what: str, seconds: float, check) -> None:
    deadline = time.monotonic() + seconds
    while not check():
        if time.monotonic() > deadline:
            raise Failure(f"{what}: not in {seconds:.0f} s")
        time.sleep(0.5)


def all_in_standby(guest) -> bool:
    found = look(guest)[1]
    return bool(found) and all(output["standby"] == "yes" for output in found.values())


def command_line(guest) -> str:
    words = guest.shell("cat /proc/cmdline").split()
    stated = [word for word in words if word.startswith("virtio_snd.msg_timeout_ms=")]
    if stated != [f"virtio_snd.msg_timeout_ms={TIMEOUT_MILLISECONDS}"]:
        raise Failure(f"the command line states {stated}")
    return stated[0]


def add_track(guest, private: pathlib.Path) -> int:
    """A silent track in the media store, and its id there."""
    tone = tones.TONES[0]
    local = private / tone.file_name
    local.write_bytes(tones.mp3(tone, TRACK_SECONDS))
    remote = f"{MUSIC_DIRECTORY}/{tone.file_name}"
    pushed = guest.adb_run("push", str(local), remote, timeout=60)
    if pushed.returncode != 0:
        raise Failure(f"push: {pushed.stdout.strip()[-300:]}")
    guest.shell("content call --uri content://media/ --method scan_volume --arg external_primary")
    found: list[int] = []

    def indexed() -> bool:
        rows = guest.shell(
            "content query --uri content://media/external/audio/media "
            f"--projection _id --where \"_display_name='{tone.file_name}'\""
        )
        found.extend(int(number) for number in re.findall(r"_id=(\d+)", rows))
        return bool(found)

    wait_for("the track is indexed", 60, indexed)
    return found[0]


def open_track(guest, media_id: int) -> None:
    guest.shell(
        f"am start -p {PLAYER} -a android.intent.action.VIEW "
        f"-d content://media/external/audio/media/{media_id} -t audio/mpeg",
        timeout=60,
    )


def play_across_a_hold(guest, directory: pathlib.Path, media_id: int) -> str:
    """Stops the sound device's thread and, while it is stopped, has the player open the track."""
    log = directory / "holds"
    request = directory / "hold"
    partial = directory / "hold.tmp"
    partial.write_text(f"{HOLD_MILLISECONDS}\n")
    partial.rename(request)
    wait_for("the hold library takes the request", 10, lambda: not request.exists())
    open_track(guest, media_id)
    wait_for(
        "the hold ends",
        HOLD_MILLISECONDS / 1000 + 10,
        lambda: log.exists() and log.read_text().endswith("\n"),
    )
    _, held, _, threads = log.read_text().split()
    if threads != "1" or int(held) < HOLD_MILLISECONDS * 900_000:
        raise Failure(f"the thread was not held: {held} ns with {threads} thread(s) of its name")
    return f"uml-audio held {int(held) / 1e9:.1f} s while the player opened the track"


def covered(guest) -> str:
    log = guest.shell("logcat -d -b all", timeout=90)
    waits = [int(value) for value in BLOCKED_WRITE.findall(log)]
    if not waits or max(waits) < COVERED_MILLISECONDS:
        raise Failure(f"no write of AudioFlinger waited {COVERED_MILLISECONDS} ms: {waits}")
    return f"a write of AudioFlinger waited {max(waits)} ms"


def no_driver_timeout(guest) -> str:
    found = DRIVER_TIMEOUT.findall(guest.log.read_text(errors="replace"))
    if found:
        raise Failure(f"{len(found)} line(s), the first: {found[0]}")
    return "none"


def no_stream_in_error(guest) -> str:
    log = guest.shell("logcat -d -b all", timeout=90)
    lines = [line for line in log.splitlines() if "state ERROR" in line]
    if lines:
        raise Failure(f"{len(lines)} line(s), the first: {lines[0].strip()[-160:]}")
    return "none"


def output_rate(guest) -> str:
    then, before = look(guest)
    time.sleep(RATE_SECONDS)
    now, after = look(guest)
    found = rates(before, after, now - then)
    text = ", ".join(f"{name} {rate:.2f}x" for name, rate in found.items())
    if not found or not RATE_RANGE[0] <= max(found.values()) <= RATE_RANGE[1]:
        raise Failure(f"outputs that wrote: {text or 'none'}")
    return f"{text} of real time over {now - then:.0f} s"


@contextlib.contextmanager
def holding(library: pathlib.Path, directory: pathlib.Path):
    """The launcher's environment with the hold library, for the start of the launcher alone."""
    added = {
        "DYLD_INSERT_LIBRARIES": str(library.resolve()),
        "UML_AUDIO_HOLD_DIRECTORY": str(directory),
    }
    saved = {name: os.environ.get(name) for name in added}
    os.environ.update(added)
    try:
        yield
    finally:
        for name, value in saved.items():
            if value is None:
                del os.environ[name]
            else:
                os.environ[name] = value


def run(options: argparse.Namespace, adb: str, private: pathlib.Path, report: Report) -> None:
    directory = private / "hold"
    directory.mkdir()
    guest = boot_home.start_guest(
        options,
        adb,
        private / "guest",
        spawning=lambda: holding(options.audio_hold_library, directory),
    )
    try:
        # Every launch of this runner has a data disk of its own, which the guest's command line names.
        if private.name not in guest.shell("cat /proc/cmdline"):
            raise Failure(f"the guest on {guest.serial} is not the one this run started")
        boot_android.provision_guest(adb, guest.serial)
        time.sleep(SETTLE_SECONDS)
        report.run("the command line states the value once", lambda: command_line(guest))
        media_id = add_track(guest, private)
        guest.adb_run("shell", f"pm grant {PLAYER} android.permission.READ_MEDIA_AUDIO")
        guest.shell("input keyevent KEYCODE_WAKEUP")
        guest.shell("wm dismiss-keyguard")
        wait_for("every output in standby", STANDBY_SECONDS, lambda: all_in_standby(guest))
        guest.shell("logcat -c -b all")
        if not report.run(
            "the player opens a track while the device's thread is stopped",
            lambda: play_across_a_hold(guest, directory, media_id),
        ):
            return
        time.sleep(3)
        report.run("the hold covered the set-up", lambda: covered(guest))
        report.run("no control message timeout", lambda: no_driver_timeout(guest))
        report.run("no audio HAL stream in ERROR", lambda: no_stream_in_error(guest))
        report.run("the output plays at the rate of audio", lambda: output_rate(guest))
        guest.alive()
    finally:
        boot_home.stop(guest)
        shutil.copyfile(guest.log, private / "emulator.log")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--emulator", required=True, type=pathlib.Path)
    parser.add_argument("--release", required=True, type=pathlib.Path)
    parser.add_argument("--audio-hold-library", required=True, type=pathlib.Path)
    parser.add_argument("--engine", choices=("gadgets", "jit"), default="gadgets")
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
        "--boot-timeout", type=int, default=600, help="seconds to wait for adbd and boot_completed"
    )
    parser.add_argument("--log", type=pathlib.Path, help="keep the launcher's log here")
    return parser


def main() -> int:
    options = build_parser().parse_args()
    adb = boot_android.resolve_executable(options.adb, sdk_fallback=True)
    # Short, so every socket path below it stays within sun_path.
    private = pathlib.Path(tempfile.mkdtemp(prefix="uml-lateaudio-"))
    report = Report()
    try:
        run(options, str(adb), private, report)
    except (Failure, boot_android.LauncherError, subprocess.TimeoutExpired, OSError) as problem:
        report.add("the run", "FAIL", str(problem))
    finally:
        if options.log and (private / "emulator.log").exists():
            shutil.copyfile(private / "emulator.log", options.log)
        shutil.rmtree(private, ignore_errors=True)
    print("FAIL" if report.failed else "PASS")
    return 1 if report.failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
