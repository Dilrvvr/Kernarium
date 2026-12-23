#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Start Steam and tell the app how its setup goes, until Big Picture maps."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

from contextlib import ExitStack, closing, suppress
import fcntl
import hashlib
import os
from pathlib import Path
import re
import select
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time

import kernarium_system as system
from kernarium_markers import (
    CLIENT_SHOWN, COUNTING_PHASES, MAX_COUNT_DIGITS, STEAM_ERRORS, STEAM_PHASES, STEAM_PROGRESS, STEAM_STATUS,
)


STEAM_COMMAND = "/usr/local/bin/steam"
FETCH_COMMAND = "/usr/local/libexec/kernarium-steam-fetch.py"
FETCH_OFFLINE, FETCH_SERVER, FETCH_CHECK_FAILED, FETCH_TLS, FETCH_OFFER_CHANGED, FETCH_DISK = range(10, 16)
# What the app is told when the installer cannot be fetched and the start cannot go on.
FETCH_REASONS = {
    FETCH_SERVER: "server",
    FETCH_CHECK_FAILED: "damaged",
    FETCH_TLS: "tls",
    FETCH_OFFER_CHANGED: "update-needed",
    FETCH_DISK: "disk-full",
}
# The client as Steam's own handheld runs it: its Deck interface, power menu and first-start pages.
DECK_OPTIONS = ("-steamos3", "-steamdeck", "-gamepadui")
# The client without the handheld's two options: Big Picture as the desktop client runs it.
PLAIN_OPTIONS = ("-gamepadui",)
# Words of the kernel command line, which the app never passes, let one image be timed both ways:
# `kernarium.deck=0` starts the client without the handheld's options, `kernarium.oobe=1` or `=0` shows
# or leaves out the first-start pages whatever the data disk says, and `kernarium.affinity=0` leaves every
# program on every vCPU. `kernarium.webgroup=0` does so only while no game runs, and
# `kernarium.webgroup.early=1` groups Steam's programs from its first web helper on rather than from its
# first page. Any other value is no switch.
CMDLINE = Path("/proc/cmdline")
DECK_SWITCH = "kernarium.deck"
OOBE_SWITCH = "kernarium.oobe"
AFFINITY_SWITCH = "kernarium.affinity"
WEB_GROUP_SWITCH = "kernarium.webgroup"
WEB_EARLY_SWITCH = "kernarium.webgroup.early"
# The client shows its first-start pages only in its test mode, and in that mode it does not remember
# having shown them. The supervisor does: it passes this option until FIRST_START_RECORD exists, and writes
# the record when the client says in its web helper log that the pages are complete.
TEST_OOBE = "-testoobe"
OOBE_COMPLETE = "SetOOBEComplete"
# The client restarts itself when the pages end, inside its launcher and with the options it was started
# with: it would show the pages again. A while after the record the supervisor asks the client to exit, as the
# power-off does, and starts it again without the test mode, so the next page is the sign-in. The restarted
# client answers only once it is up, so the request is made again, up to PAGES_ASKS times; a request is made
# only to a client that has shown Big Picture and has its web helper, as the power-off's is.
PAGES_END_SECONDS = 20
PAGES_ASK_SECONDS = 30
PAGES_ASKS = 4
# A client that has left its first process may keep others of the session. The next client is started only
# when none is left: after this long the rest are asked to end (TERM), and after DEPARTURE_SIGNAL_SECONDS
# more are ended (KILL); with one still there the session ends as failed and its unit starts it again.
CLIENT_GONE_SECONDS = 15
DEPARTURE_SIGNAL_SECONDS = 5
# How long a first-start record that could not be written waits before it is written again.
SAVE_RETRY_SECONDS = 5
OOBE_LOG = "logs/webhelper_js.txt"
# Relative to the session user's home, which is on the data disk.
FIRST_START_RECORD = ".local/state/kernarium/first-start"
# The client writes this when somebody signs in: a disk that has it is past the first start.
LOGIN_USERS = ".local/share/Steam/config/loginusers.vdf"
CLIENT_REGISTRY = ".steam/registry.vdf"
# The font rule of the image, and where Steam's own runtime reads the rules of the person: it keeps the host's
# fonts but not the host's /etc/fonts.
FONT_RULE = Path("/etc/fonts/conf.d/55-kernarium-noto-sans-first.conf")
USER_FONT_RULES = ".config/fontconfig/conf.d"
# The rule that keeps the font list Steam's runtime writes in the person's home. It is not in the image's own
# /etc/fonts: there fontconfig would write the system's list into the home of whoever runs fc-cache.
FONT_CACHE_RULE = Path("/usr/share/uml-steam/fontconfig/56-kernarium-font-cache.conf")
# What the image's own rules say of themselves: a file without it is not placed.
FONT_RULE_MARK = "Managed by kernarium-steam"
# The SHA-256 of the text of each earlier rule that an image has shipped (none yet). A rule that changes puts
# the digest of its old text here, so that the copies of the earlier image are replaced; every other copy under
# the name is the person's, edited or not. Both rules use the one set.
EARLIER_FONT_RULES: frozenset[str] = frozenset()
# The names of rules that an image has shipped and no longer does (none yet). A rule that is removed or renamed
# puts its name here and the digest of its last text above, so that the copies an image placed are removed.
RETIRED_FONT_RULES: tuple[str, ...] = ()
# The Vulkan Loader settings that turn Gamescope's WSI layer off for Steam's own UI processes alone,
# leaving ENABLE_GAMESCOPE_WSI=1 intact for launched games. Steam's runtime shares the user's ~/.config
# directory, not the host's /etc/vulkan.
VULKAN_LOADER_SETTINGS = Path("/etc/vulkan/loader_settings.d/vk_loader_settings.json")
USER_VULKAN_LOADER_SETTINGS = ".config/vulkan/loader_settings.d"
# The SHA-256 of each earlier text of the settings file that an image has shipped (none yet). The person's
# copy is read before /etc's, so a changed file that does not list its old digest here leaves the old copy
# in force: the image's tests fail until it is listed. An image that stops shipping the file must also
# remove the copies it placed, which the launcher otherwise leaves in force.
EARLIER_VULKAN_LOADER_SETTINGS: frozenset[str] = frozenset()
# Where the language the person chose is kept for the next boot.
SYSTEM_STATE = system.STATE
ZONEINFO = system.ZONEINFO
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
# Steam exits within seconds when it cannot reach its servers. The launcher tells the app it is
# offline and starts Steam again this often until the network is up.
OFFLINE_RETRY_SECONDS = 15
OFFLINE_TOKEN = "needs to be online"
FATAL = re.compile(r"(?<![\w-])fatal\b", re.I)
# A count has at most fifteen characters, commas included: anything longer is no count Steam printed.
DOWNLOADING = re.compile(r"Downloading update \((\d[\d,]{0,14}) of (\d[\d,]{0,14}) KB\)", re.I)
PHASES = (
    ("Checking for available updates", "check"),
    ("Verifying installation", "verify"),
    ("Extracting package", "extract"),
    ("Installing update", "install"),
    ("Cleaning up", "cleanup"),
    ("Update complete", "complete"),
)
# The app's word for each phase of Steam's own bootstrap log.
APP_PHASES = {
    "check": "check", "verify": "check", "download": "download",
    "extract": "install", "install": "install", "cleanup": "install", "complete": "launch",
}
# Counted progress is told at most this often, and the installer's fetch only counts after this long, so
# that a fetch that takes a moment never flashes a whole bar.
STATUS_INTERVAL = 2.0
# How long a stage marker that could not be written waits before it is written again, and the
# longest it waits.
STAGE_RETRY_FIRST = 1.0
STAGE_RETRY_LONGEST = 30.0
MAX_COUNT = 10**MAX_COUNT_DIGITS - 1


