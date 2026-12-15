# SPDX-License-Identifier: GPL-2.0-or-later
"""The parser probe of the display edges test, assembled by hand into a DEX file.

The helper builds the cutout string that android:string/config_mainBuiltInDisplayCutout takes, and system_server
parses it. The test runs this class as the shell through app_process (`CLASSPATH=probe.dex app_process
/system/bin android.kernarium.edgesprobe.ParserProbe OUT SPEC WIDTH HEIGHT ...`) to pass strings to the
framework's own parser, `CutoutSpecification.Parser`, and to write what it read to OUT, one line per string:

    L=<left bound> T=<top bound> R=<right bound> B=<bottom bound> S=<safe inset>

Each of the five is a Rect (`Rect(l, t - r, b)`) or `null` where the parser made none. The class is Java of this
shape (the order of the instructions below):

    public class ParserProbe {
        public static void main(String[] args) throws Exception {
            Writer out = new FileWriter(args[0]);
            for (int i = 1; i + 2 < args.length; i += 3) {
                CutoutSpecification s = new CutoutSpecification.Parser(1f, parseInt(args[i + 1]), parseInt(args[i + 2]))
                        .parse(args[i]);
                out.write("L=" + s.getLeftBound() + " T=" + s.getTopBound() + " R=" + s.getRightBound()
                        + " B=" + s.getBottomBound() + " S=" + s.getSafeInset() + "\\n");
            }
            out.close();
        }
    }

The probe has no handler: a string that the parser rejects ends it with the exception and the output file holds
the lines before it. A patched framework (route p0007) reads such a string as no cutout, so every line is written; an
unpatched one throws IllegalArgumentException from the path parser, which is what the test's negative cases expect
of an image without the patch. The class reaches a hidden class; app_process applies no hidden-API restriction to
a command-line tool (INFERRED: the test fails loudly if it does). Android's tools (d8, javac, the SDK) are not
available to the host, so the module writes the one class as a DEX file (version 035), reusing the assembler of
property_probe_dex.py; the runner's tooling test reads the layout back with an independent reader.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib
import struct
import zlib

import property_probe_dex as assembler

CLASS_NAME = "android.kernarium.edgesprobe.ParserProbe"
OBJECT = "Ljava/lang/Object;"
STRING = "Ljava/lang/String;"
STRING_ARRAY = "[Ljava/lang/String;"
STRING_BUILDER = "Ljava/lang/StringBuilder;"
WRITER = "Ljava/io/Writer;"
FILE_WRITER = "Ljava/io/FileWriter;"
INTEGER = "Ljava/lang/Integer;"
RECT = "Landroid/graphics/Rect;"
SPEC = "Landroid/view/CutoutSpecification;"
PARSER = "Landroid/view/CutoutSpecification$Parser;"
ACC_PUBLIC_STATIC = 0x9


def build_dex() -> bytes:
    pools = assembler.Pools()
    owner = pools.type(assembler.descriptor(CLASS_NAME))
    pools.type(OBJECT)
    main = pools.method(owner, "main", "V", (STRING_ARRAY,))
    writer_init = pools.method(FILE_WRITER, "<init>", "V", (STRING,))
    write = pools.method(WRITER, "write", "V", (STRING,))
    close = pools.method(WRITER, "close", "V")
    parse_int = pools.method(INTEGER, "parseInt", "I", (STRING,))
    parser_init = pools.method(PARSER, "<init>", "V", ("F", "I", "I"))
    parse = pools.method(PARSER, "parse", SPEC, (STRING,))
    getters = {
        name: pools.method(SPEC, name, RECT)
        for name in (
            "getLeftBound",
            "getTopBound",
            "getRightBound",
            "getBottomBound",
            "getSafeInset",
        )
    }
    builder_init = pools.method(STRING_BUILDER, "<init>", "V")
    append = pools.method(STRING_BUILDER, "append", STRING_BUILDER, (STRING,))
    append_object = pools.method(STRING_BUILDER, "append", STRING_BUILDER, (OBJECT,))
    to_string = pools.method(STRING_BUILDER, "toString", STRING)
    for item in ("V", "F", "I"):
        pools.type(item)
    labels = ("L=", " T=", " R=", " B=", " S=", "\n")
    for text in labels:
        pools.string(text)

    # v0 index, v1 writer, v2 temporary, v3 the specification's text, v4 size of the array, v5 index of the last
    # argument of a triple, v6 the specification's text, v7 width, v8 height, v9 parser then specification,
    # v10 builder, v11 float one, v12 temporary; v13 the arguments.
    body = assembler.Code(registers=14, ins=1, outs=4)
    body.op("const/4", 0, 1)
    body.op("new-instance", 1, FILE_WRITER)
    body.op("const/4", 2, 0)
    body.op("aget-object", 3, 13, 2)
    body.op("invoke-direct", writer_init, 1, 3)
    body.op("array-length", 4, 13)
    body.label("loop")
    body.op("add-int/lit8", 5, 0, 2)
    body.op("if-ge", 5, 4, "done")
    body.op("aget-object", 6, 13, 0)
    body.op("add-int/lit8", 2, 0, 1)
    body.op("aget-object", 7, 13, 2)
    body.op("invoke-static", parse_int, 7)
    body.op("move-result", 7)
    body.op("aget-object", 8, 13, 5)
    body.op("invoke-static", parse_int, 8)
    body.op("move-result", 8)
    body.op("new-instance", 9, PARSER)
    body.op("const/4", 11, 1)
    body.op("int-to-float", 11, 11)
    body.op("invoke-direct", parser_init, 9, 11, 7, 8)
    body.op("invoke-virtual", parse, 9, 6)
    body.op("move-result-object", 9)
    body.op("new-instance", 10, STRING_BUILDER)
    body.op("invoke-direct", builder_init, 10)
    for label, getter in zip(labels, getters.values()):
        body.op("const-string", 12, label)
        body.op("invoke-virtual", append, 10, 12)
        body.op("invoke-virtual", getter, 9)
        body.op("move-result-object", 12)
        body.op("invoke-virtual", append_object, 10, 12)
    body.op("const-string", 12, labels[5])
    body.op("invoke-virtual", append, 10, 12)
    body.op("invoke-virtual", to_string, 10)
    body.op("move-result-object", 12)
    body.op("invoke-virtual", write, 1, 12)
    body.op("add-int/lit8", 0, 0, 3)
    body.op("goto/16", "loop")
    body.label("done")
    body.op("invoke-virtual", close, 1)
    body.op("return-void")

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
    if list_offsets:
        sections.append((assembler.TYPE_TYPE_LIST, len(list_offsets), first))

    align(4)
    body_offset = data_off + len(data)
    data += assembler.assemble(body, pools)
    sections.append((assembler.TYPE_CODE, 1, body_offset))

    string_offsets = []
    string_first = data_off + len(data)
    for text in pools.sorted_strings:
        string_offsets.append(data_off + len(data))
        data += assembler.uleb128(len(text)) + assembler.mutf8(text) + b"\0"
    sections.append((assembler.TYPE_STRING_DATA, string_count, string_first))

    # Class data: no fields, one direct method (the public static main) and no virtual method.
    class_data_offset = data_off + len(data)
    data += (
        assembler.uleb128(0) + assembler.uleb128(0) + assembler.uleb128(1) + assembler.uleb128(0)
    )
    data += (
        assembler.uleb128(pools.method_id(main))
        + assembler.uleb128(ACC_PUBLIC_STATIC)
        + assembler.uleb128(body_offset)
    )
    sections.append((assembler.TYPE_CLASS_DATA, 1, class_data_offset))

    align(4)
    map_offset = data_off + len(data)
    entries = [
        (assembler.TYPE_HEADER, 1, 0),
        (assembler.TYPE_STRING_ID, string_count, string_ids_off),
        (assembler.TYPE_TYPE_ID, type_count, type_ids_off),
        (assembler.TYPE_PROTO_ID, proto_count, proto_ids_off),
        (assembler.TYPE_METHOD_ID, method_count, method_ids_off),
        (assembler.TYPE_CLASS_DEF, 1, class_defs_off),
        *sections,
        (assembler.TYPE_MAP_LIST, 1, map_offset),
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
            pools.string_id(assembler.shorty(return_type, parameters)),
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
        assembler.ACC_PUBLIC,
        pools.type_id(OBJECT),
        0,
        assembler.NO_INDEX,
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
