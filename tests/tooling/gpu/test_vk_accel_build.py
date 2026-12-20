#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

"""The acceleration structure builds of the Metal Vulkan driver, run against a model of the GPU.

A build reads vertices, indices, a transform, boxes or instances from the
addresses its geometries give, and writes a scratch at one more. An address and
every number that sets a length come from the application, or from a guest
through the Venus renderer, and the GPU does not look at any of them: it reads
and writes what it is told. A build that names a range that no memory object
holds makes the GPU fault, which takes the process or the machine's display
with it. This test compiles the functions of the builds and of their size
query exactly as the Mesa series leaves them, including the headers they
share, and runs them over many builds: every item of a bottom-level
geometry (vertices, indices, transform, boxes), the instances of a top-level
build and the scratch of both, each one byte inside what its memory holds and
one byte outside, with numbers that wrap and with the edges of every limit.

The model of the GPU checks every access of what the build encodes: each
dispatch of a copy or a conversion, and each read and write Metal is told of by
the descriptor and the scratch, must lie in one memory object, and every write
must lie in the scratch the size query reported. The indices Metal reads are the
copies that the clamp pass made, so that none names a vertex past the range
found to be memory, whatever the application wrote in them; the model takes the
worst index the application could have written. A build that holds what it says
must be encoded, with the copies where the size query put them; a build that does
not is refused, fails its command buffer and encodes nothing. The same
functions are then broken in the ways a reader would, and every break must fail
the run. The pass that clamps indices is Metal Shading Language: it is compiled
here as C and run against buffers with guard bytes.
"""

from __future__ import annotations

import concurrent.futures
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_vk_clipped_count as shared  # noqa: E402  (the helpers that read the patch)

ROOT = shared.ROOT
BASE = "src/kosmickrisp/vulkan/"
SERIES = ROOT / "dependencies/patches/mesa"

HUNK = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")


def series_patches() -> list[Path]:
    names = []
    for line in (SERIES / "series.tsv").read_text().splitlines():
        parts = line.split("\t")
        if parts[0] == "patch":
            names.append(SERIES / parts[1])
    return names


def file_image(path: str) -> str:
    """A file of Mesa as the whole series leaves it: the patches that make and change it, applied in order."""
    lines: list[str] = []
    seen = False
    header = f"diff --git a/{path} b/{path}"
    for patch in series_patches():
        text = patch.read_text()
        if header not in text:
            continue
        section = text.split(header, 1)[1].split("\ndiff --git ", 1)[0].split("\n-- \n", 1)[0]
        body = section.split("\n")
        new_file = any(line.startswith("new file mode") for line in body[:3])
        if new_file:
            lines = []
        out: list[str] = []
        at = 0
        i = 0
        while i < len(body) and not body[i].startswith("@@"):
            i += 1
        while i < len(body):
            match = HUNK.match(body[i])
            if match is None:
                i += 1
                continue
            start = int(match.group(1))
            start = start if match.group(2) != "0" else start + 1
            out.extend(lines[at : start - 1])
            at = start - 1
            i += 1
            while i < len(body) and not body[i].startswith("@@"):
                line = body[i]
                if line.startswith("\\"):
                    pass
                elif line.startswith("+"):
                    out.append(line[1:])
                elif line.startswith("-"):
                    if at >= len(lines) or lines[at] != line[1:]:
                        raise AssertionError(
                            f"{patch.name} does not apply to {path} at line {at + 1}"
                        )
                    at += 1
                elif line.startswith(" "):
                    if at >= len(lines) or lines[at] != line[1:]:
                        raise AssertionError(
                            f"{patch.name} does not apply to {path} at line {at + 1}"
                        )
                    out.append(line[1:])
                    at += 1
                elif line == "" and i == len(body) - 1:
                    pass
                elif line == "":
                    if at >= len(lines) or lines[at] != "":
                        raise AssertionError(
                            f"{patch.name} does not apply to {path} at line {at + 1}"
                        )
                    out.append("")
                    at += 1
                else:
                    raise AssertionError(f"{patch.name}: {line!r} is no line of a hunk")
                i += 1
        out.extend(lines[at:])
        lines = out
        seen = True
    if not seen:
        raise AssertionError(f"no patch of the series makes {path}")
    return "\n".join(lines) + "\n"


def msl_source(c_file: str) -> str:
    """The text of the kk_rt_msl string of kk_rt_state.c, from its literals."""
    start = c_file.index("kk_rt_msl[] =") + len("kk_rt_msl[] =")
    out: list[str] = []
    i = start
    while True:
        while c_file[i] in " \t\n":
            i += 1
        if c_file.startswith("/*", i):
            i = c_file.index("*/", i) + 2
        elif c_file[i] == '"':
            j = i + 1
            while c_file[j] != '"':
                j += 2 if c_file[j] == "\\" else 1
            out.append(
                re.sub(
                    r"\\(.)",
                    lambda m: {"n": "\n", "t": "\t"}.get(m.group(1), m.group(1)),
                    c_file[i + 1 : j],
                )
            )
            i = j + 1
        elif c_file[i] == ";":
            return "".join(out)
        else:
            raise AssertionError(f"unexpected text in kk_rt_msl: {c_file[i : i + 40]!r}")


def whole(text: str, name: str) -> str:
    return shared.c_function(text, name)


def vulkan_names(*texts: str) -> tuple[list[str], list[str]]:
    joined = "\n".join(texts)
    return sorted(set(re.findall(r"VK_FORMAT_\w+", joined))), sorted(
        set(re.findall(r"MTL_VERTEX_FORMAT_\w+", joined))
    )


class Sources:
    """The files of the model, as the series leaves them: headers and the text of the functions."""

    def __init__(self) -> None:
        accel = file_image(BASE + "kk_acceleration_structure.c")
        rt = file_image(BASE + "kk_rt_state.c")
        self.rt_image = rt
        bridge = file_image("src/kosmickrisp/bridge/mtl_acceleration_structure.h")
        self.files = {
            "kk_checked_math.h": file_image(BASE + "kk_checked_math.h"),
            "kk_as_limits.h": file_image(BASE + "kk_as_limits.h"),
            "kk_as_ranges.h": file_image(BASE + "kk_as_ranges.h"),
        }
        names = [
            "kk_as_vertex_format",
            "kk_as_vertex_format_sizes",
            "kk_as_geometry",
            "kk_as_is_top_level",
            "kk_as_check_info",
            "kk_as_data_address",
            "kk_as_reads_memory",
            "kk_as_translate_triangles",
            "kk_as_translate_boxes",
            "kk_as_translate_geometries",
            "kk_as_empty_geometry",
            "kk_as_convert_size_B",
            "kk_as_metal_scratch_B",
            "kk_GetAccelerationStructureBuildSizesKHR",
            "kk_as_copy_to_scratch",
            "kk_as_stage",
            "kk_as_rebase_copies",
            "kk_as_scratch_in_memory",
            "kk_as_top_level_reads",
            "kk_as_build_bottom_level",
            "kk_as_build_top_level",
            "kk_as_barrier",
            "kk_as_cmd_place",
            "kk_CmdBuildAccelerationStructuresKHR",
            "kk_CmdCopyAccelerationStructureKHR",
        ]
        pieces = [
            shared.c_text(accel, r"#define KK_AS_FAKE_ADDRESS [^\n]*\n"),
            shared.c_text(accel, r"enum kk_copy_kind \{.*?\n\};\n"),
            shared.c_text(accel, r"struct kk_copy_pass \{.*?\n\};\n"),
            shared.c_text(accel, r"struct kk_convert_args \{.*?\n\};\n"),
            shared.c_text(accel, r"struct kk_inflate_args \{.*?\n\};\n"),
            shared.c_text(accel, r"struct kk_clamp_args \{.*?\n\};\n"),
        ]
        pieces += [whole(accel, name) for name in names]
        self.functions = "\n".join(pieces)
        self.bridge_types = "\n".join(
            [
                shared.c_text(bridge, r"enum mtl_as_geometry_type \{.*?\n\};\n"),
                shared.c_text(bridge, r"struct mtl_as_geometry \{.*?\n\};\n"),
                shared.c_text(bridge, r"struct mtl_as_sizes \{.*?\n\};\n"),
            ]
        )
        self.note = whole(rt, "kk_rt_note_pointer_array_refused")
        self.msl = msl_source(rt)
        formats, mtl = vulkan_names(self.functions)
        self.enums = (
            "enum { "
            + ", ".join(f"{name} = {1000 + i}" for i, name in enumerate(formats))
            + " };\nenum mtl_vertex_format { MTL_VERTEX_FORMAT_INVALID = 0, "
            + ", ".join(name for name in mtl if name != "MTL_VERTEX_FORMAT_INVALID")
            + " };\n"
        )

    def mutate(self, where: str, old: str, new: str) -> Sources:
        copy = Sources.__new__(Sources)
        copy.__dict__.update(self.__dict__)
        copy.files = dict(self.files)
        if where in copy.files:
            text = copy.files[where]
            self._once(text, old, where)
            copy.files[where] = text.replace(old, new, 1)
        elif where == "functions":
            self._once(copy.functions, old, where)
            copy.functions = copy.functions.replace(old, new, 1)
        elif where == "note":
            self._once(copy.note, old, where)
            copy.note = copy.note.replace(old, new, 1)
        elif where == "msl":
            self._once(copy.msl, old, where)
            copy.msl = copy.msl.replace(old, new, 1)
        else:
            raise AssertionError(where)
        return copy

    @staticmethod
    def _once(text: str, old: str, where: str) -> None:
        count = text.count(old)
        if count != 1:
            raise AssertionError(
                f"the mutant text is in {where} {count} times, not once: {old[:60]!r}"
            )


HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define likely(x) (x)
#define unlikely(x) (x)
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define VKAPI_ATTR
#define VKAPI_CALL
#define KK_MTL_INSTANCE_SIZE_B 72u
#define STACK_ARRAY(type, name, size) type *name = calloc((size), sizeof(type))
#define STACK_ARRAY_FINISH(name) free(name)
static inline uint64_t align64(uint64_t value, uint64_t alignment)
{
   return (value + alignment - 1) / alignment * alignment;
}

typedef unsigned __int128 u128;

/* ---- Vulkan, as much as the functions use ---- */
typedef int32_t VkResult;
enum {
   VK_SUCCESS = 0,
   VK_ERROR_OUT_OF_HOST_MEMORY = -1,
   VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
   VK_ERROR_FEATURE_NOT_PRESENT = -8,
   VK_ERROR_FORMAT_NOT_SUPPORTED = -11,
   VK_ERROR_UNKNOWN = -13,
   VK_ERROR_VALIDATION_FAILED_EXT = -1000011001,
};
typedef uint32_t VkBool32;
#define VK_FALSE 0
#define VK_TRUE 1
typedef uint64_t VkDeviceSize;
typedef uint32_t VkFlags;
typedef VkFlags VkGeometryFlagsKHR;
typedef VkFlags VkBuildAccelerationStructureFlagsKHR;
typedef int VkFormat;
typedef int VkIndexType;
typedef int VkBuildAccelerationStructureModeKHR;
typedef int VkAccelerationStructureTypeKHR;
typedef int VkGeometryTypeKHR;
typedef int VkAccelerationStructureBuildTypeKHR;
typedef void *VkDevice;
typedef void *VkCommandBuffer;
typedef void *VkAccelerationStructureKHR;
#define VK_GEOMETRY_TYPE_TRIANGLES_KHR 0
#define VK_GEOMETRY_TYPE_AABBS_KHR 1
#define VK_GEOMETRY_TYPE_INSTANCES_KHR 2
#define VK_GEOMETRY_OPAQUE_BIT_KHR 1u
#define VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR 2u
#define VK_INDEX_TYPE_UINT16 0
#define VK_INDEX_TYPE_UINT32 1
#define VK_INDEX_TYPE_NONE_KHR 1000165000
#define VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR 0
#define VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR 1
#define VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR 2
#define VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR 0
#define VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR 1
#define VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR 0
#define VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR 1
#define VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR 2
typedef int VkCopyAccelerationStructureModeKHR;

typedef union {
   uint64_t deviceAddress;
   const void *hostAddress;
} VkDeviceOrHostAddressConstKHR;
typedef union {
   uint64_t deviceAddress;
   void *hostAddress;
} VkDeviceOrHostAddressKHR;
typedef struct {
   VkFormat vertexFormat;
   VkDeviceOrHostAddressConstKHR vertexData;
   VkDeviceSize vertexStride;
   uint32_t maxVertex;
   VkIndexType indexType;
   VkDeviceOrHostAddressConstKHR indexData;
   VkDeviceOrHostAddressConstKHR transformData;
} VkAccelerationStructureGeometryTrianglesDataKHR;
typedef struct {
   VkDeviceOrHostAddressConstKHR data;
   VkDeviceSize stride;
} VkAccelerationStructureGeometryAabbsDataKHR;
typedef struct {
   VkBool32 arrayOfPointers;
   VkDeviceOrHostAddressConstKHR data;
} VkAccelerationStructureGeometryInstancesDataKHR;
typedef union {
   VkAccelerationStructureGeometryTrianglesDataKHR triangles;
   VkAccelerationStructureGeometryAabbsDataKHR aabbs;
   VkAccelerationStructureGeometryInstancesDataKHR instances;
} VkAccelerationStructureGeometryDataKHR;
typedef struct VkAccelerationStructureGeometryKHR {
   VkGeometryTypeKHR geometryType;
   VkAccelerationStructureGeometryDataKHR geometry;
   VkGeometryFlagsKHR flags;
} VkAccelerationStructureGeometryKHR;
typedef struct {
   VkAccelerationStructureTypeKHR type;
   VkBuildAccelerationStructureFlagsKHR flags;
   VkBuildAccelerationStructureModeKHR mode;
   VkAccelerationStructureKHR srcAccelerationStructure;
   VkAccelerationStructureKHR dstAccelerationStructure;
   uint32_t geometryCount;
   const VkAccelerationStructureGeometryKHR *pGeometries;
   const VkAccelerationStructureGeometryKHR *const *ppGeometries;
   VkDeviceOrHostAddressKHR scratchData;
} VkAccelerationStructureBuildGeometryInfoKHR;
typedef struct {
   uint32_t primitiveCount;
   uint32_t primitiveOffset;
   uint32_t firstVertex;
   uint32_t transformOffset;
} VkAccelerationStructureBuildRangeInfoKHR;
typedef struct {
   VkDeviceSize accelerationStructureSize;
   VkDeviceSize updateScratchSize;
   VkDeviceSize buildScratchSize;
} VkAccelerationStructureBuildSizesInfoKHR;
typedef struct {
   VkCopyAccelerationStructureModeKHR mode;
   VkAccelerationStructureKHR src;
   VkAccelerationStructureKHR dst;
} VkCopyAccelerationStructureInfoKHR;
#define VK_FROM_HANDLE(type, name, handle) struct type *name = (struct type *)(handle)

/* ---- What the driver and Metal give the functions ---- */
enum mtl_index_type { MTL_INDEX_TYPE_UINT16 = 0, MTL_INDEX_TYPE_UINT32 = 1 };
enum mtl_as_usage { MTL_AS_USAGE_NONE = 0 };
@ENUMS@
@BRIDGE@

#include "kk_as_ranges.h"

