#!/usr/bin/python3 -EsB
# SPDX-License-Identifier: GPL-2.0-or-later
"""Own one keyboard row's mutations independently of the exporting SSH process."""

import ctypes
import fcntl
import hashlib
import json
import os
from pathlib import Path
import select
import secrets
import signal
import socket
import stat
import struct
import sys
import time

from bluetooth_keyboard_trace import NotificationTrace

BLUEZ = "org.bluez"
PROPS = "org.freedesktop.DBus.Properties"
OBJECTS = "org.freedesktop.DBus.ObjectManager"
ADAPTER = BLUEZ + ".Adapter1"
DEVICE = BLUEZ + ".Device1"
ADV = BLUEZ + ".LEAdvertisingManager1"
CALL_TIMEOUT = 4
PAIR_TIMEOUT = 180
ROW_TIMEOUT = 900
RESTORE_TIMEOUT = 12
GUARD = "/usr/local/libexec/kernarium-bluetooth-keyboard/bluetooth_keyboard_guard.py"
STATE_DIR = Path("/var/lib/bluetooth/kernarium-keyboard-row")
LEGACY_STATE = Path("/run/kernarium-bluetooth-keyboard/state.json")
RECOVERY_REQUIRED = "previous keyboard row could not be recovered"
ADAPTER_FIELDS = (
    "Address",
    "Powered",
    "Discoverable",
    "Discovering",
    "Alias",
    "Pairable",
    "PairableTimeout",
    "UUIDs",
    "ActiveInstances",
)
RETRYABLE = {
    BLUEZ + ".Error." + reason for reason in ("Busy", "InProgress", "DoesNotExist", "NotConnected")
}
RETRYABLE.add("org.freedesktop.DBus.Error.NoReply")


class Transport:
    """Read complete commands while allowing a pending operation to notice EOF."""

    def __init__(self, fd):
        self.fd = fd
        self.pending = b""
        self.eof = False

    def poll(self):
        if not self.eof and select.select([self.fd], [], [], 0)[0]:
            chunk = os.read(self.fd, 4096)
            self.eof = not chunk
            self.pending += chunk
            if len(self.pending) > 8192:
                raise ValueError("protocol input overflow")
        return self.eof

    def line(self):
        if b"\n" not in self.pending:
            return None
        line, self.pending = self.pending.split(b"\n", 1)
        return line


