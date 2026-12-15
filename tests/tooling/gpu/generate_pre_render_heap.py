#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded pre-render heap SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_pre_render_heap.py",
        __doc__,
        "pre_render_heap_spirv.hpp",
        [
            Shader("pre_render_heap_upload_vertex", "pre_render_heap_upload.vert"),
            Shader("pre_render_heap_views_vertex", "pre_render_heap_views.vert"),
            Shader("pre_render_heap_store_vertex", "pre_render_heap_store.vert"),
            Shader("pre_render_heap_upload_fragment", "pre_render_heap_upload.frag"),
            Shader("pre_render_heap_sample_vertex", "pre_render_heap_sample.vert"),
            Shader("pre_render_heap_sample_fragment", "pre_render_heap_sample.frag"),
        ],
    )


if __name__ == "__main__":
    main()
