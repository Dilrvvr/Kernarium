# SPDX-License-Identifier: GPL-2.0-or-later
"""Track inbound LE links and attribute HID notifications in an HCI monitor stream."""

from collections import deque
from dataclasses import dataclass, field
import struct


def u16(data, offset=0):
    return struct.unpack_from("<H", data, offset)[0]


def identity(address, kind):
    return ":".join(f"{byte:02X}" for byte in address[::-1]), ("random" if kind & 1 else "public")


@dataclass(eq=False)
class Link:
    peripheral: bool
    started: int
    identities: set
    outstanding: deque = field(default_factory=deque)
    fragments: dict = field(default_factory=dict)
    requests: dict = field(default_factory=dict)
    channels: set = field(default_factory=set)
    sdus: dict = field(default_factory=dict)
    uncertain: bool = False
    ended: bool = False


@dataclass
class Packet:
    credited: bool = False


@dataclass
class PDU:
    size: int
    cid: int
    value: bytes
    token: object
    packets: list


@dataclass
class Expectation:
    link: Link
    attribute: int
    value: bytes
    armed: int
    packets: list = None
    ambiguous: bool = False


class NotificationTrace:
    """A controller credit covers an ACL packet, which may carry only part of an ATT value."""

    def __init__(self, observe=lambda link: None):
        self.links = {}
        self.expected = None
        self.loss = False
        self.observe = observe

    def arm(self, peer, attribute, value, stamp):
        self.finish()
        self.expected = None
        matches = [
            link for link in self.links.values() if link.peripheral and peer in link.identities
        ]
        if (
            not self.loss
            and len(self.links) == len(matches) == 1
            and attribute
            and not matches[0].uncertain
        ):
            self.expected = Expectation(matches[0], attribute, value, stamp)
            return True
        return False

    def result(self):
        expected = self.expected
        if (
            not expected
            or self.loss
            or expected.ambiguous
            or expected.link.uncertain
            or not expected.packets
        ):
            return False, False
        return True, all(packet.credited for packet in expected.packets)

    def finish(self):
        result = self.result()
        if self.expected and not result[1]:
            # A later transmission of a timed-out value must never satisfy a new command.
            self.expected.link.uncertain = True
        self.expected = None
        return result

    def feed(self, opcode, data, stamp):
        if opcode == 3:
            self.event(data, stamp)
        elif opcode in (4, 5):
            self.acl(opcode == 4, data, stamp)

    def event(self, data, stamp):
        if len(data) < 2 or len(data) != data[1] + 2:
            self.loss = True
            return
        event, body = data[0], data[2:]
        if event == 0x3E and len(body) >= 12 and body[0] in (0x01, 0x0A, 0x29) and body[1] == 0:
            handle = u16(body, 2)
            if handle in self.links:
                self.loss = True
            addresses = {identity(body[6:12], body[5])}
            if body[0] != 0x01 and len(body) >= 24 and any(body[18:24]):
                addresses.add(identity(body[18:24], 1))
            link = Link(body[4] == 1, stamp, addresses)
            if self.expected and not self.result()[1]:
                self.expected.ambiguous = True
            self.links[handle] = link
            self.observe(link)
        elif event == 0x05 and len(body) == 4 and body[0] == 0:
            link = self.links.pop(u16(body, 1), None)
            if link is not None:
                link.ended = True
        elif event == 0x13:
            if not body or len(body) != 1 + 4 * body[0]:
                self.loss = True
                return
            for cursor in range(1, len(body), 4):
                link = self.links.get(u16(body, cursor))
                if link is None:
                    continue
                count = u16(body, cursor + 2)
                if count > len(link.outstanding):
                    self.loss = True
                    return
                for _ in range(count):
                    link.outstanding.popleft().credited = True

    def acl(self, tx, data, stamp):
        if len(data) < 4 or len(data) != 4 + u16(data, 2):
            self.loss = True
            return
        header = u16(data)
        link = self.links.get(header & 0xFFF)
        if link is None:
            return
        packet = Packet()
        if tx:
            if len(link.outstanding) == 1024:
                self.loss = True
                return
            link.outstanding.append(packet)
        payload = data[4:]
        if header >> 12 & 3 == 1:
            pdu = link.fragments.get(tx)
            if pdu is None:
                link.uncertain = True
                return
            pdu.value += payload
            pdu.packets.append(packet)
        else:
            if len(payload) < 4 or tx in link.fragments:
                link.uncertain = True
                return
            token = None
            if tx and self.expected and self.expected.link is link and stamp > self.expected.armed:
                token = self.expected
            pdu = PDU(u16(payload), u16(payload, 2), payload[4:], token, [packet])
            link.fragments[tx] = pdu
        if len(pdu.value) >= pdu.size:
            del link.fragments[tx]
            if len(pdu.value) == pdu.size:
                self.l2cap(link, tx, pdu)
            else:
                link.uncertain = True

    def l2cap(self, link, tx, pdu):
        cid, value = pdu.cid, pdu.value
        if cid == 6 and not tx and len(value) == 8 and value[0] == 0x09:
            # SMP Identity Address Information associates the resolved address with this link.
            link.identities.add(identity(value[2:], value[1]))
            self.observe(link)
        elif cid == 5:
            self.signalling(link, tx, value)
        elif cid == 4:
            self.notification(link, pdu, value)
        elif (tx, cid) in link.channels:
            self.credit_frame(link, tx, pdu)

    def credit_frame(self, link, tx, pdu):
        key = tx, pdu.cid
        if key in link.sdus:
            sdu = link.sdus[key]
            sdu.value += pdu.value
            sdu.packets.extend(pdu.packets)
        elif len(pdu.value) >= 2:
            sdu = PDU(u16(pdu.value), pdu.cid, pdu.value[2:], pdu.token, pdu.packets)
            link.sdus[key] = sdu
        else:
            link.uncertain = True
            return
        if len(sdu.value) >= sdu.size:
            del link.sdus[key]
            if len(sdu.value) == sdu.size:
                self.notification(link, sdu, sdu.value)
            else:
                link.uncertain = True

    def signalling(self, link, tx, data):
        while len(data) >= 4:
            code, identifier = data[:2]
            size = u16(data, 2)
            body, data = data[4 : 4 + size], data[4 + size :]
            if len(body) != size:
                return
            if code == 0x17 and 10 <= size <= 18 and size % 2 == 0 and u16(body) == 0x27:
                link.requests[tx, identifier] = body[8:]
            elif code == 0x18:
                request = link.requests.pop((not tx, identifier), None)
                if request and size == 8 + len(request) and u16(body, 6) == 0:
                    for offset in range(0, len(request), 2):
                        source, destination = u16(request, offset), u16(body, 8 + offset)
                        if source >= 0x40 and destination >= 0x40:
                            link.channels.update(((tx, source), (not tx, destination)))
            elif code in (0x06, 0x07) and size == 4:
                request_tx = tx == (code == 0x06)
                for key in ((request_tx, u16(body)), (not request_tx, u16(body, 2))):
                    link.channels.discard(key)
                    link.sdus.pop(key, None)

    def notification(self, link, pdu, data):
        if not data or not pdu.token or pdu.token is not self.expected:
            return
        expected = self.expected
        if link.uncertain:
            expected.ambiguous = True
            return
        if data[0] == 0x1B and len(data) >= 3:
            values = [(u16(data, 1), data[3:])]
        elif data[0] == 0x23:
            body = data[1:]
            values = []
            while body:
                if len(body) < 4 or len(body) < 4 + u16(body, 2):
                    expected.ambiguous = True
                    return
                size = u16(body, 2)
                values.append((u16(body), body[4 : 4 + size]))
                body = body[4 + size :]
        else:
            return
        matches = values.count((expected.attribute, expected.value))
        if matches > 1 or (matches and expected.packets):
            expected.ambiguous = True
        elif matches:
            expected.packets = pdu.packets