def classify(line: str) -> tuple[str, int | None, int | None] | None:
    """(phase, kilobytes downloaded, kilobytes in all) of a bootstrap log line, or None.

    The client's refusal to start offline is matched first: its own line reads
    "Fatal Error: Steam needs to be online", and offline is a state to wait out.
    """
    lowered = line.lower()
    if OFFLINE_TOKEN in lowered:
        return "offline", None, None
    downloaded = DOWNLOADING.search(line)
    if downloaded:
        current, total = (int(value.replace(",", "")) for value in downloaded.groups())
        return "download", current, total
    if FATAL.search(line):
        return "fatal", None, None
    for token, phase in PHASES:
        if token.lower() in lowered:
            return phase, None, None
    return None


class Reporter:
    """What the app is told about the start: one status line, replaced whole in `steam-status`.

    A line replaces the one before it by a rename, so the console bridge always reads a complete
    line and a quick succession of phases costs it only the latest. A phase is told as it
    begins; counted progress is told at most every STATUS_INTERVAL seconds and only as the whole
    percent grows, so a long download never floods the console. The first error is the last word,
    and nothing is told once Steam is ready.
    """

    def __init__(self, directory: Path) -> None:
        self.directory = directory
        self.line: str | None = None
        self.name: str | None = None
        self.entered = 0.0
        self.sent = 0.0
        # The percent and the byte counts of the pass being told: None until it tells its first count.
        self.percent: int | None = None
        self.pass_counts: tuple[int, int] | None = None
        self.closed = False

    def send(self, line: str) -> None:
        if self.closed or line == self.line:
            return
        staged = self.directory / f"{STEAM_STATUS}.new"
        try:
            staged.write_text(f"{line}\n")
            staged.replace(self.directory / STEAM_STATUS)
        except OSError as error:
            print(f"Kernarium: could not queue the status: {error}", file=sys.stderr, flush=True)
            return
        self.line = line
        self.sent = time.monotonic()

    def enter(self, name: str) -> None:
        self.name = name
        self.entered = time.monotonic()
        self.percent = None
        self.pass_counts = None

    def phase(self, name: str) -> None:
        """Steam's setup is in this phase; a phase already told is not told again."""
        if name not in STEAM_PHASES:
            raise ValueError(f"no such phase: {name}")
        if name != self.name:
            self.enter(name)
            self.send(f"steam-progress {name}")

    def again(self, name: str) -> None:
        """A new try at this phase begins: what the last try had counted no longer stands."""
        if name != self.name:
            self.phase(name)
            return
        self.enter(name)
        self.send(f"steam-progress {name}")

    def counted(self, name: str, done: int, total: int) -> None:
        """Steam's setup is in this phase and has done `done` of `total` bytes of it."""
        if name not in COUNTING_PHASES or not 0 < total <= MAX_COUNT or not 0 <= done <= total:
            self.phase(name)
            return
        if name != self.name:
            self.enter(name)
        if name == "fetch" and time.monotonic() - self.entered < STATUS_INTERVAL:
            self.send("steam-progress fetch")
            return
        if self.pass_counts is not None and (total != self.pass_counts[1] or done < self.pass_counts[0]):
            # Another file, or the same one over again: its percent starts from where it is.
            self.percent = None
        self.pass_counts = (done, total)
        percent = done * 100 // total
        # The first count of a pass is told at once, unless it would replace a count told a moment ago.
        showing_count = self.line is not None and self.line.startswith(f"steam-progress {name} ")
        if time.monotonic() - self.sent < STATUS_INTERVAL and (self.percent is not None or showing_count):
            return
        if self.percent is not None and percent <= self.percent and done != total:
            return
        self.send(f"steam-progress {name} {done} {total}")
        self.percent = percent

    def checking(self) -> None:
        """The client is in place and looks itself over: told only before any later phase has been.

        A wait for the network is not ended by it, and a later start of the client does not take
        the app back from launching to checking.
        """
        if self.name in (None, "fetch"):
            self.phase("check")

    def error(self, reason: str) -> None:
        """The start cannot go on, for this reason; the first reason is the only one told.

        A reason the app does not know is told as the general one, never lost to the console bridge.
        """
        self.send(f"boot-error {reason if reason in STEAM_ERRORS else 'failed'}")
        self.closed = True

    def close(self) -> None:
        """Steam is ready: nothing more is told."""
        self.closed = True


class Startup:
    """What one start of the client has shown: its deadline, its terminal cause, whether it updated."""

    def __init__(self, now: float) -> None:
        self.deadline = now + STALL_SECONDS
        self.downloaded = 0
        self.seen: set[str] = set()
        self.terminal: str | None = None
        self.updated = False

    def note(self, line: str, now: float) -> tuple[str, int | None, int | None] | None:
        """Take one complete log line; return its (phase, kilobytes done, kilobytes in all).

        Only forward progress moves the deadline: a larger byte count, or a phase
        this start has not shown before. A later line of progress ends an earlier
        refusal; the refusal is the client's last word only if nothing followed it.
        """
        found = classify(line)
        self.updated |= "Update complete, launching Steam" in line
        if found is None:
            return None
        phase, kilobytes, total = found
        if phase in ("offline", "fatal"):
            self.terminal = phase
            return found
        self.terminal = None
        if phase == "download":
            if kilobytes is not None and kilobytes > self.downloaded:
                self.downloaded = kilobytes
                self.deadline = now + STALL_SECONDS
        elif phase not in self.seen:
            self.deadline = now + STALL_SECONDS
        self.seen.add(phase)
        return found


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


# The title of the client's window follows the language its person chose ("Big-Picture-Modus"), so the window
# is known by its class (instance, then class) as well.
BIG_PICTURE_TITLE = "Steam Big Picture Mode"
BIG_PICTURE_CLASS = '("steamwebhelper" "steam")'


