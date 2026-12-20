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

- the rule itself, a header of the C library alone, compiled with its pure
  test from the series and broken in the ways a reader would; and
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


def compiler() -> str:
    return accel.compiler()


def run_pure(header: str) -> subprocess.CompletedProcess[str]:
    """The pure test of the rule, which the series adds to Mesa, against the header as given."""
    test = accel.file_image(TEST)
    with tempfile.TemporaryDirectory(prefix="deferred-release-") as directory:
        root = Path(directory)
        headers = root / "kosmickrisp/vulkan"
        headers.mkdir(parents=True)
        (headers / "kk_deferred_release.h").write_text(header)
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
            [str(binary)], capture_output=True, text=True, check=False, timeout=60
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
        if body.count("kk_destroy_bo_now(") != 3:
            found.append(
                f"a free lets go of storage {body.count('kk_destroy_bo_now(')} times, not 3"
            )
        if re.search(r"entry == NULL\) \{[^}]*kk_destroy_bo_now", body, re.DOTALL):
            found.append("storage that could not be listed is let go with work that may use it")
        check(
            "a free",
            positions(
                body,
                [
                    "if (!dev->has_queue)",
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

    # The one thing that waits: a refusal of the pool, for what is listed,
    # for a bounded time, and not for a device that is lost.
    def reclaim() -> None:
        body = function(bo, "kk_bo_reclaim")
        bound = re.search(r"#define KK_RECLAIM_WAIT_NS \((\d+)ull \* (\d+)ull\)", bo)
        if bound is None:
            found.append("the wait of a refused pool has no bound")
        elif int(bound.group(1)) * int(bound.group(2)) > 2 * 10**9:
            found.append("the wait of a refused pool is over two seconds")
        for needle in (
            "freed_B < size_B",
            "p_atomic_read(&dev->deferred_bos.count) != 0",
            "!vk_device_is_lost(&dev->vk)",
            "os_time_get_nano() < deadline",
            "os_time_sleep(KK_RECLAIM_SLICE_US)",
        ):
            if needle not in body:
                found.append(f"the wait of a refused pool lacks {needle}")

    guarded("a refused pool", reclaim)

    # The pool: storage given up is let go before the pool is asked, and a
    # refusal asks again after a sweep and the wait.
    def pool() -> None:
        segment = shared.c_text(
            bo,
            r"/\* Storage given up while work was in flight may be let go by now\. \*/.*?return vk_errorf",
        )
        check(
            "an allocation",
            positions(
                segment,
                [
                    "kk_bo_sweep(dev);",
                    "kk_device_pool_reserve(dev, size_B)",
                    "kk_bo_reclaim(dev, size_B)",
                    "kk_device_pool_reserve(dev, size_B)",
                ],
            ),
        )

    guarded("an allocation", pool)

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
        if not re.search(
            r"simple_mtx_lock\(&kk_deferred_bos_mutex\);\s*list_for_each_entry\(struct kk_deferred_bos.*?"
            r"kk_bo_sweep\(deferred->dev\);.*?simple_mtx_unlock\(&kk_deferred_bos_mutex\);",
            text,
            re.DOTALL,
        ):
            found.append("an idle device does not sweep what it gave up, with the registry locked")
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
        "a refused pool waits for ever",
        "bo",
        "#define KK_RECLAIM_WAIT_NS (2ull * 1000000000ull)",
        "#define KK_RECLAIM_WAIT_NS (200ull * 1000000000ull)",
    ),
    (
        "a refused pool waits on a device that is lost",
        "bo",
        "          !vk_device_is_lost(&dev->vk) && os_time_get_nano() < deadline) {",
        "          os_time_get_nano() < deadline) {",
    ),
    (
        "a refused pool waits with no deadline",
        "bo",
        "          !vk_device_is_lost(&dev->vk) && os_time_get_nano() < deadline) {",
        "          !vk_device_is_lost(&dev->vk)) {",
    ),
    (
        "a refused pool waits when nothing is listed",
        "bo",
        "p_atomic_read(&dev->deferred_bos.count) != 0 &&\n          ",
        "",
    ),
    (
        "an allocation asks the pool again with no sweep",
        "bo",
        "       !(kk_bo_reclaim(dev, size_B) && kk_device_pool_reserve(dev, size_B))) {",
        "       !(kk_device_pool_reserve(dev, size_B))) {",
    ),
    (
        "an allocation does not sweep before it asks the pool",
        "bo",
        "   /* Storage given up while work was in flight may be let go by now. */\n   kk_bo_sweep(dev);\n",
        "   /* Storage given up while work was in flight may be let go by now. */\n",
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

    def test_the_rule_holds_on_every_interleaving_the_model_makes(self) -> None:
        result = run_pure(accel.file_image(HEADER))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_every_break_of_the_rule_is_noticed_by_its_test(self) -> None:
        header = accel.file_image(HEADER)
        for name, (old, _new) in PURE_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(header.count(old), 1, "the mutant does not apply once")

        def run(item):
            name, (old, new) = item
            return name, run_pure(header.replace(old, new, 1))

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, PURE_MUTANTS.items()):
                with self.subTest(mutant=name):
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_the_places_that_apply_the_rule_apply_it(self) -> None:
        self.assertEqual(problems_of(self.texts.files), [])

    def test_every_break_of_a_place_is_noticed(self) -> None:
        for name, key, old, new in PLACE_MUTANTS:
            with self.subTest(mutant=name):
                mutated = self.texts.mutate(key, old, new)
                self.assertNotEqual(problems_of(mutated), [], f"{name} was not detected")

    def test_the_rule_stays_in_a_header_of_the_c_library_alone(self) -> None:
        header = accel.file_image(HEADER)
        includes = re.findall(r"^#include\s+<([^>]+)>", header, re.MULTILINE)
        self.assertEqual(sorted(includes), ["stdbool.h", "stdint.h"])
        self.assertNotIn('#include "', header)


if __name__ == "__main__":
    unittest.main()
