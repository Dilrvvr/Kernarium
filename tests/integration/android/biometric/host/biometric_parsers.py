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
from collections.abc import Iterable
from dataclasses import dataclass

SETTINGS_PACKAGE = "com.android.settings"
SENSOR_SERVICE = "android.hardware.biometrics.fingerprint.IFingerprint/default"
TOKENS_SERVICE = "kernarium.fingerprint.IFingerprintTokens/default"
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
#: What Keystore says of a per-use key that an operation reaches without a scan: it refuses at the first update, and
#: the provider wraps that in another exception class (IllegalBlockSizeException at the end of the operation).
KEYSTORE_NOT_AUTHENTICATED = re.compile(r"Key user not authenticated|internal Keystore code: -26\b")


class Failure(RuntimeError):
    """A reading that is missing, unreadable or wrong: the stage that needed it fails."""


# ---- The kernel and process logs.


def sigill_lines(text: str) -> list[str]:
    """The lines of a log that report an illegal instruction (at most 240 characters each)."""
    return [line.strip()[:240] for line in text.splitlines() if SIGILL.search(line)]


#: A line the guest kernel wrote to its console: printk's time stamp and, with CONFIG_PRINTK_CALLER, its caller.
KERNEL_CONSOLE_LINE = re.compile(r"^\[\s*\d+\.\d+\](?:\[\s*[TC]\d+\])? ")
#: The kernel's first line, which marks a console that was logged from the start.
KERNEL_BANNER = re.compile(r"^\[\s*\d+\.\d+\](?:\[\s*[TC]\d+\])? Linux version ")


def kernel_console(text: str) -> str | None:
    """The kernel's own lines of a launcher's log: the guest console (`console=ttyS0`) goes to the launcher's output,
    beside the launcher's own lines. This is how the runner reads the kernel on a user build, whose shell may read
    neither `dmesg` nor a kernel buffer. None when the log holds no kernel banner: a console that was not logged, or
    not from its start, says nothing of the kernel, so it is not read as an empty one."""
    lines = [line for line in text.splitlines() if KERNEL_CONSOLE_LINE.match(line)]
    if not any(KERNEL_BANNER.match(line) for line in lines):
        return None
    return "\n".join(lines)


def normalize_log_line(line: str) -> str:
    """A logcat line without its time, process and thread numbers and with its digit runs folded: what two boots of the
    same image say the same way, whatever their pids and times."""
    text = re.sub(
        r"^\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+\d+\s+\d+\s+([VDIWEF])\s+", r"\1 ", line.strip()
    )
    # Identifiers and addresses in hexadecimal (a refresh's id, an object's address) change from boot to boot;
    # folding the digits alone would leave their letters.
    text = re.sub(r"(?<![0-9a-zA-Z])[0-9a-f]+(?:-[0-9a-f]+){2,}(?![0-9a-zA-Z])", "#", text)
    text = re.sub(r"@[0-9a-f]+\b", "@#", text)
    return re.sub(r"\d+", "#", text)


#: A line of adbd, which logs every command the runner sends (its own words match a pattern for the sensor).
ADBD_LINE = re.compile(r"^\S+ \S+\s+\d+\s+\d+\s+[VDIWEF] adbd\s*:")
#: The line libc writes when the runner's own shell is denied the init state of the sensor's service: the runner's
#: query names the sensor, and the line is the query's, not the sensor's.
OWN_QUERY_LINE = re.compile(
    r'^\S+ \S+\s+\d+\s+\d+\s+W libc\s*: Access denied finding property "init\.svc\.'
    + re.escape(SENSOR_INIT_SERVICE)
    + '"$'
)


def log_lines_matching(text: str, pattern: re.Pattern[str]) -> list[str]:
    return [
        line
        for line in text.splitlines()
        if pattern.search(line)
        and not ADBD_LINE.match(line.strip())
        and not OWN_QUERY_LINE.match(line.strip())
    ]


#: A line that names the probe application: its installation, its windows and its launch are the runner's own doing,
#: whatever the image, and the pattern for the sensor's words matches its package name and its label. The launcher logs
#: the label of every application it lists once the home screen runs; the label counts as the probe's only in the
#: launcher's own tags, so a platform or HAL service that quotes it is still a line to compare.
PROBE_APP_LINE = re.compile(
    r"biometricprobe|BiometricActivity|CallerProbe"
    r"|^\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+\d+\s+\d+\s+[VDIWEF] "
    r"(?:AlphabeticIndexCompat|AlphabeticalAppsList)\s*:.*Biometric Probe"
)


