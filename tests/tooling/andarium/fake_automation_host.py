#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A stand-in for Kernarium/scripts/ipad-automation.py's ``tree`` command.

Run as ``fake_automation_host.py --device D --bundle B --timeout N tree``, it
records its command line in ``commands.jsonl`` of the directory ``FAKE_STATE``
names (tool ``automation``) and prints what ``FAKE_ALERT`` selects: no alert
(unset or ``none``), ``trust`` (the lockdown prompt's own identifiers in an
Alert), ``local-network`` or ``unknown`` (an Alert), ``untyped-trust`` (the
trust identifiers with no Alert element), ``unknown-then-trust`` and
``trust-then-unknown`` (two alerts), ``nohost`` (the client's status 3),
``fail`` (status 1), ``slow`` (no answer within a minute) or ``garbage`` (an
answer that is no element tree). ``FAKE_ALERT_AFTER_INSTALL`` names the mode
that holds from the first recorded ``devicectl device install app`` on. Every
title, label and identifier it prints is invented. Nothing here touches a
device.
"""

from __future__ import annotations

import json
import os
import pathlib
import sys
import time

BASE = """\
Attributes: Application, 0x600000a00000, pid: 41, label: 'Springboard'
Element subtree:
 \u2192Application, 0x600000a00000, pid: 41, label: 'Springboard'
    Window (Main), 0x600000a00010, {{0.0, 0.0}, {100.0, 200.0}}
      Other, 0x600000a00020, {{0.0, 0.0}, {100.0, 200.0}}
        Icon, 0x600000a00030, {{1.0, 1.0}, {10.0, 10.0}}, identifier: 'invented-icon', label: 'Alert'
@ALERTS@Path to element:
 \u2192Application, 0x600000a00000, pid: 41, label: 'Springboard'
"""

TRUST = """\
    Window, 0x600000a01000, {{0.0, 0.0}, {100.0, 200.0}}
      Alert, 0x600000a01010, {{10.0, 50.0}, {80.0, 100.0}}, label: 'Invented trust title'
        StaticText, 0x600000a01020, label: 'Invented trust body'
        Button, 0x600000a01030, identifier: 'com.apple.lockdown.ax.trust.confirm_trust', label: 'Trust'
        Button, 0x600000a01040, identifier: 'com.apple.lockdown.ax.trust.deny_trust', label: 'Not now'
"""
LOCAL_NETWORK = """\
    Window, 0x600000a02000, {{0.0, 0.0}, {100.0, 200.0}}
      Alert, 0x600000a02010, {{10.0, 50.0}, {80.0, 100.0}}, label: 'Invented title'
        StaticText, 0x600000a02020, label: 'Invented app would like to find devices on your Local Network'
        Button, 0x600000a02030, label: 'Refuse'
"""
UNKNOWN = """\
    Window, 0x600000a03000, {{0.0, 0.0}, {100.0, 200.0}}
      Alert, 0x600000a03010, {{10.0, 50.0}, {80.0, 100.0}}, label: 'Secret invented title'
        StaticText, 0x600000a03020, label: 'Secret invented words'
        Button, 0x600000a03030, identifier: 'secret-invented-button', label: 'Go'
"""
UNTYPED_TRUST = """\
    Window, 0x600000a04000, {{0.0, 0.0}, {100.0, 200.0}}
      Other, 0x600000a04010, {{10.0, 50.0}, {80.0, 100.0}}
        Button, 0x600000a04020, identifier: 'com.apple.lockdown.ax.trust.confirm_trust', label: 'Trust'
"""
ALERTS = {
    "none": "",
    "trust": TRUST,
    "local-network": LOCAL_NETWORK,
    "unknown": UNKNOWN,
    "untyped-trust": UNTYPED_TRUST,
    "unknown-then-trust": UNKNOWN + TRUST,
    "trust-then-unknown": TRUST + UNKNOWN,
}


def render(alerts: str) -> str:
    """The tree with these alert elements in front of its last section."""
    return BASE.replace("@ALERTS@", alerts)


def main() -> int:
    arguments = sys.argv[1:]
    state = pathlib.Path(os.environ["FAKE_STATE"])
    with (state / "commands.jsonl").open("a") as log:
        log.write(json.dumps({"tool": "automation", "args": arguments}) + "\n")
    mode = os.environ.get("FAKE_ALERT", "none")
    later = os.environ.get("FAKE_ALERT_AFTER_INSTALL")
    if later and any(
        entry["tool"] == "devicectl" and entry["args"][:3] == ["device", "install", "app"]
        for entry in map(json.loads, (state / "commands.jsonl").read_text().splitlines())
    ):
        mode = later
    if mode == "nohost":
        print("ipad-automation: the host is not running", file=sys.stderr)
        return 3
    if mode == "fail":
        return 1
    if mode == "slow":
        time.sleep(60)
        return 0
    if mode == "garbage":
        print('{"ok": true}')
        return 0
    print(render(ALERTS[mode]), end="")
    print('{"ok": true}')
    return 0


if __name__ == "__main__":
    sys.exit(main())
