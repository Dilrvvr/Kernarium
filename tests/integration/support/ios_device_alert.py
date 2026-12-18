# SPDX-License-Identifier: GPL-2.0-or-later
"""Ask the UI automation host whether a system alert is up on a device.

A system alert (iOS asking whether to trust a computer, whether an application
may use the local network, and others) covers every application until a person
answers it, and nothing on the device's console or in ``devicectl`` shows it.
A runner that installs and launches under one finds out minutes later, after
the install. Every device runner therefore asks before it installs or launches:
``require_no_system_alert`` reads SpringBoard's element tree through
Kernarium/scripts/ipad-automation.py (its ``tree`` command, which only reads)
and refuses the run when an alert is in it.

The check names a fixed *kind* of alert (``TRUST_PROMPT``,
``LOCAL_NETWORK_PROMPT``, else ``UNKNOWN_ALERT``) and nothing the alert says:
no title, label or identifier is printed, logged or kept, and nothing is ever
tapped, so the alert is left to its owner. The kind is read from the front-most
alert only (the last one the tree lists); an alert of another kind than the
fixed ones is still an alert.

A host that cannot be asked (none is serving, it did not answer in time, its
answer is no element tree) is no reason to refuse: the check says so and the
run goes on as it did before the check existed. The automation host is not a
new requirement of any runner.
"""

from __future__ import annotations

import pathlib
import re
import subprocess
import sys
import tempfile
from collections.abc import Callable, Sequence
from dataclasses import dataclass

from ios_device import DeviceError

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
# The command that reaches the host: its words are followed by the options of
# one `tree` command (replaceable, so that a test or a lane with another state
# directory names its own).
HOST_COMMAND = (sys.executable, str(REPOSITORY / "Kernarium" / "scripts" / "ipad-automation.py"))
SPRINGBOARD = "com.apple.springboard"
# ipad-automation.py's status for a host that is not serving.
EXIT_NO_HOST = 3
# How long the host may take to answer, and how long the whole question may take.
HOST_SECONDS = 60
ASK_SECONDS = 150

TRUST_PROMPT = "trust prompt"
LOCAL_NETWORK_PROMPT = "local network prompt"
UNKNOWN_ALERT = "unknown system alert"
# The kinds an alert's own elements tell apart, in the order they are tried: the
# trust prompt's buttons carry accessibility identifiers of the lockdown
# service, so it is known in any language.
TRUST_TEXT = re.compile(r"com\.apple\.lockdown\.ax\.trust\.|trust this computer", re.I)
KINDS = (
    (TRUST_PROMPT, TRUST_TEXT),
    (LOCAL_NETWORK_PROMPT, re.compile(r"local network", re.I)),
)

NOT_UNDERSTOOD = "the automation host's answer was not an element tree"
# One element of the tree XCUIElement.debugDescription prints: its type (a
# window adds its kind in parentheses), then its address.
ELEMENT = re.compile(
    r"^(?P<lead>[ \t\u2192]*)(?P<type>[A-Z][A-Za-z]*)(?: \([^)]*\))?, 0x[0-9a-fA-F]+"
)
ALERT_TYPE = "Alert"


class SystemAlertUp(DeviceError):
    """A system alert is up on the device. ``kind`` is one of the fixed kinds."""

    def __init__(self, kind: str) -> None:
        super().__init__(f"a system alert is up: {kind}; only a person answers it, on the device")
        self.kind = kind


@dataclass(frozen=True)
class Reading:
    """What the host said. ``unread`` is a fixed sentence saying why the host
    could not be asked, empty when it answered; ``kind`` is the front-most
    alert's kind, None when no alert is up."""

    kind: str | None = None
    unread: str = ""


def front_alert_kind(tree: str) -> str | None:
    """The kind of the front-most alert in an element tree, None when it holds
    none. Raises ValueError for text that holds no element at all."""
    lines = tree.splitlines()
    elements = []
    for number, line in enumerate(lines):
        found = ELEMENT.match(line)
        if found is not None:
            elements.append((number, len(found.group("lead")), found.group("type")))
    if not elements:
        raise ValueError(NOT_UNDERSTOOD)
    alerts = [element for element in elements if element[2] == ALERT_TYPE]
    if not alerts:
        # A prompt that is not typed as an alert still shows the trust
        # prompt's own identifiers.
        return TRUST_PROMPT if TRUST_TEXT.search(tree) else None
    number, depth, _ = alerts[-1]
    inside = [lines[number]]
    for line in lines[number + 1 :]:
        found = ELEMENT.match(line)
        if found is not None and len(found.group("lead")) <= depth:
            break
        inside.append(line)
    text = "\n".join(inside)
    return next((kind for kind, pattern in KINDS if pattern.search(text)), UNKNOWN_ALERT)


def ask_host(device: str, host: Sequence[str], seconds: float) -> tuple[str, str]:
    """SpringBoard's tree as the host prints it and the empty string, or the
    empty string and the fixed reason the host could not be asked. The host's
    own output is never repeated."""
    command = [*host, "--device", device, "--bundle", SPRINGBOARD]
    command += ["--timeout", str(HOST_SECONDS), "tree"]
    with tempfile.TemporaryFile() as output:
        try:
            completed = subprocess.run(
                command,
                stdin=subprocess.DEVNULL,
                stdout=output,
                stderr=subprocess.DEVNULL,
                timeout=seconds,
            )
        except subprocess.TimeoutExpired:
            return "", "the automation host did not answer in time"
        except OSError:
            return "", "the automation host's client could not be started"
        if completed.returncode == EXIT_NO_HOST:
            return "", "no automation host is serving the device"
        if completed.returncode != 0:
            return "", "the automation host could not read SpringBoard"
        output.seek(0)
        return output.read().decode("utf-8", errors="replace"), ""


def read_alert(
    device: str, *, host: Sequence[str] | None = None, seconds: float = ASK_SECONDS
) -> Reading:
    """Ask the host (``host`` words, default ``HOST_COMMAND``) for the
    front-most system alert of ``device``."""
    tree, unread = ask_host(device, host or HOST_COMMAND, seconds)
    if unread:
        return Reading(unread=unread)
    try:
        return Reading(kind=front_alert_kind(tree))
    except ValueError:
        return Reading(unread=NOT_UNDERSTOOD)


def require_no_system_alert(
    device: str,
    *,
    host: Sequence[str] | None = None,
    seconds: float = ASK_SECONDS,
    note: Callable[[str], None] = lambda line: print(line, flush=True),
) -> None:
    """Raise ``SystemAlertUp`` when an alert is up. A host that cannot be asked
    is said (to ``note``) and the run goes on."""
    reading = read_alert(device, host=host, seconds=seconds)
    if reading.unread:
        note(f"system alert check: not made ({reading.unread}); the run goes on without it")
    elif reading.kind is None:
        note("system alert check: no system alert is up")
    else:
        raise SystemAlertUp(reading.kind)