#: The platform's report that a service is not published (`SystemServiceRegistry`, for a system service that a manager
#: wrapper asks for): the one report is logged as a warning by one release and as an error by the next, and then again as
#: the exception's own line (class name first) and the frames of its stack, with the frames of whichever caller asked
#: first in that boot.
ABSENT_SERVICE_LINE = re.compile(
    r"^[VDIWEF] SystemServiceRegistry: (?:android\.os\.ServiceManager\$ServiceNotFoundException: )?"
    r"(No service published for: .*)$"
)
ABSENT_SERVICE_FRAME = re.compile(r"^[VDIWEF] SystemServiceRegistry:\s+at ")
#: A logcat line (the threadtime format) with the process and thread it came from.
THREADED_LOG_LINE = re.compile(r"^\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+(\d+)\s+(\d+)\s+[VDIWEF]\s")


def without_absent_service_frames(text: str) -> list[str]:
    """The lines of a log, apart from the frames of the stack of an absent-service report: the report's own line names
    the service, and the frames name whichever caller asked first in that boot. A frame is the report's only when
    it comes from the thread that logged the report, right after it; the frames of any other exception of the same tag
    (one that could be a real regression) stay."""
    reporting: set[tuple[str, str]] = set()
    kept = []
    for line in text.splitlines():
        threaded = THREADED_LOG_LINE.match(line.strip())
        if not threaded:
            kept.append(line)
            continue
        thread = (threaded.group(1), threaded.group(2))
        normalized = normalize_log_line(line)
        if ABSENT_SERVICE_LINE.match(normalized):
            reporting.add(thread)
        elif thread in reporting and ABSENT_SERVICE_FRAME.match(normalized):
            continue
        else:
            reporting.discard(thread)
        kept.append(line)
    return kept


def canonical_log_line(normalized: str) -> str:
    """A normalized line as two releases of the platform compare it: the report of an absent service without the level
    or the exception's class name it was logged with."""
    absent = ABSENT_SERVICE_LINE.match(normalized)
    if absent:
        return f"SystemServiceRegistry: {absent.group(1)}"
    return normalized


def canonical_log_lines(lines: Iterable[str]) -> set[str]:
    return set(map(canonical_log_line, lines))


def baseline_log_lines(text: str, pattern: re.Pattern[str]) -> set[str]:
    """The normalized lines of `text` that match `pattern`, apart from those of the probe application: what two boots of
    two images are compared by."""
    return canonical_log_lines(
        normalize_log_line(line)
        for line in log_lines_matching("\n".join(without_absent_service_frames(text)), pattern)
        if not PROBE_APP_LINE.search(line)
    )


def new_log_lines(before: set[str], after_text: str, pattern: re.Pattern[str]) -> list[str]:
    """The normalized lines of `after_text` that match `pattern` and are not in `before` (a baseline recorded before
    the platform's reports were compared by `canonical_log_line` is read the same way)."""
    return sorted(baseline_log_lines(after_text, pattern) - canonical_log_lines(before))


#: The names the platform gives its native programs that hold a dot: the HAL services and the other daemons of the
#: platform's own interfaces.
NATIVE_PROGRAM_PREFIXES = (
    "android.hardware.",
    "android.hidl.",
    "android.system.",
    "android.frameworks.",
    "vendor.",
)


#: The native programs that Android starts when a client asks and stops when none is left, so one `ps -A` of a boot
#: holds them or not, whatever the image: `artd` and `dexopt_chroot_setup` are lazy services of the ART apex (its init
#: file declares them `interface aidl`, `disabled` and `oneshot`), and system_server starts and stops `idmap2d` around
#: each overlay change (`ctl.start` and `ctl.stop` in the init log).
ON_DEMAND_PROGRAMS = frozenset({"artd", "dexopt_chroot_setup", "idmap2d"})


def native_programs(names: set[str]) -> set[str]:
    """The native programs among the process names of `ps -A`: those without a dot and the platform's HAL services. The
    kernel's threads (their numbers and work queues change from moment to moment), the applications (which start
    when something asks for them, whatever the image) and the on-demand programs are no part of what a sensor can
    change at the start of Android."""
    return {
        name
        for name in names
        if not name.startswith("[")
        and name not in ON_DEMAND_PROGRAMS
        and ("." not in name or name.startswith(NATIVE_PROGRAM_PREFIXES))
    }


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
    if result.get("outcome") != "failed":
        return False
    if result.get("exception") in REFUSAL_EXCEPTIONS:
        return True
    said = f"{result.get('message', '')} {result.get('causeMessage', '')}"
    return KEYSTORE_NOT_AUTHENTICATED.search(said) is not None


def key_worked(result: dict) -> bool:
    return key_outcome(result) == "ok"


# ---- The shell's own commands.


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


def parse_clear_pin(text: str) -> bool:
    """`locksettings clear`: whether the credential was cleared."""
    return "Lock credential cleared" in text and "rror" not in text


def parse_secure_user_id(text: str) -> int | None:
    """The secure user id `dumpsys lock_settings` prints for the first user (0 when GateKeeper has none), or None."""
    found = re.search(r"^\s*SID: ([0-9a-f]+)\s*$", text, re.MULTILINE)
    return int(found.group(1), 16) if found else None


