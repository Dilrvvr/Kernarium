#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Show real Steam bootstrap progress inside Gamescope until Big Picture maps."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from contextlib import ExitStack, suppress
import fcntl
import os
from pathlib import Path
import re
import select
import signal
import stat
import subprocess
import sys
import tempfile
import time

from kernarium_markers import CLIENT_SHOWN, STEAM_PROGRESS


STEAM_COMMAND = "/usr/local/bin/steam"
FETCH_COMMAND = "/usr/local/libexec/kernarium-steam-fetch.py"
FETCH_OFFLINE, FETCH_SERVER, FETCH_CHECK_FAILED, FETCH_TLS, FETCH_OFFER_CHANGED, FETCH_DISK = range(10, 16)
FETCH_DOWNLOAD = "Downloading the Steam installer"
FETCH_MESSAGES = {
    FETCH_OFFLINE: "Connect to the internet to download the Steam installer.",
    FETCH_SERVER: "Could not reach Steam. Try again later.",
    FETCH_CHECK_FAILED: "The Steam installer download was damaged. Try again.",
    FETCH_TLS: "Could not connect safely to Steam. Check your network and try again.",
    FETCH_OFFER_CHANGED: "The Steam installer changed. Check for a Deckarium update.",
    FETCH_DISK: "Could not save the Steam installer. Free up space, then try again.",
}
SCREEN_COMMAND = "/usr/local/libexec/kernarium-screen"
SUPERVISOR_PID = "supervisor.pid"
SUPERVISOR_LOCK = "supervisor.lock"
UPDATE_PHASES = {"download", "extract", "install"}
LOG_READ_BYTES = 1 << 20
# How long after Big Picture appears its pointer is kept out of Gamescope's parking pixel.
POINTER_SETTLE_SECONDS = 60
# The first start downloads the whole client. Startup ends after this long
# without forward progress: more bytes downloaded, or a phase of the update
# that this start has not shown before.
STALL_SECONDS = 900
# Steam exits within seconds when it cannot reach its servers. The launcher keeps
# its message on screen and starts Steam again this often until the network is up.
OFFLINE_RETRY_SECONDS = 15
OFFLINE_TOKEN = "needs to be online"
FATAL = re.compile(r"(?<![\w-])fatal\b", re.I)
# A count has at most fifteen characters, commas included: anything longer is no count Steam printed.
DOWNLOADING = re.compile(r"Downloading update \((\d[\d,]{0,14}) of (\d[\d,]{0,14}) KB\)", re.I)
PHASES = (
    ("Checking for available updates", "check", "Checking for Steam updates"),
    ("Verifying installation", "verify", "Verifying Steam installation"),
    ("Extracting package", "extract", "Installing Steam • extracting update"),
    ("Installing update", "install", "Installing Steam update"),
    ("Cleaning up", "cleanup", "Finishing Steam installation"),
    ("Update complete", "complete", "Steam is ready • starting Big Picture"),
)


def classify(line: str) -> tuple[str, str, float | None, int | None] | None:
    """(phase, caption, fraction, kilobytes downloaded) of a bootstrap log line, or None.

    The client's refusal to start offline is matched first: its own line reads
    "Fatal Error: Steam needs to be online", and offline is a state to wait out.
    """
    lowered = line.lower()
    if OFFLINE_TOKEN in lowered:
        return "offline", "Steam needs to be online to update. Check your connection; trying again.", None, None
    downloaded = DOWNLOADING.search(line)
    if downloaded:
        current, total = (int(value.replace(",", "")) for value in downloaded.groups())
        return ("download", f"Downloading Steam • {current / 1024:.1f} of {total / 1024:.1f} MiB",
                current / total if total else None, current)
    if FATAL.search(line):
        return "fatal", "Steam could not update. Check your connection and restart.", None, None
    for token, phase, caption in PHASES:
        if token.lower() in lowered:
            return phase, caption, None, None
    return None


def progress(line: str) -> tuple[str, float | None] | None:
    found = classify(line)
    return (found[1], found[2]) if found else None