def big_picture_visible() -> bool:
    try:
        tree = subprocess.run(["xwininfo", "-root", "-tree"], capture_output=True, text=True, timeout=5)
        for line in tree.stdout.splitlines():
            if BIG_PICTURE_TITLE not in line and BIG_PICTURE_CLASS not in line:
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


X_ANSWER_SECONDS = 0.25  # for all that one look asks of the X server
X_AGAIN_SECONDS = 0.5  # until a server that did not answer is asked again, doubled each time it does not
X_AGAIN_MOST_SECONDS = 30.0
X_SILENT_SECONDS = 2.0  # without an answer before the server counts as silent, not late


def x_padded(data: bytes) -> bytes:
    return data + bytes(-len(data) % 4)


def x_unpack(form: str, data: bytes, at: int) -> tuple:
    """`struct.unpack_from` for what the server sent: OSError where it sent too little."""
    if len(data) < at + struct.calcsize(form):
        raise OSError("the X server sent a short frame")
    return struct.unpack_from(form, data, at)


def x_cookie(number: str) -> tuple[bytes, bytes]:
    """What $XAUTHORITY holds for display `number`: the protocol's name and secret, empty without one."""
    data = proc_file(os.environ.get("XAUTHORITY", ""))
    at = 0
    while at < len(data):
        at += 2  # the address family
        fields = []
        for _ in range(4):  # the address, the display's number, the protocol's name and its secret
            size = int.from_bytes(data[at : at + 2], "big")
            fields.append(data[at + 2 : at + 2 + size])
            at += 2 + size
        if fields[1] in (b"", number.encode()) and fields[2] == b"MIT-MAGIC-COOKIE-1":
            return fields[2], fields[3]
    return b"", b""


