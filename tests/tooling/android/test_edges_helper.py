#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The display edges helper: its package contract, its sources, and its logic on a plain JVM.

android/lineage-24/overlay/edges is the privileged application that tells Android the shape of the host's screen
(a fabricated overlay of the framework: the display cutout and the rounded corners). This test holds the parts of
its contract that a reader of the files can state and the image build cannot:

- the manifest: one job service and one boot receiver, neither exported, two permissions, no shared uid and no
  other component; the privileged-permission allowlist and the exemption from battery saver (one allow-in-power-save
  entry); the module's installation (privileged, platform-signed, system_ext) and its two files' names;
- the policy sources: the domain, the services it finds, the one property type only it sets, the seapp line that
  selects the domain for the platform-signed privileged package alone, and the product's two lines;
- the sources: they name the two slots and the five resources and nothing else of either, and no user is
  enumerated, switched or queried beyond the system user's own;
- the logic: EdgesRequest, EdgesShape, EdgesBoot, EdgesVerifier, EdgesState, FileStore and EdgesEngine name no platform class. They
  compile and run here against the golden file that the host's tests read too (tests/unit/andarium/fixtures/
  edges-golden.txt) and against a fake overlay manager, display, clock, property and file: the grammar and the
  refusals, the shapes and their dimensions, the verifier's containment, and the engine's slots, trial, budget,
  quarantine, answers and crash recovery; the boot form of the shape against the fixture's boot rows and its loop guard
  (EdgesBootTest), and the helper's adoption of what the overlay manager did at boot (EdgesAdoptTest). The engine is
  killed after each effect of each operation (EdgesCrashTest),
  and driven through fixed-seed random traces of requests, faults, kills, reboots and time, with the invariants
  of the state machine held after every event (EdgesModelTest);
- the glue (EdgesApplier, EdgesJobService, BootReceiver) compiles against stand-ins shaped
  after the platform's declarations (edges_platform_stubs.py), which proves its names and types and nothing of
  its behaviour: that is the guest test's. The job and boot callbacks also run (edges_glue/GlueTest) against
  stand-ins that record what they are asked, for what the guest test cannot easily force: their order (the
  successor watch before the running job is released, the watch armed before readiness is advertised, the timer
  that wakes the helper for work it owes) and their user guard.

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
import xml.etree.ElementTree as ElementTree

HERE = pathlib.Path(__file__).resolve().parent
REPOSITORY = HERE.parents[2]
sys.path.insert(0, str(HERE))
import edges_platform_stubs  # noqa: E402

OVERLAY = REPOSITORY / "android" / "lineage-24" / "overlay"
MODULE = OVERLAY / "edges"
SOURCES = MODULE / "src" / "android" / "kernarium" / "edges"
TESTS = HERE / "edges" / "android" / "kernarium" / "edges"
GLUE_TESTS = HERE / "edges_glue" / "android" / "kernarium" / "edges"
GOLDEN = REPOSITORY / "tests" / "unit" / "andarium" / "fixtures" / "edges-golden.txt"
POLICY = OVERLAY / "sepolicy" / "system_ext" / "private"
MAKEFILE = OVERLAY / "lineage_andarium.mk"
PLATFORM_FREE = {
    "EdgesRequest.java",
    "EdgesShape.java",
    "EdgesBoot.java",
    "EdgesVerifier.java",
    "EdgesPorts.java",
    "EdgesState.java",
    "EdgesEngine.java",
    "FileStore.java",
}
GLUE = {"EdgesApplier.java", "EdgesJobService.java", "BootReceiver.java"}
# The files of the library that the helper and the overlay manager of the framework both link.
LIBRARY_FILES = {"EdgesRequest.java", "EdgesShape.java", "EdgesBoot.java"}
# The test classes that run, each printing PASS.
MAINS = (
    "EdgesRequestTest",
    "EdgesBootTest",
    "EdgesVerifierTest",
    "FileStoreTest",
    "EdgesEngineTest",
    "EdgesAdoptTest",
    "EdgesReplayTest",
    "EdgesCrashTest",
    "EdgesModelTest",
)
GLUE_MAIN = "GlueTest"
ANDROID = "{http://schemas.android.com/apk/res/android}"
PACKAGE = "android.kernarium.edges"
SKIP = 77

