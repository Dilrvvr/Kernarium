#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The media bridge tool: its image contract, its sources, and its logic on a plain JVM.

android/lineage-24/overlay/media_bridge is `kernarium_media`, a Java tool that Andarium runs as the adb shell user
(`kernarium_media serve 1`): it reads Android's active media session and writes it, with its artwork, as frames on
standard output, and carries out the host's commands from standard input. This test holds what a reader of the files
can state and the image build cannot:

- the module: a java_binary with a wrapper script, installed on system_ext, built against the platform; nothing else in
  its build file; the wrapper starts the tool's class from its jar the way the other shell tools start;
- the wiring: the product installs the tool and sets `ro.kernarium.media_bridge=1`, the build script requires the tool,
  the verifier requires the wrapper and the jar, and the tool has no SELinux rule, no property context and no file
  context of its own (the shell domain reaches the session service as it is);
- the sources: the Apache-2.0 header, no platform class outside the two glue files, and none of what the tool must never
  touch (a file, a socket, a process, a setting, a property, a wake lock, reflection, standard output);
- the bounds: every number that the golden frames' header states is the number that Protocol.java holds;
- the logic: every class but the glue and Main names no platform class. The sources compile and run here against the
  golden frames (tests/unit/andarium/fixtures/media-bridge-golden-frames.txt, which the host's tests read too) and a
  scripted platform: the frames byte for byte, the host's frames and what the tool refuses, text and picture bounds,
  pacing, change detection, the order of the picture and the NOW, commands and their answers, and the tool's lifetime
  on real streams;
- the same logic again with one rule removed at a time, where the named test must fail;
- the glue (AndroidPlatform, Main) compiled against stand-ins shaped after the platform's declarations
  (media_bridge_stubs), which proves its names and types; and AndroidPlatform run (media_bridge_glue/GlueTest) against
  those stand-ins, which the test scripts: which sessions exist, what each read returns or throws, and the callbacks
  the platform would make. The stand-ins hold no behaviour of the platform's: that is the guest test's.

Skipped (status 77) where the host has no JDK.
"""

from __future__ import annotations

__import__("sys").dont_write_bytecode = True

import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]

ANDROID = REPOSITORY / "android" / "lineage-24"
OVERLAY = ANDROID / "overlay"
MODULE = OVERLAY / "media_bridge"
SOURCES = MODULE / "src" / "com" / "kernarium" / "media"
TESTS = HERE / "media_bridge" / "com" / "kernarium" / "media"
GLUE_TESTS = HERE / "media_bridge_glue" / "com" / "kernarium" / "media"
STUBS = HERE / "media_bridge_stubs"
GOLDEN = REPOSITORY / "tests" / "unit" / "andarium" / "fixtures" / "media-bridge-golden-frames.txt"
SEPOLICY = OVERLAY / "sepolicy"
MAKEFILE = OVERLAY / "lineage_andarium.mk"
GLUE = {"AndroidPlatform.java", "Main.java"}
PLATFORM_FREE = {
    "Protocol.java",
    "Utf8.java",
    "Snapshot.java",
    "Position.java",
    "Command.java",
    "ProtocolException.java",
    "Frames.java",
    "FrameReader.java",
    "PixelSource.java",
    "Artwork.java",
    "SessionChoice.java",
    "Bridge.java",
    "Halt.java",
    "Wake.java",
    "Runner.java",
    "Serve.java",
}
# The test classes that run, each printing PASS.
MAINS = ("TextTest", "ChoiceTest", "ArtworkTest", "FrameCodecTest", "BridgeTest", "ServeTest")
GLUE_MAIN = "GlueTest"
SKIP = 77

# What no source of the tool may name, and why. The tool's only way out is the binder calls of the media session
# service and of the sessions themselves, and its two standard streams.
FORBIDDEN = {
    "java.net": "opens a socket",
    "Socket": "opens a socket",
    "java.nio.file": "opens a file",
    "new File(": "opens a file",
    "RandomAccessFile": "opens a file",
    "FileReader": "opens a file",
    "FileWriter": "opens a file",
    "ProcessBuilder": "starts a process",
    "Runtime.getRuntime": "starts a process or loads code",
    "System.load": "loads native code",
    "Class.forName": "loads a class by name",
    "java.lang.reflect": "uses reflection",
    "SystemProperties": "reads or writes a property",
    "Settings.": "reads or writes a setting",
    "WakeLock": "holds a wake lock",
    "PowerManager": "holds a wake lock",
    "ContentResolver": "reaches a content provider",
    "startActivity": "starts an activity",
    "sendBroadcast": "sends a broadcast",
    "bindService": "binds a service",
    "INTERACT_ACROSS_USERS": "reaches another user",
    "System.out": "writes on standard output, which carries frames only",
    "System.setOut": "replaces standard output",
    "printStackTrace": "writes on standard error with a stack of the platform's names",
}


def read(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8")


def strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL))


def module_problems() -> list[str]:
    """The build file and the wrapper: one java_binary, installed on system_ext, started through app_process."""
    problems = []
    text = re.sub(
        r"(?m)^\s*//.*$", "", read(MODULE / "Android.bp")
    )  # line comments only: the glob holds /**/
    modules = re.findall(r"(\w+)\s*\{(.*?)\n\}", text, re.DOTALL)
    names = [name for name, _ in modules]
    if names != ["package", "java_binary"]:
        return [f"Android.bp holds {names}, not a package and one java_binary"]
    body = modules[1][1]
    wanted = [
        'name: "kernarium_media"',
        'wrapper: "kernarium_media"',
        'srcs: ["src/**/*.java"]',
        "platform_apis: true",
        "system_ext_specific: true",
    ]
    for needle in wanted:
        if needle not in body:
            problems.append(f"the java_binary lacks {needle}")
    leftover = re.sub(r"\s+", " ", body)
    for needle in wanted:
        leftover = leftover.replace(re.sub(r"\s+", " ", needle) + ",", "").replace(
            re.sub(r"\s+", " ", needle), ""
        )
    if leftover.strip(" ,"):
        problems.append(f"the java_binary sets something else: {leftover.strip()}")
    wrapper = [
        line
        for line in read(MODULE / "kernarium_media").splitlines()
        if line.strip() and not line.lstrip().startswith("#") or line.startswith("#!")
    ]
    expected = [
        "#!/system/bin/sh",
        "base=/system_ext",
        "export CLASSPATH=$base/framework/kernarium_media.jar",
        'exec app_process $base/bin com.kernarium.media.Main "$@"',
    ]
    if wrapper != expected:
        problems.append(f"the wrapper is {wrapper}, not {expected}")
    if not read(MODULE / "kernarium_media").startswith(
        "#!/system/bin/sh\n# SPDX-License-Identifier: Apache-2.0\n"
    ):
        problems.append("the wrapper lacks its Apache-2.0 header")
    if not read(MODULE / "Android.bp").startswith("// SPDX-License-Identifier: Apache-2.0\n"):
        problems.append("Android.bp lacks its Apache-2.0 header")
    return problems


def wiring_problems() -> list[str]:
    """The product, the build script, the verifier and the policy."""
    problems = []
    makefile = read(MAKEFILE)
    if not re.search(r"^PRODUCT_PACKAGES \+= kernarium_media$", makefile, re.MULTILINE):
        problems.append("the product does not install kernarium_media")
    if not re.search(
        r"^PRODUCT_SYSTEM_EXT_PROPERTIES \+= ro\.kernarium\.media_bridge=1$", makefile, re.MULTILINE
    ):
        problems.append("the product does not set ro.kernarium.media_bridge=1")
    if 'kernarium_media "*' not in read(ANDROID / "build" / "build-aosp.sh"):
        problems.append(
            "build-aosp.sh does not require kernarium_media among the product's packages"
        )
    verifier = read(ANDROID / "tools" / "verify-target-files.py")
    for needle in (
        '"SYSTEM_EXT/bin/kernarium_media"',
        '"SYSTEM_EXT/framework/kernarium_media.jar"',
        'MEDIA_CLASS = "com.kernarium.media.Main"',
        "check_media_command(",
    ):
        if needle not in verifier:
            problems.append(f"verify-target-files.py lacks {needle}")
    # The shell domain reaches the session service as it is, and the tool keeps no property and no file: it has no
    # policy. A rule added for it would widen what the shell may do, which the design does not list.
    for path in sorted(SEPOLICY.rglob("*")):
        if path.is_file() and re.search(r"kernarium_media|media_bridge|media_session", read(path)):
            problems.append(
                f"{path.relative_to(OVERLAY)} names the tool or the media session service: the tool has no policy"
            )
    return problems


def load_tool(name: str):
    """A script of android/lineage-24/tools as a module (its name has a hyphen)."""
    import importlib.util  # noqa: PLC0415

    path = ANDROID / "tools" / f"{name}.py"
    sys.path.insert(0, str(path.parent))
    try:
        specification = importlib.util.spec_from_file_location(
            name.replace("-", "_") + "_media_bridge", path
        )
        module = importlib.util.module_from_spec(specification)
        specification.loader.exec_module(module)
    finally:
        sys.path.remove(str(path.parent))
    return module


def release_claim_problems() -> list[str]:
    """What a release claims of the tool is what the tool is: the version that the product sets as a property is the
    version that Protocol.java speaks and that the golden frames name, the publisher accepts and records it, the manifest
    schema allows it, and the verifier refuses a wrapper that the adb shell user could not run."""
    import io  # noqa: PLC0415
    import zipfile  # noqa: PLC0415

    problems = []
    version = protocol_constants().get("VERSION")
    match = re.search(
        r"^PRODUCT_SYSTEM_EXT_PROPERTIES \+= ro\.kernarium\.media_bridge=(\d+)$",
        read(MAKEFILE),
        re.MULTILINE,
    )
    if match is None:
        return ["lineage_andarium.mk sets no ro.kernarium.media_bridge"]
    claimed = int(match.group(1))
    if claimed != version:
        problems.append(
            f"the product claims protocol version {claimed} and Protocol.java speaks {version}"
        )
    header = re.search(r"protocol version (\d+)", read(GOLDEN))
    if header is None or int(header.group(1)) != version:
        problems.append(
            f"the golden frames are of protocol version {header and header.group(1)}, not {version}"
        )
    publisher = load_tool("publish-release")
    common = load_tool("release_common")
    if claimed not in common.MEDIA_BRIDGE_VERSIONS:
        problems.append(f"the manifest schema does not accept the claimed version {claimed}")

    def target(members: dict[str, str]) -> "zipfile.ZipFile":
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as archive:
            for name, text in members.items():
                archive.writestr(name, text)
        return zipfile.ZipFile(io.BytesIO(stream.getvalue()))

    recorded = publisher.media_bridge_version(
        target(
            {
                "SYSTEM_EXT/etc/build.prop": f"ro.kernarium.media_bridge={claimed}\n",
                "SYSTEM_EXT/bin/kernarium_media": "x",
            }
        )
    )
    if recorded != version:
        problems.append(
            f"the publisher records {recorded} for the property {claimed}, and the tool speaks {version}"
        )
    verifier = load_tool("verify-target-files")
    jar = io.BytesIO()
    with zipfile.ZipFile(jar, "w") as archive:
        archive.writestr("classes.dex", b"dex\n035\0Lcom/kernarium/media/Main;")
    wrapper = read(MODULE / "kernarium_media").encode()
    # The mode that the image gives the command is the partition's filesystem config's, whatever the staged file's mode is:
    # the shell user is neither the owner nor in the group, so everyone must be able to read and run it.
    other = "system_ext/bin/other 0 2000 600 capabilities=0x0\n"
    for line, accepted in (
        ("755", True),
        ("0755", True),
        ("775", True),
        ("555", True),
        ("644", False),
        ("750", False),
        ("700", False),
        ("751", False),
        ("640", False),
        (None, False),
    ):
        config = other + (
            ""
            if line is None
            else f"system_ext/bin/kernarium_media 0 2000 {line} capabilities=0x0\n"
        )
        try:
            verifier.check_media_command(wrapper, jar.getvalue(), set(), config)
            runs = True
        except BaseException as stop:  # noqa: BLE001  (the verifier's failure ends the run, whatever its type)
            runs = False if "could not run it" in str(stop) else None
        if runs is None or runs != accepted:
            problems.append(
                f"the verifier {'refuses' if accepted else 'accepts'} the config line {line} for the command"
            )
    # Two lines that name the command are two modes: the worse one decides.
    twice = (
        other
        + "system_ext/bin/kernarium_media 0 2000 755 capabilities=0x0\nsystem_ext/bin/kernarium_media 0 2000 640 capabilities=0x0\n"
    )
    try:
        verifier.check_media_command(wrapper, jar.getvalue(), set(), twice)
        problems.append(
            "the verifier accepts a config that gives the command a mode of 640 as well as 755"
        )
    except BaseException:  # noqa: BLE001
        pass
    return problems


def source_problems() -> list[str]:
    """What the sources may name."""
    problems = []
    names = {path.name for path in SOURCES.glob("*.java")}
    if names != PLATFORM_FREE | GLUE:
        return [f"the sources are {sorted(names)}, not {sorted(PLATFORM_FREE | GLUE)}"]
    for path in sorted(SOURCES.glob("*.java")):
        raw = read(path)
        if not raw.startswith("// SPDX-License-Identifier: Apache-2.0\n"):
            problems.append(f"{path.name} lacks the Apache-2.0 header: the image carries it")
        text = strip_comments(raw)
        imports = re.findall(r"^import (?:static )?([\w.]+);", text, re.MULTILINE)
        if path.name in PLATFORM_FREE:
            leaked = [
                name
                for name in imports
                if name.startswith(("android.", "com.android.", "dalvik.", "libcore."))
            ]
            if leaked:
                problems.append(f"{path.name} is platform-free and imports {leaked}")
            if re.search(r"\bandroid\.", text):
                problems.append(f"{path.name} is platform-free and names a class of android.*")
        for word, reason in FORBIDDEN.items():
            if word in text:
                problems.append(f"{path.name} names {word}, which {reason}")
    main = strip_comments(read(SOURCES / "Main.java"))
    for needle in ("FileDescriptor.in", "FileDescriptor.out", "FileDescriptor.err"):
        if needle not in main:
            problems.append(f"Main does not use {needle}")
    return problems


def protocol_constants() -> dict[str, int]:
    """Protocol.java's numeric constants, evaluated: integer literals (with `_`, `L` and `f`) and products and sums of them."""
    text = strip_comments(read(SOURCES / "Protocol.java"))
    expressions = dict(re.findall(r"static final (?:int|long|float) (\w+) = ([^;]+);", text))
    values: dict[str, int] = {}

    def value(name: str) -> int:
        if name not in values:
            expression = re.sub(
                r"0x[0-9a-fA-F]+", lambda match: str(int(match.group(0), 16)), expressions[name]
            )
            expression = re.sub(
                r"[A-Z][A-Z_0-9]+", lambda match: str(value(match.group(0))), expression
            )
            expression = re.sub(r"(?<=[0-9])[Lf]\b", "", expression).replace("_", "")
            if re.fullmatch(r"[0-9+*() ]+", expression) is None:
                raise AssertionError(
                    f"Protocol.java's {name} is not a plain integer expression: {expressions[name]}"
                )
            values[name] = int(eval(expression, {"__builtins__": {}}, {}))  # noqa: S307  (digits, + and * only)
        return values[name]

    plain = {name for name, expression in expressions.items() if not expression.startswith("'")}
    return {name: value(name) for name in sorted(plain)}


def golden_bound_problems() -> list[str]:
    """The numbers in the golden file's header are the numbers in Protocol.java: each bound is stated once, and the
    host's tests read it from the file."""
    header = " ".join(line[1:] for line in read(GOLDEN).splitlines() if line.startswith("#"))
    header = re.sub(r"\s+", " ", header)
    constants = protocol_constants()
    # (the constant, the text of the header that states it with its number captured, the factor to the constant's unit)
    rows = [
        ("MAX_PAYLOAD", r"payload of every frame but ARTWORK at most (\d+) bytes", 1),
        (
            "MAX_ARTWORK_PAYLOAD",
            r"ARTWORK payload 8 \+ width \* height \* 4 bytes, exactly; at most (\d+)",
            1,
        ),
        ("MAX_ARTWORK_SIDE", r"width and height from 1 to (\d+);", 1),
        ("MAX_STRING_BYTES", r"string at most (\d+) bytes of valid UTF-8", 1),
        ("MAX_PACKAGE_BYTES", r"package at most (\d+) bytes, ASCII", 1),
        ("MAX_STATE", r"state 0 to (\d+) present", 1),
        ("MAX_MS", r"position -1, or 0 to (10\^12) milliseconds", None),
        ("MAX_SPEED", r"speed finite, -(\d+) to \d+", 1),
        ("MIN_INTERVAL_MS", r"writes a NOW at most every (\d+) ms", 1),
        ("ARTWORK_INTERVAL_MS", r"at most once in (\d+) ms", 1),
        ("ARTWORK_BYTES_PER_MINUTE", r"at most (\d+) payload bytes in any 60 s", 1),
        ("COMMANDS_PER_SECOND", r"carries out at most (\d+) commands in a second", 1),
        ("SEEK_TOLERANCE_MS", r"more than (\d+) s from where", 1000),
        ("MAX_SOURCE_PIXELS", r"no source picture of more than (\d+) pixels", 1),
        ("MAX_SOURCE_SIDE", r"or with a side over (\d+);", 1),
    ]
    problems = []
    for name, pattern, factor in rows:
        match = re.search(pattern, header)
        if match is None:
            problems.append(f"the golden header does not state {name} (it should match {pattern})")
            continue
        stated = 10**12 if factor is None else int(match.group(1)) * factor
        if stated != constants[name]:
            problems.append(
                f"{name} is {constants[name]} in Protocol.java and {stated} in the golden header"
            )
    return problems


def jdk_tool(name: str) -> str | None:
    """A working javac or java: the macOS /usr/bin stubs exist without a JDK, so ask it."""
    path = shutil.which(name)
    if path is None:
        return None
    probe = subprocess.run(
        [path, "-version"],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=60,
        check=False,
    )
    return path if probe.returncode == 0 else None


def run(command: list[str], timeout: int = 240) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=timeout,
        check=False,
    )


