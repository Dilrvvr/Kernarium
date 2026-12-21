#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""What the native-oracle archives share: the manifest's host block and the
frozen copies of the repository files a request is built from.

An archive's response holds only what the host changed, so it decodes only
against the request it answered. Each generator rebuilds that request from
repository files that later change (the SVE/SME encoding table, the
instruction inventory and allocations, the feature token table). The archive therefore keeps a
compressed copy of each such file under native_oracle/inputs, named by its
digest, and its manifest lists them in "inputs"; a check rebuilds the
request from those copies, so a later edit of the live file leaves the
archive readable.
"""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import lzma
import pathlib
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[1]
ARCHIVES = REPOSITORY / "tests/unit/arm64/native_oracle"
FROZEN = ARCHIVES / "inputs"
ARM64 = REPOSITORY / "tests/unit/arm64"

# The files a generator reads, by the name its manifest gives them.
TABLE_NAME = "sme_encodings.hpp"
HEADER_NAME = "host_capabilities.hpp"
LIVE = {
    TABLE_NAME: REPOSITORY / "darwin/cpu/arm64/detail/sme_encodings.hpp",
    "a64_instruction_inventory.tsv": ARM64 / "a64_instruction_inventory.tsv",
    "a64_instruction_allocations.tsv": ARM64 / "a64_instruction_allocations.tsv",
    HEADER_NAME: REPOSITORY / "darwin/platform/host_capabilities.hpp",
}
# Where a generator reads each file; `using` points an entry at a frozen copy.
PATHS = dict(LIVE)


def _table_module():
    name = "sme_encoding_table"
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, HERE / "sme_encoding_table.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def frozen_path(name: str, sha256: str) -> pathlib.Path:
    return FROZEN / f"{name}.{sha256[:16]}.xz"


def freeze(names: list[str]) -> dict[str, str]:
    """Keep a copy of each live file the archive's request is built from;
    returns the digests a manifest lists."""
    inputs = {}
    FROZEN.mkdir(parents=True, exist_ok=True)
    for name in names:
        data = LIVE[name].read_bytes()
        inputs[name] = digest(data)
        target = frozen_path(name, inputs[name])
        if not target.exists():
            target.write_bytes(lzma.compress(data, preset=9 | lzma.PRESET_EXTREME))
    return inputs


def frozen_bytes(name: str, sha256: str) -> bytes:
    path = frozen_path(name, sha256)
    try:
        data = lzma.decompress(path.read_bytes())
    except (OSError, lzma.LZMAError) as error:
        raise ValueError(f"the frozen copy of {name} cannot be read: {error}") from error
    if digest(data) != sha256:
        raise ValueError(f"the frozen copy of {name} does not match its digest")
    return data


def unreferenced(manifests: list[dict]) -> list[str]:
    """Frozen files no manifest lists."""
    wanted = {
        frozen_path(name, sha256).name
        for manifest in manifests
        for name, sha256 in manifest.get("inputs", {}).items()
    }
    return sorted(p.name for p in FROZEN.glob("*.xz") if p.name not in wanted)


@contextlib.contextmanager
def using(inputs: dict[str, str], *caches):
    """Read the named inputs from their frozen copies. A file whose live
    copy is the frozen one stays as it is; a changed one is replaced for the
    duration, and the generators' cached results (`caches`) are dropped on
    the way in and out. Raises ValueError for a frozen copy that is missing
    or altered."""
    table = _table_module()
    saved_paths = dict(PATHS)
    saved_table = table.TABLE
    swapped = False
    with tempfile.TemporaryDirectory(prefix="native-inputs-") as scratch:
        try:
            for name, sha256 in sorted(inputs.items()):
                data = frozen_bytes(name, sha256)
                if name not in LIVE:
                    raise ValueError(f"{name} is not an input a generator reads")
                if LIVE[name].exists() and digest(LIVE[name].read_bytes()) == sha256:
                    continue
                path = pathlib.Path(scratch) / name
                path.write_bytes(data)
                PATHS[name] = path
                if name == TABLE_NAME:
                    table.TABLE = path
                swapped = True
            if swapped:
                for cache in caches:
                    cache.cache_clear()
            yield
        finally:
            PATHS.clear()
            PATHS.update(saved_paths)
            table.TABLE = saved_table
            if swapped:
                for cache in caches:
                    cache.cache_clear()


def host_record(host: dict, description: str) -> dict:
    """The manifest's account of the machine a response came from."""
    return {
        "description": description,
        "vl": host["vl"],
        "hwcap": hex(host["hwcap"]),
        "hwcap2": hex(host["hwcap2"]),
        "midr": hex(host["midr"]),
    }


def stale_failures(results) -> list[str]:
    """A result that is not a memory fault holds no syndrome and no fault
    address. The kernel leaves the last fault's syndrome in the signal frame
    of a BRK or an undefined instruction, so a capture that reads it back
    records a value that belongs to another case."""
    stale = [
        index
        for index, result in enumerate(results)
        if result.event != "memory-fault" and (result.esr or result.fault_address)
    ]
    if not stale:
        return []
    return [
        f"{len(stale)} results that are not memory faults carry a syndrome or a "
        f"fault address (the first is case {stale[0]})"
    ]


def manifest_failures(manifest: dict, request: bytes, response: bytes, host: dict) -> list[str]:
    """What every archive's manifest states of its request, its response and
    the host that ran it, checked against the two byte strings."""
    failures = []
    if digest(request) != manifest["request_sha256"]:
        failures.append(
            "the request this script writes is not the one the archive was captured with"
        )
    if len(request) != manifest["request_bytes"]:
        failures.append("the request's size is not the manifest's")
    if digest(response) != manifest["response_sha256"]:
        failures.append("the response does not match its digest")
    if len(response) != manifest["response_bytes"]:
        failures.append("the response's size is not the manifest's")
    if manifest["host"] != host_record(host, manifest["host"].get("description", "")):
        failures.append("the manifest's host is not the one the response names")
    if manifest["runs"] != 2:
        failures.append("the archive is not two runs")
    return failures
