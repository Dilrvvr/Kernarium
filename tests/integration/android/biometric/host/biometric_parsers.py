# SPDX-License-Identifier: GPL-2.0-or-later
"""What the biometric runner reads from the guest, as pure functions of text.

Everything the runner learns from the guest arrives as text: the probe application's state file, the output of
`uiautomator dump`, `dumpsys window policy`, `locksettings`, `ps`, `logcat` and the caller probe's JSON line. Each reading
is parsed here, so that a test can feed it a recorded or invented text. A reading that is missing or unreadable is a
`Failure` or `None`, never a success, a zero or an absence: the runner turns it into a failed or blocked stage.
"""

from __future__ import annotations

import json
import re
import xml.etree.ElementTree as xml_tree
from dataclasses import dataclass

SETTINGS_PACKAGE = "com.android.settings"
SYSTEM_UI_PACKAGE = "com.android.systemui"
SENSOR_SERVICE = "android.hardware.biometrics.fingerprint.IFingerprint/default"
TOKENS_SERVICE = "kernarium.fingerprint.IFingerprintTokens/default"
SENSOR_PROCESS = "android.hardware.biometrics.fingerprint-service.andarium"
SENSOR_INIT_SERVICE = "vendor.fingerprint-andarium"

#: The words a hardware fault, a kernel oops and a debuggerd tombstone use for an illegal instruction.
SIGILL = re.compile(
    r"SIGILL|ILL_ILL|ILL_PRV|[Ii]llegal instruction|[Uu]ndefined instruction|Fatal signal 4\b|signal 4 \("
)
#: A sensor line of the guest's log: its tag, its init service and the private interface.
SENSOR_LOG = re.compile(
    r"andarium\.fingerprint|fingerprint-andarium|IFingerprintTokens|kernarium\.fingerprint", re.I
)
#: The exception classes a key use that was refused for want of an authentication ends with.
REFUSAL_EXCEPTIONS = frozenset({"UserNotAuthenticatedException"})


class Failure(RuntimeError):
    """A reading that is missing, unreadable or wrong: the stage that needed it fails."""


# ---- The kernel and process logs.


def sigill_lines(text: str) -> list[str]:
    """The lines of a log that report an illegal instruction (at most 240 characters each)."""
    return [line.strip()[:240] for line in text.splitlines() if SIGILL.search(line)]


def normalize_log_line(line: str) -> str:
    """A logcat line without its time, process and thread numbers and with its digit runs folded: what two boots of the
    same image say the same way, whatever their pids and times."""
    text = re.sub(
        r"^\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+\d+\s+\d+\s+([VDIWEF])\s+", r"\1 ", line.strip()
    )
    return re.sub(r"\d+", "#", text)


def log_lines_matching(text: str, pattern: re.Pattern[str]) -> list[str]:
    return [line for line in text.splitlines() if pattern.search(line)]


def new_log_lines(before: set[str], after_text: str, pattern: re.Pattern[str]) -> list[str]:
    """The normalized lines of `after_text` that match `pattern` and are not in `before`."""
    seen = {normalize_log_line(line) for line in log_lines_matching(after_text, pattern)}
    return sorted(seen - before)


# ---- The probe application's state.


def parse_probe_state(text: str) -> dict:
    """The probe app's files/state.json."""
    try:
        root = json.loads(text)
        missing = [
            key for key in ("nonce", "now", "failure", "promptActive", "events") if key not in root
        ]
        if missing:
            raise KeyError(", ".join(missing))
        if not isinstance(root["events"], list):
            raise TypeError("events is not a list")
        return root
    except (ValueError, KeyError, TypeError) as problem:
        raise Failure(
            f"the probe's state file does not parse: {problem}: {text[:200]!r}"
        ) from problem


def events_of(state: dict, kind: str, event_id: str | None = None, since: int = 0) -> list[dict]:
    """The events of one kind after the first `since` of the app's list, only those of a command id when one is given."""
    return [
        event
        for event in state["events"][since:]
        if event.get("k") == kind and (event_id is None or event.get("id") == event_id)
    ]


def result_of(event: dict) -> dict:
    """The `result` object of an event (an empty one when the event has none)."""
    value = event.get("result")
    return value if isinstance(value, dict) else {}


def key_outcome(result: dict) -> str:
    """One word for a key operation's result: ok (and matches/verified when the app says so), the exception class when
    it failed, or the app's own outcome word (missing, no-vector, exists, created)."""
    outcome = str(result.get("outcome", "unreported"))
    if outcome == "ok":
        if result.get("matches") is False or result.get("verified") is False:
            return "ok-but-wrong-answer"
        return "ok"
    if outcome == "failed":
        return f"failed:{result.get('exception', 'unknown')}@{result.get('stage', '?')}"
    return outcome


def key_refused(result: dict) -> bool:
    """Whether a key operation was refused for want of an authentication (and not for another reason)."""
    return result.get("outcome") == "failed" and result.get("exception") in REFUSAL_EXCEPTIONS


def key_worked(result: dict) -> bool:
    return key_outcome(result) == "ok"