def compile_logic(
    javac: str, sources: pathlib.Path, classes: pathlib.Path
) -> subprocess.CompletedProcess[str]:
    classes.mkdir(parents=True, exist_ok=True)
    return run(
        [
            javac,
            "-Xlint:all",
            "-Werror",
            "-encoding",
            "UTF-8",
            "-d",
            str(classes),
            *(str(sources / name) for name in sorted(PLATFORM_FREE)),
            *(str(path) for path in sorted(TESTS.glob("*.java"))),
        ]
    )


def compile_glue(
    javac: str, sources: pathlib.Path, classes: pathlib.Path
) -> subprocess.CompletedProcess[str]:
    """The glue, the logic, their stand-ins and every test."""
    classes.mkdir(parents=True, exist_ok=True)
    return run(
        [
            javac,
            "-Xlint:all",
            "-Werror",
            "-encoding",
            "UTF-8",
            "-d",
            str(classes),
            *(str(path) for path in sorted(STUBS.rglob("*.java"))),
            *(str(sources / name) for name in sorted(PLATFORM_FREE | GLUE)),
            *(str(path) for path in sorted(TESTS.glob("*.java"))),
            *(str(path) for path in sorted(GLUE_TESTS.glob("*.java"))),
        ]
    )


def run_main(java: str, classes: pathlib.Path, main_class: str) -> subprocess.CompletedProcess[str]:
    return run(
        [
            java,
            f"-Dmedia.golden={GOLDEN}",
            "-cp",
            str(classes),
            f"com.kernarium.media.{main_class}",
        ],
        timeout=300,
    )


