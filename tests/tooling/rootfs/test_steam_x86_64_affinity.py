#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Which vCPUs the Deckarium session's programs may use while Steam runs a game.

Each case works on a fake /proc and on the kernel's affinity calls recorded over it; nothing starts
a guest, an X server or a process.
"""

from __future__ import annotations

import ctypes
import importlib.util
import os
import shutil
import signal
import sys
import tempfile
import unittest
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


class Screen:
    """What Gamescope says is in front, as the case sets it."""

    def __init__(self) -> None:
        self.front = False
        self.asked = 0

    def game_in_front(self) -> bool:
        self.asked += 1
        return self.front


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


class Server:
    """The X server's answers, as `GameScreen.value` and `GameScreen.windows` would read them."""

    def __init__(self, focused: int | None, windows: dict[int, dict[str, int]]) -> None:
        self.focused = focused
        self.properties = windows
        self.screen = launcher.GameScreen()
        self.screen.root = 1
        self.screen.connect = lambda: True
        self.screen.drain = lambda: None
        self.screen.windows = lambda: list(self.properties)
        self.screen.value = self.value

    def value(self, window: int, name: str) -> int | None:
        if window == 1:
            return self.focused if name == "GAMESCOPE_FOCUSED_APP" else None
        return self.properties[window].get(name)


class InFront(unittest.TestCase):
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
                self.assertIs(Server(focused, windows).screen.game_in_front(), front)

    def test_neither_a_closed_window_nor_a_lost_server_ends_the_process(self) -> None:
        xlib = mock.MagicMock()
        xlib.XOpenDisplay.return_value = 5
        xlib.XDefaultRootWindow.return_value = 1
        screen = launcher.GameScreen()
        with mock.patch.object(ctypes, "CDLL", return_value=xlib):
            self.assertIs(screen.connect(), True)
        # Xlib ends the process after its handler of a lost connection returns, unless the display's exit
        # handler is replaced too, and its own handler does not return at all.
        (ignored,), _ = xlib.XSetErrorHandler.call_args
        (returns,), _ = xlib.XSetIOErrorHandler.call_args
        (display, leave, data), _ = xlib.XSetIOErrorExitHandler.call_args
        self.assertEqual((ignored(None, None), returns(None), display), (0, 0, 5))
        leave(5, data)
        self.assertIs(screen.connect(), False)

    def test_without_a_server_nothing_is_in_front(self) -> None:
        screen = launcher.GameScreen()
        with mock.patch.object(ctypes, "CDLL", side_effect=OSError("no libX11")):
            self.assertIs(screen.game_in_front(), False)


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
