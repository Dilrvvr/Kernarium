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

import contextlib
import os
import pathlib
import re
import shlex
import signal
import subprocess
import sys
from collections.abc import Callable, Sequence
from dataclasses import dataclass

from ios_device import DeviceError, device_route

REPOSITORY = pathlib.Path(__file__).resolve().parents[3]
# The command that reaches the host: its words are followed by the options of
# one `tree` command (replaceable, so that a test or a lane with another state
# directory names its own).
HOST_COMMAND = (sys.executable, str(REPOSITORY / "Kernarium" / "scripts" / "ipad-automation.py"))
SPRINGBOARD = "com.apple.springboard"
# ipad-automation.py's status for a host that is not serving, and for a
# command whose BEFORE_COMMAND refused (a lost lease, for a caller under one).
EXIT_NO_HOST = 3
EXIT_COMMAND_REFUSED = 11
# The variable that names a command for the client to run, and see end with
# status 0, before each device command it makes (see `ask_host`).
BEFORE_COMMAND = "KERNARIUM_AUTOMATION_BEFORE_DEVICE_COMMAND"
# How long the host may take to answer, and how long the whole question may take.
HOST_SECONDS = 60
ASK_SECONDS = 150
# The reason given for a host that did not answer within the time the caller
# allowed it.
TIMED_OUT = "the automation host did not answer in time"

TRUST_PROMPT = "trust prompt"
LOCAL_NETWORK_PROMPT = "local network prompt"
UNKNOWN_ALERT = "unknown system alert"
# The kinds an alert's own elements tell apart, in the order they are tried: the
# trust prompt's buttons carry accessibility identifiers of the lockdown
# service, so it is known in any language.
TRUST_BUTTON = r"com\.apple\.lockdown\.ax\.trust\."
TRUST_TEXT = re.compile(TRUST_BUTTON + r"|trust this computer", re.I)
# What stands for the prompt when the tree types no alert: one of its buttons,
# by identifier. A label that reads like the prompt is no proof (an icon may
# carry it).
TRUST_IDENTIFIER = re.compile(r"identifier: ['\"]?" + TRUST_BUTTON)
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


class CommandRefused(DeviceError):
    """The command the client was asked to run before each device command
    refused one, and the client made no more."""

    def __init__(self) -> None:
        super().__init__("the command asked before each device command refused it")


class QuestionTimedOut(DeviceError):
    """The host did not answer in the time the caller allowed, and the caller
    asked that no answer be a refusal."""

    def __init__(self) -> None:
        super().__init__(f"{TIMED_OUT}, so no alert could be ruled out")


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
        # prompt's own button identifiers.
        return TRUST_PROMPT if TRUST_IDENTIFIER.search(tree) else None
    number, depth, _ = alerts[-1]
    inside = [lines[number]]
    for line in lines[number + 1 :]:
        found = ELEMENT.match(line)
        if found is not None and len(found.group("lead")) <= depth:
            break
        inside.append(line)
    text = "\n".join(inside)
    return next((kind for kind, pattern in KINDS if pattern.search(text)), UNKNOWN_ALERT)


def ask_host(
    device: str, host: Sequence[str], seconds: float, before: Sequence[str] = ()
) -> tuple[str, str]:
    """SpringBoard's tree as the host prints it and the empty string, or the
    empty string and the fixed reason the host could not be asked. The host's
    own output is never repeated, and is held in memory only: a full volume
    cannot fail the check.

    The client makes several device commands for one question (it reads the
    host's heartbeat, writes the request, polls for the reply). A caller that
    holds the device under a lease names, as ``before``, the command that
    renews it: the client runs it before each device command and makes none
    once it fails, ending with EXIT_COMMAND_REFUSED, which raises
    ``CommandRefused``. A client that does not know the variable ignores it.
    A question that is not answered within ``seconds`` ends the client and all
    it started."""
    command = [*host, "--device", device, "--bundle", SPRINGBOARD]
    command += ["--timeout", str(HOST_SECONDS), "tree"]
    # What the client runs before its device commands is what this call names:
    # a caller's own variable (a lease it holds for something else) is not.
    environment = {key: value for key, value in os.environ.items() if key != BEFORE_COMMAND}
    if before:
        environment[BEFORE_COMMAND] = shlex.join(before)
    try:
        # A session of its own: its group is the client and what it starts.
        client = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            env=environment,
            start_new_session=True,
        )
    except OSError:
        return "", "the automation host's client could not be started"
    try:
        output, _ = client.communicate(timeout=seconds)
    except subprocess.TimeoutExpired:
        end_client(client)
        return "", TIMED_OUT
    except BaseException:
        end_client(client)
        raise
    if client.returncode == EXIT_COMMAND_REFUSED and before:
        raise CommandRefused
    if client.returncode == EXIT_NO_HOST:
        return "", "no automation host is serving the device"
    if client.returncode != 0:
        return "", "the automation host could not read SpringBoard"
    return output.decode("utf-8", errors="replace"), ""


def end_client(client: subprocess.Popen[bytes]) -> None:
    """Ends the client and every process it started (a devicectl in flight, the
    command it runs before it), which would otherwise outlive the question:
    killing the client alone leaves them. The client leads a group of its own."""
    with contextlib.suppress(ProcessLookupError, PermissionError):
        os.killpg(client.pid, signal.SIGKILL)
    with contextlib.suppress(subprocess.TimeoutExpired):
        client.wait(5)
    if client.stdout is not None:
        client.stdout.close()


def host_command() -> Sequence[str]:
    """The words that reach the host: this Mac's own client, or the device route's
    `host` for a device cabled to another Mac (the route runs the client there)."""
    route = device_route()
    return (route, "host") if route is not None else HOST_COMMAND


def read_alert(
    device: str,
    *,
    host: Sequence[str] | None = None,
    seconds: float = ASK_SECONDS,
    before: Sequence[str] = (),
) -> Reading:
    """Ask the host (``host`` words, default ``HOST_COMMAND``) for the
    front-most system alert of ``device``; ``before`` is `ask_host`'s."""
    tree, unread = ask_host(device, host or host_command(), seconds, before)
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
    before: Sequence[str] = (),
    refuse_on_timeout: bool = False,
    note: Callable[[str], None] = lambda line: print(line, flush=True),
) -> None:
    """Raise ``SystemAlertUp`` when an alert is up, and ``CommandRefused`` when
    the ``before`` command refused (`ask_host`). A host that cannot be asked is
    said (to ``note``) and the run goes on, unless it did not answer in
    ``seconds`` and ``refuse_on_timeout`` is set: a caller that cannot wait
    longer for the answer cannot go on without it either, and gets
    ``QuestionTimedOut``."""
    reading = read_alert(device, host=host, seconds=seconds, before=before)
    if reading.unread == TIMED_OUT and refuse_on_timeout:
        raise QuestionTimedOut
    if reading.unread:
        note(f"system alert check: not made ({reading.unread}); the run goes on without it")
    elif reading.kind is None:
        note("system alert check: no system alert is up")
    else:
        raise SystemAlertUp(reading.kind)