# One rule removed at a time: (the file, the text, its replacement, the test that must fail). The replacement keeps the
# source valid; the test named for it is the row that holds the rule.
MUTANTS = [
    ("Protocol.java", "MAX_PAYLOAD = 16 * 1024", "MAX_PAYLOAD = 32 * 1024", "FrameCodecTest"),
    ("Protocol.java", "MAX_ARTWORK_SIDE = 512;", "MAX_ARTWORK_SIDE = 1024;", "ArtworkTest"),
    (
        "Protocol.java",
        "MAX_SOURCE_PIXELS = 2048L * 2048L",
        "MAX_SOURCE_PIXELS = 4096L * 4096L",
        "ArtworkTest",
    ),
    ("Protocol.java", "MAX_SOURCE_SIDE = 4096", "MAX_SOURCE_SIDE = 8192", "ArtworkTest"),
    ("Protocol.java", "MAX_STRING_BYTES = 1024", "MAX_STRING_BYTES = 2048", "ChoiceTest"),
    ("Protocol.java", "MAX_PACKAGE_BYTES = 255", "MAX_PACKAGE_BYTES = 511", "TextTest"),
    (
        "Protocol.java",
        "MAX_MS = 1_000_000_000_000L",
        "MAX_MS = 1_000_000_000_000_000L",
        "ChoiceTest",
    ),
    ("Protocol.java", "MAX_SPEED = 16f", "MAX_SPEED = 160f", "ChoiceTest"),
    ("Protocol.java", "MIN_INTERVAL_MS = 250", "MIN_INTERVAL_MS = 0", "BridgeTest"),
    ("Protocol.java", "ARTWORK_INTERVAL_MS = 1000", "ARTWORK_INTERVAL_MS = 0", "BridgeTest"),
    (
        "Protocol.java",
        "ARTWORK_BYTES_PER_MINUTE = 4L * 1024 * 1024",
        "ARTWORK_BYTES_PER_MINUTE = 400L * 1024 * 1024",
        "BridgeTest",
    ),
    ("Protocol.java", "COMMANDS_PER_SECOND = 8", "COMMANDS_PER_SECOND = 800", "BridgeTest"),
    ("Protocol.java", "SEEK_TOLERANCE_MS = 2000", "SEEK_TOLERANCE_MS = 2_000_000", "BridgeTest"),
    (
        "Protocol.java",
        "MAX_CARRY_MS = 24L * 3600 * 1000",
        "MAX_CARRY_MS = 24L * 3600 * 1000 * 1000",
        "TextTest",
    ),
    (
        "Utf8.java",
        "codePoint = REPLACEMENT;\n                }\n            } else if",
        "codePoint = '?';\n                }\n            } else if",
        "FrameCodecTest",
    ),
    (
        "Utf8.java",
        "if (out.size() + size > maxBytes) {",
        "if (out.size() + size > maxBytes + 1) {",
        "TextTest",
    ),
    ("FrameReader.java", "if (header[3] != 0) {", "if (false) {", "FrameCodecTest"),
    ("FrameReader.java", "(header[1] & 0xFF) != Protocol.MAGIC_1", "false", "FrameCodecTest"),
    (
        "FrameReader.java",
        "if (length > Protocol.MAX_PAYLOAD) {",
        "if (length > 0x7FFFFFFFL) {",
        "FrameCodecTest",
    ),
    (
        "FrameReader.java",
        "|| buffer.remaining() != length",
        "|| buffer.remaining() < length",
        "FrameCodecTest",
    ),
    (
        "Artwork.java",
        "sums[4 * ox] += ((argb >> 16) & 0xFF) * a;",
        "sums[4 * ox] += ((argb >> 16) & 0xFF);",
        "ArtworkTest",
    ),
    ("Artwork.java", "return id == 0 ? 1 : id;", "return id;", "ArtworkTest"),
    (
        "Snapshot.java",
        "this.state = state >= 0 && state <= Protocol.MAX_STATE ? state : 0;",
        "this.state = state;",
        "ChoiceTest",
    ),
    (
        "SessionChoice.java",
        "if (!Protocol.isPackageName(candidate.packageName)) {",
        "if (false) {",
        "ChoiceTest",
    ),
    (
        "SessionChoice.java",
        "(changedAtMs == other.changedAtMs && order > other.order)",
        "false",
        "ChoiceTest",
    ),
    ("Bridge.java", "!session.packageName.equals(command.packageName)", "false", "BridgeTest"),
    (
        "Bridge.java",
        "if ((session.actions & requiredActions(op)) == 0) {",
        "if (false) {",
        "BridgeTest",
    ),
    ("Bridge.java", "return ACTION_PLAY | ACTION_PLAY_PAUSE;", "return ACTION_PLAY;", "BridgeTest"),
    (
        "Bridge.java",
        "op = playing ? Protocol.OP_PAUSE : Protocol.OP_PLAY;",
        "op = Protocol.OP_PLAY;",
        "BridgeTest",
    ),
    ("Bridge.java", "command.argumentMs < 0 ||", "", "BridgeTest"),
    ("Bridge.java", "} else if (artwork != null) {", "} else if (false) {", "BridgeTest"),
    (
        "Bridge.java",
        "if (sendArtwork) {\n            sink.write(Frames.artwork",
        "if (sendArtwork && false) {\n            sink.write(Frames.artwork",
        "BridgeTest",
    ),
    ("Bridge.java", "if (++failures >= MAX_READ_FAILURES) {", "if (false) {", "BridgeTest"),
    (
        "Bridge.java",
        "due = Math.max(due, lastNowAt + Protocol.MIN_INTERVAL_MS);",
        "due = Math.max(due, 0);",
        "BridgeTest",
    ),
    ("Bridge.java", "lastArtworkAt = sample(at);", "lastArtworkAt = start;", "BridgeTest"),
    ("Bridge.java", "if (!lastReadKnown) {", "if (false) {", "BridgeTest"),
    (
        "Bridge.java",
        "Snapshot published = snapshot.movedOn(start, publishAt);",
        "Snapshot published = snapshot;",
        "BridgeTest",
    ),
    (
        "Bridge.java",
        "Snapshot published = snapshot.movedOn(start, publishAt);",
        "Snapshot published = snapshot.movedOn(at, publishAt);",
        "BridgeTest",
    ),
    (
        "Bridge.java",
        "long expected = sentSnapshot.movedOn(sentAt, at).positionMs;",
        "long expected = sentSnapshot.positionMs\n                + (long) ((at - sentAt) * (double) sentSnapshot.speed);",
        "BridgeTest",
    ),
    (
        "Snapshot.java",
        "if (positionMs < 0 || !advances() || laterMs <= sinceMs) {",
        "if (!advances() || laterMs <= sinceMs) {",
        "BridgeTest",
    ),
    ("Bridge.java", "playing = causedOp == Protocol.OP_PLAY;", "playing = !playing;", "BridgeTest"),
    ("Bridge.java", "&& at - causedAt < CAUSED_MS) {", ") {", "BridgeTest"),
    ("Bridge.java", "&& causedFromState == session.state", "", "BridgeTest"),
    ("Bridge.java", "causedPackage.equals(session.packageName) &&", "", "BridgeTest"),
    ("Bridge.java", "&& source.sameAs(cachedSource)) {", "&& true) {", "BridgeTest"),
    (
        "Bridge.java",
        "if (source == null || !Artwork.accepts(source.width(), source.height())) {",
        "if (source == null) {",
        "BridgeTest",
    ),
    (
        "Bridge.java",
        "if (cachedSource != null && cachedSource.width() == source.width() && cachedSource.height() == source.height()\n                    && source.sameAs",
        "if (cachedSource != null\n                    && source.sameAs",
        "BridgeTest",
    ),
    (
        "Bridge.java",
        "if (key.equals(cachedKey)) {\n            return cachedArtwork;",
        "if (false) {\n            return cachedArtwork;",
        "BridgeTest",
    ),
    (
        "Bridge.java",
        "Arrays.equals(artwork.digest, heldDigest)",
        "artwork.id == lastArtworkId",
        "BridgeTest",
    ),
    (
        "Bridge.java",
        "artworkId = artwork.idAvoiding(lastArtworkId);",
        "artworkId = artwork.id;",
        "BridgeTest",
    ),
    ("Artwork.java", "if (candidate != held) {", "if (false) {", "ArtworkTest"),
    (
        "Runner.java",
        "static final int QUEUE_BOUND = 16;",
        "static final int QUEUE_BOUND = 1_000_000;",
        "ServeTest",
    ),
    (
        "Serve.java",
        "if (Integer.parseInt(args[1]) != Protocol.VERSION) {",
        "if (false) {",
        "ServeTest",
    ),
    ("Serve.java", "halt.refuse();\n            err.println", "err.println", "ServeTest"),
    (
        "Runner.java",
        "if (endStatus > 0) {\n                        return endStatus;",
        "if (endStatus >= 0) {\n                        return endStatus;",
        "ServeTest",
    ),
    (
        "Halt.java",
        "if (refused) {\n            throw new Halted();",
        "if (false) {\n            throw new Halted();",
        "ServeTest",
    ),
    (
        "Runner.java",
        "halt.check();\n                    bridge.command(command, clock.millis());",
        "bridge.command(command, clock.millis());",
        "ServeTest",
    ),
]


