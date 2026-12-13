#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the primitive restart unroll regression shaders using an offline glslc."""

__import__("sys").dont_write_bytecode = True

from spirv_header import Shader, generate  # noqa: E402


def main() -> None:
    shaders = [
        Shader("restart_unroll_vertex", "restart_unroll.vert"),
        Shader("restart_unroll_fragment", "restart_unroll.frag"),
        Shader("restart_unroll_copy_vertex", "restart_unroll_copy.vert"),
        Shader("restart_unroll_copy_fragment", "restart_unroll_copy.frag"),
        Shader("restart_unroll_store_fragment", "restart_unroll_store.frag"),
        Shader("restart_unroll_show_fragment", "restart_unroll_show.frag"),
    ]
    generate("generate_restart_unroll.py", __doc__, "restart_unroll_spirv.hpp", shaders)


if __name__ == "__main__":
    main()