typedef void mtl_compute_encoder;
typedef void mtl_compute_pipeline_state;
typedef void mtl_acceleration_structure;
typedef void mtl_device;
struct model_descriptor {
   bool instances;
   uint32_t count;
   struct mtl_as_geometry *geometries;
   uint64_t instances_addr;
};
typedef struct model_descriptor mtl_as_descriptor;

struct vk_object_base {
   int pad;
};
struct vk_command_buffer {
   VkResult error;
   struct vk_object_base base;
};
struct util_dynarray {
   int n;
   void *items[8];
};
struct kk_bo {
   uint64_t gpu;
   uint64_t size;
};
enum kk_bo_storage { KK_BO_STORAGE_SHARED, KK_BO_STORAGE_PRIVATE };
struct kk_as_backing {
   int pad;
};
struct kk_rt_state {
   uint32_t pointer_array_said;
};
struct kk_device {
   struct kk_rt_state *rt;
   mtl_device *mtl_handle;
};
struct kk_cmd_buffer {
   struct vk_command_buffer vk;
   struct kk_device *dev;
   struct util_dynarray large_bos;
};
struct kk_acceleration_structure {
   mtl_acceleration_structure *mtl;
   uint64_t mtl_va;
   uint64_t mtl_size_B;
   bool top_level;
   struct kk_as_backing *backing;
   struct {
      uint64_t size;
   } vk;
};
enum mtl_stages { MTL_STAGE_DISPATCH = 1, MTL_STAGE_BLIT = 2, MTL_STAGE_ACCELERATION_STRUCTURE = 4 };
struct kk_rt_programs {
   mtl_compute_pipeline_state *convert_instances;
   mtl_compute_pipeline_state *inflate_boxes;
   mtl_compute_pipeline_state *clamp_indices;
};
struct kk_physical_device {
   struct {
      uint64_t max_buffer_size;
      uint64_t as_heap_alignment;
   } info;
};

static int g_prog[3];
static struct kk_rt_programs g_programs = {&g_prog[0], &g_prog[1], &g_prog[2]};
static struct kk_physical_device g_pdev;
static struct kk_device g_dev;
static struct kk_rt_state g_rt;
static struct mtl_as_sizes g_sizes;
static uint64_t g_lookups;
static int g_logs;

static void fail(const char *what) __attribute__((noreturn));
static struct kk_device *kk_cmd_buffer_device(struct kk_cmd_buffer *cmd) { return cmd->dev; }
static struct kk_physical_device *kk_as_physical(struct kk_device *dev) { (void)dev; return &g_pdev; }
static unsigned long g_error_sets;
static void vk_command_buffer_set_error(struct vk_command_buffer *cb, VkResult error)
{
   g_error_sets++;
   if (cb->error == 0)
      cb->error = error;
}
static struct kk_rt_state *kk_rt_state_get(struct kk_device *dev) { return dev->rt; }
static const struct kk_rt_programs *kk_rt_get_programs(struct kk_device *dev, struct kk_rt_state *rt)
{
   (void)dev;
   (void)rt;
   return &g_programs;
}
static void kk_rt_settle(struct kk_device *dev, struct kk_rt_state *rt) { (void)dev; (void)rt; }
static uint64_t kk_rt_control_address(struct kk_rt_state *rt) { (void)rt; return 0x7000; }
static void kk_rt_note_pointer_array_refused(struct kk_device *dev);
static enum mtl_as_usage kk_as_usage(VkBuildAccelerationStructureFlagsKHR flags, uint64_t primitives)
{
   (void)flags;
   (void)primitives;
   return MTL_AS_USAGE_NONE;
}
static uint64_t kk_as_reported_size_B(uint64_t heap_size_B, uint64_t as_size_B, uint64_t heap_align_B)
{
   (void)heap_align_B;
   return MAX2(heap_size_B, as_size_B);
}

/* ---- Memory: the objects a command buffer may name ---- */
#define MAX_OBJECTS 24
struct object { uint64_t base, size; };
static struct object mem[MAX_OBJECTS];
static int nmem;

/* The range lies in one memory object. A range of nothing reaches nothing, and the address 0 is no memory. */
static bool in_memory(u128 address, u128 size)
{
   if (size == 0)
      return true;
   if (address == 0)
      return false;
   for (int i = 0; i < nmem; i++) {
      if (address >= mem[i].base && address + size <= (u128)mem[i].base + mem[i].size)
         return true;
   }
   return false;
}

/* The memory object that holds the range, and its room from the address to its end. */
struct kk_memory_extent {
   uint64_t address;
   uint64_t size;
};
static inline uint64_t kk_memory_extent_room(const struct kk_memory_extent *extent, uint64_t address)
{
   return extent->size - (address - extent->address);
}

static bool kk_cmd_find_memory(struct kk_cmd_buffer *cmd, uint64_t address, uint64_t size,
                               struct kk_memory_extent *found)
{
   if (cmd == NULL)
      fail("a size query looked a range up in memory");
   g_lookups++;
   for (int i = 0; i < nmem; i++) {
      if (address >= mem[i].base && (u128)address + size <= (u128)mem[i].base + mem[i].size) {
         found->address = mem[i].base;
         found->size = mem[i].size;
         return true;
      }
   }
   return false;
}

static bool kk_cmd_range_is_memory(struct kk_cmd_buffer *cmd, uint64_t address, uint64_t size)
{
   if (cmd == NULL)
      fail("a size query looked a range up in memory");
   g_lookups++;
   if (size == 0)
      return true;
   if (in_memory(address, size))
      return true;
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_VALIDATION_FAILED_EXT);
   return false;
}

static mtl_as_descriptor *mtl_new_primitive_as_descriptor(const struct mtl_as_geometry *geometries, uint32_t count,
                                                          enum mtl_as_usage usage)
{
   (void)usage;
   mtl_as_descriptor *d = calloc(1, sizeof(*d));
   d->count = count;
   d->geometries = calloc(count ? count : 1, sizeof(*geometries));
   memcpy(d->geometries, geometries, count * sizeof(*geometries));
   return d;
}
static mtl_as_descriptor *mtl_new_instance_as_descriptor(uint64_t addr, uint64_t len, uint32_t count,
                                                         enum mtl_as_usage usage)
{
   (void)len;
   (void)usage;
   mtl_as_descriptor *d = calloc(1, sizeof(*d));
   d->instances = true;
   d->count = count;
   d->instances_addr = addr;
   return d;
}
static void mtl_release(mtl_as_descriptor *d)
{
   if (d != NULL) {
      free(d->geometries);
      free(d);
   }
}
static struct mtl_as_sizes mtl_device_as_sizes(mtl_device *device, mtl_as_descriptor *d)
{
   (void)device;
   (void)d;
   return g_sizes;
}
static void mtl_device_heap_as_size_and_align(mtl_device *device, uint64_t size_B, uint64_t *heap_size_B,
                                              uint64_t *align_B)
{
   (void)device;
   *heap_size_B = size_B;
   if (align_B != NULL)
      *align_B = 16;
}
static void kk_as_barrier_dispatch_to_build(mtl_compute_encoder *encoder) { (void)encoder; }

/* The driver's own storage for the copies and the converted instances: a buffer of private storage at addresses
 * no memory object of the application holds, which the command buffer holds on to. */
static uint64_t g_stage_next = (uint64_t)1 << 60;
static struct kk_bo g_stage;
static int g_stage_count;
static bool g_stage_oom;
#define util_dynarray_append(array, value)                                                                 \
   do {                                                                                                    \
      if ((array)->n >= 8)                                                                                 \
         fail("too many buffers held by a command buffer");                                                \
      (array)->items[(array)->n++] = (value);                                                              \
   } while (0)
static VkResult kk_alloc_bo_pooled_storage(struct kk_device *dev, struct vk_object_base *log_obj, uint64_t size_B,
                                           uint64_t align_B, enum kk_bo_storage storage, struct kk_bo **bo_out)
{
   (void)dev;
   (void)log_obj;
   if (g_stage_oom)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (storage != KK_BO_STORAGE_PRIVATE)
      fail("the staging of a build is not private storage");
   if (align_B != 256)
      fail("the staging of a build is not aligned as a scratch is");
   if (size_B == 0)
      fail("a staging buffer of no bytes");
   struct kk_bo *bo = calloc(1, sizeof(*bo));
   g_stage_next = align64(g_stage_next, 256);
   bo->gpu = g_stage_next;
   bo->size = size_B;
   g_stage_next += align64(size_B, (uint64_t)1 << 20);
   g_stage = *bo;
   g_stage_count++;
   *bo_out = bo;
   return VK_SUCCESS;
}

/* The commands that place a structure, and what they hand to Metal. */
static unsigned long g_barriers, g_copy_encodes, g_compact_encodes, g_retained, g_retained_storage;
static bool g_loose;
static mtl_compute_encoder *cs_get_compute(struct kk_cmd_buffer *cmd)
{
   (void)cmd;
   return (mtl_compute_encoder *)&g_prog[0];
}
static VkResult kk_as_ensure_placed(struct kk_device *dev, struct kk_acceleration_structure *as)
{
   (void)dev;
   (void)as;
   return VK_SUCCESS;
}
static void kk_cmd_retain_acceleration_structure(struct kk_cmd_buffer *cmd, mtl_acceleration_structure *as)
{
   (void)cmd;
   (void)as;
   g_retained++;
}
static void kk_cmd_retain_as_storage(struct kk_cmd_buffer *cmd, struct kk_as_backing *backing)
{
   (void)cmd;
   (void)backing;
   g_retained_storage++;
}
static void mtl_barrier_after_encoder_stages(mtl_compute_encoder *encoder, enum mtl_stages after, enum mtl_stages before)
{
   (void)encoder;
   (void)after;
   (void)before;
   g_barriers++;
}
static void mtl_encode_as_copy(mtl_compute_encoder *encoder, mtl_acceleration_structure *src,
                               mtl_acceleration_structure *dst)
{
   (void)encoder;
   (void)src;
   (void)dst;
   g_copy_encodes++;
}
static void mtl_encode_as_copy_and_compact(mtl_compute_encoder *encoder, mtl_acceleration_structure *src,
                                           mtl_acceleration_structure *dst)
{
   (void)encoder;
   (void)src;
   (void)dst;
   g_compact_encodes++;
}
static void kk_as_dispatch(struct kk_cmd_buffer *cmd, mtl_compute_encoder *encoder,
                           mtl_compute_pipeline_state *program, const void *args, uint32_t args_size_B,
                           uint32_t threads);
static void mtl_encode_as_build(mtl_compute_encoder *encoder, mtl_acceleration_structure *dst,
                                mtl_as_descriptor *d, uint64_t scratch, uint64_t scratch_B);
static void mtl_encode_as_refit(mtl_compute_encoder *encoder, mtl_acceleration_structure *src,
                                mtl_as_descriptor *d, mtl_acceleration_structure *dst, uint64_t scratch,
                                uint64_t scratch_B);

@FUNCTIONS@

#define p_atomic_xchg(ptr, value) __atomic_exchange_n((ptr), (value), __ATOMIC_SEQ_CST)
#define mesa_loge(...) (g_logs++)
@NOTE@

/* ---- The builds the model runs ---- */
struct format { VkFormat vk; uint32_t component_B, vertex_B; int metal; };
static const struct format formats[] = {
   {VK_FORMAT_R32G32B32_SFLOAT, 4, 12, MTL_VERTEX_FORMAT_FLOAT3},
   {VK_FORMAT_R32G32_SFLOAT, 4, 8, MTL_VERTEX_FORMAT_FLOAT2},
   {VK_FORMAT_R16G16B16_SFLOAT, 2, 6, MTL_VERTEX_FORMAT_HALF3},
   {VK_FORMAT_R8G8_UNORM, 1, 2, MTL_VERTEX_FORMAT_UCHAR2_NORMALIZED},
};
#define NFORMATS 4

enum { TRIANGLES, BOXES };
struct geom {
   int type;
   uint32_t count, poff, first, toff;
   int fmt;
   uint64_t vaddr, vstride;
   uint32_t max_vertex;
   int index_B;
   uint64_t iaddr, taddr;
   uint32_t index_max;
   uint64_t baddr, bstride;
};
struct build {
   bool top, update, pointers;
   uint64_t scratch;
   uint32_t n;
   struct geom g[3];
   uint32_t instances, inst_poff;
   uint64_t inst_addr;
   uint64_t as_size, dst_size, build_scratch, refit_scratch;
   /* The most one buffer of the device holds (0: no limit), and a pool that has no room for the staging. */
   uint64_t max_buffer;
   bool oom;
};

#define IMPOSSIBLE ((u128)1 << 100)
struct need { u128 addr, len; const char *what; };
struct plan {
   bool refuse;
   const char *why;
   int nneed;
   struct need need[16];
   u128 count[3];
   u128 va[3], ia[3], ba[3], ta[3];
   /* The copies of a geometry are at offsets of the staging: where its region starts. */
   u128 region[3], dest[3];
   bool clamp[3], inflate[3];
   int passes;
   u128 copies_B, stage_B, metal_B, convert_B;
   u128 source;
};

static u128 round_up(u128 value, u128 alignment) { return (value + alignment - 1) / alignment * alignment; }

static void add_need(struct plan *p, u128 addr, u128 len, const char *what)
{
   if (len == 0)
      return;
   p->need[p->nneed++] = (struct need){addr, len, what};
}

static void refuse(struct plan *p, const char *why)
{
   if (!p->refuse)
      p->why = why;
   p->refuse = true;
}

static u128 model_metal_B(const struct build *b)
{
   u128 metal = b->update ? b->refit_scratch : b->build_scratch;
   return round_up(metal < 256 ? 256 : metal, 256);
}

/* The staging of a build is one buffer of the device, which a pool may have no room for. */
static void stage_limits(const struct build *b, struct plan *p)
{
   const u128 most = b->max_buffer != 0 ? b->max_buffer : (u128)1 << 50;
   if (p->stage_B > 0 && (b->oom || p->stage_B > most))
      refuse(p, "the staging cannot be held");
}

