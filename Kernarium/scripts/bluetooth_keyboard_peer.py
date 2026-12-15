# SPDX-License-Identifier: GPL-2.0-or-later
"""BlueZ HID keyboard for the device automation tests. See bluetooth-keyboard.py."""

import json
import os
import re
import select
import signal
import subprocess
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

from bluetooth_keyboard_guard import (
    ADAPTER,
    ADV,
    BLUEZ,
    CALL_TIMEOUT,
    DEVICE,
    GUARD,
    OBJECTS,
    PAIR_TIMEOUT,
    PROPS,
    RECOVERY_REQUIRED,
    ROW_TIMEOUT,
    Transport,
)
from bluetooth_keyboard_report import ALL_UP, REPORT_MAP, KeyboardReport

GATT = BLUEZ + ".GattManager1"
AGENTS = BLUEZ + ".AgentManager1"
AGENT = BLUEZ + ".Agent1"
SERVICE = BLUEZ + ".GattService1"
CHAR = BLUEZ + ".GattCharacteristic1"
DESC = BLUEZ + ".GattDescriptor1"
ADVERTISEMENT = BLUEZ + ".LEAdvertisement1"
APP_PATH = "/org/kernarium/test_keyboard"
ADV_PATH = APP_PATH + "/advertisement"
AGENT_PATH = APP_PATH + "/agent"
NAME = "Lab Keyboard"
APPEARANCE = 0x03C1
ADV_TIMEOUTS = {"proof": 45, "pair": PAIR_TIMEOUT, "reconnect": 120}


def uuid(short):
    return f"0000{short:04x}-0000-1000-8000-00805f9b34fb"


HID, BATTERY, DIS = (uuid(short) for short in (0x1812, 0x180F, 0x180A))
READ = ("read", "encrypt-read")
NOTIFY = READ + ("notify",)
WRITE = ("write", "write-without-response", "encrypt-write")
WRITE_COMMAND = ("write-without-response", "encrypt-write")


class Refused(dbus.DBusException):
    _dbus_error_name = BLUEZ + ".Error.Rejected"


class NotPermitted(dbus.DBusException):
    _dbus_error_name = BLUEZ + ".Error.NotPermitted"


class Attribute(dbus.service.Object):
    def __init__(self, bus, path, interface, **properties):
        super().__init__(bus, path)
        self.path = path
        self.interface = interface
        self.properties = dbus.Dictionary(properties, signature="sv")

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, interface):
        if interface != self.interface:
            raise NotPermitted()
        return self.properties


class Descriptor(Attribute):
    def __init__(self, bus, char, report_type):
        super().__init__(
            bus,
            char.path + "/reference",
            DESC,
            UUID=uuid(0x2908),
            Characteristic=dbus.ObjectPath(char.path),
            Flags=dbus.Array(READ, signature="s"),
        )
        self.value = dbus.ByteArray(bytes((0, report_type)))

    @dbus.service.method(DESC, in_signature="a{sv}", out_signature="ay")
    def ReadValue(self, options):
        return self.value[int(options.get("offset", 0)) :]


class Characteristic(Attribute):
    def __init__(self, bus, service, index, short, flags, value, size=None):
        super().__init__(
            bus,
            f"{service.path}/char{index}",
            CHAR,
            UUID=uuid(short),
            Service=dbus.ObjectPath(service.path),
            Flags=dbus.Array(flags, signature="s"),
            Handle=dbus.UInt16(0),
        )
        self.bluez = bus.get_name_owner(BLUEZ)
        self.value = value
        self.size = size
        self.notifying = False
        self.on_stop = None
        self.writes = 0

    @dbus.service.method(CHAR, in_signature="a{sv}", out_signature="ay")
    def ReadValue(self, options):
        return dbus.ByteArray(self.value[int(options.get("offset", 0)) :])

    @dbus.service.method(PROPS, in_signature="ssv", sender_keyword="sender")
    def Set(self, interface, name, value, sender):
        if sender != self.bluez or interface != CHAR or name != "Handle":
            raise NotPermitted()
        self.properties[name] = dbus.UInt16(value)

    @dbus.service.method(
        CHAR, in_signature="aya{sv}", out_signature="", byte_arrays=True, sender_keyword="sender"
    )
    def WriteValue(self, value, options, sender):
        if sender != self.bluez or self.size != len(value) or options.get("offset", 0):
            raise NotPermitted()
        if str(self.properties["UUID"]) in (uuid(0x2A4C), uuid(0x2A4E)) and value[0] not in (0, 1):
            raise NotPermitted()
        self.value = bytes(value)
        self.writes += 1

    @dbus.service.method(CHAR, sender_keyword="sender")
    def StartNotify(self, sender):
        if sender != self.bluez or "notify" not in self.properties["Flags"]:
            raise NotPermitted()
        self.notifying = True

    @dbus.service.method(CHAR, sender_keyword="sender")
    def StopNotify(self, sender):
        if sender != self.bluez:
            raise NotPermitted()
        self.notifying = False
        if self.on_stop:
            self.on_stop()

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    def publish(self, report):
        self.value = report
        if self.notifying:
            self.PropertiesChanged(CHAR, {"Value": dbus.ByteArray(report)}, [])