# The only resources the helper may set, and the only overlay names it may use.
RESOURCES = {
    "android:string/config_mainBuiltInDisplayCutout",
    "android:string/config_mainBuiltInDisplayCutoutRectApproximation",
    "android:dimen/rounded_corner_radius_top",
    "android:dimen/rounded_corner_radius_bottom",
    "android:dimen/rounded_corner_content_padding",
}
SLOTS = {"edges_a", "edges_b"}
# What no source of the helper may name: a second user, however it is reached, a file of the registered overlay
# (idmap2 names each registration at random), the permission the helper deliberately lacks, or a socket.
FORBIDDEN = {
    "UserManager": "enumerates users",
    "getCurrentUser": "asks which user is current",
    "getRunningUserIds": "asks which users run",
    "getUsers": "enumerates users",
    "INTERACT_ACROSS_USERS": "reaches another user",
    ".frro": "names the registered overlay's file",
    "baseCodePath": "reads the registered overlay's file",
    "WRITE_SECURE_SETTINGS": "writes a secure setting",
    "Socket": "opens a socket",
    "com.android.internal": "names a class of the framework's generated R or its internals, which no stand-in can prove",
}


def read(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8")


def strip_comments(text: str) -> str:
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL))


def manifest_problems() -> list[str]:
    """One job service and one boot receiver, neither exported, two permissions, an identity of its own."""
    root = ElementTree.parse(MODULE / "AndroidManifest.xml").getroot()
    problems = []
    if root.get("package") != PACKAGE:
        problems.append(f"has the package {root.get('package')}, not {PACKAGE}")
    if root.get(f"{ANDROID}sharedUserId") is not None:
        problems.append(
            "shares a uid: the helper has an identity of its own and is not the system uid"
        )
    permissions = sorted(
        child.get(f"{ANDROID}name") or "" for child in root if child.tag == "uses-permission"
    )
    wanted = [
        "android.permission.CHANGE_OVERLAY_PACKAGES",
        "android.permission.RECEIVE_BOOT_COMPLETED",
    ]
    if permissions != wanted:
        problems.append(f"requests {permissions}, not {wanted}")
    problems += [
        f"declares a <{child.tag}> beside its application and permissions"
        for child in root
        if child.tag not in ("uses-permission", "application")
    ]
    application = root.find("application")
    if application is None:
        return problems + ["has no application"]
    if application.get(f"{ANDROID}persistent") != "false":
        problems.append('does not say android:persistent="false": nothing runs between requests')
    if application.get(f"{ANDROID}directBootAware") != "true":
        problems.append("is not direct boot aware: the boot receiver runs before the first unlock")
    if application.get(f"{ANDROID}allowBackup") != "false":
        problems.append('does not say android:allowBackup="false"')
    if application.get(f"{ANDROID}name") is not None:
        problems.append("names an application class")
    components = list(application)
    services = [child for child in components if child.tag == "service"]
    receivers = [child for child in components if child.tag == "receiver"]
    problems += [
        f"declares a <{child.tag}>"
        for child in components
        if child.tag not in ("service", "receiver")
    ]
    if [child.get(f"{ANDROID}name") for child in services] != [".EdgesJobService"]:
        problems.append("does not declare the one service EdgesJobService")
    if [child.get(f"{ANDROID}name") for child in receivers] != [".BootReceiver"]:
        problems.append("does not declare the one receiver BootReceiver")
    for component in services + receivers:
        name = component.get(f"{ANDROID}name")
        if component.get(f"{ANDROID}exported") != "false":
            problems.append(f'does not say android:exported="false" for {name}')
        problems += [
            f"gives {name} android:{attribute}"
            for attribute in ("process", "enabled", "isolatedProcess")
            if component.get(f"{ANDROID}{attribute}") is not None
        ]
    for service in services:
        if service.get(f"{ANDROID}permission") != "android.permission.BIND_JOB_SERVICE":
            problems.append("does not protect its job service with BIND_JOB_SERVICE")
        if len(service) != 0:
            problems.append("gives its job service an intent filter or meta-data")
    for receiver in receivers:
        actions = sorted(
            action.get(f"{ANDROID}name") or ""
            for filter_ in receiver.findall("intent-filter")
            for action in filter_.findall("action")
        )
        boot = [
            "android.intent.action.BOOT_COMPLETED",
            "android.intent.action.LOCKED_BOOT_COMPLETED",
        ]
        if (
            actions != boot
            or len(receiver.findall("intent-filter")) != 1
            or receiver.find("meta-data") is not None
        ):
            problems.append(f"filters the receiver on {actions}, not {boot} in one filter")
    return problems


