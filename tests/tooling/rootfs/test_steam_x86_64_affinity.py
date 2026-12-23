#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Which vCPUs the Deckarium session's programs may use while Steam runs a game.

Each case works on a fake /proc and on the kernel's affinity calls recorded over it; nothing starts
a guest, an X server or a process. The X server is a stand-in that speaks the protocol over a
socket pair.
"""

from __future__ import annotations

import importlib.util
import io
import os
import shutil
import signal
import socket
import struct
import sys
import tempfile
import threading
import time
import types
import unittest
from contextlib import suppress
from pathlib import Path
from unittest import mock

# The overlay is copied into the image: leave no bytecode beside it.
sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[3]
LIBEXEC = ROOT / "tools/rootfs/steam-x86_64/overlay/usr/local/libexec"
sys.path.insert(0, str(LIBEXEC))


def load_tool(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


launcher = load_tool("steam_affinity_launcher", LIBEXEC / "kernarium-steam.py")

SESSION = "0::/user.slice/user-1000.slice/session-c1.scope\n"
SERVICES = "0::/user.slice/user-1000.slice/user@1000.service/session.slice/"


class Guest:
    """A fake /proc, and the kernel's two affinity calls over its threads."""

    def __init__(self, directory: Path, cpus: int = 6) -> None:
        self.proc = directory / "proc"
        self.every = frozenset(range(cpus))
        self.masks: dict[int, frozenset[int]] = {}
        self.calls: list[tuple[int, frozenset[int]]] = []
        # Called after a thread's vCPUs are set, to make the guest change in the middle of a pass.
        self.hooks: list = []
        (self.proc / "self").mkdir(parents=True)
        (self.proc / "self/cgroup").write_text(SESSION)
        (self.proc / "sys").mkdir()

    def add(
        self,
        pid: int,
        name: str,
        parent: int = 1,
        *,
        words: tuple[str, ...] = (),
        group: str = SESSION,
        threads: int = 1,
    ) -> int:
        entry = self.proc / str(pid)
        (entry / "task").mkdir(parents=True)
        fields = ["S", str(parent), *["0"] * 17, str(1000 + pid)]
        (entry / "stat").write_text(f"{pid} ({name}) {' '.join(fields)}\n")
        (entry / "comm").write_text(f"{name}\n")
        (entry / "cmdline").write_bytes(
            b"".join(word.encode() + b"\0" for word in words or (name,))
        )
        (entry / "cgroup").write_text(group)
        inherited = self.masks.get(parent, self.every)
        for number in range(threads):
            self.thread(pid, pid if number == 0 else pid * 100 + number, inherited)
        return pid

    def reaper(self, pid: int, parent: int, app: int, group: str = SESSION) -> int:
        words = ("/x/ubuntu12_32/reaper", "SteamLaunch", f"AppId={app}", "--", "/x/proton", "run")
        return self.add(pid, "reaper", parent, words=words, group=group)

    def thread(self, pid: int, task: int, mask: frozenset[int] | None = None) -> None:
        (self.proc / str(pid) / "task" / str(task)).mkdir()
        self.masks[task] = self.masks[pid] if mask is None else frozenset(mask)

    def end(self, *pids: int) -> None:
        for pid in pids:
            for task in (self.proc / str(pid) / "task").iterdir():
                del self.masks[int(task.name)]
            shutil.rmtree(self.proc / str(pid))

    def mask(self, pid: int) -> set[int]:
        """The vCPUs of every thread of a process, which must all be the same."""
        seen = {self.masks[int(task.name)] for task in (self.proc / str(pid) / "task").iterdir()}
        assert len(seen) == 1, (pid, seen)
        return set(seen.pop())

    def get(self, task: int) -> set[int]:
        if task not in self.masks:
            raise ProcessLookupError(task)
        return set(self.masks[task])

    def set(self, task: int, cpus) -> None:
        if task not in self.masks:
            raise ProcessLookupError(task)
        self.masks[task] = frozenset(cpus)
        self.calls.append((task, frozenset(cpus)))
        for hook in list(self.hooks):
            hook(task)


class Wire:
    """The launcher's end of a socket pair: connected already, so `connect` does nothing."""

    def __init__(self, end: socket.socket) -> None:
        self.end = end

    def connect(self, _path: str) -> None:
        pass

    def __getattr__(self, name: str):
        return getattr(self.end, name)