/* What the build needs, from the numbers it is given and the Vulkan specification, in exact arithmetic. */
static void oracle(const struct build *b, struct plan *p)
{
   memset(p, 0, sizeof(*p));
   const u128 limit = (u128)1 << 64;
   if (b->scratch % 256 != 0)
      refuse(p, "the scratch is not aligned");
   p->metal_B = model_metal_B(b);

   if (b->top) {
      p->convert_B = round_up((u128)b->instances * 72, 256);
      p->stage_B = b->instances > 0 ? p->convert_B : 0;
      if (b->instances > KK_AS_MAX_INSTANCE_COUNT)
         refuse(p, "too many instances");
      if (b->instances > 0) {
         if (b->pointers) {
            refuse(p, "an array of pointers");
         } else {
            u128 source = (u128)b->inst_addr + b->inst_poff;
            if (source >= limit) {
               refuse(p, "the instances wrap");
            } else {
               p->source = source;
               if (source != 0)
                  add_need(p, source, (u128)b->instances * 64, "the instances");
            }
         }
      }
      add_need(p, b->scratch, p->metal_B, "the scratch");
      stage_limits(b, p);
      return;
   }

   u128 total = 0;
   for (uint32_t i = 0; i < b->n; i++) {
      const struct geom *g = &b->g[i];
      u128 count = g->count;
      if (count > ((u128)1 << 29))
         refuse(p, "too many primitives");
      if (g->type == TRIANGLES) {
         const struct format *f = &formats[g->fmt];
         if (g->vstride > UINT32_MAX || g->vstride % f->component_B != 0 ||
             (g->vstride != 0 && g->vstride < f->vertex_B))
            refuse(p, "the stride of the vertices");
         if (g->vstride == 0)
            count = 0;
         const bool indexed = g->index_B != 0;
         u128 va = indexed ? (u128)g->vaddr + (u128)g->first * g->vstride
                           : (u128)g->vaddr + g->poff + (u128)g->first * g->vstride;
         u128 ia = (u128)g->iaddr + g->poff;
         if (va >= limit || (indexed && ia >= limit))
            refuse(p, "the addresses wrap");
         p->va[i] = va;
         p->ia[i] = ia;
         if (g->taddr != 0) {
            u128 ta = (u128)g->taddr + g->toff;
            if (ta >= limit)
               refuse(p, "the transform wraps");
            p->ta[i] = ta;
            add_need(p, ta, 48, "the transform");
         }
         if (count > 0) {
            if (indexed) {
               add_need(p, va, (u128)g->max_vertex * g->vstride + f->vertex_B, "the vertices");
               add_need(p, ia, count * 3 * g->index_B, "the indices");
               p->region[i] = round_up(count * 3 * g->index_B, 16);
               p->clamp[i] = true;
            } else {
               add_need(p, va, (3 * count - 1) * g->vstride + f->vertex_B, "the vertices");
            }
         }
      } else {
         if (g->bstride > UINT32_MAX || g->bstride % 8 != 0)
            refuse(p, "the stride of the boxes");
         u128 ba = (u128)g->baddr + g->poff;
         p->region[i] = round_up(count * 24, 16);
         if (count > 0) {
            if (ba >= limit)
               refuse(p, "the boxes wrap");
            p->ba[i] = ba;
            add_need(p, ba, (count - 1) * g->bstride + 24, "the boxes");
            p->inflate[i] = true;
         }
      }
      p->count[i] = count;
      total += count;
      if (total > ((u128)1 << 29))
         refuse(p, "too many primitives in all");
      p->dest[i] = p->copies_B;
      p->copies_B += p->region[i];
      if (p->clamp[i] || p->inflate[i])
         p->passes++;
   }
   p->stage_B = round_up(p->copies_B, 256);
   add_need(p, b->scratch, p->metal_B, "the scratch");
   stage_limits(b, p);
}

static bool needs_met(const struct plan *p)
{
   for (int i = 0; i < p->nneed; i++) {
      if (!in_memory(p->need[i].addr, p->need[i].len))
         return false;
   }
   return true;
}

/* The memory the model holds: one object for each need, as large as it needs to be, but for the victim. */
static uint64_t g_rng = 88172645463325252ull;
static uint64_t rnd(void)
{
   g_rng ^= g_rng << 13;
   g_rng ^= g_rng >> 7;
   g_rng ^= g_rng << 17;
   return g_rng;
}

enum { EXACT, SHORT_END, LATE_START, LONGER };
static void place(const struct plan *p, int victim, int how)
{
   nmem = 0;
   for (int i = 0; i < p->nneed && nmem < MAX_OBJECTS; i++) {
      const struct need *n = &p->need[i];
      if (n->len >= IMPOSSIBLE || n->addr + n->len > ((u128)1 << 64) || n->addr == 0)
         continue;
      uint64_t base = (uint64_t)n->addr;
      u128 size = n->len;
      if (i == victim && how == SHORT_END) {
         size -= 1;
      } else if (i == victim && how == LATE_START) {
         base += 1;
         size -= 1;
      } else if (how == LONGER || (i != victim && (rnd() & 3) == 0)) {
         u128 before = base > 64 ? rnd() % 64 : 0;
         base -= before;
         size += before + rnd() % 64;
         if ((u128)base + size > ((u128)1 << 64))
            size = ((u128)1 << 64) - base;
      }
      if (size == 0)
         continue;
      mem[nmem++] = (struct object){base, (uint64_t)size};
   }
}

/* ---- What the GPU does ---- */
static const char *g_what = "";
static const struct build *g_build;
static const struct plan *g_plan;
static struct {
   int kind;
   uint64_t source, destination;
   uint32_t count, stride, max_vertex, wide;
} dispatches[8];
static int ndispatch, nencode;

static void fail(const char *what)
{
   fprintf(stderr, "FAIL %s: %s\n", g_what, what);
   exit(1);
}

static void gpu(const char *what, u128 address, u128 size, bool write)
{
   if (!in_memory(address, size)) {
      fprintf(stderr, "FAIL %s: the GPU %s %llu bytes of %s at 0x%llx, which no memory object holds\n", g_what,
              write ? "writes" : "reads", (unsigned long long)size, what, (unsigned long long)address);
      exit(1);
   }
}

/* What a pass writes and what Metal reads of the copies lie in the staging the build made for them, which is
 * storage of the driver's own: none of it is the application's memory, and no memory of the application is
 * written by a pass. */
static void stage_check(const char *what, u128 address, u128 size)
{
   if (size == 0)
      return;
   if (g_stage_count == 0 || address < g_stage.gpu || address + size > (u128)g_stage.gpu + g_stage.size) {
      fprintf(stderr, "FAIL %s: %s is not in the staging of the build\n", g_what, what);
      exit(1);
   }
}

static void kk_as_dispatch(struct kk_cmd_buffer *cmd, mtl_compute_encoder *encoder,
                           mtl_compute_pipeline_state *program, const void *args, uint32_t args_size_B,
                           uint32_t threads)
{
   (void)cmd;
   (void)encoder;
   if (ndispatch >= 8)
      fail("too many dispatches");
   if (program == &g_prog[1]) {
      struct kk_inflate_args a;
      if (args_size_B != sizeof(a))
         fail("the size of the arguments of the boxes");
      memcpy(&a, args, sizeof(a));
      if (threads != a.count)
         fail("the threads are not the boxes");
      if (a.count > 0) {
         gpu("boxes", a.source, (u128)(a.count - 1) * a.stride + 24, false);
         stage_check("the copy of the boxes", a.destination, (u128)a.count * 24);
      }
      dispatches[ndispatch++] = (typeof(dispatches[0])){1, a.source, a.destination, a.count, a.stride, 0, 0};
   } else if (program == &g_prog[2]) {
      struct kk_clamp_args a;
      if (args_size_B != sizeof(a))
         fail("the size of the arguments of the clamp");
      memcpy(&a, args, sizeof(a));
      if (threads != a.count)
         fail("the threads are not the indices");
      const uint32_t wide = a.wide != 0 ? 4 : 2;
      gpu("indices", a.source, (u128)a.count * wide, false);
      stage_check("the copy of the indices", a.destination, (u128)a.count * wide);
      dispatches[ndispatch++] =
         (typeof(dispatches[0])){2, a.source, a.destination, a.count, wide, a.max_vertex, a.wide};
   } else if (program == &g_prog[0]) {
      struct kk_convert_args a;
      if (args_size_B != sizeof(a))
         fail("the size of the arguments of the conversion");
      memcpy(&a, args, sizeof(a));
      if (threads != a.count)
         fail("the threads are not the instances");
      /* The kernel reads nothing through an address of zero. */
      if (a.source != 0)
         gpu("instances", a.source, (u128)a.count * 64, false);
      stage_check("the converted instances", a.destination, (u128)a.count * 72);
      dispatches[ndispatch++] = (typeof(dispatches[0])){0, a.source, a.destination, a.count, 0, 0, 0};
   } else {
      fail("a program that is none of the three");
   }
}

static void metal_geometry(uint32_t i, const struct mtl_as_geometry *g)
{
   const struct geom *s = &g_build->g[i];
   const u128 count = g_plan->count[i];
   if (g->primitive_count != count)
      fail("Metal is told of another count of primitives");
   if (s->type == TRIANGLES) {
      if (g->type != MTL_AS_GEOMETRY_TRIANGLES)
         fail("the type of the geometry");
   } else if (g->type != MTL_AS_GEOMETRY_BOUNDING_BOXES) {
      fail("the type of the geometry");
   }
   if (count == 0) {
      /* Metal reads nothing of a geometry of none, and is given addresses nothing has to check. */
      if (s->type == BOXES) {
         if (g->box_addr != g_build->scratch)
            fail("a geometry of no box names another address than the scratch");
      } else {
         if (g->vertex_addr != KK_AS_FAKE_ADDRESS)
            fail("a geometry of no triangle names vertices that were not looked up");
         if (g->index_addr != 0)
            fail("a geometry of no triangle names indices that were not looked up");
         if (g->transform_addr != 0)
            fail("a geometry of no triangle names a transform that was not looked up");
      }
      return;
   }
   if (s->type == BOXES) {
      if (g->box_addr != g_stage.gpu + g_plan->dest[i])
         fail("Metal reads the boxes from somewhere else than the copy");
      stage_check("the boxes", g->box_addr, (u128)(count - 1) * g->box_stride + 24);
      bool copied = false;
      for (int d = 0; d < ndispatch; d++) {
         if (dispatches[d].kind == 1 && dispatches[d].destination == g->box_addr) {
            copied = dispatches[d].source == g_plan->ba[i] && dispatches[d].count == count &&
                     dispatches[d].stride == s->bstride;
         }
      }
      if (!copied)
         fail("the boxes are not the copy of the application's");
      return;
   }
   const struct format *f = &formats[s->fmt];
   if (g->vertex_stride != s->vstride)
      fail("Metal is told of another stride");
   if (g->vertex_addr != g_plan->va[i])
      fail("Metal reads the vertices from another address");
   if (g->vertex_format != (enum mtl_vertex_format)f->metal)
      fail("the format of the vertices");
   if (s->taddr != 0) {
      if (g->transform_addr != g_plan->ta[i])
         fail("Metal reads the transform from another address");
      gpu("the transform", g->transform_addr, 48, false);
   } else if (g->transform_addr != 0) {
      fail("Metal is told of a transform the application did not give");
   }
   u128 last;
   if (s->index_B != 0) {
      const int index_B = g->index_type == MTL_INDEX_TYPE_UINT16 ? 2 : 4;
      if (index_B != s->index_B)
         fail("the width of the indices");
      if (g->index_addr != g_stage.gpu + g_plan->dest[i])
         fail("Metal reads the indices from somewhere else than the copy");
      stage_check("the indices", g->index_addr, count * 3 * index_B);
      uint32_t worst = s->index_max;
      bool copied = false;
      for (int d = 0; d < ndispatch; d++) {
         if (dispatches[d].kind == 2 && dispatches[d].destination == g->index_addr) {
            copied = dispatches[d].source == g_plan->ia[i] && dispatches[d].count == count * 3 &&
                     dispatches[d].stride == (uint32_t)index_B && dispatches[d].max_vertex == s->max_vertex;
            /* What the pass leaves: the least of the index and the highest vertex it was told. */
            if (worst > dispatches[d].max_vertex)
               worst = dispatches[d].max_vertex;
         }
      }
      if (!copied)
         fail("the indices are not the clamped copy of the application's");
      last = (u128)worst * s->vstride + f->vertex_B;
      /* Metal is told of the bytes found to be memory, and of no more. */
      if (g->vertex_len != (u128)s->max_vertex * s->vstride + f->vertex_B)
         fail("Metal is told of another length of the vertices");
   } else {
      last = (3 * count - 1) * s->vstride + f->vertex_B;
      /* A stride for each vertex, the last one's too, where the object has the room, and no further than its end. */
      u128 expected = last;
      const u128 strides = (u128)3 * count * s->vstride;
      if (strides > last) {
         u128 room = 0;
         for (int m = 0; m < nmem; m++) {
            if (g->vertex_addr >= mem[m].base && g->vertex_addr + last <= (u128)mem[m].base + mem[m].size) {
               room = (u128)mem[m].base + mem[m].size - g->vertex_addr;
               break;
            }
         }
         expected = strides < room ? strides : room;
      }
      if (g->vertex_len != expected)
         fail("Metal is told of another length of the vertices");
   }
   gpu("the vertices", g->vertex_addr, last, false);
   if (g->vertex_len != UINT64_MAX && last > g->vertex_len)
      fail("Metal reads more vertices than it is told of");
}

static void metal_build(mtl_as_descriptor *d, uint64_t scratch, uint64_t scratch_B)
{
   nencode++;
   if (g_loose)
      return;
   if (scratch != g_build->scratch)
      fail("Metal's scratch is not the application's");
   if (scratch_B != g_plan->metal_B)
      fail("Metal's scratch is of another size");
   gpu("Metal's scratch", scratch, scratch_B, true);
   if (g_build->top) {
      if (!d->instances || d->count != g_build->instances)
         fail("the instances Metal is told of");
      /* Where the conversion put them, or where Metal reads nothing of, when there are none. */
      const uint64_t from = g_plan->stage_B > 0 ? g_stage.gpu : g_build->scratch;
      if (d->instances_addr != from)
         fail("Metal reads the instances from somewhere else than the conversion");
      stage_check("the converted instances", d->instances_addr, (u128)g_build->instances * 72);
      return;
   }
   if (d->instances)
      fail("a descriptor of instances for a bottom-level build");
   for (uint32_t i = 0; i < g_build->n; i++)
      metal_geometry(i, &d->geometries[i]);
}

static void mtl_encode_as_build(mtl_compute_encoder *encoder, mtl_acceleration_structure *dst,
                                mtl_as_descriptor *d, uint64_t scratch, uint64_t scratch_B)
{
   (void)encoder;
   (void)dst;
   metal_build(d, scratch, scratch_B);
}
static void mtl_encode_as_refit(mtl_compute_encoder *encoder, mtl_acceleration_structure *src,
                                mtl_as_descriptor *d, mtl_acceleration_structure *dst, uint64_t scratch,
                                uint64_t scratch_B)
{
   (void)encoder;
   (void)src;
   (void)dst;
   metal_build(d, scratch, scratch_B);
}

/* ---- One build, and what it must do ---- */
static unsigned long accepted, refused, victims_met, victims_missed, queries, commands;