class Journal:
    def __init__(self, directory):
        directory.mkdir(mode=0o700, exist_ok=True)
        info = directory.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise ValueError("unsafe keyboard state directory")
        self.path = directory / "state.json"
        self.temp = directory / "state.tmp"
        self.directory = directory
        self.sync_directory(directory.parent)
        self.lock = os.open(directory / "lock", os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
        try:
            fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BaseException:
            os.close(self.lock)
            raise

    def read(self):
        return json.loads(self.path.read_bytes()) if self.path.exists() else None

    @staticmethod
    def sync_directory(path):
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)

    def save(self, value):
        fd = os.open(self.temp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(value, stream)
            stream.flush()
            os.fsync(stream.fileno())
        self.temp.replace(self.path)
        self.sync_directory(self.directory)

    def clear(self):
        self.temp.unlink(missing_ok=True)
        self.path.unlink(missing_ok=True)
        self.sync_directory(self.directory)


def bonded(props):
    return bool(props.get("Paired") or props.get("Bonded"))


def peer_identity(props):
    return [str(props["Address"]).upper(), str(props["AddressType"])]


def saved_bonds(devices):
    return {
        path: [*peer_identity(props), bool(props["Trusted"])]
        for path, props in devices.items()
        if bonded(props)
    }


def daemon_error(error):
    return getattr(error, "get_dbus_name", lambda: "")()


class Row:
    def __init__(self, bluez, journal):
        self.bluez = bluez
        self.journal = journal
        self.state = journal.read()
        self.first_link = None
        self.second_link = False
        self.pair_closed = False

    def begin(self):
        if self.state is not None:
            raise ValueError("previous keyboard row still needs recovery")
        adapter, devices = self.bluez.snapshot()
        if (
            not adapter["Powered"]
            or any(
                adapter[key]
                for key in ("Pairable", "Discoverable", "Discovering", "ActiveInstances")
            )
            or any(props["Connected"] for props in devices.values())
        ):
            raise ValueError("controller must be powered and idle")
        self.state = dict(
            salt=secrets.token_hex(32), opened=None, witnessed=[], owned=None, trust=None
        )
        self.state.update(
            before=self.digest(adapter),
            controller=self.digest(adapter["Address"]),
            pairable=adapter["Pairable"],
            timeout=adapter["PairableTimeout"],
            bonds=self.bonds(devices),
        )
        self.save()

    def digest(self, value):
        data = json.dumps(value, sort_keys=True, separators=(",", ":")).encode()
        return hashlib.sha256(bytes.fromhex(self.state["salt"]) + data).hexdigest()

    def bonds(self, devices):
        return {
            self.digest(path): [self.digest(info[:2]), info[2]]
            for path, info in saved_bonds(devices).items()
        }

    def save(self):
        self.journal.save(self.state)

    def open_pairing(self, now):
        if self.state["opened"] is not None:
            raise ValueError("pairing was already opened")
        self.state["opened"] = now
        self.save()
        self.bluez.set_adapter("PairableTimeout", PAIR_TIMEOUT)
        self.bluez.set_adapter("Pairable", True)

    def observe(self, link):
        opened = self.state["opened"]
        if (
            not link.peripheral
            or self.pair_closed
            or opened is None
            or not opened <= link.started <= opened + PAIR_TIMEOUT * 10**9
        ):
            return
        if self.first_link is None:
            self.first_link = link
        if self.first_link is not link:
            self.second_link = True
            return
        identities = sorted(self.digest(list(identity)) for identity in link.identities)
        if identities != self.state["witnessed"]:
            self.state["witnessed"] = identities
            self.save()

    def window_ended(self):
        if self.pair_closed:
            return False
        if self.second_link:
            return True
        if not self.first_link or not self.first_link.ended:
            return False
        _, devices = self.bluez.snapshot()
        path = self.owned(devices)
        if path is not None and devices[path].get("Bonded", devices[path]["Paired"]):
            return False
        return True

    def candidate(self, path, props):
        identity = self.digest(peer_identity(props))
        return (
            self.digest(path) not in self.state["bonds"]
            and all(identity != old[0] for old in self.state["bonds"].values())
            and identity in self.state["witnessed"]
        )

    def owned(self, devices):
        entry = self.state["owned"]
        if entry is None:
            matches = [
                path
                for path, props in devices.items()
                if bonded(props) and self.candidate(path, props)
            ]
            if len(matches) != 1:
                return None
            path = matches[0]
            entry = self.state["owned"] = [
                self.digest(path),
                self.digest(peer_identity(devices[path])),
            ]
            self.save()
        return next(
            (
                path
                for path, props in devices.items()
                if self.candidate(path, props)
                and entry == [self.digest(path), self.digest(peer_identity(props))]
            ),
            None,
        )

    def close_pairing(self, adapter=None):
        if self.state["opened"] is None:
            return
        if adapter is None:
            adapter, _ = self.bluez.snapshot()
        if self.digest(adapter["Address"]) != self.state["controller"]:
            raise ValueError("controller changed during the row")
        for key, saved in (("Pairable", "pairable"), ("PairableTimeout", "timeout")):
            if adapter[key] != self.state[saved]:
                self.bluez.set_adapter(key, self.state[saved])
        self.pair_closed = True

    def disconnect(self, reconnect):
        _, devices = self.bluez.snapshot()
        path = self.owned(devices)
        if path is None or not bonded(devices[path]):
            raise ValueError("no row-owned bond")
        if not devices[path]["Connected"]:
            return
        if reconnect and not devices[path]["Trusted"]:
            if self.state["trust"] is None:
                self.state["trust"] = devices[path]["Trusted"]
                self.save()
            self.bluez.set_trust(path, True)
        self.bluez.disconnect(path)

    def forget(self, devices):
        path = self.owned(devices)
        if path is None:
            return False
        original = self.state["trust"]
        if original is not None and devices[path]["Trusted"] != original:
            self.bluez.set_trust(path, original)
        if bonded(devices[path]):
            self.bluez.remove(path)
            return True
        return False

    def restore(self, drain=lambda: None):
        deadline = time.monotonic() + RESTORE_TIMEOUT
        self.bluez.deadline = deadline
        try:
            self.restore_until(deadline, drain)
        finally:
            self.bluez.deadline = None

    def restore_until(self, deadline, drain):
        pairing_restored = False
        quiet_since = None
        while time.monotonic() < deadline:
            drain()
            try:
                adapter, devices = self.bluez.snapshot()
                if self.digest(adapter["Address"]) != self.state["controller"]:
                    raise ValueError("controller changed during the row")
                if not pairing_restored:
                    self.close_pairing(adapter)
                    pairing_restored = True
                if not self.forget(devices):
                    connected = [
                        (path, props) for path, props in devices.items() if props["Connected"]
                    ]
                    if len(connected) == 1 and self.candidate(*connected[0]):
                        self.bluez.disconnect(connected[0][0])
                    matched = (
                        not connected
                        and self.digest(adapter) == self.state["before"]
                        and self.bonds(devices) == self.state["bonds"]
                    )
                else:
                    matched = False
            except Exception as error:
                # After an exporter dies, BlueZ may still be disabling its advertisement.
                if daemon_error(error) not in RETRYABLE:
                    raise
                matched = False
            if matched:
                if quiet_since is None:
                    quiet_since = time.monotonic()
                elif time.monotonic() - quiet_since >= 0.2:
                    self.journal.clear()
                    self.state = None
                    return
            else:
                quiet_since = None
            time.sleep(0.05)
        raise ValueError("controller baseline could not be restored")


class BlueZ:
    def __init__(self):
        import dbus

        self.dbus = dbus
        self.deadline = None
        self.bus = dbus.SystemBus(private=True)
        self.root = self.bus.get_object(BLUEZ, "/")
        tree = self.objects()
        paths = [path for path, interfaces in tree.items() if ADAPTER in interfaces]
        if len(paths) != 1 or ADV not in tree[paths[0]]:
            raise ValueError("expected one BlueZ LE controller")
        self.path = paths[0]
        self.index = int(self.path.rsplit("/hci", 1)[1])
        self.adapter = self.bus.get_object(BLUEZ, self.path)
        self.props = dbus.Interface(self.adapter, PROPS)

    def objects(self):
        return self.root.GetManagedObjects(dbus_interface=OBJECTS, timeout=self.timeout())

    def timeout(self):
        if self.deadline is None:
            return CALL_TIMEOUT
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise ValueError("controller restore deadline expired")
        return min(CALL_TIMEOUT, remaining)

    def snapshot(self):
        tree = self.objects()
        adapter = tree[self.path][ADAPTER]
        state = {key: adapter[key] for key in ADAPTER_FIELDS if key != "ActiveInstances"}
        state["UUIDs"] = sorted(adapter["UUIDs"])
        state["Address"] = str(adapter["Address"])
        state["ActiveInstances"] = int(tree[self.path][ADV]["ActiveInstances"])
        for key in ("Powered", "Discoverable", "Discovering", "Pairable"):
            state[key] = bool(state[key])
        devices = {}
        for path, interfaces in tree.items():
            if DEVICE in interfaces and interfaces[DEVICE]["Adapter"] == self.path:
                props = interfaces[DEVICE]
                devices[str(path)] = {**props, "Trusted": bool(props["Trusted"])}
        return state, devices

    def set_adapter(self, key, value):
        value = self.dbus.UInt32(value) if key == "PairableTimeout" else self.dbus.Boolean(value)
        self.props.Set(ADAPTER, key, value, timeout=self.timeout())

    def set_trust(self, path, value):
        obj = self.bus.get_object(BLUEZ, path)
        obj.Set(
            DEVICE,
            "Trusted",
            self.dbus.Boolean(value),
            dbus_interface=PROPS,
            timeout=self.timeout(),
        )

    def disconnect(self, path):
        obj = self.bus.get_object(BLUEZ, path)
        obj.Disconnect(dbus_interface=DEVICE, timeout=self.timeout())

    def remove(self, path):
        self.adapter.RemoveDevice(path, dbus_interface=ADAPTER, timeout=self.timeout())


class Monitor:
    SO_TIMESTAMPNS = 35
    SO_RXQ_OVFL = 40

    def __init__(self, index, observe):
        self.trace = NotificationTrace(observe)
        self.index = index
        self.socket = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI)
        # Linux SO_TIMESTAMPNS gives the enqueue time even for frames drained after arming.
        self.socket.setsockopt(socket.SOL_SOCKET, self.SO_TIMESTAMPNS, 1)
        self.socket.setsockopt(socket.SOL_SOCKET, self.SO_RXQ_OVFL, 1)
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
        address = struct.pack("=HHH", socket.AF_BLUETOOTH, 0xFFFF, 2)
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.bind(self.socket.fileno(), address, len(address)) < 0:
            raise OSError(ctypes.get_errno(), "could not bind HCI monitor")
        self.socket.setblocking(False)

    def drain(self):
        for _ in range(512):
            try:
                frame, ancillary, flags, _ = self.socket.recvmsg(65542, 256)
            except BlockingIOError:
                return
            if len(frame) < 6 or flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC):
                self.trace.loss = True
                continue
            stamp = None
            for level, kind, value in ancillary:
                if level != socket.SOL_SOCKET:
                    continue
                if kind == self.SO_RXQ_OVFL and any(value):
                    self.trace.loss = True
                elif kind == self.SO_TIMESTAMPNS and len(value) == struct.calcsize("@ll"):
                    seconds, nanos = struct.unpack("@ll", value)
                    stamp = seconds * 10**9 + nanos
            opcode, index, length = struct.unpack_from("<HHH", frame)
            if index != self.index or opcode not in (3, 4, 5):
                continue
            if stamp is not None and len(frame) == length + 6:
                self.trace.feed(opcode, frame[6:], stamp)
            else:
                self.trace.loss = True
        self.trace.loss = True


