# SPDX-License-Identifier: GPL-2.0-or-later
"""The WebView renderer probe: an application with a visible WebView, in a 32-bit and a 64-bit build, made without
Android's SDK.

run_android_webview_renderer.py needs an application whose WebView draws many decoded images and that reports when
its renderer process dies. The package is the one of getdents_probe_apk.py's kind: a manifest in Android's binary
XML (orientation_probe_apk.py), a DEX file written by hand (webview_renderer_dex.py), a JAR signature of a throwaway
key, and a native library built with the host's clang and lld, freestanding (oldapp_probe_apk.compile_library). It
has one exported activity, started with `am start -n`, and no permission: the page is an asset and nothing loads
from the network.

The two builds differ in the one native library, which decides the ABI the framework starts the application with:
``arm`` carries lib/armeabi-v7a only (the zygote that forks it is the 32-bit one, and its WebView runs the provider's
32-bit library in the application's own process), ``arm64`` carries lib/arm64-v8a only. Their packages differ in
name, so both can be installed. The page (webview_renderer/page.html) is the same file in both.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib  # noqa: E402

import getdents_probe_apk as getdents  # noqa: E402
import oldapp_probe_apk  # noqa: E402
import orientation_probe_apk as binary_xml  # noqa: E402
import webview_renderer_dex  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
SOURCE = HERE / "webview_renderer" / "lock_word_log.cpp"
PAGE = HERE / "webview_renderer" / "page.html"
LIBRARY = webview_renderer_dex.LIBRARY
#: The libraries the probe's undefined symbols resolve in (oldapp_probe_apk.compile_library).
NEEDED = ("libc.so", "liblog.so")
ACTIVITY = webview_renderer_dex.MAIN_CLASS
#: build -> (package, the library directory of the package, the architecture its library is built for)
BUILDS = {
    "arm": ("org.example.andarium.webviewrenderer", "lib/armeabi-v7a", "armv7"),
    "arm64": ("org.example.andarium.webviewrenderer64", "lib/arm64-v8a", "arm64"),
}
PAGE_ASSET = "assets/page.html"


def package_of(build: str) -> str:
    return BUILDS[build][0]


def component_of(build: str) -> str:
    return f"{package_of(build)}/{ACTIVITY}"


def manifest_tree(build: str, debuggable: bool = False) -> binary_xml.Element:
    """An application with one exported activity that has no intent filter."""
    return binary_xml.Element(
        "manifest",
        (("package", package_of(build)), ("versionCode", 1)),
        (
            binary_xml.Element(
                "uses-sdk",
                (("minSdkVersion", getdents.MIN_SDK), ("targetSdkVersion", getdents.TARGET_SDK)),
            ),
            binary_xml.Element(
                "application",
                (
                    ("label", "WebView Renderer Probe"),
                    *((("debuggable", True),) if debuggable else ()),
                ),
                (binary_xml.Element("activity", (("name", ACTIVITY), ("exported", True))),),
            ),
        ),
    )


def compile_library(build: str, destination: pathlib.Path, *, clang: str, lld: str) -> pathlib.Path:
    """The probe's library for the build's ABI, made with the host's tools."""
    return oldapp_probe_apk.compile_library(
        (SOURCE,),
        destination,
        f"lib{LIBRARY}.so",
        clang=clang,
        lld=lld,
        needed=NEEDED,
        include=SOURCE.parent,
        architecture=BUILDS[build][2],
    )


def build_apk(
    destination: pathlib.Path,
    build: str,
    library: pathlib.Path,
    workdir: pathlib.Path | None = None,
    keystore: pathlib.Path | None = None,
    debuggable: bool = False,
) -> pathlib.Path:
    """The signed package of a build at `destination`."""
    files = {
        "classes.dex": webview_renderer_dex.build_dex(),
        f"{BUILDS[build][1]}/lib{LIBRARY}.so": library.read_bytes(),
        PAGE_ASSET: PAGE.read_bytes(),
    }
    return binary_xml.build_apk(
        destination, workdir, manifest_tree(build, debuggable), files, keystore=keystore
    )