class XServer:
    """A connection to the X server on which nothing is waited for past `deadline`.

    Xlib and XCB wait for a reply without a limit, and Xlib ends the process when the connection is lost, so
    the few requests made here are written to the socket and read from it. OSError when the server is gone or
    too late: the connection is of no use after that.
    """

    def __init__(self) -> None:
        number = os.environ.get("DISPLAY", "").rpartition(":")[2].split(".")[0]
        if not number.isdigit():
            raise OSError("no X display")
        self.atoms: dict[str, int] = {}
        self.deadline = time.monotonic() + X_ANSWER_SECONDS
        self.socket = socket.socket(socket.AF_UNIX)
        try:
            self.wait()
            self.socket.connect(f"/tmp/.X11-unix/X{number}")
            name, secret = x_cookie(number)
            greeting = struct.pack("<cxHHHH2x", b"l", 11, 0, len(name), len(secret))  # little-endian, X11
            self.send(greeting + x_padded(name) + x_padded(secret))
            head = self.read(8)
            body = self.read(4 * struct.unpack_from("<H", head, 6)[0])
            if head[0] != 1:
                raise OSError("the X server refused the connection")
            vendor, formats = x_unpack("<H", body, 16)[0], x_unpack("<B", body, 21)[0]
            screen = 32 + (vendor + 3 & ~3) + 8 * formats  # the first screen
            self.root = x_unpack("<I", body, screen)[0]
            self.size = x_unpack("<HH", body, screen + 20)
        except OSError:
            self.socket.close()
            raise

    def wait(self) -> None:
        left = self.deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("the X server did not answer in time")
        self.socket.settimeout(left)

    def send(self, data: bytes) -> None:
        self.wait()
        self.socket.sendall(data)

    def read(self, size: int) -> bytes:
        if size > 1 << 20:  # far above any reply to what is asked here
            raise OSError("the X server sends more than a reply can hold")
        data = b""
        while len(data) < size:
            self.wait()
            more = self.socket.recv(size - len(data))
            if not more:
                raise ConnectionError("the X server closed the connection")
            data += more
        return data

    def ask(self, requests: list[tuple[int, bytes]]) -> list[bytes | None]:
        """Send requests that each have a reply, all at once, and take the reply of each: None for one that
        the server rejects, as for a window that has closed meanwhile."""
        self.send(b"".join(struct.pack("<BxH", opcode, 1 + len(body) // 4) + body for opcode, body in requests))
        replies: list[bytes | None] = []
        while len(replies) < len(requests):
            packet = self.read(32)
            if packet[0] in (1, 35):  # a reply, or an event that has a length of its own
                packet += self.read(4 * struct.unpack_from("<I", packet, 4)[0])
            if packet[0] <= 1:  # any other is an event that the server sends unasked
                replies.append(packet if packet[0] else None)
        return replies

    def values(self, windows: list[int], name: str) -> list[int | None]:
        """The first value of each window's 32-bit property `name`, None without one."""
        if name not in self.atoms:
            data = name.encode()
            reply = self.ask([(16, struct.pack("<H2x", len(data)) + x_padded(data))])[0]  # InternAtom
            if reply is None:
                raise OSError("the X server rejects a property's name")
            self.atoms[name] = struct.unpack_from("<I", reply, 8)[0]
        replies = self.ask([(20, struct.pack("<IIIII", window, self.atoms[name], 0, 0, 1)) for window in windows])
        return [  # GetProperty: the format is 32 and the length is not zero
            x_unpack("<I", reply, 32)[0] if reply and reply[1] == 32 and any(reply[16:20]) else None
            for reply in replies
        ]

    def windows(self) -> list[int]:
        """The windows just below the root."""
        reply = self.ask([(15, struct.pack("<I", self.root))])[0]  # QueryTree
        if reply is None:
            return []
        return list(x_unpack(f"<{struct.unpack_from('<H', reply, 16)[0]}I", reply, 32))

    def close(self) -> None:
        self.socket.close()


def centre_parked_pointer() -> None:
    """Move the X11 pointer from the screen's last pixel to the middle of the screen.

    Gamescope parks the pointer in that pixel, outside Steam's content window,
    and leaves the X11 input focus on the toplevel. X then delivers keys to the
    window under the pointer, so Big Picture ignores the keyboard until the
    first click. Gamescope parks it again as the windows settle, so this is
    asked repeatedly for a while; a pointer anywhere else is left alone.
    """
    with suppress(OSError), closing(XServer()) as server:
        reply = server.ask([(38, struct.pack("<I", server.root))])[0]  # QueryPointer
        width, height = server.size
        if reply and struct.unpack_from("<hh", reply, 16) == (width - 1, height - 1):
            # WarpPointer, and a question after it, whose answer says that the server has done it.
            server.send(struct.pack("<BxHIIhhHHhh", 41, 6, 0, server.root, 0, 0, 0, 0, width // 2, height // 2))
            server.ask([(43, b"")])  # GetInputFocus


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


def start(argv: list[str], *, stdout=2, env: dict[str, str] | None = None) -> subprocess.Popen:
    """Start a child in its own session and process group, so the whole group can be stopped."""
    return subprocess.Popen(argv, start_new_session=True, stdout=stdout, env=env)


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


def process_stat(pid: int, proc: Path = Path("/proc")) -> tuple[str, int, int]:
    """Return the name, parent PID and start time from Linux's process record."""
    # The parenthesized name may itself contain spaces and parentheses.
    name, _, tail = (proc / str(pid) / "stat").read_text().rpartition(") ")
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
    (STEAM_PROGRESS / stage).touch()


class Stages:
    """The stage markers the session leaves for the console bridge, each until it has been queued.

    The stages are queued in the order they were given: a marker that could not be written holds
    the later ones back, so the app never hears them out of order. It is tried again at the
    session's next poll once its pause is over; the pause doubles each time up to
    STAGE_RETRY_LONGEST, so a failing disk is never asked in a tight loop.
    """

    def __init__(self) -> None:
        self.waiting: list[str] = []
        self.not_before = 0.0
        self.pause = STAGE_RETRY_FIRST

    def queue(self, stage: str) -> None:
        if stage not in self.waiting:
            self.waiting.append(stage)

    def flush(self) -> None:
        while self.waiting and time.monotonic() >= self.not_before:
            stage = self.waiting[0]
            try:
                mark(stage)
            except OSError as error:
                print(f"Kernarium: could not queue progress marker {stage}: {error}", file=sys.stderr, flush=True)
                self.not_before = time.monotonic() + self.pause
                self.pause = min(self.pause * 2, STAGE_RETRY_LONGEST)
                return
            self.waiting.pop(0)
            self.pause = STAGE_RETRY_FIRST


def mark_client(shown: bool) -> None:
    """Keep the file that says the running client has shown Big Picture."""
    try:
        if shown:
            (STEAM_PROGRESS / CLIENT_SHOWN).touch()
        else:
            (STEAM_PROGRESS / CLIENT_SHOWN).unlink(missing_ok=True)
    except OSError as error:
        print(f"Kernarium: could not keep the client state: {error}", file=sys.stderr, flush=True)


def tell(reporter: Reporter, change: tuple[str, int | None, int | None]) -> None:
    """Tell the app about one line of Steam's bootstrap log."""
    phase, done, total = change
    if phase == "download" and done is not None and total is not None:
        reporter.counted("download", done * 1024, total * 1024)
    elif phase in APP_PHASES:
        # Each try while offline looks itself over before it fails again: that is not progress.
        if APP_PHASES[phase] == "check":
            reporter.checking()
        else:
            reporter.phase(APP_PHASES[phase])
    elif phase == "offline":
        reporter.phase("offline")


def fetch_attempt(reporter: Reporter, deadline: float, high_water: int) -> tuple[int, float, int]:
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
                            reporter.counted("fetch", count, total)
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


def await_client(binary: Path, reporter: Reporter) -> int:
    deadline = time.monotonic() + STALL_SECONDS
    high_water = failed_checks = 0
    if installed(binary):
        return 0
    reporter.phase("fetch")
    while not installed(binary):
        code, deadline, high_water = fetch_attempt(reporter, deadline, high_water)
        if code == 0:
            if installed(binary):
                return 0
            code = FETCH_DISK
        if code == FETCH_OFFLINE:
            # Waiting for the network is not a failure; the app is told once, and the next
            # attempt that gets as far as a byte tells it the fetch is on again.
            reporter.phase("offline")
            time.sleep(OFFLINE_RETRY_SECONDS)
            deadline = time.monotonic() + STALL_SECONDS
            continue
        if code not in FETCH_REASONS:
            return code
        failed_checks += code == FETCH_CHECK_FAILED
        if code in (FETCH_OFFER_CHANGED, FETCH_DISK) or failed_checks >= 3 or time.monotonic() >= deadline:
            reporter.error(FETCH_REASONS[code])
            # Keep the terminal state until the session is stopped.
            while True:
                time.sleep(OFFLINE_RETRY_SECONDS)
        # The next request starts from the first byte: what the last one had fetched is not shown.
        reporter.again("fetch")
        time.sleep(OFFLINE_RETRY_SECONDS)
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


def first_start_done(home: Path) -> bool:
    """Whether the person is past the client's first-start pages.

    The record says so, or the client has been signed in: a disk of an earlier image never showed the
    pages, and its owner is not asked for a language and a time zone on the next start. A path that cannot
    be looked up counts as present: pages shown again are worse than pages not shown.
    """
    return not marker_absent(home / FIRST_START_RECORD) or not marker_absent(home / LOGIN_USERS)


def install_font_rule(home: Path, rule: Path | None = None) -> bool:
    """Make the image's font rule the one Steam's runtime reads, and say whether it was not already.

    A copy is replaced only when its text is one that an image shipped (this image's own, or one of
    EARLIER_FONT_RULES): a file under the rule's name that anything else made, a copy that was edited and a
    link all stay. A rule that cannot be read or written is not Steam's start to hold up: the text falls
    back to the fonts' own order.
    """
    rule = FONT_RULE if rule is None else rule
    try:
        text = system.read_file(rule.parent, rule.name)
        if text is None or FONT_RULE_MARK not in text:
            return False
        directory = home / USER_FONT_RULES
        directory.mkdir(parents=True, exist_ok=True)
        if os.path.lexists(directory / rule.name):
            present = system.read_file(directory, rule.name)
            if present is None or (
                present != text and hashlib.sha256(present.encode()).hexdigest() not in EARLIER_FONT_RULES
            ):
                return False
        return system.write_state(directory, rule.name, text)
    except OSError:
        return False


def remove_retired_font_rules(home: Path) -> None:
    """Remove the copies of rules that the image no longer ships.

    Only a copy whose text is one of EARLIER_FONT_RULES goes: any other file under such a name, and a link,
    stays. One that cannot be read or removed stays for a later start.
    """
    directory = home / USER_FONT_RULES
    for name in RETIRED_FONT_RULES:
        try:
            present = system.read_file(directory, name)
            if present is not None and hashlib.sha256(present.encode()).hexdigest() in EARLIER_FONT_RULES:
                (directory / name).unlink()
        except OSError:
            pass


def install_vulkan_loader_settings(home: Path, settings: Path | None = None) -> bool:
    """Place the image's Vulkan Loader settings where Steam's runtime reads them.

    A copy is replaced only when its text is one that an image shipped (this image's own, or one of
    EARLIER_VULKAN_LOADER_SETTINGS): a file under that name that the person made or edited, and a link,
    all stay. A file that cannot be read or written does not hold up Steam's start.
    """
    settings = VULKAN_LOADER_SETTINGS if settings is None else settings
    try:
        text = system.read_file(settings.parent, settings.name)
        if text is None:
            return False
        directory = home / USER_VULKAN_LOADER_SETTINGS
        directory.mkdir(parents=True, exist_ok=True)
        if os.path.lexists(directory / settings.name):
            present = system.read_file(directory, settings.name)
            if present is None or (
                present != text
                and hashlib.sha256(present.encode()).hexdigest() not in EARLIER_VULKAN_LOADER_SETTINGS
            ):
                return False
        return system.write_state(directory, settings.name, text)
    except OSError:
        return False


def record_first_start(home: Path) -> None:
    record = home / FIRST_START_RECORD
    record.parent.mkdir(parents=True, exist_ok=True)
    system.write_state(record.parent, record.name, "done\n")


def ask_steam_to_exit() -> None:
    """Ask the running client to exit, as the power-off does. Only while one runs: with none it starts one."""
    with suppress(OSError, subprocess.SubprocessError):
        subprocess.run(
            [STEAM_COMMAND, "-shutdown"], timeout=25, stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )


def control_group(process: Path) -> str | None:
    try:
        return (process / "cgroup").read_text()
    except OSError:
        return None


def session_processes(name: str, proc: Path = Path("/proc")) -> list[tuple[int, int]]:
    """The processes of this user and of this session's control group called `name`, as (pid, start time).

    The session is one unit, so a client that outlives its first process is found here, and a Steam that
    some other session of the same user runs is not. The start time tells the process from a later one that
    has its number.
    """
    uid = os.getuid()
    own = control_group(proc / "self")
    found = []
    for entry in proc.iterdir():
        if not entry.name.isdigit():
            continue
        with suppress(OSError, ValueError, IndexError):
            if entry.stat().st_uid != uid or (entry / "comm").read_text().strip() != name:
                continue
            if own is not None and control_group(entry) != own:
                continue
            found.append((int(entry.name), process_stat(int(entry.name), proc)[2]))
    return found


def client_processes(proc: Path = Path("/proc")) -> list[tuple[int, int]]:
    """The processes called `steam`: the client and its launchers, not the web helper."""
    return session_processes("steam", proc)


def exit_requestable(proc: Path = Path("/proc")) -> bool:
    """Whether the client may be asked to exit: it has shown Big Picture and its web helper runs.

    The same test as the power-off's. Any other client is fetching, updating or starting, so it answers late
    or not at all, and with none running the request would start one.
    """
    return not marker_absent(STEAM_PROGRESS / CLIENT_SHOWN) and bool(session_processes("steamwebhelper", proc))


def signal_process(pid: int, start_time: int, number: int, proc: Path = Path("/proc")) -> bool:
    """Signal one process, by a handle opened before its identity is checked, so a reused number is safe."""
    try:
        handle = os.pidfd_open(pid)
    except OSError:
        return False
    try:
        if process_stat(pid, proc)[2] != start_time:
            return False
        signal.pidfd_send_signal(handle, number)
        return True
    except (OSError, ValueError, IndexError):
        return False
    finally:
        os.close(handle)


def wait_for_departure(seconds: float) -> list[tuple[int, int]]:
    """Look at the client's processes until none is left or the time is up; the ones left."""
    deadline = time.monotonic() + seconds
    remaining = client_processes()
    while remaining and time.monotonic() < deadline:
        time.sleep(0.5)
        remaining = client_processes()
    return remaining


def await_departure() -> bool:
    """Whether no process of the client is left in the session, ending the ones that stay.

    The client that was asked to exit may take a while to leave. Only what is still there afterwards is
    signalled, each by the identity it was seen with, and the session is looked at again.
    """
    remaining = wait_for_departure(CLIENT_GONE_SECONDS)
    for number in (signal.SIGTERM, signal.SIGKILL):
        if not remaining:
            break
        print(f"Kernarium: {len(remaining)} process(es) of the client are still running and are ended", flush=True)
        for pid, start_time in remaining:
            signal_process(pid, start_time, number)
        remaining = wait_for_departure(DEPARTURE_SIGNAL_SECONDS)
    return not remaining


def kernel_switch(name: str, cmdline: Path | None = None) -> bool | None:
    """The `name=0` or `name=1` word of the kernel command line as False or True: the last one counts.

    None when there is no such word, the command line cannot be read, or the value is neither.
    """
    try:
        words = (CMDLINE if cmdline is None else cmdline).read_text().split()
    except (OSError, UnicodeError):
        return None
    value = None
    for word in words:
        key, equals, text = word.partition("=")
        if key == name and equals:
            value = {"0": False, "1": True}.get(text)
    return value


def launch_options(home: Path, vaapi: bool, pages_complete: bool = False) -> list[str]:
    options = [*(PLAIN_OPTIONS if kernel_switch(DECK_SWITCH) is False else DECK_OPTIONS)]
    pages = kernel_switch(OOBE_SWITCH)
    if not pages_complete and (not first_start_done(home) if pages is None else pages):
        options.append(TEST_OOBE)
    if vaapi:
        # Valve's own client option is what turns on the Chromium features that
        # let its web helper decode video through VA-API in an OpenGL session.
        options.append("-cef-enable-vaapi")
    return options


def session_environment(home: Path) -> dict[str, str]:
    """The environment of the client: this one, with the locale of the language and the zone the person chose.

    The language is the client's own choice, kept in its registry file. The language page changes the interface
    at once; the system's locale follows at the client's next start, and, kept on the data disk, at the next boot.
    The zone is named: the client's web engine finds the zone of a link outside the zone database by comparing
    files, and for some zones that finds another one (Samoa showed a clock two hours off).
    """
    environment = dict(os.environ)
    zone = system.stored_zone(SYSTEM_STATE, ZONEINFO)
    if zone is not None:
        environment["TZ"] = zone
    locale = system.client_locale(home / CLIENT_REGISTRY, SYSTEM_STATE)
    if locale is not None:
        environment["LANG"] = locale
    return environment


# A vCPU keeps translated code of its own, and programs that take turns on one push each other's code out of
# it. While no game runs, Steam's web helpers, which draw its pages, therefore have vCPUs that nothing else of
# the person's takes turns on. While Steam runs a game, the game has vCPUs that neither the sound nor the rest
# of the session does. The game is everything below the `reaper` that Steam starts each game under; the sound
# is the processes of these units; the rest is what else is in the session's control group. The system's own
# services run as root and stay as they are.
WEB_HELPER = b"steamwebhelper"  # how the name of every one of them begins
STEAM_APP = 769  # the id by which Gamescope knows Steam's own windows
SOUND_UNITS = frozenset({b"pipewire.service", b"pipewire-pulse.service", b"wireplumber.service"})
SOUND_NAMES = frozenset({b"pipewire\n", b"pipewire-pulse\n", b"wireplumber\n"})  # their `comm`
# Processes are gone over again until no thread needs a change, so that one begun during a pass is found, but
# no more often than this.
BINDING_PASSES = 3
WALK_AGAIN_SECONDS = 30.0  # until every thread is looked at again, though nothing changed


def cpu_layout(cpus: set[int]) -> tuple[frozenset[int], frozenset[int], frozenset[int]] | None:
    """The vCPUs of the game, of the sound and of the rest; None below four, where nothing is bound."""
    ordered = sorted(cpus)
    if len(ordered) < 4:
        return None
    rest = frozenset(ordered[-1:])
    if len(ordered) < 6:
        return frozenset(ordered[:-1]), rest, rest
    return frozenset(ordered[:-2]), frozenset(ordered[-2:-1]), rest


def cpu_groups(cpus: set[int]) -> tuple[frozenset[int], frozenset[int]] | None:
    """The vCPUs of the web helpers and of all else while no game runs; None below four, where nothing is bound."""
    ordered = sorted(cpus)
    if len(ordered) < 4:
        return None
    web = (2 * len(ordered) + 1) // 3  # two thirds, to the nearest
    return frozenset(ordered[:web]), frozenset(ordered[web:])


def proc_file(path: str) -> bytes:
    """A file of /proc, empty when its process has ended. Read with few calls: every process is looked at."""
    try:
        handle = os.open(path, os.O_RDONLY)
        try:
            return os.read(handle, 1 << 16)
        finally:
            os.close(handle)
    except OSError:
        return b""


def scan(proc: Path = Path("/proc")) -> tuple[set[tuple[int, int]], set[int], set[int]]:
    """This user's `reaper SteamLaunch AppId=N -- ...` processes, as (pid, start time), the web helpers, and
    the processes that have a name of the sound's.

    One name is read for each process: this is what a wake costs while nothing changes.
    """
    found = set()
    webs, sounds = set(), set()
    for name in os.listdir(proc):
        if not name.isdigit():
            continue
        comm = proc_file(f"{proc}/{name}/comm")
        if comm.startswith(WEB_HELPER):
            webs.add(int(name))
        if comm in SOUND_NAMES:
            sounds.add(int(name))
        if comm != b"reaper\n":
            continue
        words = proc_file(f"{proc}/{name}/cmdline").split(b"\0")
        words = words[: words.index(b"--")] if b"--" in words else words
        if b"SteamLaunch" not in words or not any(word.startswith(b"AppId=") for word in words):
            continue
        with suppress(OSError, ValueError, IndexError):
            if os.stat(f"{proc}/{name}").st_uid == os.getuid():
                found.add((int(name), process_stat(int(name), proc)[2]))
    return found, webs, sounds


def session_tree(reapers: list[int], proc: Path = Path("/proc")) -> tuple[set[int], list[int], list[int], list[int]]:
    """The processes below and with `reapers`, those of the sound, the rest of the session's, and all of this user's."""
    uid = os.getuid()
    own = proc_file(f"{proc}/self/cgroup")
    children: dict[int, list[int]] = {}
    mine = []
    for name in os.listdir(proc):
        if not name.isdigit():
            continue
        # The parenthesized name may itself contain spaces and parentheses; the parent follows the state.
        fields = proc_file(f"{proc}/{name}/stat").rpartition(b") ")[2].split()
        if len(fields) < 2:
            continue
        children.setdefault(int(fields[1]), []).append(int(name))
        with suppress(OSError):
            if os.stat(f"{proc}/{name}").st_uid == uid:
                mine.append(int(name))
    game = set(reapers)
    below = list(game)
    while below:
        for child in children.get(below.pop(), []):
            if child not in game:
                game.add(child)
                below.append(child)
    sound, rest = [], []
    for pid in mine:
        group = proc_file(f"{proc}/{pid}/cgroup")
        if group.strip().rsplit(b"/", 1)[-1] in SOUND_UNITS:
            sound.append(pid)
        elif pid not in game and group and group == own:
            rest.append(pid)
    return game, sound, rest, mine


class GameScreen:
    """What Gamescope says is in front, asked of the X server over one connection."""

    def __init__(self) -> None:
        self.server: XServer | None = None
        self.again = 0.0  # a server that did not answer is not asked before this
        self.pause = X_AGAIN_SECONDS
        self.since: float | None = None  # the first of the questions without an answer in a row
        self.lost = False  # it has been silent and has not answered since

    def game_in_front(self) -> bool:
        """Whether a window of an app other than Steam is in front and no overlay takes its input.

        Asked while a game runs. The id in front need not be the one that the game's `reaper` names: a
        game added by hand is focused under another one. OSError when the server does not answer within
        `X_ANSWER_SECONDS`, and until it is asked again."""
        if time.monotonic() < self.again:
            raise TimeoutError("the X server is not asked again yet")
        try:
            if self.server is None:
                self.server = XServer()
            else:
                self.server.deadline = time.monotonic() + X_ANSWER_SECONDS
            front = self.look(self.server)
        except OSError:
            if self.server is not None:
                self.server.close()
                self.server = None
            now = time.monotonic()
            # A server that nobody asked for a while has not been silent for all that time.
            if self.since is None or not self.lost and now - self.again > X_SILENT_SECONDS:
                self.since = now
            self.again = now + self.pause
            self.lost = now - self.since >= X_SILENT_SECONDS
            if self.lost:
                self.pause = min(2 * self.pause, X_AGAIN_MOST_SECONDS)
            raise
        self.pause, self.since, self.lost = X_AGAIN_SECONDS, None, False
        return front

    def silent(self) -> bool:
        """Whether the server has not answered for so long that what it last said no longer holds.

        Only an answer ends that: not time without a question, nor the end of the games."""
        return self.lost

    @staticmethod
    def look(server: XServer) -> bool:
        if server.values([server.root], "GAMESCOPE_FOCUSED_APP")[0] in (None, 0, STEAM_APP):
            return False
        windows = server.windows()
        overlays = [window for window, value in zip(windows, server.values(windows, "STEAM_OVERLAY")) if value]
        return not any(server.values(overlays, "STEAM_INPUT_FOCUS"))


class Affinity:
    """Keeps programs on vCPUs of their own: one `tick` at each wake.

    Each look works out from what is known (the games, what is in front, the sound, the client's pages) which
    vCPUs each program should have, and gives them to the threads that do not have them yet. A thread whose
    mask is neither what it was last given nor what it inherited chose its own, and keeps it. A program may
    also take back a mask it had here: every half minute all threads are looked at, and one with a mask given
    here, to any thread and short of all vCPUs, is placed again.

    While no game runs, Steam's web helpers have about two thirds of the vCPUs and everything else of the
    person's the others, once the client's first page stands (or from its first web helper). While Steam runs
    a game, the game has vCPUs of its own, and the sound and the rest are parted from it once it is in front.
    While Steam or its overlay is in front the rest has every vCPU again and the sound keeps its own. While
    the X server is silent everything is free, and its answer puts everything back.
    """

    def __init__(
        self,
        cpus: set[int],
        screen: GameScreen,
        proc: Path = Path("/proc"),
        *,
        groups: bool = True,
        early: bool = False,
    ) -> None:
        self.every = frozenset(cpus)
        self.layout = cpu_layout(cpus)
        self.groups = cpu_groups(cpus) if groups else None
        # The masks given here: a thread not met yet that has one of them inherited it.
        self.ours = (self.every, *(self.layout or ()), *(cpu_groups(cpus) or ()))
        self.early = early
        self.screen = screen
        self.proc = proc
        # What is known.
        self.front = False  # a game's window is in front, as the server last said
        self.reserved = False  # the sound has a vCPU of its own until the games end
        self.grouped = False  # the web helpers are apart, no game running
        self.stands = False  # the client's first page
        self.held = False  # no grouping until the client's launcher ends
        self.told = self.failed = False
        # What has been done.
        self.given: dict[int, frozenset[int]] = {}  # what each thread was last given
        self.made: tuple | None = None  # what the last complete walk was for
        self.placed: frozenset[int] = frozenset()  # the web helpers and sound processes it met
        self.seen: set[int] = set()  # the threads the walk under way has met
        self.had: set[frozenset[int]] = set()  # the masks any thread was given, all vCPUs apart
        self.due = 0.0  # when all threads are looked at again

    def page_stands(self) -> None:
        self.stands = True

    def setup_done(self) -> None:
        """The client's first-start pages are complete: it now restarts within its launcher, and that client
        starts with every vCPU, as the first one did."""
        self.held, self.grouped = True, False
        self.free()

    def release(self) -> None:
        """Free everything and forget the client: the next one has yet to show its page."""
        self.front = self.reserved = self.grouped = self.stands = self.held = False
        self.free()

    def tick(self) -> None:
        if self.layout is None:
            return
        try:
            if self.failed:
                self.free()  # what could not be freed is met again
            else:
                self.look()
        except Exception as error:  # noqa: BLE001 - no session ends for this
            print(f"Kernarium: programs are no longer kept on vCPUs of their own: {error!r}", flush=True)
            self.failed = True
            self.release()

    def look(self) -> None:
        reapers, webs, sounds = scan(self.proc)
        if reapers:
            self.grouped = False
        else:
            self.front = self.reserved = False
            wanted = (webs or self.grouped) if self.early else self.stands
            self.grouped = bool(self.groups and not self.held and wanted)
        # A silent server is asked until it answers, game or no game.
        if reapers or self.screen.silent():
            try:
                self.front = self.screen.game_in_front() and bool(reapers)
                self.told = False
            except OSError as error:
                # One late answer moves nothing: what was last in front stands.
                if self.screen.silent():
                    if not self.told:
                        said = "Kernarium: no answer from the X server, so programs have every vCPU"
                        print(f"{said}: {error}", flush=True)
                        self.told = True
                    self.free()  # nothing that is known is forgotten: an answer puts it all back
                    return
        if not reapers:
            self.make(grouped=self.grouped, webs=webs, fresh=webs if self.grouped else set())
            return
        self.reserved = self.reserved or self.front
        self.make(reapers, self.front, self.reserved, fresh=sounds if self.reserved else set())

    def free(self) -> None:
        """Every vCPU for each thread of this user but one that chose its own.

        Not only for the session's: Steam runs a game in a group of its own, and what outlives a game is
        no longer below its `reaper`. What fails is tried again at the next look.
        """
        if self.layout is None:
            return
        before = self.made
        try:
            self.make()
        except Exception as error:  # noqa: BLE001 - the end of a session goes on
            if before is not None:
                print(f"Kernarium: programs keep their vCPUs for now: {error!r}", flush=True)

    def make(
        self,
        reapers: set[tuple[int, int]] = frozenset(),
        front: bool = False,
        reserved: bool = False,
        grouped: bool = False,
        webs: set[int] = frozenset(),
        fresh: set[int] = frozenset(),
    ) -> None:
        """Walk the person's processes unless the last complete walk was for the same, met all of `fresh`
        and was made less than half a minute ago.

        Without games and without grouping every thread has every vCPU. A thread that could not be set, or
        that the passes keep finding new, is met again at the next look.
        """
        picture = (frozenset(reapers), front, reserved, grouped)
        due = time.monotonic() >= self.due
        if picture == self.made and fresh <= self.placed and not due:
            return
        self.made, self.seen = None, set()
        for _ in range(BINDING_PASSES):  # again, so that one begun during a pass is found
            if not self.walk(*picture, webs, due):
                self.made, self.placed = picture, frozenset(fresh)
                if due:
                    self.due = time.monotonic() + WALK_AGAIN_SECONDS
                self.given = {task: cpus for task, cpus in self.given.items() if task in self.seen}
                return

    def walk(
        self, reapers: frozenset, front: bool, reserved: bool, grouped: bool, webs: set[int], due: bool
    ) -> bool:
        """One pass over the person's processes; whether a thread had to change. `due`: the half-minute one."""
        game, units, others, mine = session_tree([pid for pid, _ in reapers], self.proc)
        if not reapers:
            web, other = self.groups if grouped else (self.every, self.every)
            sets = [([pid for pid in mine if pid in webs], web), ([pid for pid in mine if pid not in webs], other)]
        else:
            front_cpus, sound, rest = self.layout
            apart = [pid for pid in mine if pid not in game and pid not in units]
            if not front:  # also what a parted program started outside the session's group
                others = apart
            sets = [
                (sorted(game), front_cpus),
                (units, sound if reserved else self.every),
                (others, rest if front else self.every),
                ([pid for pid in apart if pid not in others], self.every),  # not parted, so given back
            ]
        changed = False
        for pids, cpus in sets:
            changed = self.place(pids, cpus, due) or changed
        return changed

    def place(self, pids: list[int], cpus: frozenset[int], due: bool) -> bool:
        """Give each thread of these processes `cpus` unless it chose its own; whether one had to change."""
        changed = False
        for pid in pids:
            # A process or a thread that has ended meanwhile is left out.
            with suppress(FileNotFoundError, ProcessLookupError):
                for task in map(int, os.listdir(f"{self.proc}/{pid}/task")):
                    self.seen.add(task)
                    try:
                        mask = os.sched_getaffinity(task)
                        last = self.given.get(task)
                        if mask not in self.ours if last is None else mask != last and not (due and mask in self.had):
                            continue
                        if mask != cpus:
                            os.sched_setaffinity(task, cpus)
                            changed = True
                        self.given[task] = cpus
                        if cpus != self.every:
                            self.had.add(cpus)
                    except (ProcessLookupError, PermissionError):
                        pass  # ended, or another user's
                    except OSError:
                        changed = True  # it is there and stays as it was: not made yet
        return changed


def session_affinity() -> Affinity | None:
    """The session's `Affinity`; None when the command line says no, or there are no vCPU masks to set."""
    if kernel_switch(AFFINITY_SWITCH) is False:
        return None
    try:
        cpus = os.sched_getaffinity(0)
    except (AttributeError, OSError):
        return None
    affinity = Affinity(
        cpus,
        GameScreen(),
        groups=kernel_switch(WEB_GROUP_SWITCH) is not False,
        early=kernel_switch(WEB_EARLY_SWITCH) is True,
    )
    # A supervisor that was killed leaves the sound, which outlives its session, where it had put it.
    affinity.release()
    return affinity


def run_session() -> int:
    steam = Path.home() / ".local/share/Steam"
    marker = steam / ".crash"
    reporter = Reporter(STEAM_PROGRESS)

    home = Path.home()
    vaapi = os.environ.get("KERNARIUM_CEF_VAAPI") == "1"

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
    client = reader = startup = affinity = None
    stages = Stages()
    unread = 0
    restarts = 0
    ready_reported = update_seen = keep_marker = False
    # The client said its first-start pages are complete (kept across its launches, so no launch after it
    # shows them again), whether the record is written yet, and when it is tried again.
    pages_complete = pages_saved = False
    save_at = 0.0
    log = steam / "logs/bootstrap_log.txt"
    try:
        for number in signals:
            signal.signal(number, terminate)
        publish_supervisor()
        affinity = session_affinity()
        stages.queue("steam-starting")
        stages.flush()
        while restarts < 4:
            try:
                code = await_client(steam / "steamrt64/steam", reporter)
            except OSError:
                reporter.error("failed")
                raise
            if code:
                reporter.error("failed")
                return code
            # The client is in place; until its own log says more, it is checking itself.
            reporter.checking()
            reader = LogReader(log)
            startup = Startup(time.monotonic())
            unread = reader.offset
            # Preserve unresolved repair from before launch, even across retries.
            keep_marker |= not marker_absent(marker)
            options = launch_options(home, vaapi, pages_complete)
            install_font_rule(home)
            install_font_rule(home, FONT_CACHE_RULE)
            remove_retired_font_rules(home)
            install_vulkan_loader_settings(home)
            first_start = TEST_OOBE in options
            pages = LogReader(steam / OOBE_LOG) if first_start else None
            try:
                client = start([STEAM_COMMAND, *options], env=session_environment(home))
            except OSError:
                reporter.error("failed")
                raise
            visible = False
            unparked_until = 0.0
            pages_end = None
            asks = 0

            def take(final: bool = False) -> None:
                nonlocal unread
                unread = reader.offset - len(reader.pending)
                for line in reader.lines(final):
                    change = startup.note(line, time.monotonic())
                    if change:
                        tell(reporter, change)

            def note_pages(final: bool = False) -> None:
                """The client's word that the pages are complete is kept at once, and its record written until it is.

                A line is read once: it is not lost by a record that cannot be written yet, nor by a client
                that ends in the same moment (`final` reads what it wrote last).
                """
                nonlocal pages_complete, pages_saved, pages_end, save_at
                if pages is not None and not pages_complete and any(OOBE_COMPLETE in line for line in pages.lines(final)):
                    pages_complete = True
                    pages_end = time.monotonic() + PAGES_END_SECONDS
                    if affinity is not None:
                        affinity.setup_done()
                if pages_complete and not pages_saved and time.monotonic() >= save_at:
                    # Written before the client restarts itself, so the pages are not shown again.
                    try:
                        record_first_start(home)
                        pages_saved = True
                    except OSError as error:
                        print(f"Kernarium: the first start was not recorded: {error}", flush=True)
                        save_at = time.monotonic() + SAVE_RETRY_SECONDS

            while True:
                stages.flush()
                take()
                note_pages()
                if client.poll() is not None:
                    take(final=True)
                    note_pages(final=True)
                    break
                if pages_end is not None and time.monotonic() >= pages_end:
                    if asks == PAGES_ASKS:
                        print("Kernarium: the client did not exit after the first start", flush=True)
                        take(final=True)
                        note_pages(final=True)
                        break
                    asks += 1
                    if exit_requestable():
                        ask_steam_to_exit()
                    pages_end = time.monotonic() + PAGES_ASK_SECONDS
                if not visible and time.monotonic() >= startup.deadline:
                    reporter.error("timeout")
                    stop(client)
                    return 1
                if not visible and big_picture_visible():
                    visible = True
                    first_visible = not ready_reported
                    ready_reported = True
                    mark_client(True)
                    if affinity is not None:
                        affinity.page_stands()
                    if first_visible:
                        reporter.close()
                        stages.queue("steam-ready")
                        stages.flush()
                    unparked_until = time.monotonic() + POINTER_SETTLE_SECONDS
                if visible and time.monotonic() < unparked_until:
                    try:
                        centre_parked_pointer()
                    except OSError:
                        pass
                if affinity is not None:
                    affinity.tick()
                time.sleep(0.5)
            if affinity is not None:
                affinity.release()  # a next client inherits this process's vCPUs
            update_seen |= bool(UPDATE_PHASES & startup.seen)
            keep_marker |= not reader.reliable or reader.identity is None
            mark_client(False)
            stop(client)  # whatever the client left running in its group
            if first_start and pages_complete:
                # However the client ended, with the pages complete the next one is the start without them: not a
                # restart the client asked for, so not one of those it may ask for. The next client would only pass
                # its command line to an instance that is still leaving, and exit; the session goes on only when
                # none is left.
                if not await_departure():
                    print("Kernarium: the client did not leave the session after the first start", flush=True)
                    reporter.error("failed")
                    return 1
                reporter.phase("launch")
                continue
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
                if not visible:
                    # A client that ends without ever showing a window leaves a blank screen: not a clean end.
                    reporter.error("failed")
                    return client.returncode or 1
                return client.returncode
            reporter.phase("launch")
            restarts += 1
        reporter.error("failed")
        return 1
    except SessionStop:
        if affinity is not None:
            affinity.release()  # the client and its game end with every vCPU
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
        stopping = True  # a signal from here on must not cut the cleanup short
        if affinity is not None:
            affinity.release()
        for number, handler in zip(signals, previous):
            signal.signal(number, handler)
        mark_client(False)
        if client is not None:
            stop(client)
        with suppress(OSError):
            (STEAM_PROGRESS / SUPERVISOR_PID).unlink(missing_ok=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--stop"]:
        stop_supervisor()
    else:
        raise SystemExit(main())
