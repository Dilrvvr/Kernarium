#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A test's own management console for the guest it boots.

With ``uml_dir=`` among its kernel arguments the launcher leaves the console to
whoever chose the directory: its host passes the guest no socket and sends it
nothing, and the guest listens at ``<directory>/mconsole``. The test is then
that socket's only client, on one connected socket for the guest's life,
which a Darwin host needs. Replies carry no identifier, so the only requests
that may be outstanding together are a ``wake`` and one other, told apart by
the wake's ``running``.
"""

from __future__ import annotations

import pathlib
import select
import socket
import struct
import time

MAGIC = 0xCAFEBABE
VERSION = 2
DATA = 512
HEADER = struct.Struct("<III")


def console_directory(private: pathlib.Path) -> pathlib.Path:
    """Where the guests a test boots one at a time under `private` listen."""
    return private / "c"


def console_argument(private: pathlib.Path) -> str:
    """The kernel argument that gives such a guest's console to the test."""
    directory = console_directory(private)
    directory.mkdir(exist_ok=True)
    # A guest that was killed leaves its socket, which the next cannot bind.
    (directory / "mconsole").unlink(missing_ok=True)
    return f"uml_dir={directory}"


class Request:
    """One request and, once it has come, its reply."""

    def __init__(self, console: GuestConsole, command: str) -> None:
        self._console = console
        self.command = command
        # The error flag and text of the last datagram of the reply.
        self.reply: tuple[int, str] | None = None

    def answer(self) -> tuple[int, str] | None:
        """The reply, or None while there is none."""
        self._console.read_replies()
        return self.reply

    def close(self) -> None:
        """Stops waiting for a reply."""
        self._console.forget(self)


class GuestConsole:
    """The one client of the console of a guest booted with `console_argument`."""

    def __init__(self, private: pathlib.Path) -> None:
        self.directory = console_directory(private)
        self.path = self.directory / "mconsole"
        self._client = self.directory / "mc"
        self._socket: socket.socket | None = None
        self._bound = 0  # the inode of the guest's socket it is connected to
        self._pending: list[Request] = []

    def send(self, command: str) -> Request:
        """Sends a request; raises OSError when the console is gone."""
        wake = command == "wake"
        self.read_replies()
        if any((pending.command == "wake") == wake for pending in self._pending):
            raise RuntimeError(f"mconsole {command}: a request like it is still outstanding")
        data = command.encode()
        self._connected().send(HEADER.pack(MAGIC, VERSION, len(data)) + data.ljust(DATA, b"\0"))
        request = Request(self, command)
        self._pending.append(request)
        return request

    def exchange(self, command: str, seconds: float) -> tuple[int, str]:
        """Sends a request and waits for its reply; raises TimeoutError."""
        request = self.send(command)
        try:
            deadline = time.monotonic() + seconds
            while (answer := request.answer()) is None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(f"mconsole {command}: no reply in {seconds:.0f} s")
                select.select([self._socket], [], [], remaining)
            return answer
        finally:
            request.close()

    def read_replies(self) -> None:
        """Gives each datagram that has come to the request it answers."""
        while self._socket is not None:
            try:
                datagram = self._socket.recv(HEADER.size + DATA)
            except (BlockingIOError, ConnectionError):
                return
            error, more, length = HEADER.unpack_from(datagram)
            end = HEADER.size + min(length, DATA)
            text = datagram[HEADER.size : end].rstrip(b"\0").decode(errors="replace")
            request = self._owner(not error and not more and text == "running")
            if request is not None and not more:
                request.reply = (error, text)
                self._pending.remove(request)

    def forget(self, request: Request) -> None:
        if request in self._pending:
            self._pending.remove(request)

    def close(self) -> None:
        if self._socket is not None:
            self._socket.close()
            self._socket = None
            self._client.unlink(missing_ok=True)

    def _owner(self, running: bool) -> Request | None:
        for request in self._pending:
            if (request.command == "wake") == running:
                return request
        # A wake answered with anything else is still the wake's own.
        return self._pending[0] if self._pending and not running else None

    def _connected(self) -> socket.socket:
        # A guest that restarted listens on a new socket.
        if self._socket is not None and not self._pending:
            if not self.path.is_socket() or self.path.stat().st_ino != self._bound:
                self.close()
        if self._socket is None:
            if not self.path.is_socket():
                raise FileNotFoundError(f"the guest's management console is not {self.path}")
            endpoint = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            try:
                self._client.unlink(missing_ok=True)
                endpoint.bind(str(self._client))
                endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
                self._bound = self.path.stat().st_ino
                endpoint.connect(str(self.path))
                endpoint.setblocking(False)
            except BaseException:
                endpoint.close()
                raise
            self._socket = endpoint
        return self._socket