static void geometry_of(const struct geom *s, VkAccelerationStructureGeometryKHR *out,
                        VkAccelerationStructureBuildRangeInfoKHR *range)
{
   memset(out, 0, sizeof(*out));
   range->primitiveCount = s->count;
   range->primitiveOffset = s->poff;
   range->firstVertex = s->first;
   range->transformOffset = s->toff;
   if (s->type == TRIANGLES) {
      const struct format *f = &formats[s->fmt];
      out->geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
      out->geometry.triangles.vertexFormat = f->vk;
      out->geometry.triangles.vertexData.deviceAddress = s->vaddr;
      out->geometry.triangles.vertexStride = s->vstride;
      out->geometry.triangles.maxVertex = s->max_vertex;
      out->geometry.triangles.indexType =
         s->index_B == 0 ? VK_INDEX_TYPE_NONE_KHR : (s->index_B == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
      out->geometry.triangles.indexData.deviceAddress = s->iaddr;
      out->geometry.triangles.transformData.deviceAddress = s->taddr;
   } else {
      out->geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
      out->geometry.aabbs.data.deviceAddress = s->baddr;
      out->geometry.aabbs.stride = s->bstride;
   }
}

static void check_sizes(const struct build *b, const struct plan *p, VkAccelerationStructureBuildGeometryInfoKHR *info,
                        const uint32_t *counts)
{
   g_pdev.info.max_buffer_size = (uint64_t)1 << 50;
   VkAccelerationStructureBuildSizesInfoKHR size = {0};
   g_lookups = 0;
   kk_GetAccelerationStructureBuildSizesKHR(&g_dev, 0, info, counts, &size);
   if (g_lookups != 0)
      fail("a size query looked a range up");
   queries++;
   /* The scratch is Metal's alone: the copies and the converted instances are the driver's own storage. */
   u128 build = model_metal_B(&(struct build){.build_scratch = b->build_scratch});
   u128 update = model_metal_B(&(struct build){.update = true, .refit_scratch = b->refit_scratch});
   if (size.buildScratchSize != build)
      fail("the build scratch the size query reports is not what a build writes");
   if (size.updateScratchSize != update)
      fail("the update scratch the size query reports is not what an update writes");
}

static void make_info(const struct build *b, VkAccelerationStructureGeometryKHR *geoms,
                      VkAccelerationStructureBuildRangeInfoKHR *ranges, uint32_t *counts,
                      VkAccelerationStructureBuildGeometryInfoKHR *out)
{
   VkAccelerationStructureBuildGeometryInfoKHR info = {0};
   info.mode = b->update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
   info.scratchData.deviceAddress = b->scratch;
   if (b->top) {
      info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
      info.geometryCount = b->n;
      memset(&geoms[0], 0, sizeof(geoms[0]));
      geoms[0].geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
      geoms[0].geometry.instances.arrayOfPointers = b->pointers;
      geoms[0].geometry.instances.data.deviceAddress = b->inst_addr;
      info.pGeometries = geoms;
      ranges[0] = (VkAccelerationStructureBuildRangeInfoKHR){b->instances, b->inst_poff, 0, 0};
      counts[0] = b->instances;
   } else {
      info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
      info.geometryCount = b->n;
      for (uint32_t i = 0; i < b->n; i++) {
         geometry_of(&b->g[i], &geoms[i], &ranges[i]);
         counts[i] = b->g[i].count;
      }
      info.pGeometries = b->n ? geoms : NULL;
   }
   *out = info;
}

static void run(const struct build *b, const char *what, int victim, int how)
{
   g_what = what;
   struct plan p;
   oracle(b, &p);
   place(&p, victim, how);

   VkAccelerationStructureGeometryKHR geoms[3];
   VkAccelerationStructureBuildRangeInfoKHR ranges[3];
   uint32_t counts[3];
   VkAccelerationStructureBuildGeometryInfoKHR info;
   make_info(b, geoms, ranges, counts, &info);

   /* A structure that was of the other level, which a build that is refused leaves as it was. */
   struct kk_acceleration_structure dst = {.mtl_size_B = b->dst_size, .top_level = !b->top};
   struct kk_cmd_buffer cmd = {.dev = &g_dev};
   g_sizes = (struct mtl_as_sizes){b->as_size, b->build_scratch, b->refit_scratch};
   g_build = b;
   g_plan = &p;
   ndispatch = nencode = 0;
   g_logs = 0;
   g_rt.pointer_array_said = 0;
   g_stage_count = 0;
   g_stage_next = (uint64_t)1 << 60;
   g_stage_oom = b->oom;
   g_pdev.info.max_buffer_size = b->max_buffer != 0 ? b->max_buffer : (uint64_t)1 << 50;
   g_loose = false;
   if (b->top)
      kk_as_build_top_level(&cmd, NULL, &info, ranges, &dst, &dst);
   else
      kk_as_build_bottom_level(&cmd, NULL, &info, ranges, &dst, &dst);

   const bool expected = !p.refuse && needs_met(&p) && b->as_size <= b->dst_size;
   const bool built = cmd.vk.error == 0;
   /* A build of an array of pointers that is refused for that, and for no earlier reason, says so once. */
   const bool said = b->top && b->pointers && b->instances > 0 && b->instances <= KK_AS_MAX_INSTANCE_COUNT;
   if (g_logs != (said ? 1 : 0)) {
      fprintf(stderr, "FAIL %s: the device said %d times that it refuses an array of pointers\n", what, g_logs);
      exit(1);
   }
   if (built != expected) {
      fprintf(stderr, "FAIL %s: the build is %s, and should be %s (%s)\n", what, built ? "encoded" : "refused",
              expected ? "encoded" : "refused", p.refuse ? p.why : (needs_met(&p) ? "it is whole" : "a range is not memory"));
      exit(1);
   }
   if (!built) {
      if (ndispatch != 0 || nencode != 0)
         fail("a build that is refused encoded work");
      if (g_stage_count != 0 || cmd.large_bos.n != 0)
         fail("a build that is refused made storage for itself");
      if (dst.top_level != !b->top)
         fail("a build that is refused changed the level of the structure");
      refused++;
      return;
   }
   accepted++;
   if (nencode != 1)
      fail("a build that is accepted was not encoded once");
   if (dst.top_level != b->top)
      fail("a build that is accepted left the structure at the other level");
   /* The staging is one buffer, of the size of the copies, which the command buffer holds on to. */
   if (g_stage_count != (p.stage_B > 0 ? 1 : 0) || cmd.large_bos.n != g_stage_count)
      fail("the staging of a build is not made once, and held by the command buffer");
   if (p.stage_B > 0 && g_stage.size != p.stage_B)
      fail("the staging of a build is not of the size of its copies");
   if (p.stage_B > 0 && cmd.large_bos.items[0] == NULL)
      fail("the staging of a build is not held");
   for (int i = 0; i < cmd.large_bos.n; i++)
      free(cmd.large_bos.items[i]);
   if (b->top ? ndispatch != (b->instances > 0) : ndispatch != p.passes)
      fail("the copies of a build are not the ones its geometries need");
   if (b->top && b->instances > 0) {
      if (dispatches[0].kind != 0 || dispatches[0].source != p.source || dispatches[0].destination != g_stage.gpu ||
          dispatches[0].count != b->instances)
         fail("the conversion of the instances");
   } else if (!b->top) {
      int at = 0;
      for (uint32_t i = 0; i < b->n; i++) {
         if (!p.clamp[i] && !p.inflate[i])
            continue;
         if (dispatches[at].kind != (p.clamp[i] ? 2 : 1) || dispatches[at].destination != g_stage.gpu + p.dest[i])
            fail("a copy is not where the staging has its room");
         at++;
      }
   }
   if (!b->top || b->instances > 0) {
      /* The sizes of the same build, where it is whole. */
      if (!b->top || b->n == 1)
         check_sizes(b, &p, &info, counts);
   }
}

/* ---- Named rows ---- */
static struct geom triangles(void)
{
   struct geom g = {0};
   g.type = TRIANGLES;
   g.count = 4;
   g.vaddr = 0x100000000ull;
   g.vstride = 12;
   g.max_vertex = 11;
   g.index_B = 4;
   g.iaddr = 0x200000000ull;
   g.index_max = 11;
   return g;
}
static struct geom boxes(void)
{
   struct geom g = {0};
   g.type = BOXES;
   g.count = 4;
   g.baddr = 0x500000000ull;
   g.bstride = 24;
   return g;
}
static struct build blas(void)
{
   struct build b = {0};
   b.scratch = 0x900000000ull;
   b.n = 1;
   b.g[0] = triangles();
   b.as_size = 4096;
   b.dst_size = 8192;
   b.build_scratch = 1000;
   b.refit_scratch = 300;
   return b;
}
static struct build tlas(void)
{
   struct build b = {0};
   b.top = true;
   b.scratch = 0x900000000ull;
   b.n = 1;
   b.instances = 5;
   b.inst_addr = 0x600000000ull;
   b.as_size = 4096;
   b.dst_size = 8192;
   b.build_scratch = 1000;
   b.refit_scratch = 300;
   return b;
}

/* Every item, one byte inside and one byte outside, at its two ends. */
static void sweep(const struct build *b, const char *name)
{
   struct plan p;
   oracle(b, &p);
   char label[160];
   snprintf(label, sizeof(label), "%s, everything fits", name);
   run(b, label, -1, EXACT);
   snprintf(label, sizeof(label), "%s, everything in larger objects", name);
   run(b, label, -1, LONGER);
   for (int i = 0; i < p.nneed; i++) {
      snprintf(label, sizeof(label), "%s, %s end one byte short", name, p.need[i].what);
      run(b, label, i, SHORT_END);
      snprintf(label, sizeof(label), "%s, %s starts one byte late", name, p.need[i].what);
      run(b, label, i, LATE_START);
   }
}

static void named_rows(void)
{
   struct build b = blas();
   sweep(&b, "indexed triangles");
   b.g[0].index_B = 2;
   b.g[0].max_vertex = 40000;
   b.g[0].index_max = 65535;
   sweep(&b, "indexed triangles of 16 bits");
   b.g[0] = triangles();
   b.g[0].index_B = 0;
   b.g[0].poff = 48;
   b.g[0].first = 3;
   sweep(&b, "triangles with no index");
   b.g[0].taddr = 0xA00000000ull;
   b.g[0].toff = 16;
   sweep(&b, "triangles with a transform");
   b.g[0] = triangles();
   b.g[0].taddr = 0xA00000000ull;
   b.g[0].first = 7;
   b.g[0].poff = 24;
   b.g[0].vstride = 16;
   sweep(&b, "indexed triangles with a transform and a larger stride");
   b.g[0].index_max = UINT32_MAX;
   b.g[0].max_vertex = 3;
   sweep(&b, "indexed triangles whose indices name a vertex that is not there");
   b.g[0] = triangles();
   b.g[0].fmt = 3;
   b.g[0].vstride = 3;
   b.g[0].max_vertex = 0;
   b.g[0].index_max = 5;
   sweep(&b, "a vertex of two bytes at a stride of three");
   b.g[0] = boxes();
   sweep(&b, "boxes");
   b.g[0].bstride = 40;
   b.g[0].poff = 8;
   sweep(&b, "boxes apart");
   b.g[0].bstride = 0;
   sweep(&b, "boxes at one place");
   b.n = 3;
   b.g[0] = triangles();
   b.g[1] = boxes();
   b.g[2] = triangles();
   b.g[2].index_B = 2;
   b.g[2].count = 7;
   b.g[2].vaddr = 0x300000000ull;
   b.g[2].iaddr = 0x400000000ull;
   b.g[2].taddr = 0xB00000000ull;
   b.g[2].vstride = 20;
   b.g[2].max_vertex = 9;
   b.g[2].index_max = 100;
   b.g[2].baddr = 0;
   sweep(&b, "three geometries");
   b.update = true;
   sweep(&b, "three geometries, updated");

   b = blas();
   b.n = 0;
   sweep(&b, "no geometry");
   b = blas();
   b.g[0].count = 0;
   b.g[0].vaddr = 0;
   b.g[0].iaddr = 0;
   sweep(&b, "no triangle");
   b.g[0].taddr = 0xA00000000ull;
   sweep(&b, "no triangle with a transform");
   b = blas();
   b.g[0].vstride = 0;
   sweep(&b, "a stride of zero");

   b = tlas();
   sweep(&b, "instances");
   b.instances = 1;
   b.inst_poff = 64;
   sweep(&b, "one instance");
   b.instances = 0;
   sweep(&b, "no instance");
   b.instances = 3;
   b.inst_addr = 0;
   b.inst_poff = 0;
   sweep(&b, "instances at no address");
   b = tlas();
   b.pointers = true;
   sweep(&b, "instances given as an array of pointers");
   b.instances = 0;
   sweep(&b, "no instance given as an array of pointers");
   b = tlas();
   b.update = true;
   sweep(&b, "instances, updated");
}

/* Numbers that wrap, scratch that is not aligned, a structure that is too small: refused, none encoded. */
static void edge_rows(void)
{
   struct build b = blas();
   run(&b, "a build with all in memory", -1, EXACT);

   b = blas();
   b.scratch += 16;
   run(&b, "a scratch that is not aligned", -1, EXACT);
   b = blas();
   b.dst_size = 100;
   run(&b, "a structure that is too small", -1, EXACT);
   b = blas();
   b.g[0].vaddr = UINT64_MAX - 15;
   run(&b, "vertices at the end of the address space", -1, EXACT);
   b = blas();
   b.g[0].poff = UINT32_MAX;
   b.g[0].iaddr = UINT64_MAX - 100;
   run(&b, "indices that wrap", -1, EXACT);
   b = blas();
   b.g[0].first = UINT32_MAX;
   b.g[0].vaddr = UINT64_MAX - 100;
   run(&b, "a first vertex that wraps", -1, EXACT);
   b = blas();
   b.g[0].count = (1u << 29) + 1;
   run(&b, "more primitives than a build takes", -1, EXACT);
   b = blas();
   b.g[0].count = 1u << 29;
   b.g[0].index_B = 0;
   run(&b, "the most primitives a build takes", -1, EXACT);
   b = blas();
   b.n = 2;
   b.g[0].count = 1u << 29;
   b.g[1] = boxes();
   b.g[1].count = 1;
   run(&b, "one primitive past the most in all", -1, EXACT);
   b = blas();
   b.g[0].count = 1u << 29;
   b.g[0].max_vertex = UINT32_MAX;
   b.g[0].index_max = UINT32_MAX;
   run(&b, "the most triangles on the most vertices", -1, EXACT);
   b = blas();
   b.g[0].count = UINT32_MAX;
   run(&b, "a count of 32 bits", -1, EXACT);
   b = blas();
   b.g[0].vstride = (uint64_t)1 << 32;
   run(&b, "a stride of 33 bits", -1, EXACT);
   b = blas();
   b.g[0].vstride = 13;
   run(&b, "a stride that is no multiple of a component", -1, EXACT);
   b = blas();
   b.g[0].vstride = 8;
   run(&b, "a stride of less than a vertex", -1, EXACT);
   b = blas();
   b.g[0] = boxes();
   b.g[0].bstride = 12;
   run(&b, "a stride of boxes that is no multiple of eight", -1, EXACT);
   b = blas();
   b.g[0] = boxes();
   b.g[0].bstride = UINT32_MAX - 6;
   b.g[0].count = UINT32_MAX;
   run(&b, "boxes at the most stride", -1, EXACT);
   b = blas();
   b.g[0] = boxes();
   b.g[0].baddr = UINT64_MAX - 100;
   b.g[0].poff = 200;
   run(&b, "boxes that wrap", -1, EXACT);
   b = blas();
   b.g[0].taddr = UINT64_MAX - 10;
   b.g[0].toff = 100;
   run(&b, "a transform that wraps", -1, EXACT);
   b = blas();
   b.scratch = UINT64_MAX - 255;
   run(&b, "a scratch at the end of the address space", -1, EXACT);
   b = blas();
   b.build_scratch = (uint64_t)1 << 40;
   b.refit_scratch = (uint64_t)1 << 40;
   run(&b, "Metal asks for a scratch of a terabyte", -1, EXACT);

   /* The copies are held in storage of the driver's own, which a pool or a buffer of the device may not have room for. */
   b = blas();
   b.oom = true;
   run(&b, "indices with no room for the staging", -1, EXACT);
   b.g[0] = boxes();
   run(&b, "boxes with no room for the staging", -1, EXACT);
   b.g[0].index_B = 0;
   b.g[0] = triangles();
   b.g[0].index_B = 0;
   run(&b, "triangles with no index need no staging", -1, EXACT);
   b.n = 0;
   run(&b, "no geometry needs no staging", -1, EXACT);
   b = blas();
   b.max_buffer = 255;
   run(&b, "a staging that no buffer of the device holds", -1, EXACT);
   b.max_buffer = 256;
   run(&b, "a staging that fills a buffer of the device", -1, EXACT);
   b = blas();
   b.g[0].count = 100;
   b.max_buffer = 1279;
   run(&b, "the staging of a hundred triangles is of 1280 bytes, which no buffer of 1279 holds", -1, EXACT);
   b.max_buffer = 1280;
   run(&b, "the staging of a hundred triangles is of 1280 bytes, which a buffer of 1280 holds", -1, EXACT);
   b = tlas();
   b.oom = true;
   run(&b, "instances with no room for the staging", -1, EXACT);
   b.instances = 0;
   run(&b, "no instance needs no staging", -1, EXACT);
   b = tlas();
   b.max_buffer = 255;
   run(&b, "instances converted into no buffer of the device", -1, EXACT);

   b = tlas();
   b.instances = KK_AS_MAX_INSTANCE_COUNT + 1;
   run(&b, "more instances than a build takes", -1, EXACT);
   b = tlas();
   b.instances = KK_AS_MAX_INSTANCE_COUNT;
   run(&b, "the most instances", -1, EXACT);
   b = tlas();
   b.inst_addr = UINT64_MAX - 100;
   b.inst_poff = 1000;
   run(&b, "instances that wrap", -1, EXACT);
   b = tlas();
   b.scratch += 128;
   run(&b, "a scratch of instances that is not aligned", -1, EXACT);
   b = tlas();
   b.scratch = UINT64_MAX - 255;
   run(&b, "a scratch of instances at the end of the address space", -1, EXACT);
}

/* ---- Random builds ---- */
static uint64_t edge(const uint64_t *values, int n) { return values[rnd() % n]; }

static uint64_t pick_count(void)
{
   static const uint64_t values[] = {0, 1, 2, 3, 4, 5, 7, 100, (1u << 29) - 1, 1u << 29, (1u << 29) + 1, UINT32_MAX};
   return (rnd() % 4 == 0) ? edge(values, 12) : rnd() % 12;
}
static uint64_t pick_offset(void)
{
   static const uint64_t values[] = {0, 1, 8, 16, 24, 48, 255, 256, 1u << 20, UINT32_MAX};
   return (rnd() % 3 == 0) ? edge(values, 10) : (rnd() % 8) * 8;
}
static uint64_t window(int k) { return ((uint64_t)(k + 1)) << 36; }
static uint64_t pick_address(int k)
{
   const uint64_t r = rnd() % 64;
   if (r == 0)
      return 0;
   if (r == 1)
      return UINT64_MAX - rnd() % 64;
   if (r == 2)
      return UINT64_MAX - (rnd() & 0xFFFFFF);
   return window(k) + (rnd() % 64) * 16;
}
static uint64_t pick_stride(int fmt)
{
   const struct format *f = &formats[fmt];
   static const uint64_t edges[] = {0, 1, 2, 3, 12, 13, UINT32_MAX - 3, UINT32_MAX, (uint64_t)1 << 32,
                                    ((uint64_t)1 << 32) + 4, UINT64_MAX - 3, UINT64_MAX};
   const uint64_t r = rnd() % 8;
   if (r == 0)
      return edge(edges, 12);
   if (r == 1)
      return f->vertex_B + rnd() % 40;
   return f->vertex_B + f->component_B * (rnd() % 6);
}
static struct geom random_geom(int k)
{
   struct geom g = {0};
   if (rnd() % 4 == 0) {
      g.type = BOXES;
      g.count = pick_count();
      g.poff = pick_offset() & ~7ull;
      g.baddr = pick_address(k * 4);
      static const uint64_t strides[] = {0, 8, 16, 24, 32, 40, 12, UINT32_MAX - 7, UINT32_MAX - 6, (uint64_t)1 << 32};
      g.bstride = (rnd() % 6 == 0) ? edge(strides, 10) : 24 + 8 * (rnd() % 4);
      return g;
   }
   g.type = TRIANGLES;
   g.fmt = rnd() % NFORMATS;
   g.count = pick_count();
   g.poff = pick_offset();
   g.first = pick_offset();
   g.toff = pick_offset();
   g.vaddr = pick_address(k * 4);
   g.vstride = pick_stride(g.fmt);
   static const uint64_t vertices[] = {0, 1, 2, 3, 11, 100, UINT32_MAX - 1, UINT32_MAX};
   g.max_vertex = (rnd() % 5 == 0) ? edge(vertices, 8) : rnd() % 20;
   g.index_B = (int[]){0, 2, 4, 4}[rnd() % 4];
   g.iaddr = pick_address(k * 4 + 1);
   g.taddr = (rnd() % 3 == 0) ? pick_address(k * 4 + 2) : 0;
   const uint64_t r = rnd() % 4;
   g.index_max = r == 0 ? g.max_vertex : r == 1 ? g.max_vertex + 1 : r == 2 ? UINT32_MAX : rnd() % 30;
   return g;
}

static void random_builds(unsigned long n)
{
   char label[48];
   for (unsigned long iteration = 0; iteration < n; iteration++) {
      struct build b = {0};
      b.scratch = (rnd() % 16 == 0) ? 256 * (rnd() % 7) + (rnd() % 3 == 0 ? 8 : 0) : window(14) + 256 * (rnd() % 40);
      if (rnd() % 48 == 0)
         b.scratch = UINT64_MAX - 255 + 16 * (rnd() % 16);
      b.update = rnd() % 4 == 0;
      b.oom = rnd() % 40 == 0;
      if (rnd() % 24 == 0)
         b.max_buffer = edge((uint64_t[]){255, 256, 257, 512, 4096, (uint64_t)1 << 20, (uint64_t)1 << 33}, 7);
      b.as_size = 4096;
      b.dst_size = (rnd() % 24 == 0) ? 4000 : 8192;
      static const uint64_t scratches[] = {0, 1, 255, 256, 257, 1000, 4096, 1u << 20, (uint64_t)1 << 33, (uint64_t)1 << 40};
      b.build_scratch = (rnd() % 8 == 0) ? edge(scratches, 10) : 256 * (rnd() % 10);
      b.refit_scratch = (rnd() % 8 == 0) ? edge(scratches, 10) : 256 * (rnd() % 10);
      if (rnd() % 5 == 0) {
         b.top = true;
         b.n = rnd() % 16 == 0 ? 0 : 1;
         b.instances = (rnd() % 8 == 0) ? (uint32_t)edge((uint64_t[]){0, 1, KK_AS_MAX_INSTANCE_COUNT, KK_AS_MAX_INSTANCE_COUNT + 1, UINT32_MAX}, 5)
                                        : rnd() % 9;
         if (b.n == 0)
            b.instances = 0;
         b.inst_addr = pick_address(12);
         b.inst_poff = pick_offset() & ~15ull;
         b.pointers = rnd() % 5 == 0;
      } else {
         b.n = rnd() % 4;
         for (uint32_t i = 0; i < b.n; i++)
            b.g[i] = random_geom(i);
      }
      struct plan p;
      oracle(&b, &p);
      int victim = -1, how = EXACT;
      const uint64_t r = rnd() % 8;
      if (r < 3 && p.nneed > 0) {
         victim = rnd() % p.nneed;
         how = (rnd() & 1) ? SHORT_END : LATE_START;
      } else if (r == 3) {
         how = LONGER;
      }
      snprintf(label, sizeof(label), "random build %lu", iteration);
      run(&b, label, victim, how);
   }
}

/* ---- The size query for the most primitives ---- */
static VkDeviceSize size_of(uint64_t max_buffer, uint32_t count, int index_B, bool *none)
{
   g_what = "the size of the most primitives";
   struct geom s = triangles();
   s.count = count;
   s.index_B = index_B;
   VkAccelerationStructureGeometryKHR geometry;
   VkAccelerationStructureBuildRangeInfoKHR range;
   geometry_of(&s, &geometry, &range);
   VkAccelerationStructureBuildGeometryInfoKHR info = {0};
   info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
   info.geometryCount = 1;
   info.pGeometries = &geometry;
   g_sizes = (struct mtl_as_sizes){4096, 4096, 4096};
   g_pdev.info.max_buffer_size = max_buffer;
   VkAccelerationStructureBuildSizesInfoKHR size = {0};
   g_lookups = 0;
   kk_GetAccelerationStructureBuildSizesKHR(&g_dev, 0, &info, &s.count, &size);
   if (g_lookups != 0)
      fail("a size query looked a range up");
   *none = size.buildScratchSize == 0 && size.updateScratchSize == 0 && size.accelerationStructureSize == 0;
   return size.buildScratchSize;
}

static void size_rows(void)
{
   bool none;
   const uint64_t metal = 4096;
   const uint64_t big = (uint64_t)1 << 50;
   const uint64_t base = size_of(big, 0, 4, &none);
   if (none || base != metal)
      fail("a geometry with no triangle has more than Metal's scratch");
   /* The copy of the indices of the most triangles takes nothing of the scratch: it is the driver's own storage,
    * which the size query leaves out, so that the scratch an application gives is Metal's alone. */
   if (size_of(big, 1u << 29, 4, &none) != base)
      fail("the scratch of the most triangles of 32-bit indices is more than Metal's");
   if (size_of(big, 1u << 29, 2, &none) != base)
      fail("the scratch of the most triangles of 16-bit indices is more than Metal's");
   if (size_of(big, 1u << 29, 0, &none) != base)
      fail("triangles without an index have a scratch other than Metal's");
   /* A copy that no buffer of the device holds is a build the device does not make. */
   const uint64_t copies = (uint64_t)6 * 1024 * 1024 * 1024;
   size_of(copies, 1u << 29, 4, &none);
   if (none)
      fail("a copy that is as large as a buffer is refused");
   size_of(copies - 256, 1u << 29, 4, &none);
   if (!none)
      fail("a copy larger than a buffer is reported with a size");
   size_of(big, (1u << 29) + 1, 4, &none);
   if (!none)
      fail("more primitives than a build takes have a size");
}

/* ---- The commands that build and copy ---- */
static void add_object(uint64_t base, uint64_t size)
{
   if (nmem >= MAX_OBJECTS)
      fail("too many memory objects");
   mem[nmem++] = (struct object){base, size};
}

#define AS_A 0x1000000000ull
#define AS_C (AS_A + 0x1000ull)
#define AS_B 0x1100000000ull
#define AS_D 0x1200000000ull
#define AS_E 0x1500000000ull

static struct kk_acceleration_structure make_as(uint64_t va, uint64_t size, bool top)
{
   struct kk_acceleration_structure as = {.mtl = &g_prog[0], .mtl_va = va, .mtl_size_B = size, .top_level = top};
   as.vk.size = size;
   return as;
}

/* A command buffer, and the memory of a build with no copy to make, and of three structures: A and the C
 * that overlaps it, B, and D, which is smaller than they are. E is in no memory. */
static void command_begin(const char *what, const struct build *plan_for, struct kk_cmd_buffer *cmd)
{
   g_what = what;
   struct plan p;
   oracle(plan_for, &p);
   if (p.refuse)
      fail("the build of a row of commands is not whole");
   place(&p, -1, LONGER);
   add_object(AS_A, 0x10000);
   add_object(AS_B, 0x10000);
   add_object(AS_D, 0x10000);
   *cmd = (struct kk_cmd_buffer){.dev = &g_dev};
   g_loose = true;
   g_sizes = (struct mtl_as_sizes){plan_for->as_size, plan_for->build_scratch, plan_for->refit_scratch};
   g_error_sets = 0;
   nencode = ndispatch = 0;
   g_barriers = g_copy_encodes = g_compact_encodes = g_retained = g_retained_storage = 0;
   g_stage_count = 0;
   g_stage_oom = false;
   g_pdev.info.max_buffer_size = (uint64_t)1 << 50;
}

static struct build flat(void)
{
   struct build b = blas();
   b.g[0].index_B = 0;
   return b;
}

static void command_check(const struct kk_cmd_buffer *cmd, int errors)
{
   if ((int)g_error_sets != errors)
      fail(errors ? "a command that is refused fails the command buffer once" : "a command that is whole failed");
   if ((cmd->vk.error != 0) != (errors > 0))
      fail("the command buffer has an error that does not go with the command");
}

static void build_command(const char *what, const struct build *plan_for, const struct build *builds, int n,
                          struct kk_acceleration_structure **dsts, struct kk_acceleration_structure **srcs,
                          int encodes, int errors, int barriers, int retained)
{
   struct kk_cmd_buffer cmd;
   command_begin(what, plan_for, &cmd);
   VkAccelerationStructureGeometryKHR geoms[4][3];
   VkAccelerationStructureBuildRangeInfoKHR ranges[4][3];
   const VkAccelerationStructureBuildRangeInfoKHR *range_ptrs[4];
   uint32_t counts[4][3];
   VkAccelerationStructureBuildGeometryInfoKHR infos[4];
   for (int i = 0; i < n; i++) {
      make_info(&builds[i], geoms[i], ranges[i], counts[i], &infos[i]);
      infos[i].dstAccelerationStructure = dsts[i];
      infos[i].srcAccelerationStructure = srcs[i];
      range_ptrs[i] = ranges[i];
   }
   kk_CmdBuildAccelerationStructuresKHR(&cmd, n, infos, range_ptrs);
   command_check(&cmd, errors);
   if (nencode != encodes)
      fail("the builds of a command are not the ones that are whole, up to the first that is not");
   if (barriers >= 0 && (int)g_barriers != barriers)
      fail("the builds of a command are not ordered one after the other");
   if (retained >= 0 && (int)g_retained != retained)
      fail("the command does not keep the structures it uses");
   if (g_stage_count != 0)
      fail("a build with nothing to copy made storage for itself");
   commands++;
}

static void copy_command(const char *what, int mode, struct kk_acceleration_structure *src,
                         struct kk_acceleration_structure *dst, int errors, int copies, int compacts)
{
   struct kk_cmd_buffer cmd;
   struct build ok = flat();
   command_begin(what, &ok, &cmd);
   const bool src_top = src != NULL ? src->top_level : false;
   const bool dst_top = dst != NULL ? dst->top_level : false;
   VkCopyAccelerationStructureInfoKHR info = {mode, src, dst};
   kk_CmdCopyAccelerationStructureKHR(&cmd, &info);
   command_check(&cmd, errors);
   if ((int)g_copy_encodes != copies || (int)g_compact_encodes != compacts)
      fail("a copy of structures is not encoded as it should be");
   if (dst != NULL && dst->top_level != (errors ? dst_top : src_top))
      fail("the level of a structure is not the one of what it was copied from, or changed by a copy that is refused");
   if (errors == 0 && g_barriers != 2)
      fail("a copy is not ordered against the commands around it");
   commands++;
}

static void command_rows(void)
{
#define FRESH()                                                                                              \
   struct kk_acceleration_structure A = make_as(AS_A, 8192, false), B = make_as(AS_B, 8192, false),       \
                                    C = make_as(AS_C, 8192, false), D = make_as(AS_D, 4096, false),       \
                                    E = make_as(AS_E, 8192, false)
   struct build ok = flat();
   struct build bad = ok;
   bad.scratch += 16;
   struct build up = ok;
   up.update = true;

   {
      FRESH();
      struct build bs[2] = {ok, ok};
      struct kk_acceleration_structure *d[2] = {&A, &B}, *s2[2] = {&A, &A};
      build_command("two builds that are whole", &ok, bs, 2, d, s2, 2, 0, 3, 2);
   }
   {
      FRESH();
      struct build bs[2] = {bad, ok};
      struct kk_acceleration_structure *d[2] = {&A, &B}, *s2[2] = {&A, &A};
      build_command("the first of two builds is refused", &ok, bs, 2, d, s2, 0, 1, -1, -1);
   }
   {
      FRESH();
      struct build bs[2] = {ok, bad};
      struct kk_acceleration_structure *d[2] = {&A, &B}, *s2[2] = {&A, &A};
      build_command("the second of two builds is refused", &ok, bs, 2, d, s2, 1, 1, -1, -1);
   }
   {
      FRESH();
      struct build bs[3] = {ok, ok, ok};
      struct kk_acceleration_structure *d[3] = {&A, &B, &D}, *s2[3] = {&A, &A, &A};
      build_command("three builds that are whole", &ok, bs, 3, d, s2, 3, 0, 4, 3);
   }
   {
      FRESH();
      struct build bs[1] = {up};
      struct kk_acceleration_structure *d[1] = {&A}, *s2[1] = {&A};
      build_command("an update in place", &up, bs, 1, d, s2, 1, 0, 2, 2);
   }
   {
      FRESH();
      struct build bs[1] = {up};
      struct kk_acceleration_structure *d[1] = {&B}, *s2[1] = {&A};
      build_command("an update into another structure", &up, bs, 1, d, s2, 1, 0, 2, 2);
   }
   {
      FRESH();
      A.top_level = true;
      struct build bs[1] = {up};
      struct kk_acceleration_structure *d[1] = {&B}, *s2[1] = {&A};
      build_command("an update from a structure of the other level", &up, bs, 1, d, s2, 0, 1, -1, -1);
   }
   {
      FRESH();
      struct build bs[1] = {up};
      struct kk_acceleration_structure *d[1] = {&C}, *s2[1] = {&A};
      build_command("an update into a structure that overlaps its source", &up, bs, 1, d, s2, 0, 1, -1, -1);
   }
   {
      FRESH();
      struct build bs[1] = {up};
      struct kk_acceleration_structure *d[1] = {&B}, *s2[1] = {NULL};
      build_command("an update from no structure", &up, bs, 1, d, s2, 0, 1, -1, -1);
   }
   {
      FRESH();
      struct build bs[1] = {ok};
      struct kk_acceleration_structure *d[1] = {NULL}, *s2[1] = {&A};
      build_command("a build into no structure", &ok, bs, 1, d, s2, 0, 1, -1, -1);
   }
   {
      FRESH();
      struct build bs[1] = {ok};
      struct kk_acceleration_structure *d[1] = {&E}, *s2[1] = {&A};
      build_command("a build into a structure no memory holds", &ok, bs, 1, d, s2, 0, 1, -1, -1);
   }
   {
      FRESH();
      struct kk_as_backing heap = {0};
      E.backing = &heap;
      struct build bs[1] = {ok};
      struct kk_acceleration_structure *d[1] = {&E}, *s2[1] = {&A};
      build_command("a build into a structure of the device's own heap", &ok, bs, 1, d, s2, 1, 0, 2, 1);
      if (g_retained_storage != 1)
         fail("the heap of a structure is not kept by the command");
   }

   {
      FRESH();
      copy_command("a clone into a structure that is too small", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR, &A, &D,
                   1, 0, 0);
   }
   {
      FRESH();
      A.top_level = true;
      copy_command("a clone", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR, &A, &B, 0, 1, 0);
   }
   {
      FRESH();
      copy_command("a clone into a larger structure", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR, &D, &A, 0, 1, 0);
   }
   {
      FRESH();
      A.top_level = true;
      copy_command("a clone into a structure that overlaps its source", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR,
                   &A, &C, 1, 0, 0);
   }
   {
      FRESH();
      copy_command("a clone into the structure itself", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR, &A, &A, 1, 0, 0);
   }
   {
      FRESH();
      A.top_level = true;
      copy_command("a compaction into a smaller structure", VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR, &A, &D, 0, 0,
                   1);
   }
   {
      FRESH();
      copy_command("a compaction into a structure that overlaps its source",
                   VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR, &A, &C, 1, 0, 0);
   }
   {
      FRESH();
      copy_command("a copy that serializes", VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR, &A, &B, 1, 0, 0);
   }
   {
      FRESH();
      copy_command("a copy from a structure no memory holds", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR, &E, &B, 1, 0,
                   0);
   }
   {
      FRESH();
      copy_command("a copy into no structure", VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR, &A, NULL, 1, 0, 0);
   }
   {
      struct kk_cmd_buffer cmd;
      struct build ok2 = flat();
      command_begin("a copy of no structures", &ok2, &cmd);
      kk_CmdCopyAccelerationStructureKHR(&cmd, NULL);
      command_check(&cmd, 1);
      commands++;
   }
#undef FRESH
}

/* ---- The log of a refused array of pointers ---- */
static void log_rows(void)
{
   g_what = "the log of an array of pointers";
   struct kk_rt_state rt = {0};
   struct kk_device dev = {&rt, NULL};
   g_logs = 0;
   for (int i = 0; i < 5; i++)
      kk_rt_note_pointer_array_refused(&dev);
   if (g_logs != 1)
      fail("the device does not say once");
   struct kk_rt_state rt2 = {0};
   struct kk_device dev2 = {&rt2, NULL};
   kk_rt_note_pointer_array_refused(&dev2);
   kk_rt_note_pointer_array_refused(&dev2);
   if (g_logs != 2)
      fail("a second device does not say");
   struct kk_device none = {NULL, NULL};
   kk_rt_note_pointer_array_refused(&none);
   if (g_logs != 2)
      fail("a device with no ray tracing state says");
}

int main(void)
{
   g_dev.rt = &g_rt;
   named_rows();
   edge_rows();
   random_builds(RANDOM_BUILDS);
   size_rows();
   command_rows();
   log_rows();
   if (accepted < 3000 || refused < 3000 || queries < 1000 || commands < 20) {
      fprintf(stderr, "the builds are too few: %lu accepted, %lu refused, %lu size queries, %lu commands\n", accepted,
              refused, queries, commands);
      return 1;
   }
   printf("OK %lu builds encoded, %lu refused, %lu size queries, %lu commands\n", accepted, refused, queries, commands);
   return 0;
}
"""


KERNEL_HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char uchar;
typedef unsigned int uint;
typedef uint64_t ulong;
#define device
#define kernel
typedef struct ClampArgs ClampArgs;
static uint min(uint a, uint b) { return a < b ? a : b; }

@KERNEL@

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void)
{
   rng ^= rng << 13;
   rng ^= rng >> 7;
   rng ^= rng << 17;
   return rng;
}

#define GUARD 32
int main(void)
{
   for (int round = 0; round < 6000; round++) {
      const uint count = rnd() % 40;
      const uint wide = rnd() & 1;
      const uint width = wide ? 4 : 2;
      const uint max_vertex = (rnd() % 4 == 0) ? (rnd() & 1 ? UINT32_MAX : 0) : rnd() % 70000;
      const uint misalign = rnd() % 5;
      size_t source_size = GUARD + misalign + count * width + GUARD;
      uchar *source = malloc(source_size), *source_copy = malloc(source_size);
      uchar *destination = malloc(GUARD + count * width + GUARD), *destination_copy;
      for (size_t i = 0; i < source_size; i++)
         source[i] = rnd();
      for (uint i = 0; i < count; i++) {
         uint64_t v = (rnd() % 3 == 0) ? (wide ? rnd() : rnd() & 0xFFFF) : rnd() % 100;
         uchar *at = source + GUARD + misalign + i * width;
         at[0] = v;
         at[1] = v >> 8;
         if (wide) {
            at[2] = v >> 16;
            at[3] = v >> 24;
         }
      }
      memcpy(source_copy, source, source_size);
      memset(destination, 0xA5, GUARD + count * width + GUARD);
      destination_copy = malloc(GUARD + count * width + GUARD);
      memcpy(destination_copy, destination, GUARD + count * width + GUARD);
      struct ClampArgs args = {
         (ulong)(uintptr_t)(source + GUARD + misalign), (ulong)(uintptr_t)(destination + GUARD), count, max_vertex, wide, 0};
      for (uint gid = 0; gid < count + 5; gid++)
         kk_rt_clamp_indices(&args, gid);
      if (memcmp(source, source_copy, source_size) != 0) {
         fprintf(stderr, "FAIL the pass wrote to its source\n");
         return 1;
      }
      for (size_t i = 0; i < GUARD; i++) {
         if (destination[i] != 0xA5 || destination[GUARD + count * width + i] != 0xA5) {
            fprintf(stderr, "FAIL the pass wrote outside the room of the copy (count %u)\n", count);
            return 1;
         }
      }
      for (uint i = 0; i < count; i++) {
         const uchar *at = source + GUARD + misalign + i * width;
         uint64_t v = at[0] | (at[1] << 8);
         if (wide)
            v |= ((uint64_t)at[2] << 16) | ((uint64_t)at[3] << 24);
         if (v > max_vertex)
            v = max_vertex;
         const uchar *out = destination + GUARD + i * width;
         uint64_t w = out[0] | (out[1] << 8);
         if (wide)
            w |= ((uint64_t)out[2] << 16) | ((uint64_t)out[3] << 24);
         if (w != v) {
            fprintf(stderr, "FAIL index %u of %u is %llu, and should be %llu (highest %u)\n", i, count, (unsigned long long)w,
                    (unsigned long long)v, max_vertex);
            return 1;
         }
      }
      free(source);
      free(source_copy);
      free(destination);
      free(destination_copy);
   }
   printf("OK\n");
   return 0;
}
"""


def compiler() -> str:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if cc is None:
        raise AssertionError("no C compiler on the path")
    return cc


def run_model(sources: Sources, builds: int = 60000) -> subprocess.CompletedProcess[str]:
    program = (
        HARNESS.replace("@ENUMS@", sources.enums)
        .replace("@BRIDGE@", sources.bridge_types)
        .replace("@FUNCTIONS@", sources.functions)
        .replace("@NOTE@", sources.note)
    )
    with tempfile.TemporaryDirectory(prefix="accel-build-") as directory:
        root = Path(directory)
        for name, text in sources.files.items():
            (root / name).write_text(text)
        (root / "model.c").write_text(program)
        binary = root / "model"
        subprocess.run(
            [
                compiler(),
                "-std=gnu11",
                "-O1",
                "-g",
                "-fsanitize=undefined",
                "-fno-sanitize-recover=undefined",
                "-Wall",
                # A break may leave a variable unused or a condition in need of parentheses.
                "-Wno-unused-variable",
                "-Wno-unused-function",
                "-Wno-unused-but-set-variable",
                "-Wno-self-assign",
                "-Wno-logical-op-parentheses",
                "-Wno-tautological-compare",
                "-Wno-sign-compare",
                "-Wno-unused-value",
                "-Wno-empty-body",
                "-Werror",
                f"-DRANDOM_BUILDS={builds}",
                f"-I{root}",
                str(root / "model.c"),
                "-o",
                str(binary),
            ],
            check=True,
        )
        try:
            return subprocess.run(
                [str(binary)], capture_output=True, text=True, check=False, timeout=120
            )
        except subprocess.TimeoutExpired as expired:
            return subprocess.CompletedProcess(expired.cmd, -9, "", "the model did not end")


def clamp_kernel(msl: str) -> str:
    """The clamp kernel of the Metal source as C: its structure and its function, with the attributes of Metal taken out."""
    start = msl.index("struct ClampArgs {")
    end = msl.index("struct CopyArgs {")
    return re.sub(r"\[\[[^\]]*\]\]", "", msl[start:end])


def run_kernel(msl: str) -> subprocess.CompletedProcess[str]:
    program = KERNEL_HARNESS.replace("@KERNEL@", clamp_kernel(msl))
    with tempfile.TemporaryDirectory(prefix="clamp-kernel-") as directory:
        path = Path(directory) / "kernel.c"
        binary = Path(directory) / "kernel"
        path.write_text(program)
        subprocess.run(
            [
                compiler(),
                "-std=gnu11",
                "-O1",
                "-g",
                "-fsanitize=undefined",
                "-fno-sanitize-recover=undefined",
                "-Wall",
                "-Wno-unused-function",
                "-Werror",
                str(path),
                "-o",
                str(binary),
            ],
            check=True,
        )
        try:
            return subprocess.run(
                [str(binary)], capture_output=True, text=True, check=False, timeout=60
            )
        except subprocess.TimeoutExpired as expired:
            return subprocess.CompletedProcess(expired.cmd, -9, "", "the kernel did not end")


def run_pure(sources: Sources) -> subprocess.CompletedProcess[str]:
    """The pure test of the header, which the series adds to Mesa, against the header as given."""
    test = file_image(BASE + "tests/test_as_ranges.c")
    with tempfile.TemporaryDirectory(prefix="accel-ranges-") as directory:
        root = Path(directory)
        headers = root / "kosmickrisp/vulkan"
        headers.mkdir(parents=True)
        for name, text in sources.files.items():
            (headers / name).write_text(text)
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
                "-Werror",
                f"-I{root}",
                f"-I{headers}",
                str(root / "test.c"),
                "-o",
                str(binary),
            ],
            check=True,
        )
        return subprocess.run(
            [str(binary)], capture_output=True, text=True, check=False, timeout=60
        )