def allowlist_problems() -> list[str]:
    """The allowlist names the package and the one privileged permission it needs, in a file of the .xml name."""
    path = MODULE / "privapp-permissions-android.kernarium.edges.xml"
    root = ElementTree.parse(path).getroot()
    entries = [
        (entry.get("package"), sorted(permission.get("name") or "" for permission in entry))
        for entry in root.findall("privapp-permissions")
    ]
    wanted = [(PACKAGE, ["android.permission.CHANGE_OVERLAY_PACKAGES"])]
    return (
        []
        if entries == wanted and len(root) == 1
        else [f"the allowlist is {entries}, not {wanted}"]
    )


POWER_SAVE = "power-save-android.kernarium.edges"


def power_save_problems() -> list[str]:
    """The helper is exempt from battery saver: one allow-in-power-save entry for its package, in a file of the .xml name that
    SystemConfig reads from system_ext/etc/sysconfig. A job that a battery saver defers answers no request until it ends."""
    path = MODULE / f"{POWER_SAVE}.xml"
    if not path.is_file():
        return [f"{path.name} is missing: battery saver would hold the helper's jobs"]
    root = ElementTree.parse(path).getroot()
    entries = [(entry.tag, dict(entry.attrib)) for entry in root]
    wanted = [("allow-in-power-save", {"package": PACKAGE})]
    problems = [] if entries == wanted else [f"the power-save file holds {entries}, not {wanted}"]
    if root.tag != "config":
        problems.append(f"the power-save file has the root <{root.tag}>, not <config>")
    return problems


