#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the File API architecture audit on real configured graphs."""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import argparse
import itertools
import re
import subprocess
import tempfile
from pathlib import Path


ENGINE_KINDS = ("native", "gadget", "shared", "mixed")

# The dependency direction of AGENTS.md: the layers each layer may link besides
# itself. API and platform link nothing else.
LAYER_EDGES = {
    "api": (),
    "platform": (),
    "memory": ("platform",),
    "cpu": ("memory", "platform"),
    "device": ("memory", "platform"),
    "runtime": ("cpu", "memory", "device", "platform"),
    "emulator": ("api", "runtime", "device"),
    "app": ("api", "emulator", "device"),
}


def run(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )


def normalized(output: str) -> str:
    return re.sub(r"\s+", " ", output)


def layer_declaration(target: str, layer: str) -> str:
    """Declare target in layer, as a shared engine kind when it is a CPU one."""
    engine_kind = " shared" if layer == "cpu" else ""
    return f"uml_declare_architecture_target({target} {layer}{engine_kind})"


def configure(
    cmake: Path,
    module: Path,
    root: Path,
    body: list[str],
    languages: str = "NONE",
    platform: str | None = None,
    sources: dict[str, str] | None = None,
    cache: tuple[str, ...] = (),
) -> subprocess.CompletedProcess[str]:
    source_root = root / "source"
    build_root = root / "build"
    source_root.mkdir(parents=True)
    for name, text in (sources or {}).items():
        path = source_root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    query = build_root / ".cmake" / "api" / "v1" / "query"
    query.mkdir(parents=True)
    (query / "codemodel-v2").touch()
    (query / "cache-v2").touch()
    module_path = module.resolve().as_posix().replace('"', '\\"')
    (source_root / "CMakeLists.txt").write_text(
        "\n".join(
            [
                "cmake_minimum_required(VERSION 3.27)",
                f"project(uml_engine_kind_fixture LANGUAGES {languages})",
                f'include("{module_path}")',
                *body,
                "",
            ]
        ),
        encoding="utf-8",
    )
    command = [str(cmake), "-S", str(source_root), "-B", str(build_root)]
    if platform is not None:
        command.append(f"-DUML_APPLE_PLATFORM={platform}")
    command.extend(f"-D{entry}" for entry in cache)
    return run(command)


# The x86-64 JIT's pieces, each of which only a macOS tree and the iOS device
# runtime of the x86_64 slice may configure.
JIT_SOURCES = {
    "darwin/cpu/x86_64/jit/fex_engine.cpp": "int fixture_engine;\n",
    "darwin/runtime/x86_jit_runtime.cpp": "int fixture_seam;\n",
    "darwin/runtime/jit_user.cpp": (
        "// cpu/x86_64/jit/ in a comment is not an include\n"
        '#include "cpu/x86_64/jit/fex_engine.hpp"\n'
    ),
    "darwin/cpu/x86_64/jit/fex_engine.hpp": "#pragma once\n",
    "darwin/runtime/clean.cpp": (
        '// cpu/x86_64/jit/ named in a comment\nstatic const char *name = "cpu/x86_64/jit/";\n'
    ),
    "main.cpp": "int main() { return 0; }\n",
}
JIT_TARGET = "add_library(uml_x86_64_jit OBJECT darwin/cpu/x86_64/jit/fex_engine.cpp)"
JIT_SEAM = "add_library(seam OBJECT darwin/runtime/x86_jit_runtime.cpp)"
JIT_INCLUDE = (
    "add_library(includer OBJECT darwin/runtime/jit_user.cpp)\n"
    "target_include_directories(includer PRIVATE darwin)"
)
JIT_LINK = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libFEXCore.a)"
)
JIT_CLEAN = "add_library(ordinary OBJECT darwin/runtime/clean.cpp)"
# The runtime compiles with the definition 0 or 1; a bare one means 1.
JIT_DEFINE = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE DARWIN_UML_X86_64_JIT=1)"
)
JIT_DEFINE_BARE = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE DARWIN_UML_X86_64_JIT)"
)
JIT_DEFINE_OFF = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE DARWIN_UML_X86_64_JIT=0)"
)
JIT_ALL = [JIT_TARGET, JIT_SEAM, JIT_INCLUDE, JIT_LINK, JIT_CLEAN]
# The iOS device x86_64 tree's one final target that may carry the JIT, and
# the pieces that feed it; any other executable or shared library may not.
JIT_RUNTIME = (
    "add_library(KernariumRuntime SHARED main.cpp)\n"
    "target_link_libraries(KernariumRuntime PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libFEXCore.a)\n"
    "target_compile_definitions(KernariumRuntime PRIVATE "
    "DARWIN_UML_X86_64_JIT=1)"
)
JIT_FEEDERS = [JIT_TARGET, JIT_SEAM, JIT_INCLUDE, JIT_CLEAN]
JIT_OTHER_LIBRARY = (
    "add_library(OtherRuntime SHARED main.cpp)\n"
    "target_link_libraries(OtherRuntime PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libFEXCore.a)"
)
JIT_OTHER_LIBRARY_DEFINE = (
    "add_library(OtherRuntime SHARED main.cpp)\n"
    "target_compile_definitions(OtherRuntime PRIVATE "
    "DARWIN_UML_X86_64_JIT=1)"
)
JIT_OTHER_MODULE = (
    "add_library(OtherModule MODULE main.cpp)\n"
    "target_link_libraries(OtherModule PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libFEXCore.a)"
)
JIT_OTHER_PRODUCT_DEFINE = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE DARWIN_UML_X86_64_JIT=1)"
)
# A static framework is a final binary of its own, whatever feeds it; and
# what KernariumRuntime consumes, a second final target may not.
JIT_STATIC_FRAMEWORK = (
    "add_library(Fw STATIC main.cpp)\n"
    "set_target_properties(Fw PROPERTIES FRAMEWORK TRUE)\n"
    "target_compile_definitions(Fw PRIVATE DARWIN_UML_X86_64_JIT=1)"
)
JIT_STATIC_FRAMEWORK_CLEAN = (
    "add_library(Fw STATIC main.cpp)\nset_target_properties(Fw PROPERTIES FRAMEWORK TRUE)"
)
JIT_STATIC_LIBRARY = (
    "add_library(Plain STATIC main.cpp)\n"
    "target_compile_definitions(Plain PRIVATE DARWIN_UML_X86_64_JIT=1)"
)
# An object library with the JIT on, which KernariumRuntime takes the objects
# of.
JIT_SHARED_OBJECTS = (
    "add_library(sharedjit OBJECT main.cpp)\n"
    "target_compile_definitions(sharedjit PRIVATE DARWIN_UML_X86_64_JIT=1)"
)
JIT_RUNTIME_OF_SHARED = (
    "add_library(KernariumRuntime SHARED $<TARGET_OBJECTS:sharedjit>)\n"
    "set_target_properties(KernariumRuntime PROPERTIES LINKER_LANGUAGE CXX)\n"
    "target_link_libraries(KernariumRuntime PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libFEXCore.a)\n"
    "target_compile_definitions(KernariumRuntime PRIVATE "
    "DARWIN_UML_X86_64_JIT=1)"
)
JIT_SECOND_OF_SHARED = (
    "add_executable(second main.cpp)\ntarget_link_libraries(second PRIVATE sharedjit)"
)
JIT_SECOND_OF_OBJECTS = (
    "add_executable(second $<TARGET_OBJECTS:sharedjit>)\n"
    "set_target_properties(second PROPERTIES LINKER_LANGUAGE CXX)"
)
JIT_SECOND_OF_SEAM = "add_executable(second main.cpp)\ntarget_link_libraries(second PRIVATE seam)"
JIT_SECOND_THROUGH_ARCHIVE = (
    "add_library(mid STATIC main.cpp)\n"
    "target_link_libraries(mid PRIVATE sharedjit)\n"
    "add_executable(second main.cpp)\n"
    "target_link_libraries(second PRIVATE mid)"
)
JIT_SECOND_OF_CLEAN = (
    "add_executable(second main.cpp)\ntarget_link_libraries(second PRIVATE ordinary)"
)
JIT_FINAL_PREFIX = (
    "x86-64 JIT in a final target other than KernariumRuntime of the iOS device x86_64 tree:"
)
JIT_CACHE_ON = "UML_BUILD_X86_64_JIT:BOOL=ON"
JIT_CACHE_OFF = "UML_BUILD_X86_64_JIT:BOOL=OFF"
JIT_PREFIX = "x86-64 JIT outside macOS and the iOS device x86_64 runtime, in a UML_APPLE_PLATFORM="