# ---- The shell's own commands.


def parse_pids(text: str) -> list[int]:
    return [int(word) for word in text.split() if word.isdecimal()]


def process_names(text: str) -> set[str]:
    """The distinct process names of `ps -A -o NAME` (its header line is dropped)."""
    names = {line.strip() for line in text.splitlines() if line.strip()}
    names.discard("NAME")
    return names


def has_process(names: set[str], fragment: str) -> bool:
    return any(fragment in name for name in names)


def service_listed(text: str, name: str) -> bool:
    """Whether `service list` names the service (it prints `N<tab>NAME: [interface]`)."""
    return any(re.match(rf"\s*\d+\s+{re.escape(name)}:", line) for line in text.splitlines())


def parse_set_pin(text: str) -> bool:
    return "Pin set to" in text and "rror" not in text


def parse_lock_verify(text: str) -> bool | None:
    """`locksettings verify`: True when the credential was accepted, False when it was refused, None when the output
    says neither."""
    lowered = text.lower()
    if "verified successfully" in lowered:
        return True
    refusals = ("didn't match", "did not match", "incorrect", "verification failed")
    if any(words in lowered for words in refusals):
        return False
    return None


@dataclass(frozen=True)
class Keyguard:
    showing: bool
    secure: bool | None
    occluded: bool | None


def parse_keyguard(text: str) -> Keyguard | None:
    """The keyguard's state from `dumpsys window policy` (KeyguardServiceDelegate prints `showing=`, `secure=` and
    `occluded=` lines), or None when the text says nothing of it."""
    showing = re.search(
        r"^\s*(?:isKeyguardShowing|mKeyguardShowing|showing)=(true|false)\b", text, re.MULTILINE
    )
    if not showing:
        return None
    secure = re.search(r"^\s*(?:isKeyguardSecure|secure)=(true|false)\b", text, re.MULTILINE)
    occluded = re.search(r"^\s*(?:keyguardOccluded|occluded)=(true|false)\b", text, re.MULTILINE)
    return Keyguard(
        showing[1] == "true",
        None if secure is None else secure[1] == "true",
        None if occluded is None else occluded[1] == "true",
    )


def parse_focus(text: str) -> str | None:
    found = re.search(r"mCurrentFocus=Window\{\S+ \S+ ([^\s}]+)\}", text)
    return found[1] if found else None


def start_refusal(output: str) -> str | None:
    """What `am start` said when it did not start the activity (an intent nothing resolves, a class that does not
    exist, a refused permission), or None."""
    found = re.search(
        r"unable to resolve|does not exist|Permission Denial|SecurityException|\bError\b[^\n]*",
        output,
    )
    return output.strip()[-200:] if found else None


def parse_props(text: str) -> dict[str, str]:
    """`getprop` output lines `[name]: [value]`."""
    return dict(re.findall(r"^\[([^\]]+)\]: \[([^\]]*)\]$", text, re.MULTILINE))


def dumpsys_fingerprint_enrolled(text: str) -> int | None:
    """The number of enrolled fingerprints `dumpsys fingerprint` reports for the user 0 sensor, from its
    `Enrolled: N` / `enrolled=N` words, or None when it prints no count."""
    found = re.findall(r"[Ee]nrolled(?: [Ff]ingerprints)?\s*[:=]\s*(\d+)", text)
    return int(found[0]) if found else None


# ---- uiautomator.


@dataclass(frozen=True)
class UiNode:
    package: str
    text: str
    description: str
    resource_id: str
    bounds: tuple[int, int, int, int]
    clickable: bool

    @property
    def center(self) -> tuple[int, int]:
        left, top, right, bottom = self.bounds
        return (left + right) // 2, (top + bottom) // 2


_BOUNDS = re.compile(r"\[(\d+),(\d+)\]\[(\d+),(\d+)\]")


def parse_ui_dump(output: str) -> list[UiNode]:
    """The nodes of `uiautomator dump` as the shell printed it (the command's own words and then the file). Output with
    no XML, or XML that is not a hierarchy, is a Failure: an empty or missing dump says nothing about a page."""
    start = output.find("<?xml")
    if start < 0:
        start = output.find("<hierarchy")
    if start < 0:
        raise Failure(
            f"uiautomator printed no interface dump: {output.strip()[-200:] or 'no output'}"
        )
    document = output[start:]
    end = document.rfind("</hierarchy>")
    if end >= 0:
        document = document[: end + len("</hierarchy>")]
    try:
        root = xml_tree.fromstring(document)
    except xml_tree.ParseError as error:
        raise Failure(f"the interface dump is not XML: {error}") from error
    if root.tag != "hierarchy":
        raise Failure(f"the interface dump is a <{root.tag}>, not a hierarchy")
    nodes = []
    for node in root.iter("node"):
        found = _BOUNDS.fullmatch(node.get("bounds", ""))
        bounds = (
            (int(found[1]), int(found[2]), int(found[3]), int(found[4])) if found else (0, 0, 0, 0)
        )
        nodes.append(
            UiNode(
                node.get("package", ""),
                node.get("text", ""),
                node.get("content-desc", ""),
                node.get("resource-id", ""),
                bounds,
                node.get("clickable", "false") == "true",
            )
        )
    return nodes


