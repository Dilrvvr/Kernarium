#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the management console's wake bookkeeping and reply send without
booting a guest.

A host suspend that queued behind another console request must not put the
guest to sleep after the host's wake. The count of wakes, the stamp a queued
request takes in the interrupt, and the two tests on them are cut out of the
series' own topic and compiled, in C, against the small kernel stand-in in
mconsole-suspend/; driver.cpp plays the console around them. The handlers
that call them are not compiled, so this test also checks in the patch that
the interrupt stamps before it queues, that the suspend claims
suspend_request before it asks whether a wake overtook it and before it
enters the PM core, that the wake records itself through the helper, and that
mconsole_init() marks the console socket input-only on a Darwin host.

The reply send of mconsole_user.c is cut out the same way, as the last topic
that writes it has it, and run on real Darwin sockets with a reset left on the
console and on a connected pair, its sends counted (send_driver.cpp).

The socket the host passes in (mconsole.fd=) is cut out the same way: the
function that takes it accepts only a connected Unix datagram socket
(take_driver.cpp), and the receive that serves it takes a request only whole,
with an identifier that a request has (request_driver.cpp). The patch is
checked for what the cut-out code cannot show: a version that is not the
socket's returns after its reply, and a console on the socket sends no
notification.
"""

__import__("sys").dont_write_bytecode = True

from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "kernel/common/tooling"))
import kernel_series  # noqa: E402

LINES = (
    ROOT / "kernel/mainline-6.18/patches/metadata.env",
    ROOT / "kernel/mainline-6.18/slices/x86_64/patches/metadata.env",
)
FILE = "arch/um/drivers/mconsole_kern.c"
FIRST = "static struct mc_request *suspend_request;"
SENDER_FILE = "arch/um/drivers/mconsole_user.c"
SENDER = "static ssize_t mconsole_send("
SENDER_HEAD = """#include <errno.h>
#include <sys/socket.h>
#include <sys/types.h>
ssize_t test_sendto(int, const void *, size_t, int, const struct sockaddr *,
                    socklen_t);
ssize_t test_connected_send(int, const void *, size_t, int);
#define sendto test_sendto
#define send test_connected_send
"""
SENDER_TAIL = """
ssize_t test_send(int fd, const void *reply, size_t len,
                  const struct sockaddr *to, socklen_t to_len)
{
    return mconsole_send(fd, reply, len, to, to_len);
}
"""
PASSED_HEAD = """#include <errno.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
#include "request.h"
"""
PASSED_TAIL = """
int test_take_socket(int fd)
{
    return mconsole_take_socket(fd);
}
"""
HOST_SOCKET = "static int host_socket = -1;"
RECEIVE_START = "\treq->passed = fd == host_socket;"
RECEIVE_END = "\t} else {"
KERN_FILE = "arch/um/drivers/mconsole_kern.c"
HELPER = "static bool mconsole_overtaken("
WAKE_SOURCE = "irq_set_irq_wake(MCONSOLE_IRQ, 1)"
INPUT_ONLY = "os_irq_wake_on_input_only(sock);"

TAIL = """
void test_note_wake(void)
{
	mconsole_note_wake();
}

bool test_overtaken(const struct mc_request *request)
{
	return mconsole_overtaken(request);
}

struct mc_request **test_suspend_request(void)
{
	return &suspend_request;
}

bool *test_suspend_woken(void)
{
	return &suspend_woken;
}
"""


def run(*args, cwd=None):
    subprocess.run(args, cwd=cwd, check=True, timeout=60)


def hunks(patch, name=FILE):
    """The new side (context and added lines) of each hunk of a file in a patch."""
    result = []
    current = None
    in_file = False
    for text in patch.read_text(encoding="utf-8").splitlines():
        if text.startswith("diff --git "):
            in_file = text.endswith(" b/" + name)
            current = None
        elif not in_file:
            continue
        elif text.startswith("@@"):
            current = []
            result.append(current)
        elif current is not None and text[:1] in (" ", "+"):
            current.append(text[1:])
    return result


def topic(line):
    """The hunks of the series' topic that adds the wake count, or exit."""
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            found = hunks(patch)
            if any(HELPER in "\n".join(hunk) for hunk in found):
                return found
    raise SystemExit(f"no topic of {line} adds {HELPER.strip()}")


def reply_sender(line):
    """mconsole_send() as the last topic that writes it has it, for its reply."""
    sender = None
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            found = hunks(patch, SENDER_FILE)
            for hunk in found:
                starts = [i for i, text in enumerate(hunk) if text.startswith(SENDER)]
                if not starts:
                    continue
                if not any(
                    "n = mconsole_send(req->originating_fd" in text
                    for other in found
                    for text in other
                ):
                    raise SystemExit("a reply must be sent through mconsole_send()")
                start = starts[0]
                end = next(i for i in range(start, len(hunk)) if hunk[i] == "}")
                sender = "\n".join(hunk[start : end + 1]) + "\n"
    if sender is None:
        raise SystemExit(f"no topic of {line} adds {SENDER.strip()}")
    return sender