# The x86-64 gadget engine is in a macOS tree and in the iOS runtime of the
# x86_64 kernel slice, and nowhere else.
X86_SOURCES = {
    "darwin/cpu/x86_64/decoder.cpp": "int fixture_decoder;\n",
    "darwin/cpu/x86_64/jit/fex_engine.cpp": "int fixture_engine;\n",
    "main.cpp": "int main() { return 0; }\n",
}
X86_TARGET = "add_library(uml_x86_64_gadgets OBJECT darwin/cpu/x86_64/decoder.cpp)"
X86_SOURCE = "add_library(engine OBJECT darwin/cpu/x86_64/decoder.cpp)"
X86_GUEST = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE DARWIN_UML_X86_64_GUEST=1)"
)
X86_USERSPACE = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE "
    "DARWIN_UML_X86_64_USERSPACE_ONLY)"
)
X86_OFF = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE "
    "DARWIN_UML_X86_64_GUEST=0 DARWIN_UML_X86_64_USERSPACE_ONLY=0)"
)
X86_SOFTFLOAT = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libsoftfloat_3e.a)"
)
X86_CEPHES = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_BINARY_DIR}/prefix/lib/libcephes_128bit.a)"
)
X86_INSTALL = "add_library(engine STATIC main.cpp)\ninstall(TARGETS engine ARCHIVE DESTINATION lib)"
X86_INSTALL_PREFIX = "x86-64 runtime tree of UML_APPLE_PLATFORM="
X86_SLICE = "UML_MAINLINE_KERNEL_SLICE:STRING=x86_64"
ARM64_SLICE = "UML_MAINLINE_KERNEL_SLICE:STRING=arm64"
X86_PREFIX = "x86-64 engine in a UML_APPLE_PLATFORM="

