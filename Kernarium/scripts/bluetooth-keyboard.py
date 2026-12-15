#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stream a Bluetooth test keyboard to a BlueZ peer over an existing SSH connection.

--proof runs a non-connectable check. Otherwise feed one command per line:
  start pair [trace]             Open a pairing window, optionally checking HCI traffic
  reconnect [trace]              Advertise for the bond created in this session
  wait SECONDS                   Wait for the bonded peer to subscribe (1–180)
  down USAGE / up USAGE          Change a Keyboard/Keypad usage (decimal or 0x...)
  all-up                         Queue the all-released report and observe it in trace mode
  disconnect                     Stop advertising and disconnect the test peer
  outputs                        Read the observed lock-key LED writes
  forget                         Disconnect and remove only the test bond
  stop                           Unregister, read back state and end the session

Send modifier usages 0xe0–0xe7 independently to keep them held across other
keystrokes. Commands receive one ok/error line. The session has a hard
deadline, and EOF triggers cleanup. Pairing mode is for an approved device
row with the controller reserved for this keyboard. The installed guard
uses non-interactive sudo and removes the row's bond at exit. Closing
command input cancels a pending wait once its queued commands are exhausted.
"""

import argparse
import os
from pathlib import Path
import re
import select
import shlex
import subprocess
import sys
import time

SCRIPTS = Path(__file__).resolve().parent
BOOTSTRAP = """
import ast, sys, types
stream = sys.stdin.buffer.raw
for name in ("bluetooth_keyboard_trace", "bluetooth_keyboard_guard", "bluetooth_keyboard_report"):
    module = types.ModuleType(name)
    sys.modules[name] = module
    exec(compile(ast.literal_eval(stream.readline().decode()), name, "exec"), module.__dict__)
exec(compile(ast.literal_eval(stream.readline().decode()), "bluetooth_keyboard_peer", "exec"))
sys.exit(main())
"""
SESSION_TIMEOUT = 900


class Lines:
    def __init__(self, fd):
        self.fd = fd
        self.pending = b""
        self.eof = False

    def fill(self):
        chunk = os.read(self.fd, 4096)
        self.eof = not chunk
        self.pending += chunk
        if len(self.pending) > 8192:
            raise ValueError("line too long")

    def read(self, deadline, commands=None):
        while b"\n" not in self.pending:
            if self.eof:
                if self.pending:
                    raise ValueError("truncated protocol line")
                return None
            inputs = [self.fd]
            if commands is not None and b"\n" not in commands.pending:
                if commands.eof:
                    raise ValueError("command input closed while waiting")
                inputs.append(commands.fd)
            remaining = deadline - time.monotonic()
            ready = select.select(inputs, [], [], max(0, remaining))[0]
            if remaining <= 0 or not ready:
                raise TimeoutError("timed out waiting for a line")
            if self.fd in ready:
                self.fill()
            if commands is not None and commands.fd in ready:
                commands.fill()
        line, self.pending = self.pending.split(b"\n", 1)
        return line.decode("ascii")


class Keyboard:
    def __init__(self, host):
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", host):
            raise ValueError("expected an SSH host alias")
        self.host = host
        self.process = None

    def __enter__(self):
        payload = "".join(
            repr((SCRIPTS / script).read_text(encoding="utf-8")) + "\n"
            for script in (
                "bluetooth_keyboard_trace.py",
                "bluetooth_keyboard_guard.py",
                "bluetooth_keyboard_report.py",
                "bluetooth_keyboard_peer.py",
            )
        ).encode("utf-8")
        # A missing control socket must not fall back to establishing a login.
        self.process = subprocess.Popen(
            [
                "ssh",
                "-T",
                "-o",
                "BatchMode=yes",
                "-o",
                "ConnectTimeout=5",
                "-o",
                "ProxyCommand=/usr/bin/false",
                "-o",
                "ClearAllForwardings=yes",
                "-o",
                "PermitLocalCommand=no",
                "-o",
                "ForwardAgent=no",
                "-o",
                "ForwardX11=no",
                self.host,
                "python3 -u -B -c " + shlex.quote(BOOTSTRAP),
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        self.lines = Lines(self.process.stdout.fileno())
        os.set_blocking(self.process.stdin.fileno(), False)
        try:
            self.write(payload, 10)
            self.ready = self.response(30)
        except BaseException:
            self.close()
            raise
        return self

    def write(self, payload, seconds):
        fd = self.process.stdin.fileno()
        deadline = time.monotonic() + seconds
        while payload:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([], [fd], [], remaining)[1]:
                raise TimeoutError("timed out writing to peer")
            payload = payload[os.write(fd, payload) :]

    def response(self, timeout, commands=None):
        line = self.lines.read(time.monotonic() + timeout, commands)
        if line is None:
            raise ValueError("SSH peer closed the protocol")
        if not line.startswith("ok "):
            raise ValueError(line if line.startswith("error ") else "invalid peer response")
        return line

    def command(self, line, commands=None):
        if not line or len(line) > 128 or not line.isascii() or "\n" in line or "\r" in line:
            raise ValueError("expected one ASCII command")
        self.write((line + "\n").encode("ascii"), 5)
        words = line.split()
        if len(words) == 2 and words[0] == "wait" and words[1].isdigit():
            return self.response(min(int(words[1]), 180) + 10, commands)
        return self.response(25)

    def close(self):
        self.process.stdin.close()
        try:
            return self.process.wait(timeout=24)
        except subprocess.TimeoutExpired:
            self.process.kill()
            return self.process.wait(timeout=3)
        finally:
            self.process.stdout.close()

    def __exit__(self, kind, value, traceback):
        result = self.close()
        if kind is None and result:
            raise ValueError(f"SSH keyboard session exited {result}")


class PrivateArguments(argparse.ArgumentParser):
    def error(self, _message):
        self.exit(2, "keyboard: invalid arguments (see --help)\n")


def main():
    parser = PrivateArguments(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--host",
        default=os.environ.get("KERNARIUM_BLUETOOTH_SSH_HOST"),
        help="existing SSH host alias (or KERNARIUM_BLUETOOTH_SSH_HOST)",
    )
    parser.add_argument(
        "--proof", action="store_true", help="perform only the local broadcast proof"
    )
    options = parser.parse_args()
    if not options.host:
        parser.error("name the peer with --host or KERNARIUM_BLUETOOTH_SSH_HOST")
    try:
        with Keyboard(options.host) as keyboard:
            print(keyboard.ready, flush=True)
            if options.proof:
                print(keyboard.command("start proof"), flush=True)
                print(keyboard.command("stop"), flush=True)
            else:
                lines = Lines(sys.stdin.fileno())
                deadline = time.monotonic() + SESSION_TIMEOUT
                while (line := lines.read(deadline)) is not None:
                    print(keyboard.command(line, lines), flush=True)
                    if line == "stop":
                        break
                else:
                    print(keyboard.command("stop"), flush=True)
    except ValueError as error:
        print(f"keyboard: {error}", file=sys.stderr)
        return 1
    except (OSError, subprocess.SubprocessError):
        print("keyboard: SSH transport failed", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