def module_problems() -> list[str]:
    """The module's installation, which the manifest alone does not say."""
    text = strip_comments(read(MODULE / "Android.bp"))
    problems = []
    app = re.search(r"android_app\s*\{(.*?)\n\}", text, re.DOTALL)
    if app is None:
        return ["Android.bp has no android_app"]
    body = app.group(1)
    for needle in (
        'name: "KernariumEdges"',
        "platform_apis: true",
        'certificate: "platform"',
        "privileged: true",
        "system_ext_specific: true",
        f'required: ["privapp-permissions-android.kernarium.edges", "{POWER_SAVE}"]',
        'manifest: "AndroidManifest.xml"',
    ):
        if needle not in body:
            problems.append(f"the android_app lacks {needle}")
    for forbidden in (
        "sharedUserId",
        "uses_libs",
        "system_server",
        "product_specific",
        "vendor: true",
    ):
        if forbidden in body:
            problems.append(f"the android_app sets {forbidden}")
    # The three files the overlay manager of the framework shares are one library, linked statically by both, and the
    # application does not compile them a second time.
    shared = sorted(f'"src/android/kernarium/edges/{name}"' for name in LIBRARY_FILES)
    if 'static_libs: ["kernarium-edges-shape"]' not in body:
        problems.append("the android_app does not link kernarium-edges-shape")
    exclusion = re.search(r"exclude_srcs:\s*\[(.*?)\]", body, re.DOTALL)
    if exclusion is None or sorted(re.findall(r'"[^"]*"', exclusion.group(1))) != shared:
        problems.append(
            "the android_app does not exclude exactly the library's three files from its sources"
        )
    library = re.search(r"java_library\s*\{(.*?)\n\}", text, re.DOTALL)
    if library is None:
        problems.append("Android.bp has no java_library")
    else:
        for needle in ('name: "kernarium-edges-shape"', "platform_apis: true"):
            if needle not in library.group(1):
                problems.append(f"the java_library lacks {needle}")
        srcs = re.search(r"srcs:\s*\[(.*?)\]", library.group(1), re.DOTALL)
        if srcs is None or sorted(re.findall(r'"[^"]*"', srcs.group(1))) != shared:
            problems.append("the java_library is not the library's three files")
        for forbidden in ("static_libs", "libs:", "visibility"):
            if forbidden in library.group(1):
                problems.append(f"the java_library sets {forbidden}")
    etcs = re.findall(r"prebuilt_etc\s*\{(.*?)\n\}", text, re.DOTALL)
    if len(etcs) != 2:
        return problems + [
            f"Android.bp has {len(etcs)} prebuilt_etc modules, not the allowlist and the power-save file"
        ]
    for body, name, directory, what in (
        (etcs[0], "privapp-permissions-android.kernarium.edges", "permissions", "allowlist"),
        (etcs[1], POWER_SAVE, "sysconfig", "power-save"),
    ):
        for needle in (
            f'name: "{name}"',
            f'src: "{name}.xml"',
            "filename_from_src: true",
            f'sub_dir: "{directory}"',
            "system_ext_specific: true",
        ):
            if needle not in body:
                problems.append(f"the {what} module lacks {needle}")
    return problems


