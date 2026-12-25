#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The memory a command of the Metal Vulkan driver names, and what refuses it.

A Venus guest gives the driver handles and addresses, and frees device memory
whenever it likes. The series therefore keeps, in the command buffer, the
memory object every command found for the buffer, image or address it names,
fails the command buffer and loses the queue at a submit of one that names
memory freed since, and forgets the acceleration structures placed in memory
when the memory is freed. This test reads the places that apply those rules
from the patch of the series as it leaves them, each ordering and call broken
in turn:

- every command that names a buffer or an image to Metal by its handle (a copy,
  a blit, a resolve, the attachments of a pass) notes the memory it is bound
  to, and the note looks the memory up;
- a free of memory leaves the address space, forgets the structures placed in
  it, and only memory with no address on the CPU holds any;
- a submit checks the failed recording and the memory its commands name
  before it replaces a queue Metal has failed; and
- what the driver releases when it refuses: an image view, the size of a top
  level acceleration structure, and a query pool whose storage was refused.

The driver itself runs only on a GPU, so what is not read here is a row of the
graphics window.
"""

from __future__ import annotations

import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_vk_clipped_count as shared  # noqa: E402  (the helpers that read the patch)

BASE = "src/kosmickrisp/vulkan/"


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


class Texts:
    """The files as the series leaves the parts of them this test reads."""

    def __init__(self) -> None:
        self.files: dict[str, str] = {}
        patch = shared.PATCH.read_text()
        for key, path in (
            ("accel", "kk_acceleration_structure.c"),
            ("view", "kk_image_view.c"),
            ("query", "kk_query_pool.c"),
            ("guard_memory", "kk_device_memory.c"),
            ("guard_queue", "kk_queue.c"),
            ("guard_copy", "kk_cmd_copy.c"),
            ("guard_meta", "kk_cmd_meta.c"),
            ("guard_draw", "kk_cmd_draw.c"),
            ("guard_buffer", "kk_cmd_buffer.c"),
        ):
            self.files[key] = shared.post_image(patch, BASE + path)

    def mutate(self, key: str, old: str, new: str) -> dict[str, str]:
        text = self.files[key]
        if text.count(old) != 1:
            raise AssertionError(f"{key}: {old!r} occurs {text.count(old)} times")
        mutated = dict(self.files)
        mutated[key] = text.replace(old, new, 1)
        return mutated


def problems_of(files: dict[str, str]) -> list[str]:
    """Every way the places that apply the rules do not apply them."""
    found: list[str] = []

    def check(what: str, problems: list[str]) -> None:
        found.extend(f"{what}: {problem}" for problem in problems)

    def guarded(what: str, action) -> None:
        try:
            action()
        except AssertionError as error:
            found.append(f"{what}: {error}")

    # Every command that names a buffer or an image to Metal by its handle
    # notes the memory it is bound to, once per command or per pass.
    def noted() -> None:
        copy = files["guard_copy"]
        if (
            "if (likely(plane->mtl_handle != NULL))\n      return plane->addr == 0 ||\n"
            "             kk_cmd_range_is_memory(cmd, plane->addr, plane->layout.size_B);"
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
                    "kk_cmd_note_attachment_memory(cmd, &render->fsr_att);",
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

    # The free of a memory object: it leaves the address space and the
    # structures placed in it are forgotten.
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

    guarded("a free of memory", memory)

    # A submit finds a failed recording and memory freed since before it
    # replaces a queue Metal has failed.
    def submit() -> None:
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

    # What a refusal gives back: the image view the runtime made, the size of a
    # top level structure whose instances do not fit, and the storage a query
    # pool never got.
    def refused() -> None:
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
        check(
            "the destruction of a query pool",
            positions(
                files["query"],
                [
                    "uint16_t *remap_index = pool->bo ? kk_pool_index_ptr(pool) : NULL;",
                    "remap_index && i < pool->oq.queries",
                    "if (pool->bo != NULL)\n      kk_destroy_bo(dev, pool->bo);",
                ],
            ),
        )

    guarded("a refusal", refused)

    return found


# The places that apply the rules, broken: every one must be found.
PLACE_MUTANTS: list[tuple[str, str, str, str]] = [
    # (name, file, old, new)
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
        "a free of memory counts itself before it leaves the address space",
        "guard_memory",
        "   list_del(&mem->address_space_link);\n   p_atomic_inc(&dev->address_space.frees);",
        "   p_atomic_inc(&dev->address_space.frees);\n   list_del(&mem->address_space_link);",
    ),
    (
        "a free of memory forgets the structures before it leaves the address space",
        "guard_memory",
        "   simple_mtx_lock(&dev->address_space.mutex);\n   list_del(&mem->address_space_link);\n   p_atomic_inc(&dev->address_space.frees);\n   simple_mtx_unlock(&dev->address_space.mutex);\n\n   /* A structure placed in this memory is gone with it, whatever the\n    * application does with its objects: no instance that names it reaches\n    * what is let go below. Only memory with no CPU address holds them. */\n   struct kk_rt_state *rt = __atomic_load_n(&dev->rt, __ATOMIC_ACQUIRE);\n   if (rt != NULL && mem->bo->is_private)\n      kk_rt_table_remove_range(dev, rt, mem->bo->gpu, mem->vk.size);\n",
        "   /* A structure placed in this memory is gone with it, whatever the\n    * application does with its objects: no instance that names it reaches\n    * what is let go below. Only memory with no CPU address holds them. */\n   struct kk_rt_state *rt = __atomic_load_n(&dev->rt, __ATOMIC_ACQUIRE);\n   if (rt != NULL && mem->bo->is_private)\n      kk_rt_table_remove_range(dev, rt, mem->bo->gpu, mem->vk.size);\n\n   simple_mtx_lock(&dev->address_space.mutex);\n   list_del(&mem->address_space_link);\n   p_atomic_inc(&dev->address_space.frees);\n   simple_mtx_unlock(&dev->address_space.mutex);\n",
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
        "a submission checks its memory after the queue is replaced",
        "guard_queue",
        "      if (!kk_cmd_memory_is_held(cmd_buffer))",
        "      if (kk_queue_replace_retired(queue) && !kk_cmd_memory_is_held(cmd_buffer))",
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
        "      return plane->addr == 0 ||\n             kk_cmd_range_is_memory(cmd, plane->addr, plane->layout.size_B);",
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
        "a pass does not note its fragment shading rate attachment",
        "guard_draw",
        "      kk_cmd_note_attachment_memory(cmd, &render->fsr_att);\n",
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
    (
        "a query pool that was refused its storage reads an index it does not have",
        "query",
        "uint16_t *remap_index = pool->bo ? kk_pool_index_ptr(pool) : NULL;",
        "uint16_t *remap_index = kk_pool_index_ptr(pool);",
    ),
    (
        "a query pool that was refused its storage loops over indices it does not have",
        "query",
        "remap_index && i < pool->oq.queries",
        "i < pool->oq.queries",
    ),
    (
        "a query pool that was refused its storage gives up storage it does not have",
        "query",
        "   if (pool->bo != NULL)\n      kk_destroy_bo(dev, pool->bo);",
        "   kk_destroy_bo(dev, pool->bo);",
    ),
]


class HandleMemoryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.texts = Texts()

    def test_the_places_that_apply_the_rules_apply_them(self) -> None:
        self.assertEqual(problems_of(self.texts.files), [])

    def test_every_break_of_a_place_is_noticed(self) -> None:
        for name, key, old, new in PLACE_MUTANTS:
            with self.subTest(mutant=name):
                mutated = self.texts.mutate(key, old, new)
                self.assertNotEqual(problems_of(mutated), [], f"{name} was not detected")


if __name__ == "__main__":
    unittest.main()
