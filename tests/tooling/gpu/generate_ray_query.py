#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Regenerate the embedded ray query SPIR-V using an offline glslc."""

__import__("sys").dont_write_bytecode = True


def main() -> None:
    # Imported here, so that it leaves no bytecode beside the sources.
    from spirv_header import Shader, generate

    generate(
        "generate_ray_query.py",
        __doc__,
        "ray_query_spirv.hpp",
        # Ray queries need the Vulkan 1.2 environment (SPV_KHR_ray_query).
        [Shader("ray_query_compute", "ray_query.comp", target_env="vulkan1.2")],
        namespace="ray_query",
    )


if __name__ == "__main__":
    main()