# The same for the glue, which GlueTest runs against its stand-ins.
GLUE_MUTANTS = [
    ("AndroidPlatform.java", "if (changed || !entry.announced) {", "if (changed) {", "GlueTest"),
    ("AndroidPlatform.java", "entry.announced = first;", "entry.announced = false;", "GlueTest"),
    ("AndroidPlatform.java", "entry.announced = first;", "entry.announced = true;", "GlueTest"),
    (
        "AndroidPlatform.java",
        "entry.unknownPosition = state != null && state.getPosition() < 0;",
        "entry.unknownPosition = false;",
        "GlueTest",
    ),
    ("AndroidPlatform.java", "if (state == null && entry.hadState) {", "if (false) {", "GlueTest"),
    (
        "AndroidPlatform.java",
        "} catch (RuntimeException problem) {\n                candidates.remove(chosen);",
        "} catch (IllegalArgumentException problem) {\n                candidates.remove(chosen);",
        "GlueTest",
    ),
    (
        "AndroidPlatform.java",
        "return other instanceof BitmapSource && bitmap.sameAs(((BitmapSource) other).bitmap);",
        "return other instanceof BitmapSource;",
        "GlueTest",
    ),
    (
        "AndroidPlatform.java",
        "if (bitmap.getConfig() == Bitmap.Config.HARDWARE) {\n            return null;",
        "if (false) {\n            return null;",
        "GlueTest",
    ),
    (
        "AndroidPlatform.java",
        "boolean changed = entry.observe(state == null ? 0 : state.getState(), at);",
        "boolean changed = false;\n                    entry.state = state == null ? 0 : state.getState();",
        "GlueTest",
    ),
    (
        "AndroidPlatform.java",
        "} catch (RuntimeException problem) {\n            return absent;",
        "} catch (IllegalArgumentException problem) {\n            return absent;",
        "GlueTest",
    ),
    (
        "AndroidPlatform.java",
        "} catch (RuntimeException problem) {\n                continue;",
        "} catch (IllegalArgumentException problem) {\n                continue;",
        "GlueTest",
    ),
]


