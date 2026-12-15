# SPDX-License-Identifier: GPL-2.0-or-later
"""The code of the 32-bit WebView probe, assembled by hand into a DEX file.

The class is the Java side of webview_probe_apk.py. It is written as DEX because the host has no Android SDK;
property_probe_dex.py's assembler and tables do the work and this module only lays out a class with one method.
The Java it stands for:

    public class Probe extends BroadcastReceiver {
        public void onReceive(Context context, Intent intent) {
            StringBuilder out = new StringBuilder("is64=").append(Process.is64Bit());
            WebView view = new WebView(context.getApplicationContext());
            out.append(";agent=").append(view.getSettings().getUserAgentString());
            view.loadData("<html><body>probe</body></html>", "text/html", null);
            setResultData(out.append(";done=1").toString());   // `am broadcast` prints the result data
        }
    }

Creating the view starts Chromium's WebView in the application's own process, which loads the provider's
library for the process's ABI (and maps the shared relro file of that ABI when the system made one): a 32-bit
process that gets a user agent back has a working 32-bit WebView. The package has an armeabi-v7a library, so
the zygote that forks it is the 32-bit one.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import struct
import zlib

import property_probe_dex as base

CLASS_NAME = "org.example.andarium.webviewprobe.Probe"
PROCESS = "Landroid/os/Process;"
WEB_VIEW = "Landroid/webkit/WebView;"
WEB_SETTINGS = "Landroid/webkit/WebSettings;"


def build_dex() -> bytes:
    """The DEX file with the one class."""
    pools = base.Pools()
    owner = pools.type(base.descriptor(CLASS_NAME))
    pools.type(base.RECEIVER)
    init = pools.method(owner, "<init>", "V")
    on_receive = pools.method(owner, "onReceive", "V", (base.CONTEXT, base.INTENT))
    receiver_init = pools.method(base.RECEIVER, "<init>", "V")
    set_result = pools.method(base.RECEIVER, "setResultData", "V", (base.STRING,))
    builder_init = pools.method(base.STRING_BUILDER, "<init>", "V")
    append = pools.method(base.STRING_BUILDER, "append", base.STRING_BUILDER, (base.STRING,))
    to_string = pools.method(base.STRING_BUILDER, "toString", base.STRING)
    value_of = pools.method(base.STRING, "valueOf", base.STRING, ("Z",))
    is_64_bit = pools.method(PROCESS, "is64Bit", "Z")
    application_context = pools.method(base.CONTEXT, "getApplicationContext", base.CONTEXT)
    view_init = pools.method(WEB_VIEW, "<init>", "V", (base.CONTEXT,))
    get_settings = pools.method(WEB_VIEW, "getSettings", WEB_SETTINGS)
    load_data = pools.method(WEB_VIEW, "loadData", "V", (base.STRING, base.STRING, base.STRING))
    user_agent = pools.method(WEB_SETTINGS, "getUserAgentString", base.STRING)
    for text in ("is64=", ";agent=", ";done=1", "<html><body>probe</body></html>", "text/html"):
        pools.string(text)

    constructor = base.Code(registers=1, ins=1, outs=1)
    constructor.op("invoke-direct", receiver_init, 0)
    constructor.op("return-void")

    # v0 the builder, v1 and v2 temporaries, v3 the view; v4 this, v5 context, v6 intent.
    receive = base.Code(registers=7, ins=3, outs=4)
    receive.op("new-instance", 0, base.STRING_BUILDER)
    receive.op("invoke-direct", builder_init, 0)
    receive.op("const-string", 1, "is64=")
    receive.op("invoke-virtual", append, 0, 1)
    receive.op("invoke-static", is_64_bit)
    receive.op("move-result", 1)
    receive.op("invoke-static", value_of, 1)
    receive.op("move-result-object", 1)
    receive.op("invoke-virtual", append, 0, 1)
    receive.op("invoke-virtual", application_context, 5)
    receive.op("move-result-object", 1)
    receive.op("new-instance", 3, WEB_VIEW)
    receive.op("invoke-direct", view_init, 3, 1)
    receive.op("invoke-virtual", get_settings, 3)
    receive.op("move-result-object", 1)
    receive.op("invoke-virtual", user_agent, 1)
    receive.op("move-result-object", 1)
    receive.op("const-string", 2, ";agent=")
    receive.op("invoke-virtual", append, 0, 2)
    receive.op("invoke-virtual", append, 0, 1)
    receive.op("const-string", 1, "<html><body>probe</body></html>")
    receive.op("const-string", 2, "text/html")
    receive.op("const/4", 6, 0)
    receive.op("invoke-virtual", load_data, 3, 1, 2, 6)
    receive.op("const-string", 1, ";done=1")
    receive.op("invoke-virtual", append, 0, 1)
    receive.op("invoke-virtual", to_string, 0)
    receive.op("move-result-object", 1)
    receive.op("invoke-virtual", set_result, 4, 1)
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

    # The constructor is the one direct method; onReceive the one virtual method.
    direct = [(pools.method_id(init), base.ACC_PUBLIC | base.ACC_CONSTRUCTOR, code_offsets[init])]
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