def mutant(old: str, new: str, where: str = "functions") -> tuple[str, str, str]:
    return (where, old, new)


MUTANTS: dict[str, tuple[str, str, str]] = {
    # the ranges of a bottom-level build
    "the vertices are not looked up": mutant(
        "if (!kk_as_reads_memory(cmd, g->vertex_addr, vertices_B, error) ||", "if (false ||"
    ),
    "the transform is not looked up": mutant(
        "(t->transformData.deviceAddress != 0 &&\n        !kk_as_reads_memory(cmd, g->transform_addr, KK_AS_TRANSFORM_SIZE_B,\n                            error)))",
        "false)",
    ),
    "the transform is looked up for fewer bytes": mutant(
        "#define KK_AS_TRANSFORM_SIZE_B 48u", "#define KK_AS_TRANSFORM_SIZE_B 47u", "kk_as_ranges.h"
    ),
    "the indices are not looked up": mutant(
        "   if (!kk_as_reads_memory(cmd, index_source, indices_B, error))\n      return false;\n",
        "",
    ),
    "the boxes are not looked up": mutant(
        "         if (!kk_as_reads_memory(cmd, source, boxes_B, error))\n            return false;\n",
        "",
    ),
    "the highest vertex is not looked at": mutant(
        "kk_as_vertex_read_B(indexed, *count, t->maxVertex,",
        "kk_as_vertex_read_B(indexed, *count, 0,",
    ),
    "the vertex past the highest is read": mutant(
        "indexed ? (uint64_t)max_vertex + 1u : (uint64_t)count * 3u;",
        "indexed ? (uint64_t)max_vertex + 2u : (uint64_t)count * 3u;",
        "kk_as_ranges.h",
    ),
    "the vertices of an indexed build are those of its triangles": mutant(
        "indexed ? (uint64_t)max_vertex + 1u : (uint64_t)count * 3u;",
        "(uint64_t)count * 3u;",
        "kk_as_ranges.h",
    ),
    "the vertices of a build with no index are one a triangle": mutant(
        "indexed ? (uint64_t)max_vertex + 1u : (uint64_t)count * 3u;",
        "indexed ? (uint64_t)max_vertex + 1u : (uint64_t)count;",
        "kk_as_ranges.h",
    ),
    "the indices are two to a triangle": mutant(
        "return (uint64_t)count * 3u * index_B;",
        "return (uint64_t)count * 2u * index_B;",
        "kk_as_ranges.h",
    ),
    "the read of a record is a whole stride": mutant(
        "kk_checked_mul_u64(records - 1u, stride, &span)",
        "kk_checked_mul_u64(records, stride, &span)",
        "kk_as_ranges.h",
    ),
    "the boxes are of another size": mutant(
        "return kk_as_strided_bytes(count, stride, KK_AS_BOX_SIZE_B, out);",
        "return kk_as_strided_bytes(count, stride, KK_AS_BOX_SIZE_B + 8u, out);",
        "kk_as_ranges.h",
    ),
    "the address of the data wraps": mutant(
        "kk_checked_add_u64(base, offset, out) &&", "(*out = base + offset, true) &&"
    ),
    "the sum of the address wraps": mutant(
        "kk_checked_add_u64(*out, span, out);\n}", "(*out += span, true);\n}"
    ),
    "the boxes begin one byte late": mutant(
        "!kk_as_data_address(a->data.deviceAddress, range->primitiveOffset,\n                                 0, 0, &source)",
        "!kk_as_data_address(a->data.deviceAddress, range->primitiveOffset + 1,\n                                 0, 0, &source)",
    ),
    "no box is of a stride": mutant(
        "!kk_as_box_read_B(count, a->stride, &boxes_B)", "!kk_as_box_read_B(count, 0, &boxes_B)"
    ),
    # the copies of the indices
    "the indices are not clamped": mutant(".kind = KK_COPY_INDICES,", ".kind = KK_COPY_BOXES,"),
    "the indices are clamped to one vertex too far": mutant(
        ".max_vertex = t->maxVertex,", ".max_vertex = t->maxVertex + 1u,"
    ),
    "the indices are clamped to the wrong vertex": mutant(
        ".max_vertex = t->maxVertex,", ".max_vertex = range->firstVertex,"
    ),
    "the clamp reads indices of the wrong width": mutant(
        ".wide = pass->stride == 4u,", ".wide = pass->stride == 2u,"
    ),
    "the clamp is of the wrong count": mutant(".count = *count * 3u,", ".count = *count,"),
    "the clamp copies in place": mutant(
        ".source = index_source,\n      .destination = destination,",
        ".source = index_source,\n      .destination = index_source,",
    ),
    "the clamp is not made": mutant(
        "   *pass_made = true;\n   return true;\n}", "   *pass_made = false;\n   return true;\n}"
    ),
    "Metal reads the indices where they were": mutant(
        "   g->index_addr = destination;\n", "   g->index_addr = index_source;\n"
    ),
    "the copy of the indices is of too few bytes": mutant(
        "kk_as_copy_region_B(indices_B),\n                           copies_B)",
        "kk_as_copy_region_B(indices_B) / 2,\n                           copies_B)",
    ),
    "the copy of the boxes is of too few bytes": mutant(
        "uint64_t region_B = kk_as_copy_region_B((uint64_t)count * KK_AS_BOX_SIZE_B);",
        "uint64_t region_B = kk_as_copy_region_B((uint64_t)count * KK_AS_BOX_SIZE_B) / 2;",
    ),
    "the copies are not aligned": mutant(
        "return (bytes + KK_AS_COPY_ALIGNMENT - 1u) & ~(uint64_t)(KK_AS_COPY_ALIGNMENT - 1u);",
        "return bytes;",
        "kk_as_ranges.h",
    ),
    "no box is copied for none": mutant(
        "      if (count > 0) {\n         uint64_t source, boxes_B;",
        "      if (true) {\n         uint64_t source, boxes_B;",
    ),
    # the scratch
    "the scratch alignment is not looked at": mutant(
        "   if (!kk_as_scratch_aligned(scratch)) {", "   if (false) {"
    ),
    "the scratch is not looked up": mutant(
        "   return kk_cmd_range_is_memory(cmd, scratch, size_B);", "   return true;"
    ),
    "the copies are rounded up to a sixteenth": mutant(
        "return (copies_B + KK_AS_SCRATCH_ALIGNMENT - 1u) &\n          ~(uint64_t)(KK_AS_SCRATCH_ALIGNMENT - 1u);",
        "return (copies_B + 15u) & ~(uint64_t)15u;",
        "kk_as_ranges.h",
    ),
    "a scratch at 128 is aligned": mutant(
        "return (address & (KK_AS_SCRATCH_ALIGNMENT - 1u)) == 0u;",
        "return (address & 127u) == 0u;",
        "kk_as_ranges.h",
    ),
    # the counts
    "the count of primitives is not limited": mutant(
        "      if (count > KK_AS_MAX_PRIMITIVE_COUNT) {", "      if (false) {"
    ),
    "the primitives of all are not limited": mutant(
        "      if (total > KK_AS_MAX_PRIMITIVE_COUNT) {", "      if (false) {"
    ),
    "a build with no stride has triangles": mutant("   if (degenerate)\n      *count = 0;\n", ""),
    # the instances
    "the instances are not looked up": mutant(
        "kk_cmd_range_is_memory(\n             cmd, *source, kk_as_instance_read_B(range->primitiveCount, false));",
        "true;",
    ),
    "the instances are of pointers": mutant(
        "kk_cmd_range_is_memory(\n             cmd, *source, kk_as_instance_read_B(range->primitiveCount, false));",
        "kk_cmd_range_is_memory(\n             cmd, *source, kk_as_instance_read_B(range->primitiveCount, true));",
    ),
    "an instance is of 72 bytes": mutant(
        "return (uint64_t)count * (pointers ? KK_AS_INSTANCE_POINTER_SIZE_B\n                                      : KK_AS_INSTANCE_SIZE_B);",
        "return (uint64_t)count * (pointers ? KK_AS_INSTANCE_POINTER_SIZE_B\n                                      : 72u);",
        "kk_as_ranges.h",
    ),
    "instances at no address are not tolerated": mutant(
        "   return *source == 0 ||\n          kk_cmd_range_is_memory(",
        "   return kk_cmd_range_is_memory(",
    ),
    "an array of pointers is built": mutant(
        "   if (data->arrayOfPointers != VK_FALSE) {", "   if (false) {"
    ),
    "an array of pointers is refused without saying": mutant(
        "      kk_rt_note_pointer_array_refused(kk_cmd_buffer_device(cmd));\n", ""
    ),
    "the instances begin one byte late": mutant(
        "kk_as_data_address(data->data.deviceAddress, range->primitiveOffset, 0, 0,\n                           source)",
        "kk_as_data_address(data->data.deviceAddress, range->primitiveOffset + 1, 0, 0,\n                           source)",
    ),
    # the sizes
    "the size query counts 16-bit indices": mutant(
        "kk_as_index_copy_growth_B(*count, index_B),", "kk_as_index_copy_growth_B(*count, 2u),"
    ),
    "the size query leaves out the copy of the indices": mutant(
        "      if (indexed && *count > 0 &&\n          !kk_checked_add_u64(",
        "      if (false && *count > 0 &&\n          !kk_checked_add_u64(",
    ),
    "a copy that fills a buffer has no size": mutant(
        "return kk_as_copy_scratch_B(copies_B) <= max_buffer_B;",
        "return kk_as_copy_scratch_B(copies_B) < max_buffer_B;",
        "kk_as_ranges.h",
    ),
    "the size query looks at memory": mutant(
        "   *pass_made = false;\n   g->type = MTL_AS_GEOMETRY_TRIANGLES;",
        "   *pass_made = false;\n   kk_cmd_range_is_memory(cmd, 0x1000, 1);\n   g->type = MTL_AS_GEOMETRY_TRIANGLES;",
    ),
    # what Metal is told of the vertices
    "Metal is told of the whole of the vertices": mutant(
        "   g->vertex_len = vertices_B;\n   *pass = (struct kk_copy_pass){",
        "   g->vertex_len = UINT64_MAX;\n   *pass = (struct kk_copy_pass){",
    ),
    "Metal is told of the whole of the vertices of triangles with no index": mutant(
        "   if (!indexed) {\n      g->vertex_len = vertices_B;",
        "   if (!indexed) {\n      g->vertex_len = UINT64_MAX;",
    ),
    "Metal is told of a stride for each vertex past the end of the memory object": mutant(
        "            MIN2(strides_B, kk_memory_extent_room(&found, g->vertex_addr));",
        "            strides_B;",
    ),
    "Metal is told of no stride for the last vertex of triangles with no index": mutant(
        "          strides_B > vertices_B &&\n",
        "          strides_B > vertices_B + 0x1000000 &&\n",
    ),
    "Metal is told of the stride past the last vertex": mutant(
        "   g->vertex_len = vertices_B;\n   *pass = (struct kk_copy_pass){",
        "   g->vertex_len = vertices_B + t->vertexStride;\n   *pass = (struct kk_copy_pass){",
    ),
    # a geometry of no triangle
    "a geometry of no triangle keeps the addresses of the application": mutant(
        "   if (*count == 0) {\n      g->vertex_addr = KK_AS_FAKE_ADDRESS;\n      g->index_addr = 0;\n      g->transform_addr = 0;\n      return true;\n   }\n",
        "   if (*count == 0)\n      return true;\n",
    ),
    "a geometry of no triangle keeps its vertices": mutant(
        "      g->vertex_addr = KK_AS_FAKE_ADDRESS;\n      g->index_addr = 0;\n      g->transform_addr = 0;\n      return true;",
        "      g->index_addr = 0;\n      g->transform_addr = 0;\n      return true;",
    ),
    "a geometry of no triangle keeps its indices": mutant(
        "      g->vertex_addr = KK_AS_FAKE_ADDRESS;\n      g->index_addr = 0;\n      g->transform_addr = 0;\n      return true;",
        "      g->vertex_addr = KK_AS_FAKE_ADDRESS;\n      g->index_addr = index_source;\n      g->transform_addr = 0;\n      return true;",
    ),
    "a geometry of no triangle keeps its transform": mutant(
        "      g->vertex_addr = KK_AS_FAKE_ADDRESS;\n      g->index_addr = 0;\n      g->transform_addr = 0;\n      return true;",
        "      g->vertex_addr = KK_AS_FAKE_ADDRESS;\n      g->index_addr = 0;\n      return true;",
    ),
    # the level of a structure is the one of what was built into it
    "a build that is refused changes the level of its bottom-level structure": mutant(
        "   struct kk_device *dev = kk_cmd_buffer_device(cmd);\n\n   const uint32_t count = MAX2(info->geometryCount, 1u);",
        "   struct kk_device *dev = kk_cmd_buffer_device(cmd);\n   dst->top_level = false;\n\n   const uint32_t count = MAX2(info->geometryCount, 1u);",
    ),
    "a build that is refused changes the level of its top-level structure": mutant(
        "   const uint32_t instances = info->geometryCount > 0 ? ranges[0].primitiveCount : 0;\n   if (!kk_as_top_counts_valid(",
        "   dst->top_level = true;\n   const uint32_t instances = info->geometryCount > 0 ? ranges[0].primitiveCount : 0;\n   if (!kk_as_top_counts_valid(",
    ),
    "a bottom-level build leaves the structure as it was": mutant(
        "   dst->top_level = false;\n   built = true;", "   built = true;"
    ),
    "a top-level build leaves the structure as it was": mutant(
        "   dst->top_level = true;\n   return true;\n}", "   return true;\n}"
    ),
    # the scratch
    "the scratch of a bottom-level build is looked up for no byte": mutant(
        "   if (!kk_as_scratch_in_memory(cmd, scratch, metal_B))\n      goto out;",
        "   if (!kk_as_scratch_in_memory(cmd, scratch, 0))\n      goto out;",
    ),
    "the scratch of a top-level build is looked up for no byte": mutant(
        "   if (!kk_as_scratch_in_memory(cmd, scratch, metal_B))\n      return false;",
        "   if (!kk_as_scratch_in_memory(cmd, scratch, 0))\n      return false;",
    ),
    "the scratch holds the copies as well": mutant(
        "   if (!kk_as_scratch_in_memory(cmd, scratch, metal_B))\n      goto out;",
        "   if (!kk_as_scratch_in_memory(cmd, scratch, metal_B + kk_as_copy_scratch_B(copies_B)))\n      goto out;",
    ),
    "the scratch holds the converted instances as well": mutant(
        "   if (!kk_as_scratch_in_memory(cmd, scratch, metal_B))\n      return false;",
        "   if (!kk_as_scratch_in_memory(cmd, scratch, metal_B + convert_B))\n      return false;",
    ),
    "the scratch of Metal is not at least one alignment": mutant(
        "   return align64(MAX2(metal_B, KK_AS_SCRATCH_ALIGNMENT),\n                  KK_AS_SCRATCH_ALIGNMENT);",
        "   return align64(metal_B, KK_AS_SCRATCH_ALIGNMENT);",
    ),
    "the scratch of Metal is not rounded up": mutant(
        "   return align64(MAX2(metal_B, KK_AS_SCRATCH_ALIGNMENT),\n                  KK_AS_SCRATCH_ALIGNMENT);",
        "   return MAX2(metal_B, KK_AS_SCRATCH_ALIGNMENT);",
    ),
    "the structure is not looked at for its size": mutant(
        "   if (sizes.as_size_B > dst->mtl_size_B) {\n      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_UNKNOWN);\n      goto out;",
        "   if (false) {\n      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_UNKNOWN);\n      goto out;",
    ),
    "the structure of instances is not looked at for its size": mutant(
        "   if (sizes.as_size_B > dst->mtl_size_B) {\n      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_UNKNOWN);\n      return false;",
        "   if (false) {\n      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_UNKNOWN);\n      return false;",
    ),
    # the staging of what a build copies or converts
    "the copies are made in the scratch of the application": mutant(
        "   if (!kk_as_stage(cmd, kk_as_copy_scratch_B(copies_B), &staged))\n      goto out;\n",
        "   staged = scratch;\n",
    ),
    "the instances are converted in the scratch of the application": mutant(
        "   if (!kk_as_stage(cmd, instances > 0 ? convert_B : 0, &staged))\n      return false;\n",
        "   staged = scratch;\n",
    ),
    "the instances are converted to nowhere": mutant(
        "   if (!kk_as_stage(cmd, instances > 0 ? convert_B : 0, &staged))\n      return false;\n",
        "   staged = 0;\n",
    ),
    "a build with no instance names no address": mutant(
        "      staged != 0 ? staged : scratch,", "      staged,"
    ),
    "the conversion writes to the scratch": mutant(
        "         .destination = staged,\n         .control",
        "         .destination = scratch,\n         .control",
    ),
    "the staging of the copies is of half the bytes": mutant(
        "kk_as_stage(cmd, kk_as_copy_scratch_B(copies_B), &staged)",
        "kk_as_stage(cmd, kk_as_copy_scratch_B(copies_B) / 2, &staged)",
    ),
    "the staging is not private": mutant(
        "      KK_BO_STORAGE_PRIVATE, &bo);", "      KK_BO_STORAGE_SHARED, &bo);"
    ),
    "the staging is not aligned as a scratch is": mutant(
        "      dev, &cmd->vk.base, size_B, KK_AS_SCRATCH_ALIGNMENT,",
        "      dev, &cmd->vk.base, size_B, 16,",
    ),
    "the command buffer does not hold the staging": mutant(
        "   util_dynarray_append(&cmd->large_bos, bo);\n", ""
    ),
    "a staging that cannot be made is gone on with": mutant(
        "   if (result != VK_SUCCESS) {\n      vk_command_buffer_set_error(&cmd->vk, result);\n      return false;\n   }\n   util_dynarray_append",
        "   if (result != VK_SUCCESS && false) {\n      vk_command_buffer_set_error(&cmd->vk, result);\n      return false;\n   }\n   util_dynarray_append",
    ),
    "a staging no buffer holds is asked of the pool": mutant(
        "   if (!kk_as_copies_fit(size_B, kk_as_physical(dev)->info.max_buffer_size)) {",
        "   if (false) {",
    ),
    "the staging of a hundred triangles is held to 300 bytes less": mutant(
        "   if (!kk_as_copies_fit(size_B, kk_as_physical(dev)->info.max_buffer_size)) {",
        "   if (!kk_as_copies_fit(size_B - 300, kk_as_physical(dev)->info.max_buffer_size)) {",
    ),
    "the offsets of the copies are not moved to the staging": mutant(
        "      else if (g->index_len != UINT64_MAX)\n         g->index_addr += base;",
        "      else if (g->index_len != UINT64_MAX)\n         g->index_addr += 0;",
    ),
    "the boxes are not moved to the staging": mutant(
        "g->box_addr = g->box_len == UINT64_MAX ? fallback : base + g->box_addr;",
        "g->box_addr = g->box_len == UINT64_MAX ? fallback : g->box_addr;",
    ),
    "the geometry of no box is moved to the staging": mutant(
        "g->box_addr = g->box_len == UINT64_MAX ? fallback : base + g->box_addr;",
        "g->box_addr = base + g->box_addr;",
    ),
    "the passes are not moved to the staging": mutant(
        "      passes[i].destination += base;\n", "      passes[i].destination += 0;\n"
    ),
    "the copies are of the scratch alignment": mutant(
        "return (copies_B + KK_AS_SCRATCH_ALIGNMENT - 1u) &\n          ~(uint64_t)(KK_AS_SCRATCH_ALIGNMENT - 1u);",
        "return copies_B;",
        "kk_as_ranges.h",
    ),
    "the staging of instances is not rounded up": mutant(
        "   return align64(instances * KK_MTL_INSTANCE_SIZE_B, KK_AS_SCRATCH_ALIGNMENT);",
        "   return instances * KK_MTL_INSTANCE_SIZE_B;",
    ),
    # the instances
    "the conversion is made before the instances are looked up": mutant(
        "   if (instances > 0 && !kk_as_top_level_reads(cmd, data, &ranges[0], &source))\n      return false;\n",
        "   if (instances > 0)\n      kk_as_top_level_reads(cmd, data, &ranges[0], &source);\n",
    ),
    # the sizes
    "the size query counts the copies in the scratch": mutant(
        "   pSizeInfo->buildScratchSize = kk_as_metal_scratch_B(sizes.build_scratch_B);",
        "   pSizeInfo->buildScratchSize = kk_as_metal_scratch_B(sizes.build_scratch_B) + 256u;",
    ),
    "the size query counts the copies in the update scratch": mutant(
        "   pSizeInfo->updateScratchSize = kk_as_metal_scratch_B(sizes.refit_scratch_B);",
        "   pSizeInfo->updateScratchSize = kk_as_metal_scratch_B(sizes.refit_scratch_B) + 256u;",
    ),
    "a copy that no buffer holds has a size": mutant(
        "if (!kk_as_copies_fit(copies_B, pdev->info.max_buffer_size))\n               error = VK_ERROR_UNKNOWN;",
        "if (false)\n               error = VK_ERROR_UNKNOWN;",
    ),
    # the commands
    "a command does not stop at the first build that is refused": mutant(
        "      if (!built)\n         return;\n", ""
    ),
    "the builds of a command are not ordered": mutant(
        "      kk_as_barrier(encoder);\n\n      const bool built =", "      const bool built ="
    ),
    "the structures of a build are not placed": mutant(
        "      if (!kk_as_cmd_place(cmd, dst) ||\n          (info->mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR &&\n           !kk_as_cmd_place(cmd, src)))\n         return;",
        "      if (false)\n         return;",
    ),
    "the source of an update is not placed": mutant(
        "          (info->mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR &&\n           !kk_as_cmd_place(cmd, src)))",
        "          (false && !kk_as_cmd_place(cmd, src)))",
    ),
    "an update takes a structure of the other level": mutant(
        "          (src->top_level != kk_as_is_top_level(info) ||", "          (false ||"
    ),
    "an update takes a structure that overlaps its source": mutant(
        "           kk_as_ranges_overlap(src->mtl_va, src->mtl_size_B, dst->mtl_va,\n                                dst->mtl_size_B))) {",
        "           false)) {",
    ),
    "an update in place is refused": mutant("          src != dst &&\n", "          true &&\n"),
    "the updates between structures are not looked at": mutant(
        "          src != dst &&\n", "          false &&\n"
    ),
    "a copy takes a mode that is none of the two": mutant(
        "   if (!compact && pInfo->mode != VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR) {",
        "   if (false) {",
    ),
    "a clone is made into a structure that is too small": mutant(
        "   if ((!compact && dst->mtl_size_B < src->mtl_size_B) ||",
        "   if ((false && dst->mtl_size_B < src->mtl_size_B) ||",
    ),
    "a compaction is held to the size of the source": mutant(
        "   if ((!compact && dst->mtl_size_B < src->mtl_size_B) ||",
        "   if ((dst->mtl_size_B < src->mtl_size_B) ||",
    ),
    "a copy is made between structures that overlap": mutant(
        "dst->mtl_size_B < src->mtl_size_B) ||\n       kk_as_ranges_overlap(src->mtl_va, src->mtl_size_B, dst->mtl_va,\n                            dst->mtl_size_B)) {",
        "dst->mtl_size_B < src->mtl_size_B) ||\n       false) {",
    ),
    "a copy gives the structure the level of its source before it is refused": mutant(
        "   if ((!compact && dst->mtl_size_B < src->mtl_size_B) ||",
        "   dst->top_level = src->top_level;\n   if ((!compact && dst->mtl_size_B < src->mtl_size_B) ||",
    ),
    "a copy leaves the level of the structure": mutant(
        "   dst->top_level = src->top_level;\n\n   kk_as_barrier", "   kk_as_barrier"
    ),
    "a copy is not ordered": mutant(
        "   dst->top_level = src->top_level;\n\n   kk_as_barrier(encoder);\n   if (compact)",
        "   dst->top_level = src->top_level;\n\n   if (compact)",
    ),
    "a compaction is a clone": mutant(
        "      mtl_encode_as_copy_and_compact(encoder, src->mtl, dst->mtl);",
        "      mtl_encode_as_copy(encoder, src->mtl, dst->mtl);",
    ),
    "a structure in the memory of the application is not looked up": mutant(
        "   if (as->backing == NULL && !kk_cmd_range_is_memory(cmd, as->mtl_va, as->mtl_size_B))",
        "   if (false)",
    ),
    "a structure in a heap of the device is looked up in the memory of the application": mutant(
        "   if (as->backing == NULL && !kk_cmd_range_is_memory(cmd, as->mtl_va, as->mtl_size_B))",
        "   if (!kk_cmd_range_is_memory(cmd, as->mtl_va, as->mtl_size_B))",
    ),
    "a structure of the command is not kept": mutant(
        "   kk_cmd_retain_acceleration_structure(cmd, as->mtl);\n", ""
    ),
    "the heap of a structure is not kept": mutant(
        "   if (as->backing != NULL)\n      kk_cmd_retain_as_storage(cmd, as->backing);\n", ""
    ),
    "a command of no structure is placed": mutant(
        "   if (as == NULL) {\n      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_UNKNOWN);\n      return false;\n   }\n",
        "",
    ),
    # the log
    "the device says every time": mutant(
        "p_atomic_xchg(&rt->pointer_array_said, 1u) != 0u",
        "p_atomic_xchg(&rt->pointer_array_said, 0u) != 0u",
        "note",
    ),
    "the device never says": mutant(
        "rt == NULL || p_atomic_xchg(&rt->pointer_array_said, 1u) != 0u", "true", "note"
    ),
    "the device says with no state": mutant("rt == NULL || p_atomic_xchg", "p_atomic_xchg", "note"),
}