def policy_problems() -> list[str]:
    """The domain, its services, its one property type, the line that selects it, and the product's lines."""
    problems = []
    domain = strip_comments(read(POLICY / "kernarium_edges.te").replace("#", "//"))
    for needle in (
        "type kernarium_edges, domain;",
        "typeattribute kernarium_edges coredomain;",
        "app_domain(kernarium_edges)",
        "system_internal_prop(kernarium_edges_prop)",
        "set_prop(kernarium_edges, kernarium_edges_prop)",
        "get_prop(shell, kernarium_edges_prop)",
        "neverallow { domain -kernarium_edges -init } kernarium_edges_prop:property_service set;",
        "neverallow kernarium_edges self:{ tcp_socket udp_socket vsock_socket } *;",
    ):
        if needle not in domain:
            problems.append(f"kernarium_edges.te lacks `{needle}`")
    find = re.findall(r"allow kernarium_edges \{([^}]*)\}:service_manager find;", domain)
    if [sorted(services.split()) for services in find] != [
        [
            "activity_service",
            "display_service",
            "jobscheduler_service",
            "overlay_service",
            "package_service",
        ]
    ]:
        problems.append(f"kernarium_edges finds the services {find}, not the five it calls")
    allows = [line for line in domain.splitlines() if line.strip().startswith("allow ")]
    if len(allows) != 1:
        problems.append(
            f"kernarium_edges.te has {len(allows)} allow rules, not the one for the services"
        )
    quiet = re.findall(r"dontaudit kernarium_edges \{([^}]*)\}:service_manager find;", domain)
    if [sorted(services.split()) for services in quiet] != [
        ["app_function_service", "content_capture_service", "gpu_service", "netstats_service"]
    ]:
        problems.append(
            f"kernarium_edges leaves the finds {quiet} unaudited, not the four the framework's app start asks for"
        )
    dontaudits = [line for line in domain.splitlines() if line.strip().startswith("dontaudit ")]
    if len(dontaudits) != 1:
        problems.append(
            f"kernarium_edges.te has {len(dontaudits)} dontaudit rules, not the one for the four services"
        )
    if any(
        service in " ".join(find)
        for service in (
            "app_function_service",
            "content_capture_service",
            "gpu_service",
            "netstats_service",
        )
    ):
        problems.append(
            "kernarium_edges is allowed to find a service that the framework's app start asks for and it does not use"
        )
    boot = strip_comments(read(POLICY / "kernarium_edges_boot.te").replace("#", "//"))
    for needle in (
        "system_internal_prop(kernarium_edges_boot_prop)",
        "get_prop(system_server, kernarium_edges_boot_prop)",
        "get_prop(kernarium_edges, kernarium_edges_boot_prop)",
        "system_internal_prop(kernarium_edges_boot_state_prop)",
        "set_prop(system_server, kernarium_edges_boot_state_prop)",
        "get_prop(kernarium_edges, kernarium_edges_boot_state_prop)",
        "get_prop(shell, kernarium_edges_boot_state_prop)",
        "neverallow { domain -system_server -init } kernarium_edges_boot_state_prop:property_service set;",
    ):
        if needle not in boot:
            problems.append(f"kernarium_edges_boot.te lacks `{needle}`")
    if len([line for line in boot.splitlines() if line.strip().startswith("allow ")]) != 0:
        problems.append("kernarium_edges_boot.te allows more than the reads and the one set")
    seapp = [
        line for line in read(POLICY / "seapp_contexts").splitlines() if "kernarium_edges" in line
    ]
    wanted = (
        "user=_app seinfo=platform isPrivApp=true name=android.kernarium.edges domain=kernarium_edges "
        "type=app_data_file levelFrom=all"
    )
    if seapp != [wanted]:
        problems.append(f"seapp_contexts selects the domain with {seapp}, not {wanted}")
    properties = [
        line.split()
        for line in read(POLICY / "property_contexts").splitlines()
        if "kernarium_edges" in line and not line.lstrip().startswith("#")
    ]
    if properties != [
        ["sys.kernarium.edges.state", "u:object_r:kernarium_edges_prop:s0", "exact", "string"],
        ["ro.boot.kernarium.edges", "u:object_r:kernarium_edges_boot_prop:s0", "exact", "string"],
        [
            "sys.kernarium.edges.boot",
            "u:object_r:kernarium_edges_boot_state_prop:s0",
            "exact",
            "string",
        ],
    ]:
        problems.append(
            f"property_contexts labels {properties}, not the answer property and the two of the boot shape"
        )
    makefile = read(MAKEFILE)
    if not re.search(r"^PRODUCT_PACKAGES \+= KernariumEdges$", makefile, re.MULTILINE):
        problems.append("the product does not install KernariumEdges")
    if not re.search(
        r"^PRODUCT_SYSTEM_EXT_PROPERTIES \+= ro\.kernarium\.display_edges=1$",
        makefile,
        re.MULTILINE,
    ):
        problems.append("the product does not set ro.kernarium.display_edges=1")
    if not re.search(
        r"^PRODUCT_SYSTEM_EXT_PROPERTIES \+= ro\.kernarium\.display_edges_boot=1$",
        makefile,
        re.MULTILINE,
    ):
        problems.append("the product does not set ro.kernarium.display_edges_boot=1")
    return problems


def source_problems() -> list[str]:
    """What the helper's sources may name: two slots, five resources, no second user, no socket."""
    problems = []
    names = {path.name for path in SOURCES.glob("*.java")}
    if names != PLATFORM_FREE | GLUE:
        problems.append(f"the sources are {sorted(names)}, not {sorted(PLATFORM_FREE | GLUE)}")
        return problems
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
        for word, reason in FORBIDDEN.items():
            if word in text:
                problems.append(f"{path.name} names {word}, which {reason}")
        for literal in re.findall(r'"(android:[^"]*)"', text):
            if literal not in RESOURCES:
                problems.append(
                    f"{path.name} names the resource {literal}, which is not one of the five"
                )
        for literal in re.findall(r'"(edges_[^"]*)"', text):
            if literal not in SLOTS:
                problems.append(
                    f"{path.name} names the overlay {literal}, which is not one of the two slots"
                )
    glue = strip_comments(read(SOURCES / "EdgesApplier.java"))
    for resource in RESOURCES:
        if f'"{resource}"' not in glue:
            problems.append(f"EdgesApplier does not set {resource}")
    if 'PACKAGE = "android.kernarium.edges"' not in glue or "setOwningPackage(PACKAGE)" not in glue:
        problems.append("the fabricated overlay is not owned by the helper's own package")
    if "UserHandle.SYSTEM" not in glue or "USER_SYSTEM" not in glue:
        problems.append("the overlay queries and enables are not those of the system user")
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