def mutant_problems(javac: str, java: str, base: pathlib.Path) -> list[str]:
    """Every row above fails the test that holds it, and compiles."""
    problems = []
    rows = [(compile_logic, row) for row in MUTANTS] + [(compile_glue, row) for row in GLUE_MUTANTS]
    for number, (compile_rows, (name, old, new, main_class)) in enumerate(rows):
        source = SOURCES / name
        text = read(source)
        if text.count(old) != 1:
            problems.append(
                f"mutant {number} ({name}: {old!r}) matches {text.count(old)} places, not one"
            )
            continue
        copy = base / f"mutant{number}"
        shutil.copytree(SOURCES, copy)
        (copy / name).write_text(text.replace(old, new), encoding="utf-8")
        compiled = compile_rows(javac, copy, base / f"mutant{number}-classes")
        if compiled.returncode != 0:
            problems.append(
                f"mutant {number} ({name}: {old!r}) does not compile:\n{compiled.stdout}"
            )
            continue
        ran = run_main(java, base / f"mutant{number}-classes", main_class)
        if ran.returncode == 0 and ran.stdout.rstrip().endswith("PASS"):
            problems.append(f"{main_class} passes with the rule {old!r} of {name} removed")
        shutil.rmtree(copy)
        shutil.rmtree(base / f"mutant{number}-classes")
    return problems


