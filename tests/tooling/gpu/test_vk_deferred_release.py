#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""When the Metal Vulkan driver lets go of memory that a guest freed.

A Venus guest frees device memory whenever it likes, while the GPU may still
run work that reads or writes it. The driver used to release the Metal storage
at once, which takes the buffer out of the residency set under work that is
running. The series now gives the storage up in two steps: the memory leaves
the address space at the free, so that no command recorded or submitted after
it reaches it, and the storage is let go once the work that could use it has
reported (kk_deferred_release.h, kk_bo.c). This test checks the two halves:

- the rules themselves, three headers of the C library alone (when storage
  is due, what an allocation does while storage given up stands in its way,
  and where the upload storage of a command buffer goes), each compiled with
  its pure test from the series and broken in the ways a reader would; and
- the places that apply it, which only a device can run: the order in which a
  free stamps the storage, a submission is counted, a sweep lets storage go,
  and the device is torn down, read from the patches as the series leaves
  them, with every ordering and every call broken in turn.

The driver itself runs only on a GPU, so what is not read here is a row of the
graphics window and is named in the hand-back that adds this test.
"""

from __future__ import annotations

import concurrent.futures
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_vk_accel_build as accel  # noqa: E402  (a file of the series, as it leaves it)
import test_vk_clipped_count as shared  # noqa: E402  (the helpers that read the patch)

BASE = "src/kosmickrisp/vulkan/"
SERIES = shared.ROOT / "dependencies/patches/mesa"
RELEASE_PATCH = (
    SERIES / "kosmickrisp-free-memory-only-after-the-GPU-work-that-used-it-reports.patch"
)

HEADER = BASE + "kk_deferred_release.h"
TEST = BASE + "tests/test_deferred_release.c"
RECLAIM_HEADER = BASE + "kk_reclaim.h"
RECLAIM_TEST = BASE + "tests/test_reclaim.c"
RECYCLE_HEADER = BASE + "kk_recycle.h"
RECYCLE_TEST = BASE + "tests/test_recycle.c"


def compiler() -> str:
    return accel.compiler()


def run_pure(test_path: str, headers: dict[str, str]) -> subprocess.CompletedProcess[str]:
    """A pure test of the series against the headers it includes, as given."""
    test = accel.file_image(test_path)
    with tempfile.TemporaryDirectory(prefix="deferred-release-") as directory:
        root = Path(directory)
        include = root / "kosmickrisp/vulkan"
        include.mkdir(parents=True)
        for name, text in headers.items():
            (include / name).write_text(text)
        (root / "test.c").write_text(test)
        binary = root / "test"
        subprocess.run(
            [
                compiler(),
                "-std=gnu11",
                "-O1",
                "-g",
                "-fsanitize=undefined",
                "-fno-sanitize-recover=undefined",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{root}",
                str(root / "test.c"),
                "-o",
                str(binary),
            ],
            check=True,
        )
        return subprocess.run(
            [str(binary)], capture_output=True, text=True, check=False, timeout=120
        )


# The header, broken the way a reader would. Each text must occur once.
PURE_MUTANTS: dict[str, tuple[str, str]] = {
    "storage is let go while a submission that began before it is still running": (
        "clock->ended >= stamp->ticket",
        "clock->begun >= stamp->ticket",
    ),
    "a submission that ended after the storage left is not waited for": (
        "clock->ended >= stamp->ticket",
        "clock->ended + 1 >= stamp->ticket",
    ),
    "the storage waits for no commit": (
        "stamp->serial = clock->submitted;",
        "stamp->serial = clock->reported;",
    ),
    "the storage waits for the commits that were reserved before the submissions ended only": (
        "stamp->serial = clock->submitted;",
        "stamp->serial = 0;",
    ),
    "the last commit is not waited for": (
        "clock->reported >= stamp->serial",
        "clock->reported + 1 >= stamp->serial",
    ),
    "storage is never let go once reported": (
        "clock->reported >= stamp->serial",
        "clock->reported > stamp->serial",
    ),
    "storage not yet stamped is due": (
        "return stamp->stamped && clock->reported",
        "return clock->reported",
    ),
    "the ticket is the submissions that ended": (
        ".ticket = clock->begun",
        ".ticket = clock->ended",
    ),
    "a stamp that was never settled is settled": (
        "if (!stamp->stamped && clock->ended",
        "if (clock->ended",
    ),
}


# What an allocation does while storage given up stands in its way.
RECLAIM_MUTANTS: dict[str, tuple[str, str]] = {
    "an allocation that finds the pool short does not wait for the queue": (
        "ops->sleep_us(ops->user, slice_us);",
        "(void)slice_us;\n      return false;",
    ),
    "an allocation waits for room that cannot come": (
        "if (headroom < size_B && listed < size_B - headroom)\n            return false;",
        "(void)headroom;\n         (void)listed;",
    ),
    "the list of storage given up has no bound": (
        "return listed_B < KK_DEFERRED_MAX_B && listed_count < KK_DEFERRED_MAX_COUNT;",
        "(void)listed_B;\n   (void)listed_count;\n   return true;",
    ),
    "a caller that may not wait waits": (
        "if (wait_ns == 0 || ops->lost(ops->user))",
        "if (ops->lost(ops->user))",
    ),
    "a caller waits on a device that is lost": (
        "if (wait_ns == 0 || ops->lost(ops->user))",
        "if (wait_ns == 0)",
    ),
    "a wait has no end": (
        "else if (now >= deadline)\n         return false;",
        "else if (now >= deadline + UINT64_MAX / 2)\n         return false;",
    ),
    "a wait starts again at every sleep": (
        "if (deadline == 0)\n         deadline = now + wait_ns;",
        "if (true)\n         deadline = now + wait_ns;",
    ),
    "an allocation that is no pool's is charged to the pool": (
        "(!pooled || ops->reserve(ops->user, size_B))",
        "(ops->reserve(ops->user, size_B) && (pooled || true))",
    ),
    "an allocation is made while the list is full": (
        "if (room && (!pooled",
        "if ((!pooled",
    ),
    "an allocation is judged by what its own sweep let go of": (
        "      if (pass > 0)\n         ops->sweep(ops->user);",
        "      if (pass > 0) {\n         const uint64_t before = ops->listed_B(ops->user);\n"
        "         ops->sweep(ops->user);\n"
        "         if (before - ops->listed_B(ops->user) < size_B)\n            return false;\n      }",
    ),
}

# Where the upload storage of a command buffer goes.
RECYCLE_MUTANTS: dict[str, tuple[str, str]] = {
    "storage that commits may still read is ready for the next command buffer": (
        "   if (due)\n      return ready",
        "   if (due || true)\n      return ready",
    ),
    "a submitted command buffer's storage needs no stamp": (
        "   return submitted;",
        "   (void)submitted;\n   return false;",
    ),
    "the storage held for the commits has no bound": (
        "return held >= max ? KK_RECYCLE_GIVE_UP : KK_RECYCLE_HOLD;",
        "(void)held;\n   (void)max;\n   return KK_RECYCLE_HOLD;",
    ),
    "the storage ready for reuse has no bound": (
        "return ready >= max ? KK_RECYCLE_GIVE_UP : KK_RECYCLE_READY;",
        "return (void)ready, (void)max, KK_RECYCLE_READY;",
    ),
    "storage that is due is held": (
        "return ready >= max ? KK_RECYCLE_GIVE_UP : KK_RECYCLE_READY;",
        "return (void)ready, KK_RECYCLE_HOLD;",
    ),
}

# (test, the headers it includes, the mutants of them) of each pure rule. A
# mutant of a header that has several names it first.
PURE_RULES: dict[str, tuple[str, dict[str, str], dict[str, tuple[str, str, str]]]] = {
    "deferred release": (
        TEST,
        {"kk_deferred_release.h": HEADER},
        {name: ("kk_deferred_release.h", old, new) for name, (old, new) in PURE_MUTANTS.items()},
    ),
    "reclaim": (
        RECLAIM_TEST,
        {"kk_reclaim.h": RECLAIM_HEADER},
        {name: ("kk_reclaim.h", old, new) for name, (old, new) in RECLAIM_MUTANTS.items()},
    ),
    "recycle": (
        RECYCLE_TEST,
        {"kk_recycle.h": RECYCLE_HEADER, "kk_deferred_release.h": HEADER},
        {name: ("kk_recycle.h", old, new) for name, (old, new) in RECYCLE_MUTANTS.items()},
    ),
}


def pure_headers(names: dict[str, str]) -> dict[str, str]:
    return {name: accel.file_image(path) for name, path in names.items()}


def positions(text: str, needles: list[str]) -> list[str]:
    """What is wrong with the order of `needles` in `text`: each must be there, and after the last."""
    at = -1
    for number, needle in enumerate(needles):
        at = text.find(needle, at + 1)
        if at < 0:
            if number == 0:
                return [f"{needle!r} is missing"]
            return [f"{needle!r} does not follow {needles[number - 1]!r}"]
    return []


def function(text: str, name: str) -> str:
    return shared.c_function(text, name)


def image(patch: Path, path: str) -> str:
    return shared.post_image(patch.read_text(), BASE + path)


class Texts:
    """The files as the series leaves the parts of them this test reads."""

    def __init__(self) -> None:
        self.files: dict[str, str] = {}
        release = RELEASE_PATCH.read_text()
        guard = shared.PATCH.read_text()
        for key, path in (
            ("bo", "kk_bo.c"),
            ("device", "kk_device.c"),
            ("memory", "kk_device_memory.c"),
            ("queue", "kk_queue.c"),
            ("rt", "kk_rt_state.c"),
        ):
            self.files[key] = shared.post_image(release, BASE + path)
        for key, path in (
            ("bo_h", "kk_bo.h"),
            ("cmd_pool", "kk_cmd_pool.c"),
            ("cmd_buffer", "kk_cmd_buffer.c"),
            ("event", "kk_event.c"),
            ("query", "kk_query_pool.c"),
            ("desc_set", "kk_descriptor_set.c"),
            ("pool", "kk_device_memory_pool.c"),
        ):
            self.files[key] = shared.post_image(release, BASE + path)
        self.files["accel_full"] = accel.file_image(BASE + "kk_acceleration_structure.c")
        self.files["rt_full"] = accel.file_image(BASE + "kk_rt_state.c")
        for key, path in (
            ("accel", "kk_acceleration_structure.c"),
            ("view", "kk_image_view.c"),
        ):
            self.files[key] = shared.post_image(guard, BASE + path)
        for key, path in (
            ("guard_memory", "kk_device_memory.c"),
            ("guard_queue", "kk_queue.c"),
            ("guard_copy", "kk_cmd_copy.c"),
            ("guard_meta", "kk_cmd_meta.c"),
            ("guard_draw", "kk_cmd_draw.c"),
            ("guard_buffer", "kk_cmd_buffer.c"),
        ):
            self.files[key] = shared.post_image(guard, BASE + path)

    def mutate(self, key: str, old: str, new: str) -> dict[str, str]:
        text = self.files[key]
        if text.count(old) != 1:
            raise AssertionError(f"{key}: {old!r} occurs {text.count(old)} times")
        mutated = dict(self.files)
        mutated[key] = text.replace(old, new, 1)
        return mutated


def problems_of(files: dict[str, str]) -> list[str]:
    """Every way the places that apply the rule do not apply it."""
    found: list[str] = []

    def check(what: str, problems: list[str]) -> None:
        found.extend(f"{what}: {problem}" for problem in problems)

    def guarded(what: str, action) -> None:
        try:
            action()
        except AssertionError as error:
            found.append(f"{what}: {error}")

    bo = files["bo"]

    # The queue is read in the order the rule asks for: the submissions first,
    # then the commits, so that every commit of a submission that ended is
    # among those counted as reserved.
    def clock() -> None:
        body = function(bo, "kk_bo_release_clock")
        check(
            "the clock reads the submissions before the commits",
            positions(
                body,
                [
                    "p_atomic_read(&queue->submits_begun)",
                    "p_atomic_read(&queue->submits_ended)",
                    "kk_queue_get_progress(queue)",
                ],
            ),
        )

    guarded("the clock", clock)

    # A free takes no lock of the queue (a free that waited for a submission
    # would wait for the guest), counts after the memory left the address
    # space, and lets go at once only when the stamp says no work could use it.
    def destroy() -> None:
        body = function(bo, "kk_destroy_bo")
        if "submit_mutex" in body:
            found.append("a free takes the lock of the queue")
        if body.count("kk_destroy_bo_now(") != 4:
            found.append(
                f"a free lets go of storage {body.count('kk_destroy_bo_now(')} times, not 4"
            )
        if re.search(r"entry == NULL\) \{[^}]*kk_destroy_bo_now", body, re.DOTALL):
            found.append("storage that could not be listed is let go with work that may use it")
        check(
            "a free",
            positions(
                body,
                [
                    "if (!p_atomic_dec_zero(&bo->refs))",
                    "if (!dev->has_queue)",
                    "kk_destroy_bo_now(dev, bo);",
                    "if (bo->imported_host_B) {",
                    "kk_destroy_bo_now(dev, bo);",
                    "__atomic_thread_fence(__ATOMIC_SEQ_CST);",
                    "kk_bo_release_clock(dev)",
                    "kk_release_stamp_new(&clock)",
                    "kk_release_stamp_due(&stamp, &clock)",
                    "kk_destroy_bo_now(dev, bo);",
                    "simple_mtx_lock(&deferred->mutex);",
                    "clock = kk_bo_release_clock(dev);",
                    "stamp = kk_release_stamp_new(&clock);",
                    "util_dynarray_grow(&deferred->list",
                    "simple_mtx_unlock(&deferred->mutex);",
                    "kk_destroy_bo_now(dev, bo);",
                    "kk_bo_sweep(dev);",
                ],
            ),
        )

    guarded("a free", destroy)

    # A sweep reads nothing when nothing is listed, settles and judges every
    # entry against one clock, and lets go with the list's lock dropped.
    def sweep() -> None:
        body = function(bo, "kk_bo_sweep")
        check(
            "a sweep",
            positions(
                body,
                [
                    "p_atomic_read(&deferred->count) == 0",
                    "if (!dev->has_queue)",
                    "kk_bo_release_clock(dev)",
                    "simple_mtx_lock(&deferred->mutex);",
                    "deferred->walked_ended == clock.ended",
                    "deferred->walked_reported == clock.reported",
                    "kk_release_stamp_settle(&entries[i].stamp, &clock);",
                    "kk_release_stamp_due(&entries[i].stamp, &clock)",
                    "simple_mtx_unlock(&deferred->mutex);",
                    "kk_destroy_bo_now(dev, due[i]);",
                ],
            ),
        )
        if body.count("kk_destroy_bo_now(") != 1:
            found.append(
                "a sweep lets go of storage somewhere else than after the lock was dropped"
            )

    guarded("a sweep", sweep)

    # An allocation asks the rule of kk_reclaim.h with what the device reads:
    # the pool, the list of storage given up and its bound, the loss of the
    # device and the clock. It may wait only when its caller says so, and the
    # one caller that does holds none of the device's locks.
    def reclaim() -> None:
        body = function(bo, "kk_alloc_bo_internal")
        check(
            "an allocation",
            positions(
                body,
                [
                    "kk_bo_sweep(dev);",
                    "kk_reclaim_admit(&ops, size_B, reserved,",
                    "may_wait ? KK_RECLAIM_WAIT_NS : 0u,",
                    "KK_RECLAIM_SLICE_US)",
                    "return vk_errorf(log_obj, VK_ERROR_OUT_OF_DEVICE_MEMORY,",
                ],
            ),
        )
        for field in (
            ".reserve = kk_bo_ops_reserve,",
            ".sweep = kk_bo_ops_sweep,",
            ".listed_B = kk_bo_ops_listed_B,",
            ".listed_count = kk_bo_ops_listed_count,",
            ".headroom_B = kk_bo_ops_headroom_B,",
            ".lost = kk_bo_ops_lost,",
            ".now_ns = kk_bo_ops_now_ns,",
            ".sleep_us = kk_bo_ops_sleep_us,",
        ):
            if field not in body:
                found.append(f"an allocation does not give the rule {field}")
        for name, needle in (
            ("kk_bo_ops_listed_B", "p_atomic_read(&dev->deferred_bos.listed_B)"),
            ("kk_bo_ops_listed_count", "p_atomic_read(&dev->deferred_bos.count)"),
            ("kk_bo_ops_lost", "vk_device_is_lost(&dev->vk)"),
            ("kk_bo_ops_reserve", "kk_device_pool_reserve(user, size_B)"),
            ("kk_bo_ops_headroom_B", "kk_device_pool_headroom(user)"),
        ):
            try:
                if needle not in function(bo, name):
                    found.append(f"{name} does not read {needle}")
            except AssertionError as error:
                found.append(str(error))
        bound = re.search(
            r"#define KK_RECLAIM_WAIT_NS\s+\((\d+)ull \* (\d+)ull\)",
            accel.file_image(RECLAIM_HEADER),
        )
        if bound is None:
            found.append("the wait of an allocation has no bound")
        elif int(bound.group(1)) * int(bound.group(2)) > 2 * 10**9:
            found.append("the wait of an allocation is over two seconds")
        # Only the allocation of an application's memory may wait.
        calls = re.findall(
            r"return kk_alloc_bo_internal\(dev, log_obj, size_B, align_B,\s*(\w+),\s*(\w+),",
            bo,
        )
        if len(calls) != 5 or sum(1 for _charge, wait in calls if wait == "true") != 1:
            found.append(f"the allocations that may wait are {calls}: only one may")
        if ("true", "true") not in calls:
            found.append("the allocation of an application's memory does not wait")
        elif not re.search(
            r"kk_alloc_bo_memory\(.*?return kk_alloc_bo_internal\(dev, log_obj, size_B, align_B,\s*true,\s*true,",
            bo,
            re.DOTALL,
        ):
            found.append("an allocation other than kk_alloc_bo_memory may wait")
        for key in (
            "accel_full",
            "rt_full",
            "cmd_pool",
            "desc_set",
            "event",
            "query",
            "cmd_buffer",
            "device",
        ):
            if "kk_alloc_bo_memory(" in files[key]:
                found.append(f"{key} allocates storage that may wait, with locks it may hold")
        memory = files["memory"]
        if memory.count("kk_alloc_bo_memory(") != 1:
            found.append("the memory of an application is not allocated by kk_alloc_bo_memory")
        else:
            before = memory[: memory.index("kk_alloc_bo_memory(")]
            segment = before[before.rfind("What an application allocates") :]
            if "lock(" in segment or "mtx_" in segment:
                found.append("the memory of an application is allocated holding a lock")

    guarded("an allocation that waits", reclaim)

    # The pool: a refusal of the host's pool sweeps what was given up before
    # it reads the room again, holding no lock of the pool.
    def pool() -> None:
        check(
            "the wait of a refusal of the host's pool",
            positions(
                files["pool"],
                [
                    "kk_sweep_given_up_storage();",
                    "simple_mtx_lock(&kk_process_pool_mutex);",
                ],
            ),
        )
        device = files["device"]
        check(
            "the sweep of the devices' lists",
            positions(
                function(device, "kk_sweep_given_up_storage"),
                [
                    "simple_mtx_lock(&kk_deferred_bos_mutex);",
                    "kk_bo_sweep(deferred->dev);",
                    "simple_mtx_unlock(&kk_deferred_bos_mutex);",
                ],
            ),
        )
        # The release of idle cached memory, which takes no lock of a device,
        # sweeps no list: the walk of the devices is in the one function.
        if device.count("kk_bo_sweep(") != 1 or device.count("kk_sweep_given_up_storage") != 1:
            found.append("a sweep of a device's list is made somewhere else than where it is asked")

    guarded("a refused pool", pool)

    # The storage keeps its imported host bytes in the count until Metal lets
    # go of the buffer: the count drops before the buffer does, in the place
    # that lets go, not in the free that gives it up.
    def imported() -> None:
        check(
            "the count of imported memory",
            positions(
                bo,
                [
                    "kk_imported_host_memory_sub(bo->imported_host_B);",
                    "mtl_release(bo->map);",
                ],
            ),
        )
        memory = files["memory"]
        if "kk_imported_host_memory_sub" in memory:
            found.append("a free of memory drops the count of imported memory itself")
        if "imported_host_B" in memory.replace("mem->bo->imported_host_B", ""):
            found.append("the memory object keeps a count of its own")

    guarded("imported memory", imported)

    # The free of a memory object: it leaves the address space, the structures
    # placed in it are forgotten, and only then is the storage given up, through
    # the deferred release and never past it.
    def memory() -> None:
        guard = files["guard_memory"]
        check(
            "a free of memory",
            positions(
                guard,
                [
                    "list_del(&mem->address_space_link);",
                    "p_atomic_inc(&dev->address_space.frees);",
                    "kk_rt_table_remove_range(dev, rt, mem->bo->gpu, mem->vk.size);",
                ],
            ),
        )
        if "mem->bo->is_private" not in shared.c_text(
            guard, r"struct kk_rt_state \*rt = .*?kk_rt_table_remove_range\("
        ):
            found.append(
                "a free forgets structures only of private memory, which is where they are"
            )
        release = files["memory"]
        if "kk_destroy_bo(dev, mem->bo);" not in release:
            found.append("a free of memory does not give the storage up through kk_destroy_bo")
        for forbidden in ("kk_destroy_bo_now(", "mtl_release("):
            if forbidden in release:
                found.append(f"a free of memory calls {forbidden} itself")

    guarded("a free of memory", memory)

    # A submission is counted before it looks at memory and after it has made
    # its last commit, under the lock that makes it one at a time; the fence
    # pairs with the one in a free.
    def submit() -> None:
        queue = files["queue"]
        check(
            "a submission",
            positions(
                queue,
                [
                    "kk_exit_submit_begin()",
                    "kk_bo_sweep(kk_queue_device(queue));",
                    "mtx_lock(&queue->submit_mutex);",
                    "p_atomic_inc(&queue->submits_begun);",
                    "__atomic_thread_fence(__ATOMIC_SEQ_CST);",
                    "kk_queue_submit_locked(queue, submit)",
                    "p_atomic_inc(&queue->submits_ended);",
                    "mtx_unlock(&queue->submit_mutex);",
                ],
            ),
        )
        guard = files["guard_queue"]
        check(
            "the check of memory at a submission",
            positions(
                guard,
                [
                    "vk_command_buffer_has_error(&cmd_buffer->vk)",
                    "kk_cmd_memory_is_held(cmd_buffer)",
                ],
            ),
        )
        replaced = guard.find("kk_queue_replace_retired(queue)")
        if replaced >= 0 and replaced < guard.find("kk_cmd_memory_is_held(cmd_buffer)"):
            found.append("a queue is replaced before the memory of the commands is checked")
        if replaced < 0:
            found.append("the replacement of a queue is not in the hunk that checks the memory")

    guarded("a submission", submit)

    # The device: the registry of the idle release is left before the queue is
    # finished, what is listed is let go after the queue is finished, and an
    # idle device sweeps what has reported.
    def device() -> None:
        text = files["device"]
        check(
            "the teardown of a device",
            positions(
                text,
                [
                    "Out of the host's list of devices to let storage go of",
                    "kk_deferred_bos_unregister(&dev->deferred_bos);",
                    "dev->has_queue = false;",
                    "kk_bo_finish_list(dev);",
                    "kk_device_finish_meta(dev);",
                ],
            ),
        )
        start = text.index("Out of the host's list of devices")
        teardown = text[start : text.index("kk_device_finish_meta(dev);", start)]
        if teardown.count("kk_bo_finish_list(dev);") != 1:
            found.append(
                "the storage that is listed is let go anywhere but after the queue is finished"
            )
        check(
            "the creation of a device",
            positions(
                text, ["kk_bo_init_list(dev);", "fail_mem_cache:", "kk_bo_finish_list(dev);"]
            ),
        )

    guarded("a device", device)

    # The list of retired structures is let go once it reported, with the
    # rule's own answer and not by a second sweep.
    def retired() -> None:
        rt = files["rt"]
        if "kk_destroy_bo_now(dev, list[i].bo);" not in rt:
            found.append("a retired structure that reported is not let go at once")

    guarded("a retired structure", retired)

    # Every command that names a buffer or an image to Metal by its handle
    # notes the memory it is bound to, once per command or per pass.
    def noted() -> None:
        copy = files["guard_copy"]
        if (
            "if (likely(plane->mtl_handle != NULL))\n      return kk_cmd_range_is_memory(cmd, plane->addr, plane->layout.size_B);"
            not in copy
        ):
            found.append(
                "kk_cmd_buffer_has_metal_texture does not note the memory of the plane it is given"
            )
        for name, needle in (
            ("kk_cmd_buffer_has_metal_buffer", "kk_cmd_note_buffer_memory(cmd, buffer)"),
            ("kk_cmd_bound_buffer_address", "kk_cmd_note_buffer_memory(cmd, buffer)"),
        ):
            try:
                body = function(copy, name)
            except AssertionError as error:
                found.append(f"a command that names a handle: {error}")
                continue
            if needle not in body:
                found.append(f"{name} does not note the memory of the handle it is given")
        meta = files["guard_meta"]
        both = "!kk_cmd_note_image_memory(cmd, src) ||\n       !kk_cmd_note_image_memory(cmd, dst))"
        if meta.count(both) != 2:
            found.append("a blit or a resolve does not note the memory of both of its images")
        draw = files["guard_draw"]
        check(
            "the attachments of a pass",
            positions(
                draw,
                [
                    "kk_cmd_note_attachment_memory(cmd, &render->color_att[i]);",
                    "kk_cmd_note_attachment_memory(cmd, &render->depth_att);",
                    "kk_cmd_note_attachment_memory(cmd, &render->stencil_att);",
                ],
            ),
        )
        helper = function(draw, "kk_cmd_note_attachment_memory")
        for needle in (
            "kk_cmd_note_image_view_memory(cmd, att->iview)",
            "kk_cmd_note_image_view_memory(cmd, att->resolve_iview)",
        ):
            if needle not in helper:
                found.append(f"the attachment of a pass is not noted: {needle}")
        notes = files["guard_buffer"]
        for name, needle in (
            ("kk_cmd_note_buffer_memory", "kk_cmd_range_is_memory(cmd, buffer->vk.device_address"),
            (
                "kk_cmd_note_image_memory",
                "kk_cmd_range_is_memory(cmd, plane->addr, plane->layout.size_B)",
            ),
            ("kk_cmd_note_image_view_memory", "kk_cmd_note_image_memory("),
        ):
            try:
                body = function(notes, name)
            except AssertionError as error:
                found.append(f"the note of memory: {error}")
                continue
            if needle not in body:
                found.append(f"{name} does not look the memory up: {needle}")

    guarded("the memory of a handle", noted)

    # The storage that a recorded or submitted command buffer names: every
    # command that bakes its address takes a reference, the reference is
    # dropped when the recording is reset or freed, and the owner's destroy
    # drops its own.
    def named() -> None:
        if "bo->refs = 1u;" not in bo:
            found.append("storage does not start with the reference of its owner")
        try:
            if "kk_bo_ref(bo)" not in function(files["cmd_buffer"], "kk_cmd_name_bo"):
                found.append("a command buffer that names storage takes no reference to it")
        except AssertionError as error:
            found.append(str(error))
        # Each command that writes the address of an event or of a query
        # pool's storage into the commands names it first.
        events = re.findall(
            r"kk_cmd_name_bo\(cmd, event->bo\);\s*kk_cmd_write\(cmd, \(struct libkk_imm_write\)"
            r"\{event->addr, VK_EVENT_(SET|RESET)\}\);",
            files["event"],
        )
        if sorted(events) != ["RESET", "SET"]:
            found.append("an event that is set or reset is not named by the command that does")
        if files["query"].count("kk_cmd_name_bo(cmd, pool->bo);") != 5:
            found.append(
                "a command that writes, resets or copies the results of queries does not name"
                " the storage of the pool"
            )
        if not re.search(
            r"kk_cmd_name_bo\(cmd, pool->bo\);\s*struct libkk_reset_query_args info = \{\s*"
            r"\.availability = pool->bo->gpu,",
            files["query"],
        ):
            found.append("the reset of queries does not name the storage of the pool")
        # A set is named at every bind, also when it is the one bound before.
        check(
            "a bind of descriptor sets",
            positions(
                files["cmd_buffer"],
                ["kk_cmd_name_bo(cmd, set->bo);", "if (desc->sets[s] != set) {"],
            ),
        )
        if "set->bo = pool->bo;" not in files["desc_set"]:
            found.append("a descriptor set does not know the storage of its pool")
        check(
            "the release of a recording's resources",
            positions(
                files["cmd_buffer"],
                [
                    "kk_cmd_pool_free_bo_list(pool, &cmd->uploader.bos, cmd->submitted);",
                    "util_dynarray_foreach(&cmd->named_bos, struct kk_bo *, bo)",
                    "kk_destroy_bo(dev, *bo);",
                    "util_dynarray_clear(&cmd->named_bos);",
                ],
            ),
        )
        # A query pool that never was in a command is let go at once; one that
        # may have been is given up like any storage.
        body = function(files["query"], "kk_query_pool_destroy")
        if not re.search(
            r"if \(never_used\)\s*kk_destroy_bo_now\(dev, pool->bo\);\s*else\s*"
            r"kk_destroy_bo\(dev, pool->bo\);",
            body,
        ):
            found.append("a query pool is let go of without asking whether a command could name it")
        if files["query"].count("kk_query_pool_destroy(dev, pAllocator, pool, true);") != 4:
            found.append(
                "a query pool whose creation failed is not let go of at once, in all four places"
            )
        if "kk_query_pool_destroy(dev, pAllocator, pool, false);" not in files["query"]:
            found.append("the destroy of a query pool is not a destroy of storage that was used")

    guarded("storage that a command buffer names", named)

    # The upload storage of a command buffer that was submitted waits for the
    # commits that could read it before the pool hands it out again.
    def uploader() -> None:
        pool = files["cmd_pool"]
        body = function(pool, "kk_cmd_pool_free_bo_list")
        for needle in (
            "kk_recycle_needs_stamp(submitted)",
            "kk_bo_stamp_new(dev)",
            "kk_bo_stamp_due(dev, &stamp)",
            "kk_recycle_place(pool->num_free_bos, pool->num_held_bos,",
            "case KK_RECYCLE_HOLD:",
            "bo->stamp = stamp;",
            "list_addtail(&bo->link, &pool->held_bos);",
            "case KK_RECYCLE_GIVE_UP:",
            "kk_cmd_bo_destroy(pool, bo);",
        ):
            if needle not in body:
                found.append(f"the storage of a command buffer is not placed: {needle} is missing")
        check(
            "the storage a command pool hands out",
            positions(
                function(pool, "kk_cmd_pool_alloc_bo"),
                ["kk_cmd_pool_settle_held_bos(pool);", "&pool->free_bos"],
            ),
        )
        check(
            "the storage held for the commits",
            positions(
                function(pool, "kk_cmd_pool_settle_held_bos"),
                [
                    "kk_bo_stamp_due(dev, &bo->stamp)",
                    "list_addtail(&bo->link, &pool->free_bos);",
                ],
            ),
        )
        if not re.search(r"&pool->held_bos, link\)\s*kk_cmd_bo_destroy\(pool, bo\);", pool):
            found.append("a command pool does not let go of the storage it holds")

    guarded("the upload storage of a command buffer", uploader)

    # A queue that was finished with work it never answered for keeps the
    # storage given up while it ran; one that answered for all lets go of it.
    def gave_up() -> None:
        if "dev->queue_gave_up = drain.unanswered || drain.replays;" not in files["queue"]:
            found.append("a queue that is finished does not say whether it gave up")
        check(
            "the list at the end of a device",
            positions(
                function(bo, "kk_bo_finish_list"),
                [
                    "if (dev->queue_gave_up) {",
                    "} else {",
                    "kk_destroy_bo_now(dev, entry->bo);",
                ],
            ),
        )

    guarded("a queue that gave up", gave_up)

    # Storage that no command could have named, because its owner failed to
    # start, is let go at once, and what failed to start releases the base the
    # runtime made.
    def never_used() -> None:
        rt = files["rt"]
        for needle in (
            "kk_destroy_bo_now(dev, rt->null_bo);",
            "kk_destroy_bo_now(dev, rt->control_bo);",
        ):
            if needle not in rt:
                found.append(f"a ray tracing state that failed to start does not {needle}")
        check(
            "the refusal of an image view",
            positions(
                files["view"],
                [
                    "if (!kk_image_view_counts_ok(image, view)) {",
                    "kk_image_view_finish(dev, view);",
                    "return vk_errorf(dev, VK_ERROR_VALIDATION_FAILED_EXT,",
                ],
            ),
        )
        check(
            "the size of a top level structure",
            positions(
                files["accel"],
                [
                    "if (top_level) {",
                    "!kk_as_copies_fit(kk_as_convert_size_B(instances),",
                    "pSizeInfo->accelerationStructureSize = 0;",
                    "mtl_new_instance_as_descriptor(",
                ],
            ),
        )

    guarded("an owner that failed to start", never_used)

    return found


# The places that apply the rule, broken: every one must be found.
PLACE_MUTANTS: list[tuple[str, str, str, str]] = [
    # (name, file, old, new)
    (
        "the clock reads the commits before the submissions",
        "bo",
        "clock.begun = p_atomic_read(&queue->submits_begun);\n   clock.ended = p_atomic_read(&queue->submits_ended);\n   const struct kk_queue_progress progress = kk_queue_get_progress(queue);",
        "const struct kk_queue_progress progress = kk_queue_get_progress(queue);\n   clock.begun = p_atomic_read(&queue->submits_begun);\n   clock.ended = p_atomic_read(&queue->submits_ended);",
    ),
    (
        "the clock reads the end of a submission before its beginning",
        "bo",
        "clock.begun = p_atomic_read(&queue->submits_begun);\n   clock.ended = p_atomic_read(&queue->submits_ended);",
        "clock.ended = p_atomic_read(&queue->submits_ended);\n   clock.begun = p_atomic_read(&queue->submits_begun);",
    ),
    (
        "a free takes the lock of the queue",
        "bo",
        "   struct kk_release_clock clock = kk_bo_release_clock(dev);\n   struct kk_release_stamp stamp",
        "   mtx_lock(&dev->queue.submit_mutex);\n   struct kk_release_clock clock = kk_bo_release_clock(dev);\n   struct kk_release_stamp stamp",
    ),
    (
        "a free reads the clock before the fence",
        "bo",
        "   __atomic_thread_fence(__ATOMIC_SEQ_CST);\n\n   struct kk_release_clock clock",
        "   struct kk_release_clock clock",
    ),
    (
        "a free lets go of the storage with no queue to ask",
        "bo",
        "   if (!dev->has_queue) {\n      kk_destroy_bo_now(dev, bo);\n      return;\n   }\n",
        "   if (!dev->has_queue) {\n      return;\n   }\n",
    ),
    (
        "a free lets go of storage that could not be listed",
        "bo",
        '      mesa_loge("kosmickrisp: storage could not be listed for release");',
        "      kk_destroy_bo_now(dev, bo);",
    ),
    (
        "a free is always listed, even when nothing could use the storage",
        "bo",
        "   if (kk_release_stamp_due(&stamp, &clock)) {\n      kk_destroy_bo_now(dev, bo);\n      kk_bo_sweep(dev);\n      return;\n   }",
        "   if (false) {\n      kk_destroy_bo_now(dev, bo);\n      kk_bo_sweep(dev);\n      return;\n   }",
    ),
    (
        "a free does not read the clock again with the list held",
        "bo",
        "   simple_mtx_lock(&deferred->mutex);\n   clock = kk_bo_release_clock(dev);\n   stamp = kk_release_stamp_new(&clock);",
        "   simple_mtx_lock(&deferred->mutex);\n   stamp = kk_release_stamp_new(&clock);",
    ),
    (
        "a sweep reads the clock with no queue",
        "bo",
        "   if (!dev->has_queue)\n      return 0;\n\n   const struct kk_release_clock clock",
        "   const struct kk_release_clock clock",
    ),
    (
        "a sweep lets go with the list locked",
        "bo",
        "      simple_mtx_unlock(&deferred->mutex);\n\n      /* The residency set's lock and Metal's releases are taken with the\n       * list's lock dropped. */",
        "\n      /* The residency set's lock and Metal's releases are taken with the\n       * list's lock dropped. */",
    ),
    (
        "a sweep stays away from the list for an entry it has not settled",
        "bo",
        "         kk_release_stamp_settle(&entries[i].stamp, &clock);\n",
        "",
    ),
    (
        "a sweep walks the list only when nothing is listed",
        "bo",
        "   if (p_atomic_read(&deferred->count) == 0)\n      return 0;",
        "   if (p_atomic_read(&deferred->count) != 0)\n      return 0;",
    ),
    (
        "an allocation that holds locks may wait",
        "bo",
        "                         may_wait ? KK_RECLAIM_WAIT_NS : 0u,",
        "                         KK_RECLAIM_WAIT_NS,",
    ),
    (
        "an allocation waits for longer than the bound of the rule",
        "bo",
        "                         may_wait ? KK_RECLAIM_WAIT_NS : 0u,",
        "                         may_wait ? 100 * KK_RECLAIM_WAIT_NS : 0u,",
    ),
    (
        "an allocation does not sweep before it asks the pool",
        "bo",
        "   /* Storage given up while work was in flight may be let go by now. */\n   kk_bo_sweep(dev);\n",
        "   /* Storage given up while work was in flight may be let go by now. */\n",
    ),
    (
        "an allocation does not read how much is listed",
        "bo",
        "      .listed_B = kk_bo_ops_listed_B,\n",
        "      .listed_B = NULL,\n",
    ),
    (
        "an allocation does not read how many are listed",
        "bo",
        "      .listed_count = kk_bo_ops_listed_count,\n",
        "      .listed_count = NULL,\n",
    ),
    (
        "an allocation does not look at the loss of the device",
        "bo",
        "   return vk_device_is_lost(&dev->vk);",
        "   return false;",
    ),
    (
        "an allocation that has no memory to give to the guest may wait",
        "bo",
        "   return kk_alloc_bo_internal(dev, log_obj, size_B, align_B, true, false,\n                               KK_BO_STORAGE_SHARED, bo_out);",
        "   return kk_alloc_bo_internal(dev, log_obj, size_B, align_B, true, true,\n                               KK_BO_STORAGE_SHARED, bo_out);",
    ),
    (
        "storage over host memory is given up like the rest",
        "bo",
        "   if (bo->imported_host_B) {\n      kk_destroy_bo_now(dev, bo);",
        "   if (false) {\n      kk_destroy_bo_now(dev, bo);",
    ),
    (
        "a free of storage that a command buffer names lets go of it",
        "bo",
        "   if (!p_atomic_dec_zero(&bo->refs))\n      return;\n",
        "   p_atomic_dec(&bo->refs);\n",
    ),
    (
        "storage starts with no reference of its owner",
        "bo",
        "   bo->refs = 1u;",
        "   bo->refs = 0u;",
    ),
    (
        "a device whose queue gave up lets go of the storage that was given up",
        "bo",
        "   if (dev->queue_gave_up) {",
        "   if (false) {",
    ),
    (
        "the end of a device lets go of the list with the deferral",
        "bo",
        "         kk_destroy_bo_now(dev, entry->bo);",
        "         kk_destroy_bo(dev, entry->bo);",
    ),
    (
        "a queue that was finished does not say it gave up",
        "queue",
        "   dev->queue_gave_up = drain.unanswered || drain.replays;",
        "   dev->queue_gave_up = false;",
    ),
    (
        "the memory of an application is allocated holding the lock of the address space",
        "memory",
        "      result = kk_alloc_bo_memory(dev, &dev->vk.base, aligned_size,",
        "      simple_mtx_lock(&dev->address_space.mutex);\n      result = kk_alloc_bo_memory(dev, &dev->vk.base, aligned_size,",
    ),
    (
        "the memory of an application is allocated without a wait",
        "memory",
        "      result = kk_alloc_bo_memory(dev, &dev->vk.base, aligned_size,",
        "      result = kk_alloc_bo_pooled_storage(dev, &dev->vk.base, aligned_size,",
    ),
    (
        "the tables of a ray tracing state wait for the queue",
        "rt_full",
        "kk_alloc_bo_pooled(dev, &dev->vk.base, table_B,",
        "kk_alloc_bo_memory(dev, &dev->vk.base, table_B,",
    ),
    (
        "the staging of a build waits for the queue",
        "accel_full",
        "const VkResult result = kk_alloc_bo_pooled_storage(",
        "const VkResult result = kk_alloc_bo_memory(",
    ),
    (
        "an event that is set is not named by the command",
        "event",
        "   kk_cmd_name_bo(cmd, event->bo);\n   kk_cmd_write(cmd, (struct libkk_imm_write){event->addr, VK_EVENT_SET});",
        "   kk_cmd_write(cmd, (struct libkk_imm_write){event->addr, VK_EVENT_SET});",
    ),
    (
        "an event that is reset is not named by the command",
        "event",
        "   kk_cmd_name_bo(cmd, event->bo);\n   kk_cmd_write(cmd, (struct libkk_imm_write){event->addr, VK_EVENT_RESET});",
        "   kk_cmd_write(cmd, (struct libkk_imm_write){event->addr, VK_EVENT_RESET});",
    ),
    (
        "a reset of queries does not name the pool",
        "query",
        "   kk_cmd_name_bo(cmd, pool->bo);\n   struct libkk_reset_query_args info = {",
        "   struct libkk_reset_query_args info = {",
    ),
    (
        "a timestamp does not name the pool",
        "query",
        "   kk_cmd_name_bo(cmd, pool->bo);\n\n   /* A multiview write resolves",
        "   /* A multiview write resolves",
    ),
    (
        "a statistics query does not name the pool",
        "query",
        "   kk_cmd_name_bo(cmd, pool->bo);\n   const struct kk_statistics_query statistics_query = {",
        "   const struct kk_statistics_query statistics_query = {",
    ),
    (
        "a begin or an end of a query does not name the pool",
        "query",
        "   kk_cmd_name_bo(cmd, pool->bo);\n   switch (pool->vk.query_type) {",
        "   switch (pool->vk.query_type) {",
    ),
    (
        "a copy of query results does not name the pool",
        "query",
        "   kk_cmd_name_bo(cmd, pool->bo);\n\n   /* The GPU writes the results of each query at the destination",
        "   /* The GPU writes the results of each query at the destination",
    ),
    (
        "a query pool is given up with no look at whether a command could name it",
        "query",
        "      if (never_used)\n         kk_destroy_bo_now(dev, pool->bo);\n      else\n         kk_destroy_bo(dev, pool->bo);",
        "      kk_destroy_bo(dev, pool->bo);",
    ),
    (
        "a bind of descriptor sets does not name the storage of the set",
        "cmd_buffer",
        "      if (set != NULL)\n         kk_cmd_name_bo(cmd, set->bo);\n",
        "",
    ),
    (
        "a descriptor set does not know the storage of its pool",
        "desc_set",
        "   set->bo = pool->bo;\n",
        "",
    ),
    (
        "a command buffer names storage with no reference to it",
        "cmd_buffer",
        "   kk_bo_ref(bo);\n   *slot = bo;",
        "   *slot = bo;",
    ),
    (
        "a reset of a command buffer lets go of the storage it named at once",
        "cmd_buffer",
        "   util_dynarray_foreach(&cmd->named_bos, struct kk_bo *, bo)\n      kk_destroy_bo(dev, *bo);",
        "   util_dynarray_foreach(&cmd->named_bos, struct kk_bo *, bo)\n      kk_destroy_bo_now(dev, *bo);",
    ),
    (
        "a command buffer that was submitted recycles its upload storage at once",
        "cmd_buffer",
        "kk_cmd_pool_free_bo_list(pool, &cmd->uploader.bos, cmd->submitted);",
        "kk_cmd_pool_free_bo_list(pool, &cmd->uploader.bos, false);",
    ),
    (
        "the upload storage of a submitted command buffer takes no stamp",
        "cmd_pool",
        "   if (kk_recycle_needs_stamp(submitted) && !list_is_empty(bos)) {",
        "   if (false) {",
    ),
    (
        "held storage is handed out before it is due",
        "cmd_pool",
        "      if (!kk_bo_stamp_due(dev, &bo->stamp))\n         break;\n",
        "",
    ),
    (
        "a command pool does not look at the storage it holds when it hands out",
        "cmd_pool",
        "   if (!list_is_empty(&pool->held_bos))\n      kk_cmd_pool_settle_held_bos(pool);\n",
        "",
    ),
    (
        "a command pool keeps the storage it holds when it is destroyed",
        "cmd_pool",
        "   list_for_each_entry_safe(struct kk_cmd_bo, bo, &pool->held_bos, link)\n      kk_cmd_bo_destroy(pool, bo);\n",
        "",
    ),
    (
        "a command pool keeps the storage it has no room for",
        "cmd_pool",
        "      case KK_RECYCLE_GIVE_UP:\n         kk_cmd_bo_destroy(pool, bo);\n         break;",
        "      case KK_RECYCLE_GIVE_UP:\n         break;",
    ),
    (
        "the wait of a refused pool does not sweep what was given up",
        "pool",
        "      kk_sweep_given_up_storage();\n",
        "",
    ),
    (
        "a ray tracing state that failed to start gives up its storage with the deferral",
        "rt",
        "      kk_destroy_bo_now(dev, rt->null_bo);",
        "      kk_destroy_bo(dev, rt->null_bo);",
    ),
    (
        "an image view that is refused keeps what the runtime made of it",
        "view",
        "      kk_image_view_finish(dev, view);\n      return vk_errorf(dev, VK_ERROR_VALIDATION_FAILED_EXT,",
        "      return vk_errorf(dev, VK_ERROR_VALIDATION_FAILED_EXT,",
    ),
    (
        "the size of a top level structure is asked of no limit",
        "accel",
        "          !kk_as_copies_fit(kk_as_convert_size_B(instances),",
        "          kk_as_copies_fit(kk_as_convert_size_B(instances),",
    ),
    (
        "the count of imported memory drops after the buffer is let go",
        "bo",
        "   if (bo->imported_host_B)\n      kk_imported_host_memory_sub(bo->imported_host_B);\n\n   mtl_release(bo->map);",
        "   mtl_release(bo->map);\n\n   if (bo->imported_host_B)\n      kk_imported_host_memory_sub(bo->imported_host_B);",
    ),
    (
        "a free of memory lets go of the storage itself",
        "memory",
        "   kk_destroy_bo(dev, mem->bo);",
        "   kk_destroy_bo_now(dev, mem->bo);",
    ),
    (
        "a free of memory drops the count of imported memory itself",
        "memory",
        "   kk_destroy_bo(dev, mem->bo);",
        "   kk_imported_host_memory_sub(mem->bo->imported_host_B);\n   kk_destroy_bo(dev, mem->bo);",
    ),
    (
        "a free of memory forgets the structures after the address space",
        "guard_memory",
        "   list_del(&mem->address_space_link);\n   p_atomic_inc(&dev->address_space.frees);",
        "   p_atomic_inc(&dev->address_space.frees);\n   list_del(&mem->address_space_link);",
    ),
    (
        "a free of memory forgets no structure",
        "guard_memory",
        "      kk_rt_table_remove_range(dev, rt, mem->bo->gpu, mem->vk.size);",
        "      (void)rt;",
    ),
    (
        "a free of memory forgets the structures of memory that has no address on the CPU only",
        "guard_memory",
        "rt != NULL && mem->bo->is_private",
        "rt != NULL",
    ),
    (
        "a submission is counted after its memory is checked",
        "queue",
        "   p_atomic_inc(&queue->submits_begun);\n   __atomic_thread_fence(__ATOMIC_SEQ_CST);\n   VkResult result = kk_queue_submit_locked(queue, submit);",
        "   VkResult result = kk_queue_submit_locked(queue, submit);\n   p_atomic_inc(&queue->submits_begun);\n   __atomic_thread_fence(__ATOMIC_SEQ_CST);",
    ),
    (
        "a submission is counted with no fence",
        "queue",
        "   p_atomic_inc(&queue->submits_begun);\n   __atomic_thread_fence(__ATOMIC_SEQ_CST);\n",
        "   p_atomic_inc(&queue->submits_begun);\n",
    ),
    (
        "a submission is counted as ended before it ran",
        "queue",
        "   VkResult result = kk_queue_submit_locked(queue, submit);\n   p_atomic_inc(&queue->submits_ended);",
        "   p_atomic_inc(&queue->submits_ended);\n   VkResult result = kk_queue_submit_locked(queue, submit);",
    ),
    (
        "a submission is counted outside the lock that makes it one at a time",
        "queue",
        "   mtx_lock(&queue->submit_mutex);\n   /* The submission is counted",
        "   /* The submission is counted",
    ),
    (
        "a submission does not sweep",
        "queue",
        "   kk_bo_sweep(kk_queue_device(queue));\n",
        "",
    ),
    (
        "a submission checks its memory after the queue is replaced",
        "guard_queue",
        "      if (!kk_cmd_memory_is_held(cmd_buffer))",
        "      if (kk_queue_replace_retired(queue) && !kk_cmd_memory_is_held(cmd_buffer))",
    ),
    (
        "the registry of the idle release is left after the queue is finished",
        "device",
        "   kk_deferred_bos_unregister(&dev->deferred_bos);\n\n   /* The queue goes first",
        "\n   /* The queue goes first",
    ),
    (
        "a device lets go of what is listed before its queue is finished",
        "device",
        "      dev->has_queue = false;\n   }\n\n   /* Nothing the queue was given can name what was given up while it ran: the\n    * rest is let go now, and what is given up from here on is let go at once. */\n   kk_bo_finish_list(dev);",
        "      dev->has_queue = false;\n   }\n\n   /* Nothing the queue was given can name what was given up while it ran: the\n    * rest is let go now, and what is given up from here on is let go at once. */",
    ),
    (
        "an idle device sweeps with the registry unlocked",
        "device",
        "   simple_mtx_lock(&kk_deferred_bos_mutex);\n   list_for_each_entry(struct kk_deferred_bos, deferred,",
        "   list_for_each_entry(struct kk_deferred_bos, deferred,",
    ),
    (
        "an idle device does not sweep",
        "device",
        "      kk_bo_sweep(deferred->dev);",
        "      (void)deferred;",
    ),
    (
        "a retired structure that reported goes through the deferral again",
        "rt",
        "         kk_destroy_bo_now(dev, list[i].bo);",
        "         kk_destroy_bo(dev, list[i].bo);",
    ),
    (
        "a copy does not note the memory of a buffer",
        "guard_copy",
        "      return kk_cmd_note_buffer_memory(cmd, buffer);\n\n   vk_command_buffer_set_error",
        "      return true;\n\n   vk_command_buffer_set_error",
    ),
    (
        "a copy does not note the memory of an image",
        "guard_copy",
        "      return kk_cmd_range_is_memory(cmd, plane->addr, plane->layout.size_B);",
        "      return true;",
    ),
    (
        "an update of a buffer does not note its memory",
        "guard_copy",
        "   if (!kk_cmd_note_buffer_memory(cmd, buffer))\n      return false;\n",
        "",
    ),
    (
        "a pass does not note its attachments",
        "guard_draw",
        "   kk_cmd_note_attachment_memory(cmd, &render->stencil_att);\n",
        "",
    ),
    (
        "an attachment of a pass does not note what it resolves to",
        "guard_draw",
        "   if (att->resolve_iview != NULL)\n      kk_cmd_note_image_view_memory(cmd, att->resolve_iview);\n",
        "",
    ),
    (
        "a blit does not note its destination",
        "guard_meta",
        '   if (!kk_cmd_note_image_memory(cmd, src) ||\n       !kk_cmd_note_image_memory(cmd, dst))\n      return;\n\n   const struct kk_image_dims src_dims = kk_image_dims_of(src);\n   const struct kk_image_dims dst_dims = kk_image_dims_of(dst);\n\n   struct kk_meta_save save;\n   kk_meta_begin(cmd, &save, VK_PIPELINE_BIND_POINT_GRAPHICS,\n                 "meta:vkCmdBlitImage2");',
        '   if (!kk_cmd_note_image_memory(cmd, src))\n      return;\n\n   const struct kk_image_dims src_dims = kk_image_dims_of(src);\n   const struct kk_image_dims dst_dims = kk_image_dims_of(dst);\n\n   struct kk_meta_save save;\n   kk_meta_begin(cmd, &save, VK_PIPELINE_BIND_POINT_GRAPHICS,\n                 "meta:vkCmdBlitImage2");',
    ),
    (
        "the note of the memory of a buffer asks for nothing",
        "guard_buffer",
        "   return kk_cmd_range_is_memory(cmd, buffer->vk.device_address,\n                                 buffer->vk.size);",
        "   return true;",
    ),
    (
        "the note of the memory of an image skips its planes",
        "guard_buffer",
        "         held &= kk_cmd_range_is_memory(cmd, plane->addr, plane->layout.size_B);",
        "         held &= true;",
    ),
]


class DeferredReleaseTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.texts = Texts()

    def test_the_rules_hold_on_every_interleaving_the_models_make(self) -> None:
        for name, (test, names, _mutants) in PURE_RULES.items():
            with self.subTest(rule=name):
                result = run_pure(test, pure_headers(names))
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_every_break_of_a_rule_is_noticed_by_its_test(self) -> None:
        jobs = []
        for rule, (test, names, mutants) in PURE_RULES.items():
            headers = pure_headers(names)
            for name, (header, old, new) in mutants.items():
                with self.subTest(rule=rule, mutant=name):
                    self.assertEqual(
                        headers[header].count(old), 1, "the mutant does not apply once"
                    )
                broken = dict(headers)
                broken[header] = headers[header].replace(old, new, 1)
                jobs.append((rule, name, test, broken))

        def run(job):
            rule, name, test, broken = job
            return rule, name, run_pure(test, broken)

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for rule, name, result in pool.map(run, jobs):
                with self.subTest(rule=rule, mutant=name):
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_the_places_that_apply_the_rule_apply_it(self) -> None:
        self.assertEqual(problems_of(self.texts.files), [])

    def test_every_break_of_a_place_is_noticed(self) -> None:
        for name, key, old, new in PLACE_MUTANTS:
            with self.subTest(mutant=name):
                mutated = self.texts.mutate(key, old, new)
                self.assertNotEqual(problems_of(mutated), [], f"{name} was not detected")

    def test_the_rules_stay_in_headers_of_the_c_library_alone(self) -> None:
        for path, quoted in (
            (HEADER, []),
            (RECLAIM_HEADER, []),
            (RECYCLE_HEADER, ["kk_deferred_release.h"]),
        ):
            with self.subTest(header=path):
                header = accel.file_image(path)
                includes = re.findall(r"^#include\s+<([^>]+)>", header, re.MULTILINE)
                self.assertEqual(sorted(includes), ["stdbool.h", "stdint.h"])
                self.assertEqual(re.findall(r'^#include\s+"([^"]+)"', header, re.MULTILINE), quoted)


if __name__ == "__main__":
    unittest.main()