def x_setup() -> bytes:
    """What a server answers a greeting with: one screen, its root window 1 and its size."""
    body = struct.pack("<16xHHBB10x", 4, 0, 1, 1) + b"fake" + bytes(8)
    body += struct.pack("<I16xHH16x", 1, 1280, 720)
    return struct.pack("<BxHHH", 1, 11, 0, len(body) // 4) + body


class Frames:
    """A socket with these bytes to give, for frames that no server should send."""

    def __init__(self, data: bytes) -> None:
        self.data = io.BytesIO(data)

    def connect(self, _path: str) -> None:
        pass

    def settimeout(self, _seconds: float) -> None:
        pass

    def sendall(self, _data: bytes) -> None:
        pass

    def recv(self, size: int) -> bytes:
        assert size <= 1 << 20, size
        return self.data.read(size)

    def close(self) -> None:
        pass


class FakeX:
    """An X server with window properties and a pointer. `held`, it takes requests and answers none."""

    def __init__(self) -> None:
        self.properties: dict[int, dict[str, int]] = {1: {}}  # 1 is the root window
        self.closed: list[int] = []  # listed as the root's children, gone when asked about
        self.pointer = (0, 0)
        self.warps: list[tuple[int, int]] = []
        self.cookies: list[tuple[bytes, bytes]] = []
        self.held = False
        self.ends: list[socket.socket] = []

    def socket(self, *_family: int) -> Wire:
        client, server = socket.socketpair()
        self.ends.append(server)
        threading.Thread(target=self.serve, args=(server,), daemon=True).start()
        return Wire(client)

    def close(self) -> None:
        for end in self.ends:
            with suppress(OSError):
                end.shutdown(socket.SHUT_RDWR)

    def serve(self, end: socket.socket) -> None:
        with suppress(OSError), end, end.makefile("rb") as stream:

            def padded(size: int) -> bytes:
                return stream.read(size + -size % 4)[:size]

            head = stream.read(12)
            if len(head) < 12:
                return
            name, secret = struct.unpack_from("<6xHH", head)
            self.cookies.append((padded(name), padded(secret)))
            if not self.held:
                end.sendall(x_setup())
            atoms: dict[int, str] = {}
            event = struct.pack("<B31x", 34)  # one that no client asks for, before the first answer
            while head := stream.read(4):
                opcode, length = struct.unpack("<BxH", head)
                body = stream.read(4 * length - 4)
                if self.held:
                    continue
                answer = self.answer(opcode, body, atoms)
                if answer is not None:
                    end.sendall(event + answer)
                    event = b""

    def answer(self, opcode: int, body: bytes, atoms: dict[int, str]) -> bytes | None:
        if opcode == 16:  # InternAtom
            (size,) = struct.unpack_from("<H", body)
            atom = 100 + len(atoms)
            atoms[atom] = body[4 : 4 + size].decode()
            return struct.pack("<BxHII20x", 1, 0, 0, atom)
        if opcode == 20:  # GetProperty
            window, atom = struct.unpack_from("<II", body)
            if window not in self.properties:
                return struct.pack("<BB30x", 0, 3)  # BadWindow
            value = self.properties[window].get(atoms[atom])
            if value is None:
                return struct.pack("<B31x", 1)
            return struct.pack("<BBHIIII12xI", 1, 32, 0, 1, 6, 0, 1, value)
        if opcode == 15:  # QueryTree
            children = [window for window in self.properties if window != 1] + self.closed
            reply = struct.pack("<BxHIIIH14x", 1, 0, len(children), 1, 0, len(children))
            return reply + struct.pack(f"<{len(children)}I", *children)
        if opcode == 38:  # QueryPointer
            return struct.pack("<BBHIIIhhhhH6x", 1, 1, 0, 0, 1, 0, *self.pointer, 0, 0, 0)
        if opcode == 41:  # WarpPointer has no reply
            self.warps.append(struct.unpack_from("<hh", body, 16))
            return None
        assert opcode == 43, opcode  # GetInputFocus
        return struct.pack("<BxHII20x", 1, 0, 0, 1)


class Screen:
    """What Gamescope says is in front, as the case sets it."""

    def __init__(self) -> None:
        self.front = False
        self.asked = 0

    def game_in_front(self) -> bool:
        self.asked += 1
        return self.front

    def silent(self) -> bool:
        return False


def serve_x(case: unittest.TestCase) -> FakeX:
    """A `FakeX` as the display of `case`, with time to answer that no loaded host misses."""
    server = FakeX()
    case.addCleanup(server.close)
    stand_in = types.SimpleNamespace(socket=server.socket, AF_UNIX=socket.AF_UNIX)
    case.enterContext(mock.patch.object(launcher, "socket", stand_in, create=True))
    case.enterContext(mock.patch.object(launcher, "X_ANSWER_SECONDS", 5.0, create=True))
    case.enterContext(mock.patch.dict(os.environ, {"DISPLAY": ":7"}))
    case.enterContext(mock.patch.dict(os.environ))
    os.environ.pop("XAUTHORITY", None)
    return server


class Case(unittest.TestCase):
    cpus = 6

    def setUp(self) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.guest = Guest(directory, self.cpus)
        self.screen = Screen()
        for name, call in (
            ("sched_getaffinity", self.guest.get),
            ("sched_setaffinity", self.guest.set),
        ):
            self.enterContext(mock.patch.object(launcher.os, name, call, create=True))
        self.affinity = launcher.Affinity(set(self.guest.every), self.screen, self.guest.proc)

    def desktop(self) -> None:
        """Gamescope's session with Steam and its web helper, and the sound's three services."""
        guest = self.guest
        guest.add(10, "gamescope-wl", threads=3)
        guest.add(11, "Xwayland", 10, threads=2)
        guest.add(12, "python3", 10)
        guest.add(13, "steam", 12, threads=4)
        guest.add(14, "steamwebhelper", 13, threads=5)
        for pid, name in ((20, "pipewire"), (21, "pipewire-pulse"), (22, "wireplumber")):
            guest.add(pid, name, group=f"{SERVICES}{name}.service\n", threads=3)

    def game(self, reaper: int = 30, app: int = 440, parent: int = 13) -> list[int]:
        """A game as Steam starts it: the reaper, Proton's processes, Wine's and the program, in a scope of
        the person's service manager, not in the session's control group."""
        guest = self.guest
        scope = (
            f"{SERVICES.replace('session.slice', 'app.slice')}app-steam-app{app}-{reaper}.scope\n"
        )
        guest.reaper(reaper, parent, app, group=scope)
        guest.add(reaper + 1, "python3", reaper, group=scope)
        guest.add(reaper + 2, "wineserver", reaper, group=scope)
        guest.add(reaper + 3, "services.exe", reaper + 1, group=scope)
        guest.add(reaper + 4, "noita.exe", reaper + 1, threads=8, group=scope)
        return [reaper + number for number in range(5)]

    def tick(self, front: bool | None = None) -> None:
        if front is not None:
            self.screen.front = front
        self.affinity.tick()

    def assert_masks(self, pids, expected: set[int]) -> None:
        for pid in pids:
            self.assertEqual(self.guest.mask(pid), expected, f"process {pid}")


DESKTOP = (10, 11, 12, 13, 14)
SOUND = (20, 21, 22)
# While no game runs, the web helper of the desktop and everything else of the person's.
WEB = (14,)
NOT_WEB = (10, 11, 12, 13, *SOUND)
EVERY = set(range(6))


class Layout(unittest.TestCase):
    def test_by_the_number_of_vcpus(self) -> None:
        expected = {
            1: None,
            2: None,
            3: None,
            4: ({0, 1, 2}, {3}, {3}),
            5: ({0, 1, 2, 3}, {4}, {4}),
            6: ({0, 1, 2, 3}, {4}, {5}),
            7: ({0, 1, 2, 3, 4}, {5}, {6}),
            8: ({0, 1, 2, 3, 4, 5}, {6}, {7}),
        }
        for count, layout in expected.items():
            with self.subTest(vcpus=count):
                got = launcher.cpu_layout(set(range(count)))
                self.assertEqual(got, None if layout is None else tuple(map(frozenset, layout)))

    def test_the_groups_of_a_time_without_a_game(self) -> None:
        expected = {
            1: None,
            2: None,
            3: None,
            4: ({0, 1, 2}, {3}),
            5: ({0, 1, 2}, {3, 4}),
            6: ({0, 1, 2, 3}, {4, 5}),
            7: ({0, 1, 2, 3, 4}, {5, 6}),
            8: ({0, 1, 2, 3, 4}, {5, 6, 7}),
        }
        for count, groups in expected.items():
            with self.subTest(vcpus=count):
                got = launcher.cpu_groups(set(range(count)))
                self.assertEqual(got, None if groups is None else tuple(map(frozenset, groups)))

    def test_counts_the_vcpus_it_is_given_not_their_numbers(self) -> None:
        self.assertEqual(
            launcher.cpu_layout({2, 3, 5, 7}),
            (frozenset({2, 3, 5}), frozenset({7}), frozenset({7})),
        )


class Binding(Case):
    def test_without_a_game_nothing_is_bound_and_no_server_is_asked(self) -> None:
        self.desktop()
        self.tick(front=True)
        self.assertEqual(self.guest.calls, [])
        self.assertEqual(self.screen.asked, 0)

    def test_a_game_is_what_is_below_a_reaper_of_steam_not_a_name(self) -> None:
        self.desktop()
        guest = self.guest
        # A program with a game's name, a reaper with no launch and Gamescope's own reaper.
        guest.add(40, "noita.exe", 13)
        guest.add(41, "reaper", 13, words=("reaper", "--", "x"))
        guest.add(42, "gamescopereaper", 10, words=("gamescopereaper", "SteamLaunch", "AppId=1"))
        guest.add(43, "reaper", 13, words=("reaper", "--", "SteamLaunch", "AppId=1"))
        guest.add(44, "reaper", 13, words=("reaper", "AppId=2", "--", "x"))
        self.tick()
        self.assertEqual(guest.calls, [])
        tree = self.game()
        self.tick()
        self.assert_masks(tree, {0, 1, 2, 3})
        # A web helper is never the game, and neither is anything else of the desktop.
        self.assert_masks((*DESKTOP, *SOUND, 40, 41, 42, 43, 44), EVERY)
        self.assertEqual(self.screen.asked, 1)

    def test_a_reaper_of_another_user_is_not_a_game(self) -> None:
        self.desktop()
        self.game()
        with mock.patch.object(launcher.os, "getuid", return_value=os.getuid() + 1):
            self.tick()
        self.assertEqual(self.guest.calls, [])

    def test_the_games_window_in_front_parts_the_sound_and_the_rest(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.assert_masks(tree, {0, 1, 2, 3})
        self.assert_masks(SOUND, {4})
        self.assert_masks(DESKTOP, {5})

    def test_the_sound_is_found_by_its_unit_not_by_its_name(self) -> None:
        self.desktop()
        self.guest.add(23, "pipewire", 13)
        self.guest.add(24, "rtkit", group=f"{SERVICES}wireplumber.service\n")
        self.guest.add(25, "gvfsd", group=f"{SERVICES}gvfs-daemon.service\n")
        self.game()
        self.tick(front=True)
        self.assert_masks((23,), {5})
        self.assert_masks((24,), {4})
        # A service of the person that is neither sound nor of the session stays as it is.
        self.assert_masks((25,), EVERY)

    def test_steam_in_front_gives_the_rest_every_vcpu_and_the_others_keep_theirs(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.tick(front=False)
        self.assert_masks(DESKTOP, EVERY)
        # The game runs on behind the menu, so the sound stays clear of it.
        self.assert_masks(SOUND, {4})
        self.assert_masks(tree, {0, 1, 2, 3})
        self.tick(front=True)
        self.assert_masks(DESKTOP, {5})
        self.assert_masks(SOUND, {4})

    def test_a_wake_with_nothing_new_binds_nothing(self) -> None:
        self.desktop()
        self.game()
        self.tick(front=True)
        calls = len(self.guest.calls)
        self.tick()
        self.tick()
        self.assertEqual(len(self.guest.calls), calls)

    def test_a_thread_the_game_placed_itself_is_not_bound_again(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        program = tree[-1]
        self.guest.masks[program * 100 + 1] = frozenset({2})
        self.tick(front=False)
        self.tick(front=True)
        self.assertEqual(self.guest.masks[program * 100 + 1], {2})

    def test_the_last_game_ending_frees_every_thread(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.guest.end(*tree)
        self.tick()
        self.assert_masks((*DESKTOP, *SOUND), EVERY)
        calls = len(self.guest.calls)
        self.tick()
        self.assertEqual(len(self.guest.calls), calls)

    def test_what_a_parted_program_started_is_freed_too(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.guest.add(50, "steamwebhelper", 14, threads=2)
        self.assert_masks((50,), {5})
        self.guest.end(*tree)
        self.tick()
        self.assert_masks((50,), EVERY)

    def test_a_game_in_the_sessions_own_group_is_still_the_game(self) -> None:
        self.desktop()
        self.guest.reaper(30, 13, 440)
        self.guest.add(31, "game", 30, threads=2)
        self.tick(front=True)
        self.assert_masks((30, 31), {0, 1, 2, 3})
        self.tick(front=False)
        self.assert_masks((30, 31), {0, 1, 2, 3})

    def test_what_a_parted_program_started_elsewhere_is_freed_by_the_menu(self) -> None:
        self.desktop()
        self.game()
        self.tick(front=True)
        self.guest.add(50, "tool", 13, group=f"{SERVICES}tool.scope\n")
        self.assert_masks((50,), {5})
        self.tick(front=False)
        self.assert_masks((50,), EVERY)

    def test_what_outlives_a_game_in_its_own_group_is_freed_at_the_end(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.guest.end(*tree[:-1])
        self.assert_masks((tree[-1],), {0, 1, 2, 3})
        self.tick()
        self.assert_masks((tree[-1],), EVERY)

    def test_a_second_game_starts_while_the_first_ends(self) -> None:
        self.desktop()
        first = self.game(30, 440)
        self.tick(front=True)
        self.guest.end(*first)
        second = self.game(60, 570)
        # Steam was on the last vCPU alone when it started the second one.
        self.assertEqual(self.guest.mask(60), {5})
        self.tick()
        self.assert_masks(second, {0, 1, 2, 3})
        self.assert_masks(DESKTOP, {5})
        self.guest.end(*second)
        self.tick()
        self.assert_masks((*DESKTOP, *SOUND), EVERY)

    def test_one_of_two_games_ending_leaves_the_other_bound(self) -> None:
        self.desktop()
        first = self.game(30, 440)
        second = self.game(60, 570)
        self.tick(front=True)
        self.guest.end(*first)
        self.tick()
        self.assert_masks(second, {0, 1, 2, 3})
        self.assert_masks(DESKTOP, {5})

    def test_release_frees_the_games_too(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.affinity.release()
        self.assert_masks((*DESKTOP, *SOUND, *tree), EVERY)

    def test_release_leaves_a_mask_that_was_not_given_here(self) -> None:
        self.desktop()
        self.guest.masks[11] = self.guest.masks[1101] = frozenset({1, 2})
        self.affinity.release()
        self.assertEqual(self.guest.calls, [])

    def test_a_process_that_ends_during_a_pass_is_no_error(self) -> None:
        self.desktop()
        tree = self.game()

        def end_the_program(task: int) -> None:
            if task == tree[0]:
                self.guest.end(tree[-1])

        self.guest.hooks.append(end_the_program)
        with mock.patch("builtins.print") as told:
            self.tick(front=True)
        told.assert_not_called()
        self.assert_masks(tree[:-1], {0, 1, 2, 3})
        self.assert_masks(DESKTOP, {5})

    def test_a_thread_made_during_a_pass_is_found_by_the_next_one(self) -> None:
        self.desktop()
        tree = self.game()
        program = tree[-1]

        def make_a_thread(task: int) -> None:
            if task == program:
                self.guest.hooks.clear()
                self.guest.thread(program, 9000, self.guest.every)

        self.guest.hooks.append(make_a_thread)
        self.tick()
        self.assert_masks((program,), {0, 1, 2, 3})

    def test_the_passes_end_when_threads_keep_coming(self) -> None:
        self.desktop()
        self.game()
        made: list[int] = []

        def keep_making(_task: int) -> None:
            if len(made) < 1000:
                made.append(9000 + len(made))
                self.guest.thread(34, made[-1], self.guest.every)

        self.guest.hooks.append(keep_making)
        self.tick()
        self.assertLess(len(made), 100)

    def test_a_cleanup_that_fails_is_tried_again_until_it_is_done(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        failure = OSError(12, "no memory")
        with (
            mock.patch.object(launcher.os, "listdir", side_effect=failure),
            mock.patch("builtins.print"),
        ):
            self.tick()  # the look fails, and so does the cleanup after it
        self.guest.end(*tree)
        self.tick()
        self.assert_masks((*DESKTOP, *SOUND), EVERY)

    def test_a_thread_that_could_not_be_freed_is_freed_at_a_later_wake(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.guest.end(*tree)

        def fail_for_steam(task: int, cpus) -> None:
            if task == 13:
                raise OSError(12, "no memory")
            self.guest.set(task, cpus)

        with mock.patch.object(launcher.os, "sched_setaffinity", fail_for_steam, create=True):
            self.tick()
        self.assertEqual(self.guest.masks[13], {5})
        self.tick()
        self.assert_masks((*DESKTOP, *SOUND), EVERY)

    def test_a_write_that_fails_on_the_way_to_the_menu_is_tried_again(self) -> None:
        self.desktop()
        self.game()
        self.tick(front=True)

        def fail_for_steam(task: int, cpus) -> None:
            if task == 13:
                raise OSError(12, "no memory")
            self.guest.set(task, cpus)

        with mock.patch.object(launcher.os, "sched_setaffinity", fail_for_steam, create=True):
            self.tick(front=False)
        self.assertEqual(self.guest.masks[13], {5})
        self.tick()
        self.assert_masks(DESKTOP, EVERY)
        self.assert_masks(SOUND, {4})

    def test_what_the_passes_leave_unplaced_is_taken_up_at_the_next_wake(self) -> None:
        self.desktop()
        tree = self.game()
        chain = [tree[-1]]
        real = launcher.session_tree

        def tree_then_child(*args):
            # Each program starts the next one after the processes were listed, before it is placed.
            found = real(*args)
            if args[0] and len(chain) < 5:
                chain.append(self.guest.add(50 + len(chain), "child", chain[-1]))
            return found

        with mock.patch.object(launcher, "session_tree", tree_then_child):
            self.tick()
            self.assertEqual(self.guest.mask(chain[-1]), EVERY)
            self.guest.masks[tree[-1]] = frozenset({2})  # the program's own choice meanwhile
            self.tick()
            self.tick()
        self.assert_masks(chain[1:], {0, 1, 2, 3})
        self.assertEqual(self.guest.masks[tree[-1]], {2})

    def test_a_sound_service_that_restarts_during_a_game_gets_its_vcpu(self) -> None:
        self.desktop()
        self.game()
        self.tick(front=True)
        old = 20
        # While the game is in front, and while Steam's menu is.
        for pid, front in ((23, True), (24, False)):
            with self.subTest(front=front):
                self.guest.end(old)
                self.guest.add(pid, "pipewire", group=f"{SERVICES}pipewire.service\n", threads=2)
                self.tick(front)
                self.assert_masks((pid,), {4})
                old = pid

    def test_an_error_turns_the_binding_off_and_frees_everything(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        with (
            mock.patch.object(self.screen, "game_in_front", side_effect=TypeError("broken")),
            mock.patch("builtins.print") as told,
        ):
            self.tick()
        self.assertIn("broken", told.call_args.args[0])
        self.assert_masks((*DESKTOP, *SOUND, *tree), EVERY)
        calls = len(self.guest.calls)
        self.tick()
        self.affinity.release()
        self.assertEqual(len(self.guest.calls), calls)


class FewVcpus(Case):
    cpus = 3

    def test_below_four_nothing_is_bound(self) -> None:
        self.desktop()
        self.affinity.page_stands()
        self.tick()
        self.game()
        self.tick(front=True)
        self.affinity.release()
        self.assertEqual(self.guest.calls, [])


class FourVcpus(Case):
    cpus = 4

    def test_the_sound_shares_the_last_vcpu(self) -> None:
        self.desktop()
        tree = self.game()
        self.tick(front=True)
        self.assert_masks(tree, {0, 1, 2})
        self.assert_masks((*DESKTOP, *SOUND), {3})
        self.tick(front=False)
        self.assert_masks(DESKTOP, {0, 1, 2, 3})
        self.assert_masks(SOUND, {3})


class AtRest(Case):
    """No game runs: the web helpers on vCPUs of their own, everything else of the person's on the others."""

    def stands(self) -> None:
        self.desktop()
        self.affinity.page_stands()
        self.tick()

    def test_nothing_is_bound_until_the_first_page_stands(self) -> None:
        self.desktop()
        self.tick()
        self.assertEqual(self.guest.calls, [])
        self.affinity.page_stands()
        self.tick()
        self.assert_masks(WEB, {0, 1, 2, 3})
        self.assert_masks(NOT_WEB, {4, 5})
        self.assertEqual(self.screen.asked, 0)

    def test_a_program_outside_the_sessions_group_is_bound_too(self) -> None:
        self.desktop()
        self.guest.add(25, "gvfsd", group=f"{SERVICES}gvfs-daemon.service\n")
        self.affinity.page_stands()
        self.tick()
        self.assert_masks((25,), {4, 5})

    def test_the_group_can_begin_with_the_first_web_helper(self) -> None:
        self.affinity = launcher.Affinity(
            set(self.guest.every), self.screen, self.guest.proc, early=True
        )
        self.guest.add(13, "steam", threads=4)
        self.tick()
        self.assertEqual(self.guest.calls, [])
        self.guest.add(14, "steamwebhelper", 13, threads=5)
        self.tick()
        self.assert_masks(WEB, {0, 1, 2, 3})
        self.assert_masks((13,), {4, 5})

    def test_a_later_web_helper_joins_at_the_next_wake(self) -> None:
        self.stands()
        # A helper's child inherits; one that Steam starts anew inherits Steam's vCPUs until the next wake.
        self.guest.add(15, "steamwebhelper", 14, threads=2)
        self.assert_masks((15,), {0, 1, 2, 3})
        self.guest.add(60, "steamwebhelper", 13, threads=3)
        self.assert_masks((60,), {4, 5})
        self.guest.calls.clear()
        self.tick()
        self.assert_masks((60,), {0, 1, 2, 3})
        self.assertEqual({task for task, _ in self.guest.calls}, {60, 6001, 6002})
        # A thread that a helper places itself later stays where it is.
        self.guest.masks[6001] = frozenset({1})
        self.tick()
        self.assertEqual(self.guest.masks[6001], {1})

    def test_a_wake_with_nothing_new_reads_no_process_tree(self) -> None:
        self.stands()
        self.guest.calls.clear()
        with mock.patch.object(launcher, "session_tree") as tree:
            self.tick()
            self.tick()
        tree.assert_not_called()
        self.assertEqual(self.guest.calls, [])

    def test_a_game_starts_on_a_free_desktop_and_the_group_returns_after_it(self) -> None:
        self.stands()
        tree = self.game()  # begun with Steam's vCPUs
        self.tick(front=False)
        self.assert_masks(tree, {0, 1, 2, 3})
        self.assert_masks((*DESKTOP, *SOUND), EVERY)
        self.tick(front=True)
        self.assert_masks(DESKTOP, {5})
        self.assert_masks(SOUND, {4})
        self.tick(front=False)
        self.assert_masks(DESKTOP, EVERY)
        self.guest.end(*tree)
        self.tick()
        self.assert_masks(WEB, {0, 1, 2, 3})
        self.assert_masks(NOT_WEB, {4, 5})

    def test_a_client_that_restarts_after_setup_is_not_grouped_until_the_next_run(self) -> None:
        for early in (False, True):
            with self.subTest(early=early):
                self.setUp()
                self.affinity = launcher.Affinity(
                    set(self.guest.every), self.screen, self.guest.proc, early=early
                )
                self.stands()
                self.assert_masks(WEB, {0, 1, 2, 3})
                self.affinity.setup_done()
                self.assert_masks((*DESKTOP, *SOUND), EVERY)
                # Steam restarts its client inside the launcher that runs.
                self.guest.end(13, 14)
                self.guest.add(15, "steam", 12, threads=2)
                self.guest.add(16, "steamwebhelper", 15)
                self.tick()
                self.tick()
                self.assert_masks((15, 16), EVERY)
                self.affinity.release()
                self.affinity.page_stands()
                self.tick()
                self.assert_masks((16,), {0, 1, 2, 3})
                self.assert_masks((15,), {4, 5})

    def test_a_next_client_starts_free(self) -> None:
        self.stands()
        self.affinity.release()
        self.assert_masks((*DESKTOP, *SOUND), EVERY)
        self.tick()
        self.assert_masks((*DESKTOP, *SOUND), EVERY)

    def test_the_group_can_be_left_out(self) -> None:
        self.affinity = launcher.Affinity(
            set(self.guest.every), self.screen, self.guest.proc, groups=False
        )
        self.stands()
        self.assertEqual(self.guest.calls, [])


class Switch(Case):
    def test_the_group_of_a_time_without_a_game(self) -> None:
        cmdline = self.guest.proc / "cmdline"
        cases = (
            ("", (True, False)),
            ("kernarium.webgroup=0", (False, False)),
            ("kernarium.webgroup.early=1", (True, True)),
        )
        with (
            mock.patch.object(launcher, "CMDLINE", cmdline),
            mock.patch.object(
                launcher.os, "sched_getaffinity", return_value=set(range(6)), create=True
            ),
            mock.patch.object(launcher.Affinity, "release"),
        ):
            for words, expected in cases:
                with self.subTest(words=words):
                    cmdline.write_text(f"root=/dev/ubda {words}\n")
                    affinity = launcher.session_affinity()
                    self.assertEqual((affinity.groups is not None, affinity.early), expected)

    def test_on_unless_the_command_line_says_no(self) -> None:
        cmdline = self.guest.proc / "cmdline"
        with (
            mock.patch.object(launcher, "CMDLINE", cmdline),
            mock.patch.object(
                launcher.os, "sched_getaffinity", return_value=set(range(6)), create=True
            ),
            mock.patch.object(launcher.Affinity, "release") as released,
        ):
            for words, on in (
                ("", True),
                ("kernarium.affinity=1", True),
                ("kernarium.affinity=0", False),
            ):
                with self.subTest(words=words):
                    cmdline.write_text(f"root=/dev/ubda {words}\n")
                    self.assertEqual(launcher.session_affinity() is not None, on)
        # What an earlier supervisor left is freed as the binding starts.
        self.assertEqual(released.call_count, 2)


class InFront(unittest.TestCase):
    """What the X server says, asked over the protocol."""

    def setUp(self) -> None:
        self.server = serve_x(self)

    def test_an_app_other_than_steam_is_focused_and_no_overlay_takes_input(self) -> None:
        overlay = {"STEAM_OVERLAY": 1, "STEAM_INPUT_FOCUS": 0}
        cases = (
            ("the game", 440, {2: overlay}, True),
            # A game added by hand is focused under an id that is not the one its reaper names.
            ("an id above 31 bits", 0x8000_0005, {2: overlay}, True),
            ("Steam", 769, {2: overlay}, False),
            ("no app", 0, {}, False),
            ("nothing", None, {}, False),
            ("the overlay takes input", 440, {2: overlay | {"STEAM_INPUT_FOCUS": 1}}, False),
            ("a window of Steam that takes input", 440, {2: {"STEAM_INPUT_FOCUS": 1}}, True),
        )
        for what, focused, windows, front in cases:
            with self.subTest(what=what):
                root = {} if focused is None else {"GAMESCOPE_FOCUSED_APP": focused}
                self.server.properties = {1: root, **windows}
                self.assertIs(launcher.GameScreen().game_in_front(), front)

    def test_neither_a_closed_window_nor_a_lost_server_ends_the_process(self) -> None:
        self.server.properties = {1: {"GAMESCOPE_FOCUSED_APP": 440}, 2: {}}
        self.server.closed = [3]
        screen = launcher.GameScreen()
        self.assertIs(screen.game_in_front(), True)
        self.server.close()
        with self.assertRaises(OSError):
            screen.game_in_front()
        # The connection that was lost is not kept: another is made once the pause is over.
        screen.again = 0.0
        self.assertIs(screen.game_in_front(), True)

    def test_a_frame_that_cannot_be_read_is_an_error_of_the_connection(self) -> None:
        good = x_setup()
        frames = (
            ("a setup with no body", struct.pack("<BxHHH", 1, 11, 0, 0)),
            ("a reply of 16 GiB", good + struct.pack("<B3xI24x", 1, 0xFFFF_FFFF)),
            ("a request of a name that is refused", good + struct.pack("<BB30x", 0, 2)),
        )
        for what, data in frames:
            with self.subTest(what=what):
                stand_in = types.SimpleNamespace(
                    socket=mock.Mock(return_value=Frames(data)), AF_UNIX=socket.AF_UNIX
                )
                with mock.patch.object(launcher, "socket", stand_in), self.assertRaises(OSError):
                    launcher.GameScreen().game_in_front()

    def test_without_a_display_there_is_no_answer(self) -> None:
        del os.environ["DISPLAY"]
        with self.assertRaises(OSError):
            launcher.GameScreen().game_in_front()

    def test_the_cookie_of_the_display_is_shown_to_the_server(self) -> None:
        def entry(number: bytes, secret: bytes) -> bytes:
            fields = (b"host", number, b"MIT-MAGIC-COOKIE-1", secret)
            return struct.pack(">H", 256) + b"".join(struct.pack(">H", len(f)) + f for f in fields)

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Xauthority"
            path.write_bytes(entry(b"6", b"other") + entry(b"7", b"the secret, 16 b"))
            os.environ["XAUTHORITY"] = str(path)
            launcher.GameScreen().game_in_front()
        self.assertEqual(self.server.cookies, [(b"MIT-MAGIC-COOKIE-1", b"the secret, 16 b")])

    def test_a_parked_pointer_is_moved_to_the_middle_and_another_is_left_alone(self) -> None:
        for pointer, expected in (((1279, 719), [(640, 360)]), ((300, 200), [])):
            with self.subTest(pointer=pointer):
                self.server.pointer, self.server.warps = pointer, []
                launcher.centre_parked_pointer()
                self.assertEqual(self.server.warps, expected)

    def test_a_pointer_question_without_an_answer_is_given_up(self) -> None:
        self.server.held = True
        with mock.patch.object(launcher, "X_ANSWER_SECONDS", 0.2, create=True):
            began = time.monotonic()
            launcher.centre_parked_pointer()
        self.assertLess(time.monotonic() - began, 5)
        del os.environ["DISPLAY"]
        launcher.centre_parked_pointer()
        self.assertEqual(self.server.warps, [])


class Silence(Case):
    """An X server that stops answering does not stop the supervisor."""

    def test_a_held_reply_frees_everything_and_the_server_is_asked_again_later(self) -> None:
        server = serve_x(self)
        server.properties = {1: {"GAMESCOPE_FOCUSED_APP": 440}, 2: {}}
        screen = launcher.GameScreen()
        self.affinity = launcher.Affinity(set(self.guest.every), screen, self.guest.proc)
        self.desktop()
        tree = self.game()
        self.tick()
        self.assert_masks(SOUND, {4})
        with (
            mock.patch.object(launcher, "X_ANSWER_SECONDS", 0.2, create=True),
            mock.patch.object(launcher, "X_AGAIN_SECONDS", 60.0, create=True),
            mock.patch.object(launcher, "X_SILENT_SECONDS", 0.0, create=True),  # silent at once
            mock.patch("builtins.print") as told,
        ):
            screen.pause = 60.0
            for held in (True, True, False):
                server.held = held
                began = time.monotonic()
                self.tick()
                self.assertLess(time.monotonic() - began, 5)
                self.assert_masks((*DESKTOP, *SOUND, *tree), EVERY)
        # Told once, and no further connection before the pause is over.
        self.assertEqual(told.call_count, 1)
        self.assertEqual(len(server.ends), 1)
        screen.again = 0.0
        self.tick()
        self.assertEqual(len(server.ends), 2)
        self.assert_masks(tree, {0, 1, 2, 3})
        self.assert_masks(SOUND, {4})
        self.assert_masks(DESKTOP, {5})

    def test_a_server_that_does_not_greet_is_given_up_too(self) -> None:
        server = serve_x(self)
        server.held = True
        with mock.patch.object(launcher, "X_ANSWER_SECONDS", 0.2, create=True):
            began = time.monotonic()
            with self.assertRaises(OSError):
                launcher.GameScreen().game_in_front()
        self.assertLess(time.monotonic() - began, 5)


class Wakes(Case):
    """A game in front and a server that answers late or not at all, wake after wake, half a second apart."""

    def setUp(self) -> None:
        super().setUp()
        self.server = serve_x(self)
        self.server.properties = {1: {"GAMESCOPE_FOCUSED_APP": 440}, 2: {}}
        self.now = 100.0
        clock = types.SimpleNamespace(monotonic=lambda: self.now, sleep=time.sleep)
        self.enterContext(mock.patch.object(launcher, "time", clock))
        self.affinity = launcher.Affinity(
            set(self.guest.every), launcher.GameScreen(), self.guest.proc
        )
        self.desktop()
        self.tree = self.game()
        self.looks(1, held=False)

    def looks(self, count: int, *, held: bool) -> None:
        self.server.held = held
        # A held reply is waited for, so briefly; an answer is not to be missed on a loaded host.
        with mock.patch.object(launcher, "X_ANSWER_SECONDS", 0.2 if held else 5.0, create=True):
            for _ in range(count):
                self.now += 0.5
                self.tick()

    def test_one_late_answer_moves_nothing(self) -> None:
        calls = list(self.guest.calls)
        self.looks(1, held=True)
        self.looks(2, held=False)
        self.assertEqual(self.guest.calls, calls)
        # Nor does one for a game that starts long after another one's last question went unanswered.
        self.looks(1, held=True)
        self.guest.end(*self.tree)
        self.looks(1, held=False)
        self.now += 100
        second = self.game(60)
        self.looks(1, held=True)
        self.assert_masks(second, {0, 1, 2, 3})

    def test_a_silent_server_frees_everything_and_its_answer_puts_it_back(self) -> None:
        calls = list(self.guest.calls)
        self.looks(3, held=True)  # one second
        self.assertEqual(self.guest.calls, calls)
        with mock.patch("builtins.print") as told:
            self.looks(4, held=True)  # three in all
        self.assert_masks((*DESKTOP, *SOUND, *self.tree), EVERY)
        self.assertEqual(told.call_count, 1)
        self.server.properties[1]["GAMESCOPE_FOCUSED_APP"] = 769  # the menu was opened meanwhile
        self.looks(16, held=False)
        self.assert_masks(self.tree, {0, 1, 2, 3})
        self.assert_masks(SOUND, {4})
        self.assert_masks(DESKTOP, EVERY)
        # The launch is still known: a sound service that restarts in the menu gets its vCPU.
        self.guest.end(20)
        self.guest.add(23, "pipewire", group=f"{SERVICES}pipewire.service\n")
        self.looks(1, held=False)
        self.assert_masks((23,), {4})

    def test_only_an_answer_ends_a_silence(self) -> None:
        self.affinity.page_stands()
        self.looks(8, held=True)
        self.now += 4  # the supervisor itself stood still
        self.looks(1, held=True)
        self.assert_masks((*DESKTOP, *SOUND, *self.tree), EVERY)
        self.guest.end(*self.tree)
        asked = len(self.server.ends)
        self.looks(120, held=True)
        self.assertGreater(len(self.server.ends), asked)  # asked for still, without a game
        self.assert_masks((*DESKTOP, *SOUND), EVERY)
        self.looks(61, held=False)
        self.assert_masks(WEB, {0, 1, 2, 3})
        self.assert_masks(NOT_WEB, {4, 5})

    def test_a_thread_the_game_placed_itself_is_not_moved_by_a_silence(self) -> None:
        worker = self.tree[-1] * 100 + 1
        self.guest.masks[worker] = frozenset({2})
        self.looks(8, held=True)
        self.assertEqual(self.guest.masks[worker], {2})
        self.assertEqual(self.guest.mask(self.tree[0]), EVERY)
        self.looks(16, held=False)
        self.assertEqual(self.guest.masks[worker], {2})
        self.assertEqual(self.guest.mask(self.tree[0]), {0, 1, 2, 3})


class HalfMinute(Case):
    """What the walks on a change leave behind is met by the one that is made every half minute."""

    def setUp(self) -> None:
        super().setUp()
        self.now = 100.0
        clock = types.SimpleNamespace(monotonic=lambda: self.now, sleep=time.sleep)
        self.enterContext(mock.patch.object(launcher, "time", clock))
        self.desktop()
        self.affinity.page_stands()
        self.tick()

    def later(self) -> None:
        self.now += 31
        self.tick()

    def test_a_worker_that_takes_back_a_mask_given_here_after_the_game_is_moved(self) -> None:
        tree = self.game()
        self.tick(front=True)
        worker = 14 * 100 + 1
        saved = self.guest.masks[worker]  # what the rest has in play
        self.guest.masks[worker] = frozenset({2})
        self.guest.end(*tree)
        self.tick(front=False)
        self.guest.masks[worker] = saved
        self.later()
        self.assertEqual(self.guest.masks[worker], {0, 1, 2, 3})

    def test_a_game_that_takes_back_what_it_inherited_is_placed_again(self) -> None:
        tree = self.game()
        program = tree[-1]
        first, second, third = (program * 100 + number for number in (1, 2, 3))
        saved = self.guest.masks[first]  # Steam's vCPUs, while no game ran
        self.tick(front=True)
        self.guest.masks[first] = saved
        self.guest.masks[second] = self.guest.every  # its own choices: every vCPU, and one
        self.guest.masks[third] = frozenset({2})
        self.later()
        self.assertEqual(self.guest.masks[first], {0, 1, 2, 3})
        self.assertEqual(self.guest.masks[second], EVERY)
        self.assertEqual(self.guest.masks[third], {2})

    def test_a_service_outside_the_session_is_freed_by_a_game_that_is_in_front_at_once(
        self,
    ) -> None:
        self.guest.add(25, "gvfsd", group=f"{SERVICES}gvfs-daemon.service\n")
        self.later()
        self.assert_masks((25,), {4, 5})
        self.game()
        self.tick(front=True)
        self.assert_masks((25,), EVERY)


class Recorded:
    """An `Affinity` that records, in one list with the stops of the client, what the supervisor asks of it."""

    def __init__(self) -> None:
        self.events: list[str] = []
        self.handlers: set[str] = set()
        self.signal_then = self.signal_at_release = None

    def tick(self) -> None:
        self.events.append("tick")
        if self.events.count("tick") == 3 and self.signal_then is not None:
            os.kill(os.getpid(), self.signal_then)

    def page_stands(self) -> None:
        self.events.append("page")

    def setup_done(self) -> None:
        self.events.append("setup_done")

    def release(self) -> None:
        self.events.append("release")
        self.handlers.add(getattr(signal.getsignal(signal.SIGTERM), "__name__", "default"))
        if self.events.count("release") == self.signal_at_release:
            os.kill(os.getpid(), signal.SIGTERM)


class Supervisor(unittest.TestCase):
    """The supervisor's loop looks at each wake and frees everything however it ends."""

    def setUp(self) -> None:
        directory = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.recorded = Recorded()
        self.polls = 0

        class Client:
            returncode = None

            def poll(client) -> int | None:
                self.polls += 1
                if self.polls > 5:
                    client.returncode = 0
                return client.returncode

        def sleep(_seconds: float) -> None:
            self.assertLess(self.polls, 100, "the loop did not end")

        self.directory, self.client = directory, Client

        for target, name, value in (
            (launcher, "STEAM_PROGRESS", directory),
            (launcher, "CMDLINE", directory / "cmdline"),
            (launcher, "session_affinity", lambda: self.recorded),
            (launcher, "await_client", lambda *_: 0),
            (launcher, "start", lambda *_args, **_options: Client()),
            (launcher, "stop", lambda _process: self.recorded.events.append("stop") or True),
            (launcher, "big_picture_visible", lambda: True),
            (launcher, "centre_parked_pointer", lambda: None),
            (launcher.time, "sleep", sleep),
            (Path, "home", mock.Mock(return_value=directory)),
        ):
            self.enterContext(mock.patch.object(target, name, value))

    def test_each_wake_looks_and_the_end_frees(self) -> None:
        self.assertEqual(launcher.run_session(), 0)
        # Freed when the client is gone, so that a next one starts with every vCPU, and again at the end.
        self.assertEqual(
            self.recorded.events, ["page", *["tick"] * 5, "release", "stop", "release", "stop"]
        )

    def test_the_word_that_setup_is_complete_reaches_the_affinity(self) -> None:
        log = self.directory / ".local/share/Steam" / launcher.OOBE_LOG
        log.parent.mkdir(parents=True)

        def client(*_args, **_options):
            with log.open("a") as written:
                written.write(f"{launcher.OOBE_COMPLETE}\n")
            return self.client()

        with (
            mock.patch.object(launcher, "start", client),
            mock.patch.object(launcher, "await_departure", return_value=True),
        ):
            launcher.run_session()
        events = self.recorded.events
        self.assertIn("setup_done", events)
        self.assertLess(events.index("setup_done"), events.index("release"))

    def test_a_stop_in_play_frees_before_the_client_is_stopped(self) -> None:
        self.recorded.signal_then = signal.SIGTERM
        with self.assertRaises(launcher.SessionStop):
            launcher.run_session()
        self.assertEqual(
            self.recorded.events, ["page", *["tick"] * 3, "release", "stop", "release"]
        )
        # Both while a second signal is still held off.
        self.assertEqual(self.recorded.handlers, {"terminate"})

    def test_a_signal_during_the_cleanup_does_not_cut_it_short(self) -> None:
        self.recorded.signal_at_release = 2  # the one that ends the session
        self.assertEqual(launcher.run_session(), 0)
        self.assertEqual(self.recorded.events[-2:], ["release", "stop"])

    def test_a_failure_frees_too(self) -> None:
        with (
            mock.patch.object(launcher, "start", side_effect=OSError("no program")),
            self.assertRaises(OSError),
        ):
            launcher.run_session()
        self.assertEqual(self.recorded.events, ["release"])


if __name__ == "__main__":
    unittest.main()