# What the pure test of the header must notice: the sums and products that wrap, which the driver's own
# numbers are too small to reach, and the edges of every length.
PURE_MUTANTS: dict[str, tuple[str, str, str]] = {
    "the read of records wraps": mutant(
        "kk_checked_mul_u64(records - 1u, stride, &span) &&\n          kk_checked_add_u64(span, record_B, out);",
        "(span = (records - 1u) * stride, true) &&\n          kk_checked_add_u64(span, record_B, out);",
        "kk_as_ranges.h",
    ),
    "the end of a read wraps": mutant(
        "kk_checked_add_u64(span, record_B, out);\n}",
        "(*out = span + record_B, true);\n}",
        "kk_as_ranges.h",
    ),
    "a read of one record takes a stride": mutant(
        "kk_checked_mul_u64(records - 1u, stride, &span)",
        "kk_checked_mul_u64(records, stride, &span)",
        "kk_as_ranges.h",
    ),
    "a read of none takes a record": mutant(
        "   if (records == 0u) {\n      *out = 0u;\n      return true;\n   }\n",
        "",
        "kk_as_ranges.h",
    ),
    "an index is not clamped": mutant(
        "return index < max_vertex ? index : max_vertex;", "return index;", "kk_as_ranges.h"
    ),
    "an index is clamped one too far": mutant(
        "return index < max_vertex ? index : max_vertex;",
        "return index <= max_vertex ? index : max_vertex + 1u;",
        "kk_as_ranges.h",
    ),
    "the copies of the indices of the most triangles are of 16 bits": mutant(
        "return kk_as_copy_region_B(kk_as_index_read_B(count, index_B));",
        "return kk_as_copy_region_B(kk_as_index_read_B(count, 2u));",
        "kk_as_ranges.h",
    ),
    "a count of 32 bits wraps in the indices": mutant(
        "return (uint64_t)count * 3u * index_B;",
        "return (uint64_t)(count * 3u) * index_B;",
        "kk_as_ranges.h",
    ),
    "an overlap that runs past the address space is none": mutant(
        "       !kk_checked_add_u64(b, b_size_B, &b_end))\n      return true;",
        "       !kk_checked_add_u64(b, b_size_B, &b_end))\n      return false;",
        "kk_as_ranges.h",
    ),
    "structures that touch overlap": mutant(
        "return a < b_end && b < a_end;", "return a <= b_end && b <= a_end;", "kk_as_ranges.h"
    ),
    "structures one inside the other do not overlap": mutant(
        "return a < b_end && b < a_end;", "return a < b_end && b_end < a_end;", "kk_as_ranges.h"
    ),
    "copies that fill a buffer do not fit": mutant(
        "return kk_as_copy_scratch_B(copies_B) <= max_buffer_B;",
        "return kk_as_copy_scratch_B(copies_B) < max_buffer_B;",
        "kk_as_ranges.h",
    ),
    "the fit of copies is looked at before they are rounded": mutant(
        "return kk_as_copy_scratch_B(copies_B) <= max_buffer_B;",
        "return copies_B <= max_buffer_B;",
        "kk_as_ranges.h",
    ),
    "the copies are rounded up to a sixteenth in the header": mutant(
        "return (copies_B + KK_AS_SCRATCH_ALIGNMENT - 1u) &\n          ~(uint64_t)(KK_AS_SCRATCH_ALIGNMENT - 1u);",
        "return (copies_B + 15u) & ~(uint64_t)15u;",
        "kk_as_ranges.h",
    ),
    "a stride of zero is a scratch": mutant(
        "return (address & (KK_AS_SCRATCH_ALIGNMENT - 1u)) == 0u;",
        "return (address & (KK_AS_SCRATCH_ALIGNMENT - 1u)) <= 1u;",
        "kk_as_ranges.h",
    ),
}