class Process:
    """A pidfd binds cleanup signals to the exporting process's original generation."""

    def __init__(self, pid):
        self.fd = os.pidfd_open(pid)

    def kill(self):
        try:
            signal.pidfd_send_signal(self.fd, signal.SIGKILL)
        except ProcessLookupError:
            pass


def operate(row, monitor, line):
    match json.loads(line):
        case ["pair"]:
            row.open_pairing(time.time_ns())
        case ["pair-done"]:
            row.close_pairing()
        case ["authorize", path]:
            _, devices = row.bluez.snapshot()
            return not row.pair_closed and path in devices and row.candidate(path, devices[path])
        case ["owned", path]:
            _, devices = row.bluez.snapshot()
            return row.owned(devices) == path and bool(
                devices[path].get("Bonded", devices[path]["Paired"])
            )
        case ["disconnect", bool() as reconnect]:
            row.disconnect(reconnect)
        case ["forget"]:
            _, devices = row.bluez.snapshot()
            if not row.forget(devices):
                raise ValueError("no row-owned bond")
        case ["arm", int() as attribute, str() as report] if (
            0 < attribute <= 0xFFFF and len(report) == 16
        ):
            _, devices = row.bluez.snapshot()
            path = row.owned(devices)
            if path is None or not devices[path]["Connected"]:
                raise ValueError("no connected row-owned bond")
            monitor.drain()
            return monitor.trace.arm(
                tuple(peer_identity(devices[path])),
                attribute,
                bytes.fromhex(report),
                time.time_ns(),
            )
        case ["evidence"]:
            return monitor.trace.result()
        case ["finish"]:
            return monitor.trace.finish()
        case _:
            raise ValueError("invalid cleanup command")