class Startup:
    """What one start of the client has shown: its deadline, its terminal cause, whether it updated."""

    def __init__(self, now: float) -> None:
        self.deadline = now + STALL_SECONDS
        self.downloaded = 0
        self.seen: set[str] = set()
        self.terminal: str | None = None
        self.updated = False

    def note(self, line: str, now: float) -> tuple[str, float | None] | None:
        """Take one complete log line; return the caption to show.

        Only forward progress moves the deadline: a larger byte count, or a phase
        this start has not shown before. A later line of progress ends an earlier
        refusal; the refusal is the client's last word only if nothing followed it.
        """
        found = classify(line)
        self.updated |= "Update complete, launching Steam" in line
        if found is None:
            return None
        phase, caption, fraction, kilobytes = found
        if phase in ("offline", "fatal"):
            self.terminal = phase
            return caption, fraction
        self.terminal = None
        if phase == "download":
            if kilobytes is not None and kilobytes > self.downloaded:
                self.downloaded = kilobytes
                self.deadline = now + STALL_SECONDS
        elif phase not in self.seen:
            self.deadline = now + STALL_SECONDS
        self.seen.add(phase)
        return caption, fraction


class LogReader:
    """The complete lines Steam's bootstrap log gains, kept whole across reads.

    A line without its newline waits for the next read; `final` (after the client
    exited) also returns that last partial line.
    """

    def __init__(self, path: Path) -> None:
        self.path = path
        self.identity: tuple[int, int] | None = None
        self.reliable = True
        self.offset = self.size()
        self.pending = b""

    def observe(self, info: os.stat_result) -> None:
        identity = info.st_dev, info.st_ino
        if self.identity is not None and self.identity != identity:
            self.reliable = False
        self.identity = identity

    def size(self) -> int:
        try:
            info = self.path.stat()
            self.observe(info)
            return info.st_size
        except FileNotFoundError:
            self.reliable &= self.identity is None
        except OSError:
            self.reliable = False
        return 0

    def lines(self, final: bool = False) -> list[str]:
        if self.size() < self.offset:
            self.reliable = False
            self.offset, self.pending = 0, b""
        out: list[bytes] = []
        while True:
            try:
                with self.path.open("rb") as source:
                    self.observe(os.fstat(source.fileno()))
                    source.seek(self.offset)
                    data = source.read(LOG_READ_BYTES)
            except FileNotFoundError:
                self.reliable &= self.identity is None
                break
            except OSError:
                self.reliable = False
                break
            if not data:
                break
            self.offset += len(data)
            *complete, self.pending = (self.pending + data).split(b"\n")
            out += complete
            if not final:
                break
        if final and self.pending:
            self.reliable = False
            out.append(self.pending)
            self.pending = b""
        return [line.decode("utf-8", errors="replace").rstrip("\r") for line in out]

    def complete_since(self, offset: int) -> list[str] | None:
        """Read the unaccounted log after the client has stopped, or report uncertainty."""
        try:
            with self.path.open("rb") as source:
                info = os.fstat(source.fileno())
                self.observe(info)
                remaining = info.st_size - offset
                if not self.reliable or not 0 <= remaining <= LOG_READ_BYTES:
                    return None
                source.seek(offset)
                data = source.read(remaining + 1)
            if len(data) != remaining or (data and not data.endswith(b"\n")):
                return None
            return data.decode("utf-8").splitlines()
        except (OSError, UnicodeError):
            return None


def big_picture_visible() -> bool:
    try:
        tree = subprocess.run(["xwininfo", "-root", "-tree"], capture_output=True, text=True, timeout=5)
        for line in tree.stdout.splitlines():
            if "Steam Big Picture Mode" not in line:
                continue
            window = re.search(r"0x[0-9a-f]+", line)
            if window:
                state = subprocess.run(["xwininfo", "-id", window[0]], capture_output=True, text=True, timeout=5)
                if "Map State: IsViewable" in state.stdout:
                    return True
    except (subprocess.TimeoutExpired, OSError):
        # A stalled X server is not a reason to end the session: ask again.
        return False
    return False