# The pass that clamps the indices of a geometry, which the Metal compiler runs on the GPU.
KERNEL_MUTANTS: dict[str, tuple[str, str]] = {
    "the indices are not clamped": ("   v = min(v, args->max_vertex);\n", ""),
    "the indices are clamped to one past": (
        "   v = min(v, args->max_vertex);\n",
        "   v = min(v, args->max_vertex + 1u);\n",
    ),
    "the threads past the count work": (
        "   if (gid >= args->count)\n      return;\n   uint wide",
        "   uint wide",
    ),
    "the width is of 16 bits for none": (
        "uint wide = args->wide != 0u ? 4u : 2u;",
        "uint wide = args->wide != 0u ? 2u : 4u;",
    ),
    "the high bytes are not read": (
        "   if (wide == 4u)\n      v |= ((uint)s[2] << 16) | ((uint)s[3] << 24);\n",
        "",
    ),
    "the high bytes are not written": (
        "   if (wide == 4u) {\n      d[2] = (uchar)(v >> 16);\n      d[3] = (uchar)(v >> 24);\n   }\n",
        "",
    ),
    "the copy goes to the wrong index": (
        "(args->destination + (ulong)gid * (ulong)wide)",
        "(args->destination + (ulong)gid * 4ul)",
    ),
    "the source is read at the wrong index": (
        "(args->source + (ulong)gid * (ulong)wide)",
        "(args->source + (ulong)gid * 4ul)",
    ),
}


class AccelBuildTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.sources = Sources()

    def test_a_build_that_holds_what_it_says_is_encoded_and_no_other(self) -> None:
        result = run_model(self.sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_the_series_has_no_array_of_pointers_in_the_convert_kernel(self) -> None:
        msl = self.sources.msl
        start = msl.index("kernel void kk_rt_convert_instances")
        kernel = msl[start : msl.index("struct FixupArgs")]
        self.assertNotIn("pointers", kernel)
        self.assertIn("if (source != 0ul)", kernel)

    def test_the_clamp_kernel_leaves_no_index_above_the_highest_vertex(self) -> None:
        result = run_kernel(self.sources.msl)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_every_break_of_the_kernel_is_noticed(self) -> None:
        for name, (old, _new) in KERNEL_MUTANTS.items():
            with self.subTest(mutant=name):
                self.assertEqual(self.sources.msl.count(old), 1, "the mutant does not apply once")

        def run(item):
            name, (old, new) = item
            return name, run_kernel(self.sources.msl.replace(old, new, 1))

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, KERNEL_MUTANTS.items()):
                with self.subTest(mutant=name):
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_the_pure_test_of_the_header_is_whole(self) -> None:
        result = run_pure(self.sources)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_every_break_of_the_header_is_noticed_by_its_test(self) -> None:
        for name, (where, old, new) in PURE_MUTANTS.items():
            with self.subTest(mutant=name):
                result = run_pure(self.sources.mutate(where, old, new))
                self.assertNotEqual(result.returncode, 0, f"{name} was not detected")

    def test_every_break_is_noticed(self) -> None:
        mutated = {}
        for name, (where, old, new) in MUTANTS.items():
            with self.subTest(mutant=name):
                mutated[name] = self.sources.mutate(where, old, new)

        def run(item):
            name, sources = item
            return name, run_model(sources, builds=20000)

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for name, result in pool.map(run, mutated.items()):
                with self.subTest(mutant=name):
                    self.assertNotEqual(result.returncode, 0, f"{name} was not detected")


if __name__ == "__main__":
    unittest.main()
