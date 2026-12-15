# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot keyboard report layout, also used by the HOGP report characteristics."""

# Generic Desktop/Keyboard with eight modifiers, a reserved byte and six keys.
# The output report contains the five keyboard LEDs followed by padding.
REPORT_MAP = bytes.fromhex(
    "05 01 09 06 a1 01 "
    "05 07 19 e0 29 e7 15 00 25 01 75 01 95 08 81 02 "
    "75 08 95 01 81 01 "
    "05 08 19 01 29 05 75 01 95 05 91 02 75 03 95 01 91 01 "
    "05 07 19 00 29 df 15 00 26 df 00 75 08 95 06 81 00 c0"
)
ALL_UP = bytes(8)


class KeyboardReport:
    def __init__(self):
        self.modifiers = 0
        self.keys = set()

    def clear(self):
        self.modifiers = 0
        self.keys.clear()
        return ALL_UP

    def update(self, usage, pressed):
        if 0xE0 <= usage <= 0xE7:
            bit = 1 << (usage - 0xE0)
            if pressed:
                self.modifiers |= bit
            else:
                self.modifiers &= ~bit
        elif 0x04 <= usage <= 0xDF:
            if pressed:
                self.keys.add(usage)
            else:
                self.keys.discard(usage)
        else:
            raise ValueError("usage outside the keyboard report map")

        if len(self.keys) > 6:
            slots = b"\x01" * 6  # ErrorRollOver in every key slot
        else:
            slots = bytes(sorted(self.keys)).ljust(6, b"\x00")
        return bytes((self.modifiers, 0)) + slots
