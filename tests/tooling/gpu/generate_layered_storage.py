#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded layered-storage SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_layered_storage.py",
        __doc__,
        "layered_storage_spirv.hpp",
        [
            Shader("layered_storage_vertex", "layered_storage.vert"),
            Shader("layered_storage_layer_vertex", "layered_storage.vert", ["-DSELECT_LAYER"]),
            Shader("layered_storage_fragment", "layered_storage.frag"),
        ],
    )


if __name__ == "__main__":
    main()
