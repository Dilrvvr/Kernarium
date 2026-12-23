# SPDX-License-Identifier: GPL-2.0-or-later
"""The code of the WebView renderer probe, assembled by hand into a DEX file with two classes.

The classes are the Java side of webview_renderer_apk.py (the native side is webview_renderer/lock_word_log.cpp, the
page it shows is webview_renderer/page.html). They are written as DEX because the host has no Android SDK;
property_probe_dex.py's assembler and tables do the work and this module only lays out the classes. The Java they
stand for:

    public class Main extends Activity {
        protected void onCreate(Bundle state) {
            super.onCreate(state);
            System.loadLibrary("kwebviewrenderer");     // the thread that watches the discardable segments
            WebView view = new WebView(this);
            view.getSettings().setJavaScriptEnabled(true);
            view.setWebViewClient(new Client());
            setContentView(view);
            String url = getIntent().getStringExtra("url");
            view.loadUrl(url != null ? url : "file:///android_asset/page.html");
        }
    }

    class Client extends WebViewClient {
        public boolean onRenderProcessGone(WebView view, RenderProcessGoneDetail detail) {
            Log.e("WRRenderGone", detail.didCrash() ? "render process gone: didCrash=true"
                                                    : "render process gone: didCrash=false");
            return true;                                // the application survives the renderer
        }
        public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
            Log.i("WRPage", request.getUrl().toString());   // the page's report: it requests a URL that says what it did
            return null;
        }
    }

The page reports what it does by requesting URLs of a host that does not exist (the client logs each request and lets
it fail; a console message reaches the platform log only for a debuggable application, and the probe is not one); the
client reports the death of the renderer, and the library reports the discardable segments of the process.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import hashlib  # noqa: E402
import struct  # noqa: E402
import zlib  # noqa: E402

import property_probe_dex as base  # noqa: E402

PACKAGE_PATH = "org.example.andarium.webviewrenderer"
MAIN_CLASS = f"{PACKAGE_PATH}.Main"
CLIENT_CLASS = f"{PACKAGE_PATH}.Client"
LIBRARY = "kwebviewrenderer"
DEFAULT_URL = "file:///android_asset/page.html"
URL_EXTRA = "url"
PAGE_TAG = "WRPage"
RENDER_GONE_TAG = "WRRenderGone"
RENDER_GONE_CRASH = "render process gone: didCrash=true"
RENDER_GONE_KILLED = "render process gone: didCrash=false"

SYSTEM = "Ljava/lang/System;"
LOG = "Landroid/util/Log;"
ACTIVITY = "Landroid/app/Activity;"
BUNDLE = "Landroid/os/Bundle;"
VIEW = "Landroid/view/View;"
WEB_VIEW = "Landroid/webkit/WebView;"
WEB_SETTINGS = "Landroid/webkit/WebSettings;"
WEB_VIEW_CLIENT = "Landroid/webkit/WebViewClient;"
RENDER_PROCESS_GONE_DETAIL = "Landroid/webkit/RenderProcessGoneDetail;"
WEB_RESOURCE_REQUEST = "Landroid/webkit/WebResourceRequest;"
WEB_RESOURCE_RESPONSE = "Landroid/webkit/WebResourceResponse;"
URI = "Landroid/net/Uri;"

ACC_PROTECTED = 0x4


class DexClass:
    """One class of the file: its descriptor, its superclass, its interfaces, and its methods with their bodies
    (None: native)."""

    def __init__(self, descriptor: str, superclass: str, interfaces: tuple[str, ...] = ()) -> None:
        self.descriptor, self.superclass = descriptor, superclass
        self.interfaces = interfaces
        self.methods: list[
            tuple[base.Method, int, base.Code | None, bool]
        ] = []  # (method, access, body, direct)

    def add(
        self, method: base.Method, access: int, body: base.Code | None, direct: bool = False
    ) -> None:
        self.methods.append((method, access, body, direct))


def build_dex() -> bytes:
    """The DEX file with the two classes."""
    pools = base.Pools()
    main = DexClass(pools.type(base.descriptor(MAIN_CLASS)), pools.type(ACTIVITY))
    client = DexClass(pools.type(base.descriptor(CLIENT_CLASS)), pools.type(WEB_VIEW_CLIENT))

    main_init = pools.method(main.descriptor, "<init>", "V")
    on_create = pools.method(main.descriptor, "onCreate", "V", (BUNDLE,))
    activity_init = pools.method(ACTIVITY, "<init>", "V")
    activity_on_create = pools.method(ACTIVITY, "onCreate", "V", (BUNDLE,))
    set_content_view = pools.method(ACTIVITY, "setContentView", "V", (VIEW,))
    get_intent = pools.method(ACTIVITY, "getIntent", base.INTENT)
    get_string_extra = pools.method(base.INTENT, "getStringExtra", base.STRING, (base.STRING,))
    load_library = pools.method(SYSTEM, "loadLibrary", "V", (base.STRING,))
    view_init = pools.method(WEB_VIEW, "<init>", "V", (base.CONTEXT,))
    get_settings = pools.method(WEB_VIEW, "getSettings", WEB_SETTINGS)
    set_client = pools.method(WEB_VIEW, "setWebViewClient", "V", (WEB_VIEW_CLIENT,))
    load_url = pools.method(WEB_VIEW, "loadUrl", "V", (base.STRING,))
    enable_script = pools.method(WEB_SETTINGS, "setJavaScriptEnabled", "V", ("Z",))

    client_init = pools.method(client.descriptor, "<init>", "V")
    on_gone = pools.method(
        client.descriptor,
        "onRenderProcessGone",
        "Z",
        (WEB_VIEW, RENDER_PROCESS_GONE_DETAIL),
    )
    super_client_init = pools.method(WEB_VIEW_CLIENT, "<init>", "V")
    did_crash = pools.method(RENDER_PROCESS_GONE_DETAIL, "didCrash", "Z")
    log_error = pools.method(LOG, "e", "I", (base.STRING, base.STRING))
    log_info = pools.method(LOG, "i", "I", (base.STRING, base.STRING))
    on_intercept = pools.method(
        client.descriptor,
        "shouldInterceptRequest",
        WEB_RESOURCE_RESPONSE,
        (WEB_VIEW, WEB_RESOURCE_REQUEST),
    )
    get_url = pools.method(WEB_RESOURCE_REQUEST, "getUrl", URI)
    uri_to_string = pools.method(URI, "toString", base.STRING)
    for text in (
        PAGE_TAG,
        LIBRARY,
        URL_EXTRA,
        DEFAULT_URL,
        RENDER_GONE_TAG,
        RENDER_GONE_CRASH,
        RENDER_GONE_KILLED,
    ):
        pools.string(text)

    main_constructor = base.Code(registers=1, ins=1, outs=1)
    main_constructor.op("invoke-direct", activity_init, 0)
    main_constructor.op("return-void")

    # v0 temporary, v1 the view, v2 and v3 temporaries; v4 this, v5 the saved state.
    create = base.Code(registers=6, ins=2, outs=2)
    create.op("invoke-super", activity_on_create, 4, 5)
    create.op("const-string", 0, LIBRARY)
    create.op("invoke-static", load_library, 0)
    create.op("new-instance", 1, WEB_VIEW)
    create.op("invoke-direct", view_init, 1, 4)
    create.op("invoke-virtual", get_settings, 1)
    create.op("move-result-object", 2)
    create.op("const/4", 3, 1)
    create.op("invoke-virtual", enable_script, 2, 3)
    create.op("new-instance", 2, client.descriptor)
    create.op("invoke-direct", client_init, 2)
    create.op("invoke-virtual", set_client, 1, 2)
    create.op("invoke-virtual", set_content_view, 4, 1)
    create.op("invoke-virtual", get_intent, 4)
    create.op("move-result-object", 2)
    create.op("const-string", 3, URL_EXTRA)
    create.op("invoke-virtual", get_string_extra, 2, 3)
    create.op("move-result-object", 2)
    create.op("if-nez", 2, "have")
    create.op("const-string", 2, DEFAULT_URL)
    create.label("have")
    create.op("invoke-virtual", load_url, 1, 2)
    create.op("return-void")

    client_constructor = base.Code(registers=1, ins=1, outs=1)
    client_constructor.op("invoke-direct", super_client_init, 0)
    client_constructor.op("return-void")

    # v0 the tag, v1 the message; v2 this, v3 the view, v4 the detail.
    gone = base.Code(registers=5, ins=3, outs=2)
    gone.op("const-string", 0, RENDER_GONE_TAG)
    gone.op("invoke-virtual", did_crash, 4)
    gone.op("move-result", 1)
    gone.op("if-eqz", 1, "killed")
    gone.op("const-string", 1, RENDER_GONE_CRASH)
    gone.op("goto/16", "log")
    gone.label("killed")
    gone.op("const-string", 1, RENDER_GONE_KILLED)
    gone.label("log")
    gone.op("invoke-static", log_error, 0, 1)
    gone.op("const/4", 0, 1)
    gone.op("return", 0)

    # v0 the tag, v1 the URL; v2 this, v3 the view, v4 the request.
    intercept = base.Code(registers=5, ins=3, outs=2)
    intercept.op("const-string", 0, PAGE_TAG)
    intercept.op("invoke-interface", get_url, 4)
    intercept.op("move-result-object", 1)
    intercept.op("invoke-virtual", uri_to_string, 1)
    intercept.op("move-result-object", 1)
    intercept.op("invoke-static", log_info, 0, 1)
    intercept.op("const/4", 0, 0)
    intercept.op("return-object", 0)

    main.add(main_init, base.ACC_PUBLIC | base.ACC_CONSTRUCTOR, main_constructor, direct=True)
    main.add(on_create, ACC_PROTECTED, create)
    client.add(client_init, base.ACC_PUBLIC | base.ACC_CONSTRUCTOR, client_constructor, direct=True)
    client.add(on_gone, base.ACC_PUBLIC, gone)
    client.add(on_intercept, base.ACC_PUBLIC, intercept)
    return write_dex(pools, [main, client])


def write_dex(pools: base.Pools, classes: list[DexClass]) -> bytes:
    """The DEX file of `classes`, whose methods and strings `pools` already holds."""
    pools.finish()
    string_count, type_count = len(pools.sorted_strings), len(pools.sorted_types)
    proto_count, method_count = len(pools.sorted_protos), len(pools.sorted_methods)

    header_size = 0x70
    string_ids_off = header_size
    type_ids_off = string_ids_off + 4 * string_count
    proto_ids_off = type_ids_off + 4 * type_count
    method_ids_off = proto_ids_off + 12 * proto_count
    class_defs_off = method_ids_off + 8 * method_count
    data_off = class_defs_off + 32 * len(classes)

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
    for dex_class in classes:
        if dex_class.interfaces and dex_class.interfaces not in list_offsets:
            align(4)
            list_offsets[dex_class.interfaces] = data_off + len(data)
            data += struct.pack("<I", len(dex_class.interfaces)) + b"".join(
                struct.pack("<H", pools.type_id(item)) for item in dex_class.interfaces
            )
    sections.append((base.TYPE_TYPE_LIST, len(list_offsets), first))

    code_offsets: dict[int, int] = {}
    first_code = None
    for dex_class in classes:
        for method, _, body, _ in dex_class.methods:
            if body is None:
                continue
            align(4)
            code_offsets[pools.method_id(method)] = data_off + len(data)
            first_code = (
                first_code if first_code is not None else code_offsets[pools.method_id(method)]
            )
            data += base.assemble(body, pools)
    sections.append((base.TYPE_CODE, len(code_offsets), first_code))

    string_offsets = []
    string_first = data_off + len(data)
    for text in pools.sorted_strings:
        string_offsets.append(data_off + len(data))
        data += base.uleb128(len(text)) + base.mutf8(text) + b"\0"
    sections.append((base.TYPE_STRING_DATA, string_count, string_first))

    # Each class's data: its direct methods (the constructor) and virtual methods, each in method-index order with
    # the index written as the difference from the one before.
    class_data_offsets: dict[str, int] = {}
    class_data_first = data_off + len(data)
    for dex_class in classes:
        class_data_offsets[dex_class.descriptor] = data_off + len(data)
        groups = []
        for want_direct in (True, False):
            groups.append(
                sorted(
                    (pools.method_id(method), access, code_offsets.get(pools.method_id(method), 0))
                    for method, access, _, direct in dex_class.methods
                    if direct == want_direct
                )
            )
        data += (
            base.uleb128(0)
            + base.uleb128(0)
            + base.uleb128(len(groups[0]))
            + base.uleb128(len(groups[1]))
        )
        for group in groups:
            previous = 0
            for index, access, code in group:
                data += base.uleb128(index - previous) + base.uleb128(access) + base.uleb128(code)
                previous = index
    sections.append((base.TYPE_CLASS_DATA, len(classes), class_data_first))

    align(4)
    map_offset = data_off + len(data)
    entries = [
        (base.TYPE_HEADER, 1, 0),
        (base.TYPE_STRING_ID, string_count, string_ids_off),
        (base.TYPE_TYPE_ID, type_count, type_ids_off),
        (base.TYPE_PROTO_ID, proto_count, proto_ids_off),
        (base.TYPE_METHOD_ID, method_count, method_ids_off),
        (base.TYPE_CLASS_DEF, len(classes), class_defs_off),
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
    for dex_class in classes:
        tables += struct.pack(
            "<IIIIIIII",
            pools.type_id(dex_class.descriptor),
            base.ACC_PUBLIC,
            pools.type_id(dex_class.superclass),
            list_offsets.get(dex_class.interfaces, 0),
            base.NO_INDEX,
            0,
            class_data_offsets[dex_class.descriptor],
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
        (len(classes), class_defs_off),
    ):
        header += struct.pack("<II", count, offset)
    header += struct.pack("<II", len(data), data_off)
    assert len(header) == header_size, len(header)
    image = bytearray(header + tables + data)
    assert len(image) == total
    image[12:32] = hashlib.sha1(bytes(image[32:])).digest()
    image[8:12] = struct.pack("<I", zlib.adler32(bytes(image[12:])) & 0xFFFFFFFF)
    return bytes(image)
