# SPDX-License-Identifier: GPL-2.0-or-later
"""The code of the getdents probe, assembled by hand into a DEX file.

The class is the Java side of getdents_probe_apk.py (the native side is getdents/getdents_probe.cpp). It is
written as DEX because the host has no Android SDK; property_probe_dex.py's assembler and tables do the work
and this module only lays out a class with one native method. The Java it stands for:

    public class Probe extends BroadcastReceiver {
        public void onReceive(Context context, Intent intent) {
            System.loadLibrary("kgetdentsprobe");
            setResultData(run());           // `am broadcast` prints the result data
        }
        public static native String run();
    }
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import struct
import zlib

import property_probe_dex as base

CLASS_NAME = "org.example.andarium.getdentsprobe.Probe"
LIBRARY = "kgetdentsprobe"
SYSTEM = "Ljava/lang/System;"
ACC_STATIC = 0x8
ACC_NATIVE = 0x100


def build_dex() -> bytes:
    """The DEX file with the one class."""
    pools = base.Pools()
    owner = pools.type(base.descriptor(CLASS_NAME))
    pools.type(base.RECEIVER)
    init = pools.method(owner, "<init>", "V")
    on_receive = pools.method(owner, "onReceive", "V", (base.CONTEXT, base.INTENT))
    run = pools.method(owner, "run", base.STRING)
    receiver_init = pools.method(base.RECEIVER, "<init>", "V")
    load_library = pools.method(SYSTEM, "loadLibrary", "V", (base.STRING,))
    set_result = pools.method(base.RECEIVER, "setResultData", "V", (base.STRING,))
    pools.string(LIBRARY)

    constructor = base.Code(registers=1, ins=1, outs=1)
    constructor.op("invoke-direct", receiver_init, 0)
    constructor.op("return-void")

    # v0 temporary; v1 this, v2 context, v3 intent.
    receive = base.Code(registers=4, ins=3, outs=2)
    receive.op("const-string", 0, LIBRARY)
    receive.op("invoke-static", load_library, 0)
    receive.op("invoke-static", run)
    receive.op("move-result-object", 0)
    receive.op("invoke-virtual", set_result, 1, 0)
    receive.op("return-void")

    pools.finish()
    string_count, type_count = len(pools.sorted_strings), len(pools.sorted_types)
    proto_count, method_count = len(pools.sorted_protos), len(pools.sorted_methods)

    header_size = 0x70
    string_ids_off = header_size
    type_ids_off = string_ids_off + 4 * string_count
    proto_ids_off = type_ids_off + 4 * type_count
    method_ids_off = proto_ids_off + 12 * proto_count
    class_defs_off = method_ids_off + 8 * method_count
    data_off = class_defs_off + 32

    data = bytearray()
    sections: list[tuple[int, int, int]] = []

    def align(boundary: int) -> None:
        while (data_off + len(data)) % boundary:
            data.append(0)

    list_offsets: dict[tuple[str, ...], int] = {}
    align(4)
    first = data_off + len(data)
    for _, parameters in pools.sorted_protos:
        if parameters and parameters not in list_offsets:
            align(4)
            list_offsets[parameters] = data_off + len(data)
            data += struct.pack("<I", len(parameters)) + b"".join(
                struct.pack("<H", pools.type_id(item)) for item in parameters
            )
    sections.append((base.TYPE_TYPE_LIST, len(list_offsets), first))

    bodies = {init: constructor, on_receive: receive}
    code_offsets: dict[object, int] = {}
    first_code = None
    for method, body in bodies.items():
        align(4)
        code_offsets[method] = data_off + len(data)
        first_code = first_code if first_code is not None else code_offsets[method]
        data += base.assemble(body, pools)
    sections.append((base.TYPE_CODE, len(bodies), first_code))

    string_offsets = []
    string_first = data_off + len(data)
    for text in pools.sorted_strings:
        string_offsets.append(data_off + len(data))
        data += base.uleb128(len(text)) + base.mutf8(text) + b"\0"
    sections.append((base.TYPE_STRING_DATA, string_count, string_first))

    # Direct methods (the constructor and the static native one) and virtual methods, each in method-index order with
    # the index written as the difference from the one before.
    direct = sorted(
        (
            (pools.method_id(init), base.ACC_PUBLIC | base.ACC_CONSTRUCTOR, code_offsets[init]),
            (pools.method_id(run), base.ACC_PUBLIC | ACC_STATIC | ACC_NATIVE, 0),
        )
    )
    virtual = [(pools.method_id(on_receive), base.ACC_PUBLIC, code_offsets[on_receive])]
    class_data_offset = data_off + len(data)
    data += (
        base.uleb128(0) + base.uleb128(0) + base.uleb128(len(direct)) + base.uleb128(len(virtual))
    )
    for group in (direct, virtual):
        previous = 0
        for index, access, code in group:
            data += base.uleb128(index - previous) + base.uleb128(access) + base.uleb128(code)
            previous = index
    sections.append((base.TYPE_CLASS_DATA, 1, class_data_offset))

    align(4)
    map_offset = data_off + len(data)
    entries = [
        (base.TYPE_HEADER, 1, 0),
        (base.TYPE_STRING_ID, string_count, string_ids_off),
        (base.TYPE_TYPE_ID, type_count, type_ids_off),
        (base.TYPE_PROTO_ID, proto_count, proto_ids_off),
        (base.TYPE_METHOD_ID, method_count, method_ids_off),
        (base.TYPE_CLASS_DEF, 1, class_defs_off),
        *sections,
        (base.TYPE_MAP_LIST, 1, map_offset),
    ]
    entries.sort(key=lambda entry: entry[2])
    data += struct.pack("<I", len(entries)) + b"".join(
        struct.pack("<HHII", kind, 0, count, offset) for kind, count, offset in entries
    )

    tables = bytearray()
    for offset in string_offsets:
        tables += struct.pack("<I", offset)
    for item in pools.sorted_types:
        tables += struct.pack("<I", pools.string_id(item))
    for return_type, parameters in pools.sorted_protos:
        tables += struct.pack(
            "<III",
            pools.string_id(base.shorty(return_type, parameters)),
            pools.type_id(return_type),
            list_offsets.get(parameters, 0),
        )
    for method in pools.sorted_methods:
        tables += struct.pack(
            "<HHI",
            pools.type_id(method.owner),
            pools.index["proto"][(method.return_type, method.parameters)],
            pools.string_id(method.name),
        )
    tables += struct.pack(
        "<IIIIIIII",
        pools.type_id(owner),
        base.ACC_PUBLIC,
        pools.type_id(base.RECEIVER),
        0,
        base.NO_INDEX,
        0,
        class_data_offset,
        0,
    )

    total = data_off + len(data)
    header = bytearray(b"dex\n035\0" + bytes(24))
    header += struct.pack("<IIIII", total, header_size, 0x12345678, 0, 0)
    header += struct.pack("<I", map_offset)
    for count, offset in (
        (string_count, string_ids_off),
        (type_count, type_ids_off),
        (proto_count, proto_ids_off),
        (0, 0),
        (method_count, method_ids_off),
        (1, class_defs_off),
    ):
        header += struct.pack("<II", count, offset)
    header += struct.pack("<II", len(data), data_off)
    assert len(header) == header_size, len(header)
    image = bytearray(header + tables + data)
    assert len(image) == total
    image[12:32] = hashlib.sha1(bytes(image[32:])).digest()
    image[8:12] = struct.pack("<I", zlib.adler32(bytes(image[12:])) & 0xFFFFFFFF)
    return bytes(image)