def run(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        timeout=240,
        check=False,
    )


def main() -> int:
    for label, problems in (
        ("manifest", manifest_problems()),
        ("allowlist", allowlist_problems()),
        ("power-save file", power_save_problems()),
        ("module", module_problems()),
        ("policy", policy_problems()),
        ("sources", source_problems()),
    ):
        if problems:
            print(f"FAIL: the helper's {label}: " + "; ".join(problems), file=sys.stderr)
            return 1
    javac, java = jdk_tool("javac"), jdk_tool("java")
    if javac is None or java is None:
        print("SKIP: no JDK (javac and java) on PATH")
        return SKIP
    with tempfile.TemporaryDirectory(prefix="uml-edges-helper-") as scratch:
        base = pathlib.Path(scratch)
        classes = base / "classes"
        classes.mkdir()
        compiled = run(
            [
                javac,
                "-Xlint:all",
                "-Werror",
                "-encoding",
                "UTF-8",
                "-d",
                str(classes),
                *(str(SOURCES / name) for name in sorted(PLATFORM_FREE)),
                *(str(path) for path in sorted(TESTS.glob("*.java"))),
            ]
        )
        if compiled.returncode != 0:
            print(f"FAIL: javac of the logic and its tests:\n{compiled.stdout}", file=sys.stderr)
            return 1
        glue_classes = base / "glue"
        glue_classes.mkdir()
        stubs = edges_platform_stubs.write_stubs(base / "stubs")
        compiled = run(
            [
                javac,
                "-Xlint:all",
                "-Werror",
                "-encoding",
                "UTF-8",
                "-d",
                str(glue_classes),
                *(str(path) for path in stubs),
                *(str(SOURCES / name) for name in sorted(PLATFORM_FREE | GLUE)),
            ]
        )
        if compiled.returncode != 0:
            print(
                f"FAIL: javac of the glue against the platform's stand-ins:\n{compiled.stdout}",
                file=sys.stderr,
            )
            return 1
        # The callbacks run against stand-ins that record what they are asked.
        behaviour_classes = base / "behaviour"
        behaviour_classes.mkdir()
        behaviour_stubs = edges_platform_stubs.write_stubs(base / "behaviour-stubs", behaviour=True)
        compiled = run(
            [
                javac,
                "-Xlint:all",
                "-Werror",
                "-encoding",
                "UTF-8",
                "-d",
                str(behaviour_classes),
                *(str(path) for path in behaviour_stubs),
                *(str(SOURCES / name) for name in sorted(PLATFORM_FREE | GLUE)),
                *(str(path) for path in sorted(GLUE_TESTS.glob("*.java"))),
            ]
        )
        if compiled.returncode != 0:
            print(f"FAIL: javac of the glue's callback test:\n{compiled.stdout}", file=sys.stderr)
            return 1
        ran = run([java, "-cp", str(behaviour_classes), f"android.kernarium.edges.{GLUE_MAIN}"])
        print(ran.stdout, end="")
        if ran.returncode != 0 or not ran.stdout.rstrip().endswith("PASS"):
            print(f"FAIL: {GLUE_MAIN}", file=sys.stderr)
            return 1
        for main_class in MAINS:
            ran = run(
                [
                    java,
                    f"-Dedges.golden={GOLDEN}",
                    "-cp",
                    str(classes),
                    f"android.kernarium.edges.{main_class}",
                ]
            )
            print(ran.stdout, end="")
            if ran.returncode != 0 or not ran.stdout.rstrip().endswith("PASS"):
                print(f"FAIL: {main_class}", file=sys.stderr)
                return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