def serve(row, monitor, exporter, transport, reply, deadline):
    closing = False
    ended = False
    try:
        while time.monotonic() < deadline:
            monitor.drain()
            if transport.poll() or select.select([exporter.fd], [], [], 0)[0]:
                break
            if not ended and row.window_ended():
                reply("pairing-ended")
                ended = True
                deadline = min(deadline, time.monotonic() + 2)
                try:
                    row.close_pairing()
                except Exception as error:
                    if daemon_error(error) not in RETRYABLE:
                        raise
            line = transport.line()
            if line == b'["close"]':
                closing = True
                break
            if line is not None and not ended:
                try:
                    result = operate(row, monitor, line)
                except Exception as error:
                    name = daemon_error(error)
                    if not isinstance(error, ValueError) and not name.startswith(
                        ("org.bluez.Error.", "org.freedesktop.DBus.Error.")
                    ):
                        raise
                    reply(["error"])
                else:
                    reply(result)
            else:
                select.select([transport.fd, exporter.fd, monitor.socket], [], [], 0.05)
    finally:
        if not closing:
            exporter.kill()
        row.restore(monitor.drain)
    if closing:
        reply("restored")


def exporter_parent(pid):
    # Limit signalling to the invoking user's exporter, through sudo's parent chain.
    caller = int(os.environ["SUDO_UID"])
    if pid <= 1 or Path(f"/proc/{pid}").stat().st_uid != caller:
        raise ValueError("invalid exporter process")
    parent = os.getppid()
    for _ in range(8):
        if parent == pid:
            return Process(pid)
        if parent <= 1:
            break
        stat = Path(f"/proc/{parent}/stat").read_text().rsplit(")", 1)[1].split()
        parent = int(stat[1])
    raise ValueError("invalid exporter process")