def centre_parked_pointer() -> None:
    """Move the X11 pointer from the screen's last pixel to the middle of the screen.

    Gamescope parks the pointer in that pixel, outside Steam's content window,
    and leaves the X11 input focus on the toplevel. X then delivers keys to the
    window under the pointer, so Big Picture ignores the keyboard until the
    first click. Gamescope parks it again as the windows settle, so this is
    asked repeatedly for a while; a pointer anywhere else is left alone.
    """
    import ctypes

    xlib = ctypes.CDLL("libX11.so.6")
    pointer = ctypes.POINTER
    xlib.XOpenDisplay.restype = ctypes.c_void_p
    xlib.XOpenDisplay.argtypes = [ctypes.c_char_p]
    display = xlib.XOpenDisplay(None)
    if not display:
        return
    try:
        xlib.XDefaultScreen.argtypes = [ctypes.c_void_p]
        xlib.XDisplayWidth.argtypes = xlib.XDisplayHeight.argtypes = [ctypes.c_void_p, ctypes.c_int]
        xlib.XRootWindow.restype = ctypes.c_ulong
        xlib.XRootWindow.argtypes = [ctypes.c_void_p, ctypes.c_int]
        xlib.XQueryPointer.argtypes = [ctypes.c_void_p, ctypes.c_ulong, pointer(ctypes.c_ulong),
                                       pointer(ctypes.c_ulong), pointer(ctypes.c_int), pointer(ctypes.c_int),
                                       pointer(ctypes.c_int), pointer(ctypes.c_int), pointer(ctypes.c_uint)]
        xlib.XWarpPointer.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
                                      ctypes.c_uint, ctypes.c_uint, ctypes.c_int, ctypes.c_int]
        xlib.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        screen = xlib.XDefaultScreen(display)
        root = xlib.XRootWindow(display, screen)
        width, height = xlib.XDisplayWidth(display, screen), xlib.XDisplayHeight(display, screen)
        reply = [ctypes.c_ulong(), ctypes.c_ulong(), ctypes.c_int(), ctypes.c_int(),
                 ctypes.c_int(), ctypes.c_int(), ctypes.c_uint()]
        xlib.XQueryPointer(display, root, *(ctypes.byref(value) for value in reply))
        if (reply[2].value, reply[3].value) == (width - 1, height - 1):
            xlib.XWarpPointer(display, 0, root, 0, 0, 0, 0, width // 2, height // 2)
            xlib.XSync(display, 0)
    finally:
        xlib.XCloseDisplay.argtypes = [ctypes.c_void_p]
        xlib.XCloseDisplay(display)


def installed(binary: Path) -> bool:
    """Check a regular, non-empty client using the session user's execute access."""
    try:
        for directory in reversed(binary.parents):
            if not stat.S_ISDIR(directory.lstat().st_mode):
                return False
        info = binary.lstat()
    except OSError:
        return False
    return stat.S_ISREG(info.st_mode) and info.st_size > 0 and os.access(binary, os.X_OK)


def start(argv: list[str], *, stdout=2) -> subprocess.Popen:
    """Start a child in its own session and process group, so the whole group can be stopped."""
    return subprocess.Popen(argv, start_new_session=True, stdout=stdout)


def signal_group(process: subprocess.Popen, number: int) -> bool | None:
    """Signal the group, distinguishing confirmed absence from missing permission."""
    try:
        os.killpg(process.pid, number)
    except ProcessLookupError:
        return False
    except PermissionError:
        return None
    return True


def stop(process: subprocess.Popen) -> bool:
    """Stop the group, returning whether it exited cleanly in response to TERM."""
    was_running = process.returncode is None and process.poll() is None
    term_sent = alive = signal_group(process, signal.SIGTERM)
    deadline = time.monotonic() + 5
    while alive is True and time.monotonic() < deadline:
        process.poll()
        alive = signal_group(process, 0)
        if alive:
            time.sleep(0.1)
    if alive:
        signal_group(process, signal.SIGKILL)
    try:
        code = process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        return False
    return was_running and term_sent is True and alive is False and code in (0, -signal.SIGTERM)


class SessionStop(SystemExit):
    """The session received SIGTERM or SIGHUP."""


def process_stat(pid: int) -> tuple[str, int, int]:
    """Return the name, parent PID and start time from Linux's process record."""
    # The parenthesized name may itself contain spaces and parentheses.
    name, _, tail = Path(f"/proc/{pid}/stat").read_text().rpartition(") ")
    fields = tail.split()
    return name.partition(" (")[2], int(fields[1]), int(fields[19])


def publish_supervisor() -> None:
    with suppress(OSError):
        pid = os.getpid()
        _, reaper, start_time = process_stat(pid)
        name, _, reaper_start = process_stat(reaper)
        if name == "gamescopereaper":
            record = STEAM_PROGRESS / SUPERVISOR_PID
            staged = record.with_suffix(".new")
            staged.write_text(f"{pid} {start_time} {reaper} {reaper_start}\n")
            staged.replace(record)


def stop_supervisor() -> None:
    """Signal the recorded primary child and wait for its reaper's own exit."""
    with suppress(OSError, ValueError, OverflowError), ExitStack() as handles:
        with (STEAM_PROGRESS / SUPERVISOR_PID).open("rb") as record:
            data = record.read(128)
        if len(data) == 128:
            return
        pid, start_time, reaper, reaper_start = map(int, data.split())
        # Open both handles before checking /proc so PID reuse cannot redirect
        # either the signal or the wait.
        child_fd = os.pidfd_open(pid)
        handles.callback(os.close, child_fd)
        reaper_fd = os.pidfd_open(reaper)
        handles.callback(os.close, reaper_fd)
        _, parent, child_start = process_stat(pid)
        name, _, parent_start = process_stat(reaper)
        if (parent, child_start) != (reaper, start_time):
            return
        if (name, parent_start) != ("gamescopereaper", reaper_start):
            return
        exited = select.poll()
        exited.register(reaper_fd, select.POLLIN)
        signal.pidfd_send_signal(child_fd, signal.SIGTERM)
        exited.poll(9_000)


def mark(stage: str) -> None:
    try:
        (STEAM_PROGRESS / stage).touch()
    except OSError as error:
        print(f"Kernarium: could not queue progress marker: {error}", file=sys.stderr, flush=True)


def mark_client(shown: bool) -> None:
    """Keep the file that says the running client has shown Big Picture."""
    try:
        if shown:
            (STEAM_PROGRESS / CLIENT_SHOWN).touch()
        else:
            (STEAM_PROGRESS / CLIENT_SHOWN).unlink(missing_ok=True)
    except OSError as error:
        print(f"Kernarium: could not keep the client state: {error}", file=sys.stderr, flush=True)


def fetch_attempt(display, deadline: float, high_water: int) -> tuple[int, float, int]:
    with tempfile.TemporaryFile(dir="/tmp") as progress:
        process = start([FETCH_COMMAND], stdout=progress)
        try:
            offset = 0
            while True:
                status = process.poll()
                data = os.pread(progress.fileno(), 4096, offset)
                complete, separator, _ = data.rpartition(b"\n")
                offset += len(complete) + len(separator)
                for line in complete.splitlines():
                    match = re.fullmatch(rb"progress ([0-9]{1,9}) ([0-9]{1,9})", line)
                    if match:
                        count, total = map(int, match.groups())
                        if 0 < count <= total:
                            display(FETCH_DOWNLOAD, count / total)
                            if count > high_water:
                                high_water = count
                                deadline = time.monotonic() + STALL_SECONDS
                if status is not None:
                    return status, deadline, high_water
                if time.monotonic() >= deadline:
                    return FETCH_SERVER, deadline, high_water
                time.sleep(0.25)
        finally:
            stop(process)


def await_client(binary: Path, display) -> int:
    deadline = time.monotonic() + STALL_SECONDS
    high_water = failed_checks = 0
    if installed(binary):
        return 0
    display(FETCH_DOWNLOAD)
    while not installed(binary):
        code, deadline, high_water = fetch_attempt(display, deadline, high_water)
        if code == 0:
            if installed(binary):
                return 0
            code = FETCH_DISK
        if code not in FETCH_MESSAGES:
            return code

        display(FETCH_MESSAGES[code])
        failed_checks += code == FETCH_CHECK_FAILED
        if (code in (FETCH_OFFER_CHANGED, FETCH_DISK) or failed_checks >= 3
                or (code != FETCH_OFFLINE and time.monotonic() >= deadline)):
            # Keep the terminal state visible until the session is stopped.
            while True:
                time.sleep(OFFLINE_RETRY_SECONDS)
        time.sleep(OFFLINE_RETRY_SECONDS)
        if code == FETCH_OFFLINE:
            deadline = time.monotonic() + STALL_SECONDS
    return 0


def main() -> int:
    # The lock file stays in place so every launch locks the same inode.
    try:
        lock = (STEAM_PROGRESS / SUPERVISOR_LOCK).open("a")
    except OSError:
        return 1
    with lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            return 1
        return run_session()


def marker_absent(marker: Path) -> bool:
    try:
        marker.lstat()
    except FileNotFoundError:
        return True
    except OSError:
        pass
    return False


def run_session() -> int:
    steam = Path.home() / ".local/share/Steam"
    marker = steam / ".crash"
    state = Path(os.environ["XDG_RUNTIME_DIR"]) / "kernarium-install.status"

    def display(message: str, fraction: float | None = None) -> None:
        staged = state.with_suffix(".new")
        staged.write_text(f"{fraction if fraction is not None else -1}\n{message.replace(chr(10), chr(32))}\n")
        staged.replace(state)

    options = ["-gamepadui"]
    if os.environ.get("KERNARIUM_CEF_VAAPI") == "1":
        # Valve's own client option is what turns on the Chromium features that
        # let its web helper decode video through VA-API in an OpenGL session.
        options.append("-cef-enable-vaapi")

    stopping = False

    def terminate(number: int, _frame: object) -> None:
        nonlocal stopping
        # The scope can send both TERM and HUP. Let the first signal finish
        # the marker cleanup even if the second arrives before handler restore.
        if not stopping:
            stopping = True
            raise SessionStop(128 + number)

    signals = (signal.SIGTERM, signal.SIGHUP)
    previous = [signal.getsignal(number) for number in signals]
    screen = client = reader = startup = None
    unread = 0
    restarts = 0
    ready_reported = update_seen = keep_marker = False
    log = steam / "logs/bootstrap_log.txt"
    try:
        for number in signals:
            signal.signal(number, terminate)
        publish_supervisor()
        display("Starting Steam")
        screen = start([SCREEN_COMMAND, "--status", str(state)])
        mark("steam-starting")
        while restarts < 4:
            if screen.poll() is not None:
                screen = start([SCREEN_COMMAND, "--status", str(state)])
            code = await_client(steam / "steamrt64/steam", display)
            if code:
                return code
            reader = LogReader(log)
            startup = Startup(time.monotonic())
            unread = reader.offset
            # Preserve unresolved repair from before launch, even across retries.
            keep_marker |= not marker_absent(marker)
            client = start([STEAM_COMMAND, *options])
            visible = False
            unparked_until = 0.0

            def take(final: bool = False) -> None:
                nonlocal unread
                unread = reader.offset - len(reader.pending)
                for line in reader.lines(final):
                    change = startup.note(line, time.monotonic())
                    if change:
                        display(*change)

            while True:
                take()
                if client.poll() is not None:
                    take(final=True)
                    break
                if not visible and time.monotonic() >= startup.deadline:
                    display("Steam startup timed out. Check your connection and restart.")
                    stop(client)
                    return 1
                if not visible and big_picture_visible():
                    visible = True
                    first_visible = not ready_reported
                    ready_reported = True
                    mark_client(True)
                    if first_visible:
                        mark("steam-ready")
                    stop(screen)
                    unparked_until = time.monotonic() + POINTER_SETTLE_SECONDS
                if visible and time.monotonic() < unparked_until:
                    try:
                        centre_parked_pointer()
                    except OSError:
                        pass
                time.sleep(0.5)
            update_seen |= bool(UPDATE_PHASES & startup.seen)
            keep_marker |= not reader.reliable or reader.identity is None
            mark_client(False)
            stop(client)  # whatever the client left running in its group
            if startup.terminal == "offline" and not visible and client.returncode >= 0:
                # Steam could not reach its servers, and said so last: wait and ask
                # again. Waiting for the network is not a restart request; a client
                # killed by a signal, or one whose last word was another failure, is not offline.
                time.sleep(OFFLINE_RETRY_SECONDS)
                continue
            # Steam's bootstrap updater exits after replacing itself. Restart
            # that completed update, but do not override a user's normal Quit.
            # Valve's steam.sh defines 42 as MAGIC_RESTART_EXITCODE. Gamescope
            # does not propagate that child status as its own service status.
            restart = client.returncode == 42 or (client.returncode == 0 and startup.updated and not visible)
            if not restart:
                return client.returncode
            display("Steam updated • starting Big Picture")
            restarts += 1
        display("Steam repeatedly requested a restart. Please restart the guest.")
        return 1
    except SessionStop:
        clean_stop = False
        if client is not None:
            interrupted, client = client, None
            clean_stop = stop(interrupted)
        if (
            clean_stop and not keep_marker and not ready_reported and not update_seen
            and reader is not None and startup is not None
            and UPDATE_PHASES.isdisjoint(startup.seen)
        ):
            # The stopped group can no longer add update lines. Recheck from
            # before the last read in case the signal interrupted its parsing.
            lines = reader.complete_since(unread)
            if lines is not None:
                for line in lines:
                    startup.note(line, time.monotonic())
                if startup.terminal is None and UPDATE_PHASES.isdisjoint(startup.seen):
                    with suppress(OSError):
                        marker.unlink(missing_ok=True)
        raise
    finally:
        for number, handler in zip(signals, previous):
            signal.signal(number, handler)
        mark_client(False)
        if client is not None:
            stop(client)
        if screen is not None:
            stop(screen)
        with suppress(OSError):
            (STEAM_PROGRESS / SUPERVISOR_PID).unlink(missing_ok=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--stop"]:
        stop_supervisor()
    else:
        raise SystemExit(main())