# The software GPU renderer is the iOS Simulator's. A software GPU prefix is
# the one that carries the Simulator's platform contract.
SOFTWARE_CONTRACT = "prefix/share/uml-dependencies/ios-simulator-gpu-software-arm64.tsv"
SOFTWARE_SOURCES = {
    "main.cpp": "int main() { return 0; }\n",
    "lib.cpp": "int fixture_library;\n",
    SOFTWARE_CONTRACT: "field\tvalue\n",
    "hardware/share/uml-dependencies/ios-gpu-vulkan-arm64.tsv": "field\tvalue\n",
}
SOFTWARE_PREFIX = "Simulator-only software GPU renderer in a UML_APPLE_PLATFORM="
SOFTWARE_DEFINE = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE UML_GPU_SOFTWARE_RENDERER=1)"
)
SOFTWARE_OFF = (
    "add_executable(product main.cpp)\n"
    "target_compile_definitions(product PRIVATE UML_GPU_SOFTWARE_RENDERER=0)"
)
SOFTWARE_LINK = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_SOURCE_DIR}/prefix/lib/libvirglrenderer.a)"
)
SOFTWARE_FRAMEWORK_LINK = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_SOURCE_DIR}/prefix/Frameworks/MesaGallium.framework/MesaGallium)"
)
HARDWARE_LINK = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_SOURCE_DIR}/hardware/lib/libvirglrenderer.a)"
)
# The one target that compiles the device as the Simulator does, and its test.
SOFTWARE_VARIANT = (
    "add_library(uml_gpu_protocol_device_software_test_variant STATIC "
    "lib.cpp)\n"
    "target_compile_definitions("
    "uml_gpu_protocol_device_software_test_variant "
    "PRIVATE UML_GPU_SOFTWARE_RENDERER=1)"
)
SOFTWARE_VARIANT_TEST = (
    "add_executable(uml_gpu_device_software_variant_tests main.cpp)\n"
    "target_link_libraries(uml_gpu_device_software_variant_tests PRIVATE "
    "uml_gpu_protocol_device_software_test_variant)"
)
SOFTWARE_VARIANT_PRODUCT = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "uml_gpu_protocol_device_software_test_variant)"
)
# lavapipe from a directory that carries no contract, and by name.
LAVAPIPE_PATH_LINK = (
    "add_executable(product main.cpp)\n"
    "target_link_libraries(product PRIVATE "
    "${CMAKE_SOURCE_DIR}/hardware/Frameworks/Lavapipe.framework/Lavapipe)"
)
LAVAPIPE_NAME_LINK = (
    'add_executable(product main.cpp)\ntarget_link_libraries(product PRIVATE "-framework Lavapipe")'
)
# The same name through the compiler driver, which expands the forwarded form
# to the two linker arguments.
LAVAPIPE_FORWARDED_LINK = (
    "add_executable(product main.cpp)\n"
    'target_link_libraries(product PRIVATE "-Wl,-framework,Lavapipe")'
)
# File API replies may put a driver option and each argument in separate
# fragments (target_link_options), or keep them in one (target_link_libraries).
LAVAPIPE_XLINKER_SPLIT = (
    "add_executable(product main.cpp)\n"
    "target_link_options(product PRIVATE "
    '"SHELL:-Xlinker -framework -Xlinker Lavapipe")'
)
LAVAPIPE_XLINKER_ONE = (
    "add_executable(product main.cpp)\n"
    'target_link_libraries(product PRIVATE "-Xlinker -framework -Xlinker Lavapipe")'
)
KOSMICKRISP_XLINKER_SPLIT = LAVAPIPE_XLINKER_SPLIT.replace("Lavapipe", "KosmicKrisp")
# The Simulator runtime, which reaches its Vulkan provider through the static
# renderer as the product does.
PROVIDER_PREFIX = "Simulator Vulkan provider in a UML_APPLE_PLATFORM="
PROVIDER_CACHE = (
    "UML_GPU_SOFTWARE_RENDERER:INTERNAL=TRUE",
    "UML_BUILD_KERNARIUM_RUNTIME:BOOL=ON",
)
PROVIDER_RENDERER = (
    "add_library(renderer STATIC lib.cpp)\n"
    "target_link_libraries(renderer PRIVATE "
    "${CMAKE_SOURCE_DIR}/prefix/lib/libvirglrenderer.a "
    "${CMAKE_SOURCE_DIR}/prefix/Frameworks/Lavapipe.framework/Lavapipe)"
)
PROVIDER_RUNTIME = "add_library(KernariumRuntime SHARED main.cpp)"
PROVIDER_RUNTIME_EDGE = "target_link_libraries(KernariumRuntime PRIVATE renderer)"
PROVIDER_KOSMICKRISP = (
    "target_link_libraries(KernariumRuntime PRIVATE "
    "${CMAKE_SOURCE_DIR}/hardware/Frameworks/KosmicKrisp.framework/"
    "KosmicKrisp)"
)
PROVIDER_KOSMICKRISP_NAME = (
    'target_link_libraries(KernariumRuntime PRIVATE "-framework KosmicKrisp")'
)
PROVIDER_KOSMICKRISP_FORWARDED = (
    'target_link_libraries(KernariumRuntime PRIVATE "-Wl,-framework,KosmicKrisp")'
)
PROVIDER_KOSMICKRISP_XLINKER = (
    "target_link_options(KernariumRuntime PRIVATE "
    '"SHELL:-Xlinker -weak_framework -Xlinker KosmicKrisp")'
)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cmake", type=Path, required=True)
    parser.add_argument("--audit", type=Path, required=True)
    parser.add_argument(
        "--shard",
        action="append",
        help="INDEX/COUNT: configure every COUNTth graph from INDEX; the COUNT shards run each once. "
        "With --list it may repeat",
    )
    parser.add_argument(
        "--list",
        action="store_true",
        help="print the graph indices each --shard selects, without running cmake",
    )
    options = parser.parse_args()
    module = options.audit.parent.parent / "cmake" / "UmlArchitecture.cmake"
    specs = options.shard or ["0/1"]
    if len(specs) > 1 and not options.list:
        parser.error("--shard repeats only with --list")
    shards = []
    for spec in specs:
        try:
            index, count = (int(part) for part in spec.split("/"))
        except ValueError:
            index = count = 0
        if not 0 <= index < count:
            parser.error("--shard takes INDEX/COUNT with 0 <= INDEX < COUNT")
        shards.append((spec, index, count))
    graphs_seen = itertools.count()

    def mine() -> bool:
        """Whether this process configures the next graph, in the one order every shard walks."""
        graph = next(graphs_seen)
        if options.list:
            for spec, index, count in shards:
                if graph % count == index:
                    print(f"{spec} graph:{graph}")
            return False
        _, index, count = shards[0]
        return graph % count == index

    failures: list[str] = []
    accepted = rejected = 0
    with tempfile.TemporaryDirectory(prefix="uml-engine-kind-") as directory:
        root = Path(directory)

        # A CPU target must declare its engine kind at configure time.
        if mine():
            unclassified = configure(
                options.cmake,
                module,
                root / "unclassified",
                [
                    "add_library(unclassified_cpu_target INTERFACE)",
                    "uml_declare_architecture_target(unclassified_cpu_target cpu)",
                ],
            )
            if unclassified.returncode == 0 or "requires an explicit engine kind" not in normalized(
                unclassified.stdout
            ):
                failures.append(
                    f"CPU target without an engine kind was accepted:\n{unclassified.stdout}"
                )

        # One configured graph per kind pair: an engine may link its own kind
        # or shared code, shared code links only shared code, and only the
        # mixed composition may link everything.
        for source_kind, destination_kind in itertools.product(ENGINE_KINDS, repeat=2):
            label = f"{source_kind} -> {destination_kind}"
            fixture = root / f"{source_kind}-{destination_kind}"
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [
                    "add_library(source_engine INTERFACE)",
                    "add_library(destination_engine INTERFACE)",
                    f"uml_declare_architecture_target(source_engine cpu {source_kind})",
                    f"uml_declare_architecture_target(destination_engine cpu {destination_kind})",
                    "target_link_libraries(source_engine INTERFACE destination_engine)",
                    "uml_write_architecture_manifest()",
                ],
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            allowed = (
                source_kind == "mixed"
                or destination_kind == "shared"
                or source_kind == destination_kind
            )
            if allowed:
                accepted += 1
                if audited.returncode != 0:
                    failures.append(f"rejected allowed {label}:\n{audited.stdout}")
            else:
                rejected += 1
                if audited.returncode == 0 or "Forbidden cross-engine" not in normalized(
                    audited.stdout
                ):
                    failures.append(f"accepted forbidden {label}:\n{audited.stdout}")

        # The ahead-of-time component's shape: a runtime and a framework of
        # shared kind, linked from the executor of each engine kind and from
        # the mixed composition, which is one graph the audit accepts; and the
        # same runtime linking an engine's own target, which it rejects.
        aot_shape = [
            "add_library(aot_framework INTERFACE)",
            "add_library(aot_runtime INTERFACE)",
            "add_library(native_executor INTERFACE)",
            "add_library(gadget_executor INTERFACE)",
            "add_library(composition INTERFACE)",
            "uml_declare_architecture_target(aot_framework cpu shared)",
            "uml_declare_architecture_target(aot_runtime cpu shared)",
            "uml_declare_architecture_target(native_executor cpu native)",
            "uml_declare_architecture_target(gadget_executor cpu gadget)",
            "uml_declare_architecture_target(composition cpu mixed)",
            "target_link_libraries(aot_runtime INTERFACE aot_framework)",
            "target_link_libraries(native_executor INTERFACE aot_runtime)",
            "target_link_libraries(gadget_executor INTERFACE aot_runtime)",
            "target_link_libraries(composition INTERFACE native_executor "
            "gadget_executor aot_runtime aot_framework)",
        ]
        for label, extra, message in (
            ("aot-shared-from-both-engines", [], None),
            (
                "aot-shared-links-an-engine",
                [
                    "add_library(gadget_helper INTERFACE)",
                    "uml_declare_architecture_target(gadget_helper cpu gadget)",
                    "target_link_libraries(aot_runtime INTERFACE gadget_helper)",
                ],
                "Forbidden cross-engine",
            ),
        ):
            fixture = root / label
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [*aot_shape, *extra, "uml_write_architecture_manifest()"],
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            if message is None:
                accepted += 1
                if audited.returncode != 0:
                    failures.append(f"rejected {label}:\n{audited.stdout}")
            else:
                rejected += 1
                if audited.returncode == 0 or message not in normalized(audited.stdout):
                    failures.append(f"accepted {label}:\n{audited.stdout}")

        # Every ordered pair of declared layers, in one configured graph each:
        # a layer may link itself and the layers LAYER_EDGES lists for it.
        for source_layer, destination_layer in itertools.product(LAYER_EDGES, repeat=2):
            label = f"{source_layer} -> {destination_layer}"
            fixture = root / f"layer-{source_layer}-{destination_layer}"
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [
                    "add_library(source_target INTERFACE)",
                    "add_library(destination_target INTERFACE)",
                    layer_declaration("source_target", source_layer),
                    layer_declaration("destination_target", destination_layer),
                    "target_link_libraries(source_target INTERFACE destination_target)",
                    "uml_write_architecture_manifest()",
                ],
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            if source_layer == destination_layer or destination_layer in LAYER_EDGES[source_layer]:
                accepted += 1
                if audited.returncode != 0:
                    failures.append(f"rejected allowed {label}:\n{audited.stdout}")
            else:
                rejected += 1
                if (
                    audited.returncode == 0
                    or "Forbidden declared link architecture edge: "
                    f"source_target ({source_layer}) -> "
                    f"destination_target ({destination_layer})"
                    not in normalized(audited.stdout)
                ):
                    failures.append(f"accepted forbidden {label}:\n{audited.stdout}")

        # A dependency the manifest does not declare has no layer, and no layer
        # may link it. The configure step cannot write such a row, so the
        # manifest is written by hand.
        if mine():
            fixture = root / "undeclared"
            configured = configure(
                options.cmake, module, fixture, ["uml_write_architecture_manifest()"]
            )
            if configured.returncode != 0:
                failures.append(f"could not configure undeclared:\n{configured.stdout}")
            else:
                (fixture / "build" / "uml-architecture-targets.tsv").write_text(
                    "# target\tlayer\ttarget_kind\tengine_kind\tdependencies\n"
                    "declared\tmemory\tinterface\t-\tlink@undeclared\n",
                    encoding="utf-8",
                )
                audited = run(
                    [
                        str(options.cmake),
                        f"-DBUILD_ROOT={fixture / 'build'}",
                        "-P",
                        str(options.audit),
                    ]
                )
                rejected += 1
                if audited.returncode == 0 or (
                    "Forbidden declared link architecture edge: "
                    "declared (memory) -> undeclared ()" not in normalized(audited.stdout)
                ):
                    failures.append(f"accepted undeclared:\n{audited.stdout}")

        # The same audit rejects a declared cycle, a link against the layer
        # direction, a declared target the codemodel lacks, and a dependency
        # whose name the manifest cannot carry.
        graphs = {
            "cycle": (
                [
                    "add_library(first INTERFACE)",
                    "add_library(second INTERFACE)",
                    "uml_declare_architecture_target(first platform)",
                    "uml_declare_architecture_target(second platform)",
                    "target_link_libraries(first INTERFACE second)",
                    "target_link_libraries(second INTERFACE first)",
                ],
                "Declared architecture target dependency cycle: first -> second -> first",
            ),
            "layer": (
                [
                    "add_library(memory_contract INTERFACE)",
                    "add_library(cpu_contract INTERFACE)",
                    "uml_declare_architecture_target(memory_contract memory)",
                    "uml_declare_architecture_target(cpu_contract cpu shared)",
                    "target_link_libraries(memory_contract INTERFACE cpu_contract)",
                ],
                "Forbidden declared link architecture edge: "
                "memory_contract (memory) -> cpu_contract (cpu)",
            ),
            "absent": (
                [
                    "add_library(imported_platform STATIC IMPORTED)",
                    "uml_declare_architecture_target(imported_platform platform)",
                ],
                "Declared architecture target is absent from the CMake File API: imported_platform",
            ),
            "malformed": (
                [
                    "add_library(Fixture::contract INTERFACE IMPORTED)",
                    "add_library(platform_user INTERFACE)",
                    "uml_declare_architecture_target(Fixture::contract platform)",
                    "uml_declare_architecture_target(platform_user platform)",
                    "target_link_libraries(platform_user INTERFACE Fixture::contract)",
                ],
                "Malformed architecture dependency for platform_user: link@Fixture::contract",
            ),
        }
        for label, (body, message) in graphs.items():
            fixture = root / label
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [*body, "uml_write_architecture_manifest()"],
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            rejected += 1
            if audited.returncode == 0 or message not in normalized(audited.stdout):
                failures.append(f"accepted {label}:\n{audited.stdout}")

        # The x86-64 JIT is in a macOS tree and in the iOS device runtime of
        # the x86_64 slice: every other tree rejects each of its pieces (the
        # arm64 Linux and Android runtimes of the device have the arm64
        # slice, the Simulator has either slice, an unnamed platform or slice
        # is held to the strictest rules), and the two products accept them
        # all at once.
        jit_graphs = {
            "jit-target-ios": (
                "ios",
                (),
                [JIT_TARGET],
                "ios configuration of the unset kernel slice: target uml_x86_64_jit",
            ),
            "jit-target-unset": (
                None,
                (),
                [JIT_TARGET],
                "unset configuration of the unset kernel slice: target uml_x86_64_jit",
            ),
            "jit-target-arm64-slice-ios": (
                "ios",
                (ARM64_SLICE,),
                [JIT_TARGET],
                "ios configuration of the arm64 kernel slice: target uml_x86_64_jit",
            ),
            "jit-target-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE,),
                [JIT_TARGET],
                "ios-simulator configuration of the x86_64 kernel slice: target uml_x86_64_jit",
            ),
            "jit-target-unset-x86-slice": (
                None,
                (X86_SLICE,),
                [JIT_TARGET],
                "unset configuration of the x86_64 kernel slice: target uml_x86_64_jit",
            ),
            "jit-source-simulator": (
                "ios-simulator",
                (),
                ["add_library(engine OBJECT darwin/cpu/x86_64/jit/fex_engine.cpp)"],
                "engine compiles darwin/cpu/x86_64/jit/fex_engine.cpp",
            ),
            "jit-source-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE,),
                ["add_library(engine OBJECT darwin/cpu/x86_64/jit/fex_engine.cpp)"],
                "engine compiles darwin/cpu/x86_64/jit/fex_engine.cpp",
            ),
            "jit-seam-ios": (
                "ios",
                (),
                [JIT_SEAM],
                "seam compiles darwin/runtime/x86_jit_runtime.cpp",
            ),
            "jit-seam-arm64-slice-ios": (
                "ios",
                (ARM64_SLICE,),
                [JIT_SEAM],
                "seam compiles darwin/runtime/x86_jit_runtime.cpp",
            ),
            "jit-seam-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE,),
                [JIT_SEAM],
                "seam compiles darwin/runtime/x86_jit_runtime.cpp",
            ),
            "jit-include-ios": (
                "ios",
                (),
                [JIT_INCLUDE],
                "includer compiles darwin/runtime/jit_user.cpp, which includes cpu/x86_64/jit/",
            ),
            "jit-include-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE,),
                [JIT_INCLUDE],
                "includer compiles darwin/runtime/jit_user.cpp, which includes cpu/x86_64/jit/",
            ),
            "jit-link-ios": (
                "ios",
                (),
                [JIT_LINK],
                "product links FEXCore",
            ),
            "jit-link-arm64-slice-ios": (
                "ios",
                (ARM64_SLICE,),
                [JIT_LINK],
                "product links FEXCore",
            ),
            "jit-link-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE,),
                [JIT_LINK],
                "product links FEXCore",
            ),
            "jit-define-ios": (
                "ios",
                (ARM64_SLICE,),
                [JIT_DEFINE],
                "product compiles with DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-define-bare-ios": (
                "ios",
                (ARM64_SLICE,),
                [JIT_DEFINE_BARE],
                "product compiles with DARWIN_UML_X86_64_JIT",
            ),
            "jit-define-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE,),
                [JIT_DEFINE],
                "product compiles with DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-define-unset": (
                None,
                (),
                [JIT_DEFINE],
                "unset configuration of the unset kernel slice: product "
                "compiles with DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-cache-ios": (
                "ios",
                (ARM64_SLICE, JIT_CACHE_ON),
                ["add_executable(product main.cpp)"],
                "cache UML_BUILD_X86_64_JIT is ON",
            ),
            "jit-cache-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE, JIT_CACHE_ON),
                ["add_executable(product main.cpp)"],
                "cache UML_BUILD_X86_64_JIT is ON",
            ),
            "jit-cache-unset": (
                None,
                (JIT_CACHE_ON,),
                ["add_executable(product main.cpp)"],
                "unset configuration of the unset kernel slice: cache UML_BUILD_X86_64_JIT is ON",
            ),
            "jit-clean-ios": ("ios", (), [JIT_CLEAN], None),
            "jit-off-ios": (
                "ios",
                (ARM64_SLICE, JIT_CACHE_OFF),
                [JIT_DEFINE_OFF, JIT_CLEAN],
                None,
            ),
            "jit-off-simulator-x86-slice": (
                "ios-simulator",
                (X86_SLICE, JIT_CACHE_OFF),
                [JIT_DEFINE_OFF, JIT_CLEAN],
                None,
            ),
            "jit-all-macos": (
                "macos",
                (JIT_CACHE_ON,),
                [*JIT_ALL, JIT_DEFINE.split("\n", 1)[1]],
                None,
            ),
            "jit-all-device-x86-slice": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME],
                None,
            ),
            # In that tree only KernariumRuntime is a final target that may
            # link FEXCore or compile with the JIT on, installed or not.
            "jit-device-x86-product-link": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [JIT_LINK],
                JIT_FINAL_PREFIX + " product links FEXCore",
            ),
            "jit-device-x86-product-define": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [JIT_OTHER_PRODUCT_DEFINE],
                JIT_FINAL_PREFIX + " product compiles with DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-device-x86-library-link": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_OTHER_LIBRARY],
                JIT_FINAL_PREFIX + " OtherRuntime links FEXCore",
            ),
            "jit-device-x86-library-define": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_OTHER_LIBRARY_DEFINE],
                JIT_FINAL_PREFIX + " OtherRuntime compiles with DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-device-x86-module-link": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_OTHER_MODULE],
                JIT_FINAL_PREFIX + " OtherModule links FEXCore",
            ),
            "jit-device-x86-installed-library": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [
                    *JIT_FEEDERS,
                    JIT_RUNTIME,
                    JIT_OTHER_LIBRARY + "\ninstall(TARGETS OtherRuntime LIBRARY DESTINATION lib)",
                ],
                JIT_FINAL_PREFIX + " OtherRuntime links FEXCore",
            ),
            "jit-device-x86-static-framework-define": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_STATIC_FRAMEWORK],
                JIT_FINAL_PREFIX + " Fw compiles with DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-device-x86-static-framework-clean": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_STATIC_FRAMEWORK_CLEAN],
                None,
            ),
            # A static library that is no framework feeds, so it is the
            # JIT's own.
            "jit-device-x86-static-feeder": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_STATIC_LIBRARY],
                None,
            ),
            # A JIT-enabled object library that KernariumRuntime and a second
            # final target both consume puts the JIT in the second.
            "jit-device-x86-shared-objects-linked": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [JIT_SHARED_OBJECTS, JIT_RUNTIME_OF_SHARED, JIT_SECOND_OF_SHARED],
                JIT_FINAL_PREFIX + " second consumes sharedjit, which compiles with "
                "DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-device-x86-shared-objects-taken": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [JIT_SHARED_OBJECTS, JIT_RUNTIME_OF_SHARED, JIT_SECOND_OF_OBJECTS],
                JIT_FINAL_PREFIX + " second consumes sharedjit, which compiles with "
                "DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-device-x86-shared-objects-through-archive": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [JIT_SHARED_OBJECTS, JIT_RUNTIME_OF_SHARED, JIT_SECOND_THROUGH_ARCHIVE],
                JIT_FINAL_PREFIX + " second consumes sharedjit, which compiles with "
                "DARWIN_UML_X86_64_JIT=1",
            ),
            "jit-device-x86-shared-seam": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [*JIT_FEEDERS, JIT_RUNTIME, JIT_SECOND_OF_SEAM],
                JIT_FINAL_PREFIX + " second consumes seam, which compiles "
                "darwin/runtime/x86_jit_runtime.cpp",
            ),
            "jit-device-x86-shared-with-runtime-alone": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [JIT_SHARED_OBJECTS, JIT_RUNTIME_OF_SHARED, JIT_CLEAN, JIT_SECOND_OF_CLEAN],
                None,
            ),
            "jit-device-x86-no-fexcore-library": (
                "ios",
                (X86_SLICE, JIT_CACHE_ON),
                [
                    *JIT_FEEDERS,
                    JIT_RUNTIME,
                    "add_library(Plain SHARED main.cpp)\nadd_executable(tool main.cpp)",
                ],
                None,
            ),
        }
        for label, (platform, cache, body, message) in jit_graphs.items():
            fixture = root / label
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [*body, "uml_write_architecture_manifest()"],
                languages="CXX",
                platform=platform,
                sources=JIT_SOURCES,
                cache=cache,
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            output = normalized(audited.stdout)
            if message is None:
                accepted += 1
                if audited.returncode != 0:
                    failures.append(f"rejected {label}:\n{audited.stdout}")
            else:
                rejected += 1
                if (
                    audited.returncode == 0
                    or (JIT_PREFIX not in output and not message.startswith(JIT_FINAL_PREFIX))
                    or message not in output
                ):
                    failures.append(f"accepted {label}:\n{audited.stdout}")

        # The software GPU renderer is the iOS Simulator's: any other
        # platform rejects selecting it in the cache, compiling with it and
        # linking a library of the prefix that carries it.
        software_graphs = {
            "software-define-ios": (
                "ios",
                [SOFTWARE_DEFINE],
                (),
                "product compiles with UML_GPU_SOFTWARE_RENDERER=1",
            ),
            "software-define-macos": (
                "macos",
                [SOFTWARE_DEFINE],
                (),
                "product compiles with UML_GPU_SOFTWARE_RENDERER=1",
            ),
            "software-define-unset": (
                None,
                [SOFTWARE_DEFINE],
                (),
                "unset configuration: product compiles with UML_GPU_SOFTWARE_RENDERER=1",
            ),
            "software-cache-ios": (
                "ios",
                ["add_executable(product main.cpp)"],
                ("UML_GPU_SOFTWARE_RENDERER:BOOL=ON",),
                "cache UML_GPU_SOFTWARE_RENDERER is ON",
            ),
            "software-cache-macos": (
                "macos",
                ["add_executable(product main.cpp)"],
                ("UML_GPU_SOFTWARE_RENDERER:INTERNAL=TRUE",),
                "cache UML_GPU_SOFTWARE_RENDERER is TRUE",
            ),
            "software-link-ios": (
                "ios",
                [SOFTWARE_LINK],
                (),
                ("product links ", "/prefix/lib/libvirglrenderer.a"),
            ),
            "software-link-macos": (
                "macos",
                [SOFTWARE_LINK],
                (),
                ("product links ", "/prefix/lib/libvirglrenderer.a"),
            ),
            "software-framework-ios": (
                "ios",
                [SOFTWARE_FRAMEWORK_LINK],
                (),
                ("product links ", "/prefix/Frameworks/MesaGallium.framework/MesaGallium"),
            ),
            "software-off-ios": ("ios", [SOFTWARE_OFF], (), None),
            "software-cache-off-ios": (
                "ios",
                ["add_executable(product main.cpp)"],
                ("UML_GPU_SOFTWARE_RENDERER:INTERNAL=FALSE",),
                None,
            ),
            "software-hardware-link-ios": (
                "ios",
                [HARDWARE_LINK],
                (),
                None,
            ),
            "software-all-simulator": (
                "ios-simulator",
                [
                    SOFTWARE_DEFINE,
                    SOFTWARE_LINK.split("\n", 1)[1],
                    SOFTWARE_FRAMEWORK_LINK.split("\n", 1)[1],
                ],
                ("UML_GPU_SOFTWARE_RENDERER:INTERNAL=TRUE",),
                None,
            ),
            # The one test variant may compile with it, for its own test.
            "software-variant-macos": (
                "macos",
                [SOFTWARE_VARIANT, SOFTWARE_VARIANT_TEST],
                (),
                None,
            ),
            "software-variant-second-macos": (
                "macos",
                [SOFTWARE_VARIANT, SOFTWARE_VARIANT_TEST, SOFTWARE_DEFINE],
                (),
                "product compiles with UML_GPU_SOFTWARE_RENDERER=1",
            ),
            "software-variant-product-macos": (
                "macos",
                [SOFTWARE_VARIANT, SOFTWARE_VARIANT_TEST, SOFTWARE_VARIANT_PRODUCT],
                (),
                "product depends on uml_gpu_protocol_device_software_test_variant",
            ),
            # lavapipe is refused by name, whatever directory holds it.
            "software-lavapipe-path-macos": (
                "macos",
                [LAVAPIPE_PATH_LINK],
                (),
                ("product links ", "/hardware/Frameworks/Lavapipe.framework/Lavapipe"),
            ),
            "software-lavapipe-path-ios": (
                "ios",
                [LAVAPIPE_PATH_LINK],
                (),
                ("product links ", "/hardware/Frameworks/Lavapipe.framework/Lavapipe"),
            ),
            "software-lavapipe-name-macos": (
                "macos",
                [LAVAPIPE_NAME_LINK],
                (),
                ("product links ", "-framework Lavapipe"),
            ),
            "software-lavapipe-forwarded-macos": (
                "macos",
                [LAVAPIPE_FORWARDED_LINK],
                (),
                ("product links ", "-Wl,-framework,Lavapipe"),
            ),
            "software-lavapipe-xlinker-split-macos": (
                "macos",
                [LAVAPIPE_XLINKER_SPLIT],
                (),
                ("product links ", "-Xlinker -framework -Xlinker Lavapipe"),
            ),
            "software-lavapipe-xlinker-one-ios": (
                "ios",
                [LAVAPIPE_XLINKER_ONE],
                (),
                ("product links ", "-Xlinker -framework -Xlinker Lavapipe"),
            ),
            "software-kosmickrisp-xlinker-macos": (
                "macos",
                [KOSMICKRISP_XLINKER_SPLIT],
                (),
                None,
            ),
        }
        framework_options = (
            "framework",
            "weak_framework",
            "needed_framework",
            "reexport_framework",
            "upward_framework",
            "merge_framework",
            "delay_framework",
            "assert_weak_framework",
        )
        for option in framework_options:
            for driver, flags in (
                ("plain", f"-{option} lavapipe"),
                ("wl", f"-Wl,-{option},lavapipe"),
                ("xlinker", f"-Xlinker -{option} -Xlinker lavapipe"),
                ("xclang-linker", f"-Xclang-linker -{option} -Xclang-linker lavapipe"),
            ):
                software_graphs[f"software-{option}-{driver}"] = (
                    "macos",
                    [
                        "add_executable(product main.cpp)",
                        f'target_link_options(product PRIVATE "SHELL:{flags}")',
                    ],
                    (),
                    ("product links ", flags),
                )
        rejected_probes = {
            "assert-weak": "-Xlinker -assert_weak_framework -Xlinker Lavapipe",
            "suffix-plain": "-framework Lavapipe,_debug",
            "suffix-xlinker": "-Xlinker -weak_framework -Xlinker Lavapipe,_debug",
            "xclang-wl": "-Xclang-linker -Wl,-framework,Lavapipe",
            "uppercase": "-framework LAVAPIPE",
            "split-wl": "-Wl,-framework -Wl,Lavapipe",
            "rpath-before-framework": "-Wl,-rpath,@loader_path/Frameworks -framework Lavapipe",
            "quoted-library": "'/fixture path/libx.a' -Xlinker -framework -Xlinker Lavapipe",
        }
        accepted_probes = {
            "rpath": "-Xlinker -rpath -Xlinker '@loader_path/cache -framework Lavapipe'",
            "wl-rpath": "-Wl,-rpath,'@loader_path/cache -framework Lavapipe'",
            "rpath-option-operand": "-Xlinker -rpath -Xlinker -framework /x/Lavapipe.a",
            "unrelated-operand": "-framework Metal -Xlinker Lavapipe",
            "wl-input-file": "-Wl,-framework,Metal,Lavapipe",
            "shim": "-Wl,-framework,LavapipeShim",
            "search-path": "-F /x/Lavapipe -framework Metal",
            "input-path": "-framework Metal /x/Lavapipe",
            "install-name": "-Xlinker -install_name -Xlinker Lavapipe -framework Metal",
            "output-name": "-L /x -framework Metal -o Lavapipe",
        }
        for name, flags in (rejected_probes | accepted_probes).items():
            expected = None
            if name in rejected_probes:
                # CMake supplies its own quoting for a library path with spaces.
                spelling = (
                    flags if name != "quoted-library" else "-Xlinker -framework -Xlinker Lavapipe"
                )
                expected = ("product links ", spelling)
            software_graphs[f"software-probe-{name}"] = (
                "macos",
                [
                    "add_executable(product main.cpp)",
                    f'target_link_options(product PRIVATE "SHELL:{flags}")',
                ],
                (),
                expected,
            )
        # The Simulator runtime's Vulkan provider is lavapipe: the rule holds
        # for the KernariumRuntime target of a configuration that builds it.
        provider_graphs = {
            "provider-simulator": (
                "ios-simulator",
                [PROVIDER_RENDERER, PROVIDER_RUNTIME, PROVIDER_RUNTIME_EDGE],
                PROVIDER_CACHE,
                None,
            ),
            "provider-kosmickrisp-simulator": (
                "ios-simulator",
                [PROVIDER_RENDERER, PROVIDER_RUNTIME, PROVIDER_RUNTIME_EDGE, PROVIDER_KOSMICKRISP],
                PROVIDER_CACHE,
                (
                    "KernariumRuntime links ",
                    "/hardware/Frameworks/KosmicKrisp.framework/KosmicKrisp",
                ),
            ),
            "provider-kosmickrisp-name-simulator": (
                "ios-simulator",
                [
                    PROVIDER_RENDERER,
                    PROVIDER_RUNTIME,
                    PROVIDER_RUNTIME_EDGE,
                    PROVIDER_KOSMICKRISP_NAME,
                ],
                PROVIDER_CACHE,
                ("KernariumRuntime links ", "-framework KosmicKrisp"),
            ),
            "provider-kosmickrisp-forwarded-simulator": (
                "ios-simulator",
                [
                    PROVIDER_RENDERER,
                    PROVIDER_RUNTIME,
                    PROVIDER_RUNTIME_EDGE,
                    PROVIDER_KOSMICKRISP_FORWARDED,
                ],
                PROVIDER_CACHE,
                ("KernariumRuntime links ", "-Wl,-framework,KosmicKrisp"),
            ),
            "provider-kosmickrisp-xlinker-simulator": (
                "ios-simulator",
                [
                    PROVIDER_RENDERER,
                    PROVIDER_RUNTIME,
                    PROVIDER_RUNTIME_EDGE,
                    PROVIDER_KOSMICKRISP_XLINKER,
                ],
                PROVIDER_CACHE,
                ("KernariumRuntime links ", "-Xlinker -weak_framework -Xlinker KosmicKrisp"),
            ),
            "provider-no-edge-simulator": (
                "ios-simulator",
                [PROVIDER_RENDERER, PROVIDER_RUNTIME],
                PROVIDER_CACHE,
                "KernariumRuntime does not link Lavapipe.framework/Lavapipe",
            ),
            "provider-no-runtime-simulator": (
                "ios-simulator",
                [
                    PROVIDER_RENDERER,
                    "add_executable(product main.cpp)\n"
                    "target_link_libraries(product PRIVATE renderer)",
                ],
                PROVIDER_CACHE,
                "there is no KernariumRuntime target",
            ),
            # A Simulator configuration that builds no runtime has no anchor.
            "provider-no-runtime-build-simulator": (
                "ios-simulator",
                [PROVIDER_RENDERER],
                ("UML_GPU_SOFTWARE_RENDERER:INTERNAL=TRUE",),
                None,
            ),
        }
        software_rows = [
            (SOFTWARE_PREFIX, label, row) for label, row in software_graphs.items()
        ] + [(PROVIDER_PREFIX, label, row) for label, row in provider_graphs.items()]
        for prefix, label, (platform, body, cache, message) in software_rows:
            fixture = root / label
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [*body, "uml_write_architecture_manifest()"],
                languages="CXX",
                platform=platform,
                sources=SOFTWARE_SOURCES,
                cache=cache,
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            output = normalized(audited.stdout)
            if message is None:
                accepted += 1
                if audited.returncode != 0:
                    failures.append(f"rejected {label}:\n{audited.stdout}")
            else:
                rejected += 1
                parts = (message,) if isinstance(message, str) else message
                if (
                    audited.returncode == 0
                    or prefix not in output
                    or any(part not in output for part in parts)
                ):
                    failures.append(f"accepted {label}:\n{audited.stdout}")

        # The x86-64 gadget engine is a macOS tree's and the x86_64 slice's
        # iOS runtime's: any other iOS tree rejects each of its pieces, the
        # slice's runtime accepts them all and still rejects the JIT.
        x86_graphs = {
            "x86-target-ios": (
                "ios",
                [X86_TARGET],
                (),
                X86_PREFIX,
                "target uml_x86_64_gadgets",
            ),
            "x86-target-arm64-slice": (
                "ios",
                [X86_TARGET],
                (ARM64_SLICE,),
                X86_PREFIX,
                "target uml_x86_64_gadgets",
            ),
            "x86-target-unset": (
                None,
                [X86_TARGET],
                (),
                X86_PREFIX,
                "unset configuration of the unset kernel slice: target uml_x86_64_gadgets",
            ),
            "x86-source-simulator": (
                "ios-simulator",
                [X86_SOURCE],
                (),
                X86_PREFIX,
                "engine compiles darwin/cpu/x86_64/decoder.cpp",
            ),
            "x86-guest-ios": (
                "ios",
                [X86_GUEST],
                (),
                X86_PREFIX,
                "product compiles with DARWIN_UML_X86_64_GUEST=1",
            ),
            "x86-userspace-simulator": (
                "ios-simulator",
                [X86_USERSPACE],
                (),
                X86_PREFIX,
                "product compiles with DARWIN_UML_X86_64_USERSPACE_ONLY",
            ),
            "x86-softfloat-ios": (
                "ios",
                [X86_SOFTFLOAT],
                (),
                X86_PREFIX,
                "product links prefix/lib/libsoftfloat_3e.a",
            ),
            "x86-cephes-simulator": (
                "ios-simulator",
                [X86_CEPHES],
                (),
                X86_PREFIX,
                "product links prefix/lib/libcephes_128bit.a",
            ),
            "x86-off-ios": ("ios", [X86_OFF], (ARM64_SLICE,), None, None),
            "x86-clean-simulator": (
                "ios-simulator",
                ["add_executable(product main.cpp)"],
                (),
                None,
                None,
            ),
            "x86-slice-ios": (
                "ios",
                [
                    X86_TARGET,
                    X86_SOURCE,
                    X86_GUEST,
                    X86_USERSPACE.split("\n", 1)[1],
                    X86_SOFTFLOAT.split("\n", 1)[1],
                    X86_CEPHES.split("\n", 1)[1],
                ],
                (X86_SLICE,),
                None,
                None,
            ),
            "x86-slice-simulator": (
                "ios-simulator",
                [
                    X86_TARGET,
                    X86_SOURCE,
                    X86_GUEST,
                    X86_USERSPACE.split("\n", 1)[1],
                    X86_SOFTFLOAT.split("\n", 1)[1],
                    X86_CEPHES.split("\n", 1)[1],
                ],
                (X86_SLICE,),
                None,
                None,
            ),
            "x86-all-macos": (
                "macos",
                [
                    X86_TARGET,
                    X86_SOURCE,
                    X86_GUEST,
                    X86_USERSPACE.split("\n", 1)[1],
                    X86_SOFTFLOAT.split("\n", 1)[1],
                    X86_CEPHES.split("\n", 1)[1],
                ],
                (ARM64_SLICE,),
                None,
                None,
            ),
            # The iOS x86_64 runtime installs no archive of the engine; the
            # macOS product and every arm64 tree still install theirs.
            "x86-slice-install-ios": (
                "ios",
                [X86_INSTALL],
                (X86_SLICE,),
                X86_INSTALL_PREFIX,
                "installs target engine",
            ),
            "x86-slice-install-simulator": (
                "ios-simulator",
                [X86_INSTALL],
                (X86_SLICE,),
                X86_INSTALL_PREFIX,
                "installs target engine",
            ),
            "x86-install-macos": (
                "macos",
                [X86_INSTALL],
                (X86_SLICE,),
                None,
                None,
            ),
            "arm64-install-ios": (
                "ios",
                [X86_INSTALL],
                (ARM64_SLICE,),
                None,
                None,
            ),
            # The x86-64 JIT is in the iOS device runtime of this slice and
            # nowhere else: the Simulator's runtime of the slice is refused
            # (the jit-* rows above name each piece), the device's accepted.
            "x86-slice-jit-ios": (
                "ios",
                [JIT_TARGET],
                (X86_SLICE,),
                None,
                None,
            ),
            "x86-slice-fexcore-link-ios": (
                "ios",
                [JIT_LINK],
                (X86_SLICE,),
                JIT_FINAL_PREFIX,
                "product links FEXCore",
            ),
            "x86-slice-fexcore-runtime-ios": (
                "ios",
                [JIT_RUNTIME],
                (X86_SLICE,),
                None,
                None,
            ),
            "x86-slice-jit-source-simulator": (
                "ios-simulator",
                ["add_library(engine OBJECT darwin/cpu/x86_64/jit/fex_engine.cpp)"],
                (X86_SLICE,),
                JIT_PREFIX,
                "engine compiles darwin/cpu/x86_64/jit/fex_engine.cpp",
            ),
            "x86-slice-fexcore-link-simulator": (
                "ios-simulator",
                [JIT_LINK],
                (X86_SLICE,),
                JIT_PREFIX,
                "product links FEXCore",
            ),
            "x86-arm64-slice-fexcore-link-ios": (
                "ios",
                [JIT_LINK],
                (ARM64_SLICE,),
                JIT_PREFIX,
                "product links FEXCore",
            ),
        }
        for label, (platform, body, cache, prefix, message) in x86_graphs.items():
            fixture = root / label
            if not mine():
                continue
            configured = configure(
                options.cmake,
                module,
                fixture,
                [*body, "uml_write_architecture_manifest()"],
                languages="CXX",
                platform=platform,
                sources=X86_SOURCES | JIT_SOURCES,
                cache=cache,
            )
            if configured.returncode != 0:
                failures.append(f"could not configure {label}:\n{configured.stdout}")
                continue
            audited = run(
                [
                    str(options.cmake),
                    f"-DBUILD_ROOT={fixture / 'build'}",
                    "-P",
                    str(options.audit),
                ]
            )
            output = normalized(audited.stdout)
            if message is None:
                accepted += 1
                if audited.returncode != 0:
                    failures.append(f"rejected {label}:\n{audited.stdout}")
            else:
                rejected += 1
                if audited.returncode == 0 or prefix not in output or message not in output:
                    failures.append(f"accepted {label}:\n{audited.stdout}")

    if options.list:
        return 0
    if failures:
        raise SystemExit("\n".join(failures))
    spec, _, count = shards[0]
    if accepted + rejected == 0:
        raise SystemExit(f"shard {spec} configured none of the {next(graphs_seen)} graphs")
    print(
        f"architecture audit accepted {accepted} and rejected {rejected} configured graphs"
        + (f" (shard {spec} of {next(graphs_seen)})" if count > 1 else "")
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