def reply(value):
    print(json.dumps(value, separators=(",", ":")), flush=True)


def recover(row):
    if row.state is not None:
        try:
            row.restore()
        except Exception:
            raise ValueError(RECOVERY_REQUIRED) from None


def run(exporter):
    os.umask(0o077)
    if os.geteuid() != 0:
        raise ValueError("cleanup requires root")
    # The control pipe and the pidfd detect exporter death even without an SSH signal.
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    journal = Journal(STATE_DIR)
    try:
        if LEGACY_STATE.exists():
            raise ValueError(RECOVERY_REQUIRED)
        row = Row(BlueZ(), journal)
        recover(row)
        if exporter is None:
            reply("restored")
            return
        monitor = Monitor(row.bluez.index, row.observe)
        transport = Transport(0)
        row.begin()

        # Handshake failure still goes through the cleanup owner.
        deadline = time.monotonic() + ROW_TIMEOUT
        try:
            reply("ready")
        except OSError:
            row.restore(monitor.drain)
            raise
        serve(row, monitor, exporter, transport, reply, deadline)
    finally:
        os.close(journal.lock)


def main(args):
    try:
        match args:
            case ["recover"]:
                run(None)
            case ["serve", pid] if pid.isascii() and pid.isdecimal() and len(pid) <= 10:
                exporter = exporter_parent(int(pid))
                try:
                    run(exporter)
                finally:
                    os.close(exporter.fd)
            case _:
                raise ValueError("invalid helper arguments")
    except Exception as error:
        reply("recovery-required" if str(error) == RECOVERY_REQUIRED else ["error"])
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