def main() -> int:
    for label, problems in (
        ("module", module_problems()),
        ("wiring", wiring_problems()),
        ("sources", source_problems()),
        ("bounds", golden_bound_problems()),
        ("release claim", release_claim_problems()),
    ):
        if problems:
            print(f"FAIL: the media bridge's {label}: " + "; ".join(problems), file=sys.stderr)
            return 1
    javac, java = jdk_tool("javac"), jdk_tool("java")
    if javac is None or java is None:
        print("SKIP: no JDK (javac and java) on PATH")
        return SKIP
    with tempfile.TemporaryDirectory(prefix="uml-media-bridge-") as scratch:
        base = pathlib.Path(scratch)
        classes = base / "classes"
        compiled = compile_logic(javac, SOURCES, classes)
        if compiled.returncode != 0:
            print(f"FAIL: javac of the logic and its tests:\n{compiled.stdout}", file=sys.stderr)
            return 1
        for main_class in MAINS:
            ran = run_main(java, classes, main_class)
            print(ran.stdout, end="")
            if ran.returncode != 0 or not ran.stdout.rstrip().endswith("PASS"):
                print(f"FAIL: {main_class}", file=sys.stderr)
                return 1
        # The glue runs against stand-ins that the test scripts: the platform's declarations, not its behaviour.
        glue_classes = base / "glue"
        compiled = compile_glue(javac, SOURCES, glue_classes)
        if compiled.returncode != 0:
            print(
                f"FAIL: javac of the glue against the platform's stand-ins:\n{compiled.stdout}",
                file=sys.stderr,
            )
            return 1
        ran = run_main(java, glue_classes, GLUE_MAIN)
        print(ran.stdout, end="")
        if ran.returncode != 0 or not ran.stdout.rstrip().endswith("PASS"):
            print(f"FAIL: {GLUE_MAIN}", file=sys.stderr)
            return 1
        problems = mutant_problems(javac, java, base)
        if problems:
            print("FAIL: a rule is held by no test: " + "; ".join(problems), file=sys.stderr)
            return 1
        print(
            f"mutants: {len(MUTANTS) + len(GLUE_MUTANTS)} rules removed one at a time, each caught"
        )
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