def normalized(text: str) -> str:
    return " ".join(text.split()).casefold()


def find_words(
    nodes: list[UiNode], words: tuple[str, ...], package: str | None = None
) -> list[UiNode]:
    """The nodes whose whole text or description is one of `words` (English, case folded), clickable ones first."""
    wanted = {normalized(word) for word in words}
    found = [
        node
        for node in nodes
        if (package is None or node.package == package)
        and (normalized(node.text) in wanted or normalized(node.description) in wanted)
    ]
    return sorted(found, key=lambda node: not node.clickable)


def mentions(nodes: list[UiNode], fragment: str, package: str | None = None) -> bool:
    """Whether any node's text or description contains `fragment` (case folded)."""
    wanted = normalized(fragment)
    return any(
        wanted in normalized(value)
        for node in nodes
        if package is None or node.package == package
        for value in (node.text, node.description)
    )


#: The resource ids of the PIN entry of the lock screen, of Settings' confirm-credential page and of the credential
#: view of the prompt's sheet.
PIN_ENTRY_IDS = ("pinEntry", "password_entry", "lockPassword", "keyguard_pin_view", "pin_view")


def pin_entry(nodes: list[UiNode]) -> UiNode | None:
    for node in nodes:
        if any(name in node.resource_id for name in PIN_ENTRY_IDS):
            return node
    return None


def window_packages(nodes: list[UiNode]) -> list[str]:
    return sorted({node.package for node in nodes if node.package})


# ---- The caller probe.


def parse_caller_probe(output: str) -> dict:
    """The one JSON line CallerProbe prints (the shell may print other lines before it). Anything else is a Failure."""
    for line in reversed(output.strip().splitlines()):
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            try:
                return check_caller_probe(json.loads(line))
            except (ValueError, KeyError, TypeError) as problem:
                raise Failure(
                    f"the caller probe's line does not parse: {problem}: {line[:200]!r}"
                ) from problem
    raise Failure(f"the caller probe printed no JSON line: {output.strip()[-200:] or 'no output'}")


def check_caller_probe(root: object) -> dict:
    """The caller probe's object, with both services read; a Failure when a service's reading is missing."""
    if not isinstance(root, dict):
        raise Failure("the caller probe's reading is not an object")
    try:
        for name in ("uid", "sensor", "tokens"):
            if name not in root:
                raise KeyError(name)
        for name in ("sensor", "tokens"):
            for key in ("lookup", "calls"):
                if key not in root[name]:
                    raise KeyError(f"{name}.{key}")
    except (KeyError, TypeError) as problem:
        raise Failure(f"the caller probe's reading lacks {problem}") from problem
    return root


#: What the words of one service's reading mean. They stay apart: a lookup that gave nothing says nothing of dispatch.
LOOKUP_FOUND = "found"
LOOKUP_NULL = "null"
LOOKUP_UNREACHABLE = "api-unreachable"


def service_words(service: dict) -> dict:
    """One service's reading as words: `lookup` (found, null, api-unreachable) and, for a found service, `dispatch`
    (denied for EX_SECURITY, or ok, exception:N, transport:X) per method, whose set is `calls`."""
    calls = service.get("calls", {})
    return {
        "lookup": service.get("lookup", "missing"),
        "calls": dict(calls),
        "dispatch": sorted({str(word) for word in calls.values() if word != "not-run"}),
    }


def lookup_blocked(app_service: dict, shell_service: dict) -> str:
    """How an application's lookup that gave nothing is told apart from a service that is not there: the shell found
    it (so it is registered) and the application did not (the policy blocked the find). `blocked` is that;
    `absent` is nothing found by either; `found` is a lookup that gave a binder; `unreachable` is a lookup the platform
    did not let the application make, which says nothing of the policy."""
    app = app_service.get("lookup")
    shell = shell_service.get("lookup")
    if app == LOOKUP_UNREACHABLE or shell == LOOKUP_UNREACHABLE:
        return "unreachable"
    if app == LOOKUP_FOUND:
        return "found"
    if app == LOOKUP_NULL and shell == LOOKUP_FOUND:
        return "blocked"
    if app == LOOKUP_NULL and shell == LOOKUP_NULL:
        return "absent"
    return "unreadable"


def denied_everywhere(service: dict) -> bool:
    """Whether the lookup found the service and every dispatched call returned EX_SECURITY (the dispatched caller
    denial)."""
    calls = service.get("calls", {})
    return (
        service.get("lookup") == LOOKUP_FOUND
        and bool(calls)
        and all(word == "denied" for word in calls.values())
    )


def selinux_denials(text: str, fragments: tuple[str, ...]) -> list[str]:
    """The `avc: denied` lines of a log that name one of `fragments` (a domain, a service type, a class)."""
    return [
        line.strip()[:240]
        for line in text.splitlines()
        if "avc:" in line and "denied" in line and any(fragment in line for fragment in fragments)
    ]
