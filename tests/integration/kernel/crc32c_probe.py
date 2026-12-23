#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Guest probe: the kernel's CRC32C is the CRC-32C of every buffer.

It asks the kernel's "crc32c" hash through AF_ALG, which hashes the program's
own pages in place, so an odd address in the program is an odd address in the
kernel.  It checks the published check value, every length from 0 to 4096 at
odd addresses against a table-driven reference, seeds other than the default,
and data hashed in two parts.  It also reports how fast the kernel hashes.
Prints one line per check and exits with the number of failures.
"""

import ctypes
import random
import socket
import struct
import time

failures = 0
CHECK_INPUT = b"123456789"
CHECK_VALUE = 0xE3069283  # CRC-32C of "123456789"
LONGEST = 4096
OFFSETS = (1, 3, 5, 7)
SEEDS = (0x00000000, 0x00000001, 0xDEADBEEF)


def check(condition, message):
    global failures
    print(("ok   " if condition else "FAIL ") + message)
    if not condition:
        failures += 1


def table_of(polynomial):
    table = []
    for index in range(256):
        value = index
        for _ in range(8):
            value = (value >> 1) ^ (polynomial if value & 1 else 0)
        table.append(value)
    return table


TABLE = table_of(0x82F63B78)


def states(seed, data):
    """The raw CRC register after each prefix of data, the seed first."""
    value = seed
    result = [value]
    for byte in data:
        value = TABLE[(value ^ byte) & 0xFF] ^ (value >> 8)
        result.append(value)
    return result


def digest_of(state):
    """What the hash reports for a register value."""
    return struct.pack("<I", state ^ 0xFFFFFFFF)


def hasher(seed=None):
    listener = socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET, 0)
    listener.bind(("hash", "crc32c"))
    if seed is not None:
        listener.setsockopt(socket.SOL_ALG, socket.ALG_SET_KEY, struct.pack("<I", seed))
    operation, _ = listener.accept()
    listener.close()
    return operation


def digest(operation, view):
    operation.send(view)
    return operation.recv(4)


def main():
    generator = random.Random(1)
    buffer = bytearray(generator.randbytes(LONGEST + 16))
    address = ctypes.addressof(ctypes.c_char.from_buffer(buffer))
    check(address % 8 == 0, f"the buffer starts on a multiple of 8 (+{address % 8})")
    view = memoryview(buffer)
    operation = hasher()

    got = digest(operation, CHECK_INPUT)
    check(got == struct.pack("<I", CHECK_VALUE), f"check value: {got[::-1].hex()}")

    for offset in OFFSETS:
        expected = states(0xFFFFFFFF, view[offset : offset + LONGEST])
        wrong = [
            length
            for length in range(LONGEST + 1)
            if digest(operation, view[offset : offset + length]) != digest_of(expected[length])
        ]
        check(not wrong, f"lengths 0 to {LONGEST} at offset {offset}: wrong {wrong[:8]}")

        wrong = []
        for length in range(2, LONGEST + 1, 61):
            split = generator.randrange(1, length)
            operation.send(view[offset : offset + split], socket.MSG_MORE)
            operation.send(view[offset + split : offset + length])
            if operation.recv(4) != digest_of(expected[length]):
                wrong.append((length, split))
        check(not wrong, f"two parts at offset {offset}: wrong {wrong[:8]}")

    for seed in SEEDS:
        seeded = hasher(seed)
        expected = states(seed, view[1 : 1 + 300])
        wrong = [
            length
            for length in range(301)
            if digest(seeded, view[1 : 1 + length]) != digest_of(expected[length])
        ]
        check(not wrong, f"seed {seed:#010x}: wrong {wrong[:8]}")
        seeded.close()

    large = bytearray(generator.randbytes(1 << 20))
    total = 0
    start = time.monotonic()
    while time.monotonic() - start < 2.0:
        digest(operation, large)
        total += len(large)
    rate = total / (time.monotonic() - start) / 1e6
    print(f"info crc32c {rate:.0f} MB/s over 1 MiB buffers")
    operation.close()
    return failures


if __name__ == "__main__":
    raise SystemExit(main())