def passed_socket(line):
    """mconsole_take_socket() and the passed socket's receive, as the topic has them."""
    take = receive = None
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            for hunk in hunks(patch, SENDER_FILE):
                if HOST_SOCKET in hunk:
                    start = hunk.index(HOST_SOCKET)
                    end = next(i for i in range(start, len(hunk)) if hunk[i] == "}")
                    take = "\n".join(hunk[start : end + 1]) + "\n"
                if RECEIVE_START in hunk:
                    start = hunk.index(RECEIVE_START)
                    end = next(i for i in range(start, len(hunk)) if hunk[i] == RECEIVE_END)
                    receive = (
                        "\nint test_take_request(int fd, struct mc_request *req)\n{\n"
                        + "\n".join(hunk[start:end])
                        + "\n\t}\n\treturn 1;\n}\n"
                    )
    if take is None or receive is None:
        raise SystemExit(f"no topic of {line} takes a socket the host passes in")
    return PASSED_HEAD + take + receive + PASSED_TAIL


def passed_socket_wiring(line):
    """What the cut-out code cannot show: the mismatch's return, and no notification."""
    version = notified = False
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            for hunk in hunks(patch, SENDER_FILE):
                lines = [text.strip() for text in hunk]
                for i, text in enumerate(lines):
                    if text.startswith("STRING(MCONSOLE_VERSION)") and text.endswith(
                        '" clients", 1, 0);'
                    ):
                        rest = [t for t in lines[i + 1 :] if not t.startswith(("/*", "*"))]
                        version = rest[:2] == ["if (req->passed)", "return 0;"]
            for hunk in hunks(patch, KERN_FILE):
                lines = [text.strip() for text in hunk]
                if "mconsole_greet(sock);" in lines and "notify_socket = NULL;" in lines:
                    notified = lines.index("notify_socket = NULL;") < lines.index(
                        "mconsole_greet(sock);"
                    )
    if not version:
        raise SystemExit(
            "a request of another version on the passed socket must return after its reply"
        )
    if not notified:
        raise SystemExit("a console on the passed socket must clear its notification socket")


def build_and_run(work, fixtures, name, text, driver):
    source = work / f"{name}.c"
    source.write_text(text, encoding="utf-8")
    run(
        "cc",
        "-std=gnu11",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{fixtures}",
        "-c",
        str(source),
        "-o",
        str(work / f"{name}.o"),
    )
    run(
        "c++",
        "-std=c++20",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{fixtures}",
        str(fixtures / driver),
        str(work / f"{name}.o"),
        "-o",
        str(work / name),
    )
    run(str(work / name), cwd=work)


def bookkeeping(found):
    """From suspend_request to the end of mconsole_overtaken(), in one hunk."""
    for hunk in found:
        if FIRST not in hunk or not any(text.startswith(HELPER) for text in hunk):
            continue
        start = hunk.index(FIRST)
        last = next(i for i, text in enumerate(hunk) if text.startswith(HELPER))
        end = next(i for i in range(last, len(hunk)) if hunk[i] == "}")
        return "\n".join(hunk[start : end + 1]) + "\n"
    raise SystemExit("the wake bookkeeping is not one hunk after suspend_request")


def before(lines, first, second):
    """Whether the first line is present and comes before the second."""
    firsts = [i for i, text in enumerate(lines) if first in text]
    seconds = [i for i, text in enumerate(lines) if second in text]
    return bool(firsts) and bool(seconds) and firsts[0] < seconds[0]


def call_order(found):
    lines = [text for hunk in found for text in hunk]
    if not before(
        lines, "mconsole_stamp_request(&new->request);", "list_add(&new->list, &mc_requests);"
    ):
        raise SystemExit("the interrupt must stamp a request before it queues it")
    if not before(lines, "cmpxchg(&suspend_request, NULL, req)", "mconsole_overtaken(req)"):
        raise SystemExit("a suspend must claim suspend_request before it reads the wakes")
    if not before(lines, "mconsole_overtaken(req)", "error = pm_suspend(PM_SUSPEND_MEM);"):
        raise SystemExit("a suspend must ask whether a wake overtook it before the PM core")
    if not before(lines, "mconsole_note_wake();", "pm_system_wakeup();"):
        raise SystemExit("a wake must record itself before it wakes the PM core")


def input_only_wiring(line):
    """mconsole_init() marks its socket where it makes it a wake source."""
    for series in kernel_series.check(kernel_series.load_line(line)):
        for patch in series.patches:
            for hunk in hunks(patch):
                calls = [i for i, text in enumerate(hunk) if text.strip() == INPUT_ONLY]
                if not calls:
                    continue
                before_call = hunk[: calls[0]]
                guards = [text for text in before_call if text.startswith("#")]
                wake_source = any(WAKE_SOURCE in text for text in before_call)
                if wake_source and guards[-1:] == ["#ifdef UML_HOST_DARWIN"]:
                    return
    raise SystemExit("mconsole_init() must mark the console socket input-only")


def main():
    fixtures = Path(__file__).with_name("mconsole-suspend")
    for line in LINES:
        found = topic(line)
        call_order(found)
        input_only_wiring(line)
        text = bookkeeping(found)
        sender = reply_sender(line)
        passed = passed_socket(line)
        passed_socket_wiring(line)
        with tempfile.TemporaryDirectory(prefix="uml-mconsole-suspend-") as temporary:
            work = Path(temporary)
            build_and_run(
                work,
                fixtures,
                "mconsole_suspend",
                '#include "kernel.h"\n' + text + TAIL,
                "driver.cpp",
            )
            build_and_run(
                work,
                fixtures,
                "mconsole_send",
                SENDER_HEAD + sender + SENDER_TAIL,
                "send_driver.cpp",
            )
            build_and_run(work, fixtures, "mconsole_take", passed, "take_driver.cpp")
            build_and_run(work, fixtures, "mconsole_request", passed, "request_driver.cpp")


if __name__ == "__main__":
    main()