class Application(dbus.service.Object):
    def __init__(self, bus, existing_dis):
        super().__init__(bus, APP_PATH)
        self.attributes = []

        def service(name, identifier):
            obj = Attribute(
                bus, APP_PATH + "/" + name, SERVICE, UUID=identifier, Primary=dbus.Boolean(True)
            )
            self.attributes.append(obj)
            return obj

        def char(parent, short, flags, value=b"", size=None, reference=None):
            obj = Characteristic(bus, parent, len(self.attributes), short, flags, value, size)
            self.attributes.append(obj)
            if reference is not None:
                self.attributes.append(Descriptor(bus, obj, reference))
            return obj

        hid = service("hid", HID)
        char(hid, 0x2A4A, READ, b"\x11\x01\x00\x02")  # HID 1.11, normally connectable
        char(hid, 0x2A4B, READ, REPORT_MAP)
        char(hid, 0x2A4C, WRITE_COMMAND, size=1)  # Suspend / Exit Suspend
        self.protocol = char(hid, 0x2A4E, READ + WRITE_COMMAND, b"\x01", size=1)
        self.boot_input = char(hid, 0x2A22, NOTIFY, ALL_UP)
        self.boot_output = char(hid, 0x2A32, READ + WRITE, b"\x00", size=1)
        self.report_input = char(hid, 0x2A4D, NOTIFY, ALL_UP, reference=1)
        self.report_output = char(hid, 0x2A4D, READ + WRITE, b"\x00", size=1, reference=2)
        char(service("battery", BATTERY), 0x2A19, NOTIFY, b"\x64")
        # Some BlueZ configurations already serve a singular Device Information service.
        if not existing_dis:
            char(service("device_information", DIS), 0x2A50, READ, b"\x01\xff\xff\0\0\0\0")

    @dbus.service.method(OBJECTS, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {obj.path: {obj.interface: obj.properties} for obj in self.attributes}

    def input_characteristic(self):
        return self.boot_input if self.protocol.value == b"\x00" else self.report_input

    def publish(self, report):
        active = self.input_characteristic()
        active.publish(report)
        other = self.report_input if active is self.boot_input else self.boot_input
        other.value = report

    def outputs(self):
        return " ".join(
            f"{mode}_led_writes={char.writes} {mode}_leds=0x{char.value[0]:02x}"
            for mode, char in (("boot", self.boot_output), ("report", self.report_output))
        )


class Advertisement(Attribute):
    def __init__(self, bus, mode):
        props = dict(
            Type="broadcast" if mode == "proof" else "peripheral",
            ServiceUUIDs=dbus.Array([HID, BATTERY, DIS], signature="s"),
            LocalName=NAME,
            Appearance=dbus.UInt16(APPEARANCE),
            Timeout=dbus.UInt16(ADV_TIMEOUTS[mode]),
        )
        if mode == "pair":
            props["Discoverable"] = dbus.Boolean(True)
        super().__init__(bus, ADV_PATH, ADVERTISEMENT, **props)
        self.released = False

    @dbus.service.method(ADVERTISEMENT)
    def Release(self):
        self.released = True


class PairingAgent(dbus.service.Object):
    def __init__(self, bus, peer):
        super().__init__(bus, AGENT_PATH)
        self.peer = peer
        self.bluez = bus.get_name_owner(BLUEZ)

    @dbus.service.method(AGENT)
    def Release(self):
        pass

    @dbus.service.method(AGENT)
    def Cancel(self):
        pass

    @dbus.service.method(AGENT, in_signature="o", sender_keyword="sender")
    def RequestAuthorization(self, device, sender):
        self.authorize(device, sender)

    @dbus.service.method(AGENT, in_signature="ou", sender_keyword="sender")
    def RequestConfirmation(self, device, passkey, sender):
        self.authorize(device, sender)

    @dbus.service.method(AGENT, in_signature="os", sender_keyword="sender")
    def AuthorizeService(self, device, identifier, sender):
        if identifier != HID:
            raise Refused()
        self.authorize(device, sender)

    def authorize(self, device, sender):
        if sender != self.bluez:
            raise Refused()
        self.peer.authorize(device)


def objects(bus):
    root = bus.get_object(BLUEZ, "/")
    return root.GetManagedObjects(dbus_interface=OBJECTS, timeout=CALL_TIMEOUT)


class PairingEnded(ValueError):
    pass


class GuardLost(ValueError):
    pass


class InputEnded(ValueError):
    pass


class Guard:
    def __init__(self):
        self.process = subprocess.Popen(
            self.command("serve", str(os.getpid())),
            start_new_session=True,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            bufsize=0,
        )
        self.responses = Transport(self.process.stdout.fileno())
        self.ended = False
        os.set_blocking(self.process.stdin.fileno(), False)
        try:
            if self.read(24) != "ready":
                raise ValueError("cleanup owner could not reserve the controller")
        except BaseException:
            self.close_input()
            raise

    @staticmethod
    def command(*arguments):
        return ["/usr/bin/sudo", "-n", GUARD, *arguments]

    def close_input(self):
        self.process.stdin.close()
        self.process.stdout.close()

    def poll(self):
        self.responses.poll()
        if self.responses.pending.startswith(b'"pairing-ended"\n'):
            self.responses.line()
            self.ended = True

    def check(self):
        self.poll()
        if self.ended:
            raise PairingEnded()
        if self.responses.eof or self.process.poll() is not None:
            raise GuardLost("cleanup owner exited")

    def read(self, seconds, closing=False):
        deadline = time.monotonic() + seconds
        while True:
            self.poll()
            if self.ended and not closing:
                raise PairingEnded()
            line = self.responses.line()
            if line is not None:
                value = json.loads(line)
                if value == "recovery-required":
                    raise ValueError(RECOVERY_REQUIRED)
                return value
            if self.responses.eof:
                raise GuardLost("cleanup owner exited")
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([self.responses.fd], [], [], remaining)[0]:
                raise GuardLost("cleanup owner did not reply")

    def call(self, *command, timeout=CALL_TIMEOUT + 1, closing=False):
        if not closing:
            self.check()
        data = json.dumps(command, separators=(",", ":")).encode("ascii") + b"\n"
        fd = self.process.stdin.fileno()
        if not select.select([], [fd], [], CALL_TIMEOUT)[1]:
            raise GuardLost("cleanup owner input timed out")
        try:
            # All commands fit in PIPE_BUF.
            os.write(fd, data)
        except BrokenPipeError:
            raise GuardLost("cleanup owner exited") from None
        reply = self.read(timeout, closing=closing)
        if reply == ["error"]:
            raise ValueError("cleanup owner rejected the operation")
        return reply

    def close(self):
        try:
            restored = self.call("close", timeout=16, closing=True) == "restored"
        except ValueError:
            restored = False
        finally:
            self.close_input()
        if restored:
            self.process.wait(timeout=3)
        else:
            # The exporting bus is already closed. A fresh fixed helper can acquire the
            # journal even if the original process was killed mid-window.
            result = subprocess.run(
                self.command("recover"), stdin=subprocess.DEVNULL, capture_output=True, timeout=20
            )
            if result.returncode or result.stdout != b'"restored"\n':
                raise ValueError(RECOVERY_REQUIRED)


class Peer:
    def __init__(self, guard, stopping):
        self.guard = guard
        self.bus = dbus.SystemBus(private=True)
        self.context = GLib.MainContext.default()
        self.stopping = stopping
        tree = objects(self.bus)
        adapters = [(path, props) for path, props in tree.items() if ADAPTER in props]
        if len(adapters) != 1:
            raise ValueError("expected one BlueZ controller")
        self.path, props = adapters[0]
        self.adapter = self.bus.get_object(BLUEZ, self.path)
        self.props = dbus.Interface(self.adapter, PROPS)
        self.gatt = dbus.Interface(self.adapter, GATT)
        self.adv = dbus.Interface(self.adapter, ADV)
        self.agents = dbus.Interface(self.bus.get_object(BLUEZ, "/org/bluez"), AGENTS)
        self.report = KeyboardReport()
        self.mode = None
        self.app = None
        self.advertisement = None
        self.agent = None
        self.trace = False
        self.held = False
        self.before = self.snapshot()
        if not all(interface in props for interface in (GATT, ADV)) or "peripheral" not in props[
            ADAPTER
        ].get("Roles", []):
            raise ValueError("controller lacks BlueZ LE peripheral interfaces")

    def devices(self):
        return {
            path: props[DEVICE]
            for path, props in objects(self.bus).items()
            if DEVICE in props and props[DEVICE]["Adapter"] == self.path
        }

    def snapshot(self):
        adapter = self.props.GetAll(ADAPTER, timeout=CALL_TIMEOUT)
        keys = ("Powered", "Discoverable", "Discovering", "Pairable", "PairableTimeout", "Alias")
        snapshot = {key: adapter[key] for key in keys}
        snapshot["UUIDs"] = frozenset(adapter["UUIDs"])
        snapshot["ActiveInstances"] = self.props.Get(ADV, "ActiveInstances", timeout=CALL_TIMEOUT)
        devices = self.devices()
        snapshot["Paired"] = sum(bool(props["Paired"]) for props in devices.values())
        snapshot["Connected"] = sum(bool(props["Connected"]) for props in devices.values())
        return snapshot

    @staticmethod
    def status(state):
        fields = (
            "Powered",
            "Discoverable",
            "Discovering",
            "Pairable",
            "ActiveInstances",
            "Paired",
            "Connected",
        )
        return " ".join(f"{key}={int(state[key])}" for key in fields)

    def pump(self):
        for _ in range(16):
            if not self.context.iteration(False):
                break

    def register(self, method, path):
        # BlueZ queries our exported objects before replying to registration.
        result = []
        method(
            path,
            dbus.Dictionary({}, signature="sv"),
            timeout=CALL_TIMEOUT,
            reply_handler=lambda: result.append(None),
            error_handler=result.append,
        )
        deadline = time.monotonic() + CALL_TIMEOUT + 1
        while not result and time.monotonic() < deadline and not self.stopping():
            self.pump()
            time.sleep(0.01)
        if not result:
            raise ValueError("registration did not complete")
        if result[0] is not None:
            raise result[0]

    def start(self, mode, trace=False):
        if self.mode is not None:
            raise ValueError("keyboard already started")
        output = subprocess.run(
            ["btmgmt", "info"], capture_output=True, text=True, check=True, timeout=CALL_TIMEOUT
        ).stdout
        settings = re.findall(r"^\s*current settings:\s*([^\n]+)", output, re.M)
        if len(settings) != 1 or {"connectable", "advertising"} & set(settings[0].split()):
            raise ValueError("controller has global connectability or advertising enabled")
        if self.before["UUIDs"] & {HID, BATTERY}:
            raise ValueError("controller already offers HID or Battery")
        self.mode = mode
        self.trace = trace
        self.existing_dis = DIS in self.before["UUIDs"]
        self.app = Application(self.bus, self.existing_dis)
        for characteristic in (self.app.boot_input, self.app.report_input):
            characteristic.on_stop = self.reset_when_unsubscribed
        self.register(self.gatt.RegisterApplication, APP_PATH)
        active_uuids = set(self.props.Get(ADAPTER, "UUIDs", timeout=CALL_TIMEOUT))
        if not {HID, BATTERY, DIS} <= active_uuids:
            raise ValueError("BlueZ did not list the keyboard service UUIDs")
        if not all(
            char.properties["Handle"] for char in (self.app.boot_input, self.app.report_input)
        ):
            raise ValueError("BlueZ did not assign both input characteristic handles")
        if mode == "pair":
            self.agent = PairingAgent(self.bus, self)
            self.agents.RegisterAgent(AGENT_PATH, "NoInputNoOutput", timeout=CALL_TIMEOUT)
            self.agents.RequestDefaultAgent(AGENT_PATH, timeout=CALL_TIMEOUT)
            self.guard.call("pair")
        advertisement = self.advertise(mode)
        return (
            f"RegisterApplication ok UUIDs=1812,180f,180a "
            f"DIS={'native' if self.existing_dis else 'application'} {advertisement}"
        )

    def advertise(self, mode):
        if self.advertisement:
            self.advertisement.remove_from_connection()
        self.advertisement = Advertisement(self.bus, mode)
        self.register(self.adv.RegisterAdvertisement, ADV_PATH)
        now = self.snapshot()
        if now["ActiveInstances"] != 1:
            raise ValueError("BlueZ did not report exactly one active instance")
        if mode == "proof" and (now["Connected"] or now["Pairable"] or now["Discoverable"]):
            raise ValueError("controller changed during proof")
        return (
            f"RegisterAdvertisement ok appearance=0x{APPEARANCE:04x} "
            f"type={self.advertisement.properties['Type']} timeout={ADV_TIMEOUTS[mode]} "
            f"instances={int(now['ActiveInstances'])}"
        )

    def finish_pairing(self):
        self.guard.call("pair-done")
        if self.agent is not None:
            self.agents.UnregisterAgent(AGENT_PATH, timeout=CALL_TIMEOUT)
            self.agent.remove_from_connection()
            self.agent = None

    def reconnect(self, trace=False):
        if self.mode != "pair" or not any(
            not props["Connected"]
            and props.get("Bonded", props["Paired"])
            and self.guard.call("owned", path)
            for path, props in self.devices().items()
        ):
            raise ValueError("row-owned peer must be bonded and disconnected")
        self.finish_pairing()
        self.trace |= trace
        self.mode = "reconnect"
        return self.advertise("reconnect")

    def authorize(self, device):
        if (
            self.mode != "pair"
            or not self.advertisement
            or self.advertisement.released
            or not self.guard.call("authorize", str(device))
        ):
            raise Refused()

    def ready(self):
        if self.mode not in ("pair", "reconnect") or not self.app.input_characteristic().notifying:
            return False
        connected = [str(path) for path, props in self.devices().items() if props["Connected"]]
        return len(connected) == 1 and self.guard.call("owned", connected[0])

    def reset_when_unsubscribed(self):
        if not (self.app.boot_input.notifying or self.app.report_input.notifying):
            self.app.protocol.value = b"\x01"
            self.app.publish(self.report.clear())
            self.held = False

    def stop_advertising(self):
        if self.advertisement and not self.advertisement.released:
            self.adv.UnregisterAdvertisement(ADV_PATH, timeout=CALL_TIMEOUT)
            self.advertisement.released = True

    def disconnect(self, for_reconnect=False):
        self.stop_advertising()
        evidence = self.send_report(self.report.clear()) if self.ready() else "no release queued"
        self.guard.call("disconnect", for_reconnect)
        self.report.clear()
        if self.mode == "pair":
            self.finish_pairing()
        return evidence

    def release(self):
        try:
            if self.held and self.ready():
                return self.send_report(self.report.clear(), ending=True)
        except (ValueError, dbus.DBusException):
            pass
        return "not_queued"

    def send_report(self, report, ending=False):
        active = self.app.input_characteristic()
        if not active.notifying:
            raise ValueError("no bonded subscriber")
        if self.trace:
            if self.guard.call("arm", int(active.properties["Handle"]), report.hex()) is not True:
                raise ValueError("could not arm a unique report link")
        self.app.publish(report)
        self.held = report != ALL_UP
        if not self.trace:
            return "local notification queued"
        deadline = time.monotonic() + CALL_TIMEOUT
        tx = completed = False
        try:
            while time.monotonic() < deadline and (ending or not self.stopping()):
                self.pump()
                if self.guard.call("evidence")[1]:
                    break
                time.sleep(0.02)
            tx, completed = self.guard.call("finish")
        except (GuardLost, PairingEnded):
            # Publication already happened. Only a surviving trace can report HCI evidence.
            pass
        return (
            f"local notification queued hci_tx={int(tx)} "
            f"controller_completed={int(completed)} {self.app.outputs()}"
        )

    def run_command(self, command, deadline):
        match command.split():
            case ["start", mode] if mode in ("proof", "pair"):
                return self.start(mode)
            case ["start", "pair", "trace"]:
                return self.start("pair", trace=True)
            case ["reconnect"]:
                return self.reconnect()
            case ["reconnect", "trace"]:
                return self.reconnect(trace=True)
            case ["outputs"] if self.app is not None:
                return self.app.outputs()
            case ["wait", seconds] if (
                seconds.isascii() and seconds.isdigit() and 1 <= int(seconds) <= PAIR_TIMEOUT
            ):
                end = min(deadline, time.monotonic() + int(seconds))
                while time.monotonic() < end:
                    if self.stopping():
                        raise InputEnded(
                            "command input ended while waiting for bonded subscription"
                        )
                    self.pump()
                    if self.ready():
                        self.stop_advertising()
                        self.finish_pairing()
                        return "subscribed"
                    time.sleep(0.05)
                raise ValueError("timed out waiting for bonded subscription")
            case [event, usage] if event in ("down", "up"):
                if not self.ready():
                    raise ValueError("no bonded subscriber")
                try:
                    report = self.report.update(int(usage, 0), event == "down")
                except ValueError:
                    raise ValueError("invalid keyboard usage") from None
                return self.send_report(report)
            case ["all-up"]:
                if not self.ready():
                    raise ValueError("no bonded subscriber")
                return self.send_report(self.report.clear())
            case ["disconnect"] if self.mode in ("pair", "reconnect"):
                evidence = self.disconnect(for_reconnect=self.mode == "pair")
                return "disconnected " + evidence
            case ["forget"] if self.mode in ("pair", "reconnect"):
                self.disconnect()
                self.guard.call("forget")
                return "bond removed"
            case _:
                raise ValueError("invalid command")


def run():
    DBusGMainLoop(set_as_default=True)
    interrupted = False
    transport = Transport(0)

    def stop(_signum, _frame):
        nonlocal interrupted
        interrupted = True

    def stopping():
        guard.check()
        return interrupted or transport.poll()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGHUP, stop)
    signal.signal(signal.SIGINT, stop)
    guard = Guard()
    peer = None
    deadline = time.monotonic() + ROW_TIMEOUT
    stopped = False
    ended = None
    release = "not_queued"
    try:
        peer = Peer(guard, stopping)
        print("ok ready " + Peer.status(peer.before), flush=True)
        while time.monotonic() < deadline and not stopping():
            peer.pump()
            line = transport.line()
            if line == b"stop":
                stopped = True
                break
            if line is None:
                select.select([transport.fd, guard.responses.fd], [], [], 0.05)
            else:
                if len(line) > 128 or not line.isascii():
                    raise ValueError("invalid protocol line")
                result = peer.run_command(line.decode("ascii"), deadline)
                print("ok " + result, flush=True)
    except PairingEnded:
        ended = "pairing window ended"
    except GuardLost:
        ended = "cleanup owner exited"
    except InputEnded:
        pass
    finally:
        try:
            if peer:
                try:
                    if ended is None:
                        release = peer.release()
                finally:
                    # BlueZ removes objects when the exporting bus closes.
                    peer.bus.close()
        finally:
            guard.close()
    if ended:
        print(f"error {ended} baseline_match=1", flush=True)
        return 1
    status = "stopped" if stopped else "ended"
    print(f"ok {status} baseline_match=1 release={release}", flush=True)
    return int(not stopped)


def main():
    try:
        return run()
    except dbus.DBusException as error:
        print("error " + error.get_dbus_name(), flush=True)
    except ValueError as error:
        print("error " + str(error), flush=True)
    except (OSError, subprocess.SubprocessError):
        print("error keyboard transport or helper command failed", flush=True)
    return 1