def unified_challenge(text: str) -> bool:
    """`locksettings` refused a work profile whose lock is its parent's (it has no lock of its own to change)."""
    return "Profile uses unified challenge" in text


def parse_created_user(text: str) -> int | None:
    """The id `pm create-user` printed, or None when it created nothing."""
    found = re.search(r"Success: created user id (\d+)", text)
    return int(found[1]) if found else None


#: What the sensor's framework says of the templates it removes because their credential is gone.
STALE_REMOVAL = re.compile(r"Removing (\d+) stale templates of user (\d+)")
#: The framework's lines about the check of each user's templates against the credential.
CREDENTIAL_CHECK_LINES = re.compile(
    r"stale templates|stays unverified|Rejecting the authentication|Not reconciling|"
    r"was not made ready|Refusing the request|credential of user"
)


def stale_removals(text: str) -> list[tuple[int, int]]:
    """The (count, user) of every removal of stale templates a log reports."""
    return [(int(count), int(user)) for count, user in STALE_REMOVAL.findall(text)]


def parse_fingerprint_counts(text: str) -> dict[int, int]:
    """The templates each user has, from `dumpsys fingerprint` (a JSON line with a `prints` list of `id` and `count`,
    one per sensor). A dump with no such line is a Failure: it says nothing of any user."""
    counts: dict[int, int] = {}
    for line in text.splitlines():
        start = line.find("{")
        if start < 0 or '"prints"' not in line:
            continue
        try:
            for item in json.loads(line[start:])["prints"]:
                user = int(item["id"])
                counts[user] = counts.get(user, 0) + int(item["count"])
        except (ValueError, KeyError, TypeError) as problem:
            raise Failure(
                f"the fingerprint dump's prints do not parse: {problem}: {line[:200]!r}"
            ) from problem
    if not counts:
        raise Failure(f"the fingerprint dump lists no prints: {text.strip()[:200]!r}")
    return counts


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


def parse_focus_user(text: str) -> int | None:
    """The Android user of the window that has the focus (`u11` in the dump), or None."""
    found = re.search(r"mCurrentFocus=Window\{\S+ u(\d+) [^\s}]+\}", text)
    return int(found[1]) if found else None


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


def find_matching(
    nodes: list[UiNode], patterns: tuple[str, ...], package: str | None = None
) -> list[UiNode]:
    """The nodes whose whole text or description matches one of the regular `patterns` (case folded), clickable first."""
    wanted = [re.compile(pattern, re.IGNORECASE) for pattern in patterns]
    found = [
        node
        for node in nodes
        if (package is None or node.package == package)
        and any(
            pattern.fullmatch(normalized(value))
            for pattern in wanted
            for value in (node.text, node.description)
            if value
        )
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
#: The prompt sheet's button from the scan page to the credential view.
USE_CREDENTIAL = ("Use PIN", "Use password", "Use pattern")


def pin_entry(nodes: list[UiNode]) -> UiNode | None:
    for node in nodes:
        if any(name in node.resource_id for name in PIN_ENTRY_IDS):
            return node
    return None


def pin_pad(nodes: list[UiNode]) -> tuple[dict[str, UiNode], UiNode] | None:
    """The PIN pad of BiometricPrompt's credential sheet (Android 17 draws its own, without a text field): its digit
    buttons by digit and its enter key, or None when the page has no such pad."""
    if not any(node.resource_id.endswith("cred_pin_pad") for node in nodes):
        return None
    digits = {node.text: node for node in nodes if len(node.text) == 1 and node.text.isdigit()}
    enter = next((node for node in nodes if node.resource_id.endswith("key_enter")), None)
    if len(digits) != 10 or enter is None:
        return None
    return digits, enter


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


#: The words of a call the policy refuses at the binder driver (before the service sees it): a failed transaction,
#: which Java throws as DeadObjectException, or SecurityException for a permission error. EX_SECURITY from the service
#: itself, which a call that got through gets, is `denied`.
REFUSED_AT_BINDER = ("transport:DeadObjectException", "transport:SecurityException")
DENIED_BY_SERVICE = ("denied",)
#: A call that libbinder refuses in the caller's own process (a system context calling a vendor-stability binder).
REFUSED_BY_STABILITY = ("transport:IllegalArgumentException",)


def calls_all_in(service: dict, words: tuple[str, ...]) -> bool:
    """Whether the lookup found the service and every dispatched call gave one of `words`."""
    calls = service.get("calls", {})
    return (
        service.get("lookup") == LOOKUP_FOUND
        and bool(calls)
        and all(word in words for word in calls.values())
    )


def selinux_denials(text: str, fragments: tuple[str, ...]) -> list[str]:
    """The `avc: denied` lines of a log that name one of `fragments` (a domain, a service type, a class)."""
    return [
        line.strip()[:240]
        for line in text.splitlines()
        if "avc:" in line and "denied" in line and any(fragment in line for fragment in fragments)
    ]
